#include "pipeline/token_context_collector.h"

#include <gtest/gtest.h>
#include <slang/syntax/SyntaxKind.h>

#include <algorithm>
#include <string_view>
#include <vector>

#include "data/format_style.h"
#include "data/lex_context.h"
#include "pipeline/line_joiner.h"
#include "pipeline/policy_assigner.h"
#include "pipeline/token_annotator.h"
#include "pipeline/tree_unwrapper.h"

namespace {

using Kind = slang::syntax::SyntaxKind;

[[nodiscard]] auto contextFor(
    const std::vector<format::UnwrappedLine<format::FormatToken>>& lines,
    std::string_view text) -> std::vector<Kind> {
  for (const auto& line : lines) {
    for (const auto& token : line.tokens) {
      if (token.token.rawText() == text) {
        return token.syntax_context;
      }
    }
  }
  return {};
}

[[nodiscard]] auto contains(const std::vector<Kind>& context, Kind kind)
    -> bool {
  return std::ranges::find(context, kind) != context.end();
}

[[nodiscard]] auto tokenFor(
    const std::vector<format::UnwrappedLine<format::FormatToken>>& lines,
    std::string_view text) -> const format::FormatToken* {
  for (const auto& line : lines) {
    for (const auto& token : line.tokens) {
      if (token.token.rawText() == text) {
        return &token;
      }
    }
  }
  return nullptr;
}

TEST(TokenContextCollectorTest, DistinguishesAdjacentIfNodes) {
  constexpr std::string_view source =
      "module m; initial begin if (a) first = 1; if (b) second = 2; end "
      "endmodule\n";
  LexContext ctx;
  const auto tokens = ctx.lex_string(source);
  const auto lines =
      format::TreeUnwrapper(tokens, format::FormatStyle::defaults(), source)
          .unwrap();
  const auto contextualized = format::collectTokenContexts(lines, source);
  const auto* first = tokenFor(contextualized, "first");
  const auto* second = tokenFor(contextualized, "second");
  ASSERT_NE(first, nullptr);
  ASSERT_NE(second, nullptr);
  const auto ifAncestor = [](const format::FormatToken& token) {
    return std::ranges::find_if(token.syntax_ancestors, [](const auto& node) {
      return node.kind == Kind::ConditionalStatement;
    });
  };
  const auto first_if = ifAncestor(*first);
  const auto second_if = ifAncestor(*second);
  ASSERT_NE(first_if, first->syntax_ancestors.end());
  ASSERT_NE(second_if, second->syntax_ancestors.end());
  EXPECT_NE(*first_if, *second_if);
  EXPECT_LT(first_if->end, second_if->start);
}

TEST(TokenContextCollectorTest, AnnotatorUsesCstRolesAcrossUnwrappedLines) {
  constexpr std::string_view source =
      "module m; foo #(.P(2)) inst (\n.a(value)\n); endmodule\n";
  LexContext ctx;
  const auto tokens = ctx.lex_string(source);
  const auto style = format::FormatStyle::defaults();
  const auto lines = format::TreeUnwrapper(tokens, style, source).unwrap();
  const auto contextualized = format::collectTokenContexts(lines, source);
  const auto annotated = format::TokenAnnotator(style).annotateWithDiagnostics(
      contextualized, source);
  const auto* type = tokenFor(annotated.lines, "foo");
  const auto* parameter = tokenFor(annotated.lines, "P");
  const auto* instance = tokenFor(annotated.lines, "inst");
  const auto* port = tokenFor(annotated.lines, "a");
  ASSERT_NE(type, nullptr);
  ASSERT_NE(parameter, nullptr);
  ASSERT_NE(instance, nullptr);
  ASSERT_NE(port, nullptr);
  EXPECT_EQ(type->type, format::TokenType::kTypeName);
  EXPECT_EQ(parameter->type, format::TokenType::kParameterName);
  EXPECT_EQ(instance->type, format::TokenType::kInstanceName);
  EXPECT_EQ(port->type, format::TokenType::kPortName);
}

TEST(TokenContextCollectorTest, DistinguishesPortDimensionRoles) {
  constexpr std::string_view source =
      "module m (input logic [7:0] a[3:0]); endmodule\n";
  LexContext ctx;
  const auto tokens = ctx.lex_string(source);
  const auto lines =
      format::TreeUnwrapper(tokens, format::FormatStyle::defaults(), source)
          .unwrap();
  const auto contextualized = format::collectTokenContexts(lines, source);
  std::vector<const format::FormatToken*> brackets;
  for (const auto& line : contextualized) {
    for (const auto& token : line.tokens) {
      if (token.token.rawText() == "[") {
        brackets.push_back(&token);
      }
    }
  }
  ASSERT_EQ(brackets.size(), 2U);
  EXPECT_TRUE(
      format::hasSyntaxAncestor(*brackets.at(0), Kind::VariableDimension));
  EXPECT_FALSE(format::hasSyntaxAncestor(*brackets.at(0), Kind::Declarator));
  EXPECT_TRUE(
      format::hasSyntaxAncestor(*brackets.at(1), Kind::VariableDimension));
  EXPECT_TRUE(format::hasSyntaxAncestor(*brackets.at(1), Kind::Declarator));
}

TEST(TokenContextCollectorTest, JoinerUsesIfNodeWhenLineDepthIsUnavailable) {
  constexpr std::string_view source =
      "module m; initial begin if (a) first = 1; if (b) second = 2; end "
      "endmodule\n";
  LexContext ctx;
  const auto tokens = ctx.lex_string(source);
  const auto style = format::FormatStyle::defaults();
  const auto unwrapped = format::TreeUnwrapper(tokens, style, source).unwrap();
  const auto contextualized = format::collectTokenContexts(unwrapped, source);
  auto lines = format::TokenAnnotator(style)
                   .annotateWithDiagnostics(contextualized, source)
                   .lines;
  format::PolicyAssigner(style).assign(lines);
  for (auto& line : lines) {
    line.nesting_level = 0;
  }
  format::LineJoiner(style).join(lines);
  for (std::string_view body : {"first", "second"}) {
    const auto line =
        std::ranges::find_if(lines, [body](const auto& candidate) {
          return std::ranges::any_of(candidate.tokens,
                                     [body](const auto& token) {
                                       return token.token.rawText() == body;
                                     });
        });
    ASSERT_NE(line, lines.end());
    EXPECT_EQ(line->tokens.front().token.kind,
              slang::parsing::TokenKind::IfKeyword);
  }
}

TEST(TokenContextCollectorTest, RecordsClosestAncestorsBeforeModule) {
  constexpr std::string_view source =
      "module m; initial begin if (enable) value = 1; end endmodule\n";
  LexContext ctx;
  const auto tokens = ctx.lex_string(source);
  const auto lines =
      format::TreeUnwrapper(tokens, format::FormatStyle::defaults(), source)
          .unwrap();
  const auto contextualized = format::collectTokenContexts(lines, source);
  const auto annotated = format::TokenAnnotator(format::FormatStyle::defaults())
                             .annotateWithDiagnostics(contextualized, source);

  const auto context = contextFor(annotated.lines, "value");
  ASSERT_TRUE(contains(context, Kind::ConditionalStatement));
  ASSERT_TRUE(contains(context, Kind::ModuleDeclaration));
  const auto conditional =
      std::ranges::find(context, Kind::ConditionalStatement);
  const auto module = std::ranges::find(context, Kind::ModuleDeclaration);
  EXPECT_LT(conditional - context.begin(), module - context.begin());
}

TEST(TokenContextCollectorTest, ParsesBothConditionalBranchesInModule) {
  constexpr std::string_view source =
      "module m; initial begin\n"
      "`ifdef FEATURE\n"
      "if (enable) active_value = 1;\n"
      "`else\n"
      "if (enable) inactive_value = 2;\n"
      "`endif\n"
      "end endmodule\n";
  LexContext ctx;
  const auto tokens = ctx.lex_string(source);
  const auto lines =
      format::TreeUnwrapper(tokens, format::FormatStyle::defaults(), source)
          .unwrap();
  const auto contextualized = format::collectTokenContexts(lines, source);

  for (const std::string_view name : {"active_value", "inactive_value"}) {
    const auto context = contextFor(contextualized, name);
    EXPECT_TRUE(contains(context, Kind::ConditionalStatement)) << name;
    EXPECT_TRUE(contains(context, Kind::ModuleDeclaration)) << name;
    const auto* token = tokenFor(contextualized, name);
    ASSERT_NE(token, nullptr);
    const auto conditional =
        std::ranges::find_if(token->syntax_ancestors, [](const auto& node) {
          return node.kind == Kind::ConditionalStatement;
        });
    ASSERT_NE(conditional, token->syntax_ancestors.end());
    EXPECT_LE(conditional->start, token->token.location().offset());
    EXPECT_GT(conditional->end, token->token.location().offset());
  }
}

TEST(TokenContextCollectorTest, PreservesOuterContextInNestedInactiveBranch) {
  constexpr std::string_view source =
      "module m; initial begin\n"
      "`ifdef OUTER\n"
      "`ifdef INNER\n"
      "if (enable) nested_value = 1;\n"
      "`else\n"
      "if (enable) other_value = 2;\n"
      "`endif\n"
      "`else\n"
      "if (enable) outer_value = 3;\n"
      "`endif\n"
      "end endmodule\n";
  LexContext ctx;
  const auto tokens = ctx.lex_string(source);
  const auto lines =
      format::TreeUnwrapper(tokens, format::FormatStyle::defaults(), source)
          .unwrap();
  const auto contextualized = format::collectTokenContexts(lines, source);

  for (const std::string_view name :
       {"nested_value", "other_value", "outer_value"}) {
    const auto context = contextFor(contextualized, name);
    EXPECT_TRUE(contains(context, Kind::ConditionalStatement)) << name;
    EXPECT_TRUE(contains(context, Kind::ModuleDeclaration)) << name;
  }
}

TEST(TokenContextCollectorTest, KeepsIfParentOutsideConditionalRegion) {
  constexpr std::string_view source =
      "module m; initial if (enable)\n"
      "`ifdef FEATURE\n"
      "active_value = 1;\n"
      "`else\n"
      "inactive_value = 2;\n"
      "`endif\n"
      "endmodule\n";
  LexContext ctx;
  const auto tokens = ctx.lex_string(source);
  const auto lines =
      format::TreeUnwrapper(tokens, format::FormatStyle::defaults(), source)
          .unwrap();
  const auto contextualized = format::collectTokenContexts(lines, source);

  for (const std::string_view name : {"active_value", "inactive_value"}) {
    const auto context = contextFor(contextualized, name);
    EXPECT_TRUE(contains(context, Kind::ConditionalStatement)) << name;
    EXPECT_TRUE(contains(context, Kind::ModuleDeclaration)) << name;
  }
}

TEST(TokenContextCollectorTest, ParsesConditionalExpressionFragmentInModule) {
  constexpr std::string_view source =
      "module m; assign y = a\n"
      "`ifdef USE_ADD\n"
      " + add_value\n"
      "`else\n"
      " * mul_value\n"
      "`endif\n"
      "; endmodule\n";
  LexContext ctx;
  const auto tokens = ctx.lex_string(source);
  const auto lines =
      format::TreeUnwrapper(tokens, format::FormatStyle::defaults(), source)
          .unwrap();
  const auto contextualized = format::collectTokenContexts(lines, source);

  const auto add_context = contextFor(contextualized, "add_value");
  const auto mul_context = contextFor(contextualized, "mul_value");
  EXPECT_TRUE(contains(add_context, Kind::AddExpression));
  EXPECT_TRUE(contains(mul_context, Kind::MultiplyExpression));
  EXPECT_TRUE(contains(add_context, Kind::ModuleDeclaration));
  EXPECT_TRUE(contains(mul_context, Kind::ModuleDeclaration));
}

TEST(TokenContextCollectorTest, ParsesConditionalTopLevelModule) {
  constexpr std::string_view source =
      "`ifdef FEATURE\n"
      "module active_module; assign y = active_value; endmodule\n"
      "`else\n"
      "module inactive_module; assign y = inactive_value; endmodule\n"
      "`endif\n";
  LexContext ctx;
  const auto tokens = ctx.lex_string(source);
  const auto lines =
      format::TreeUnwrapper(tokens, format::FormatStyle::defaults(), source)
          .unwrap();
  const auto contextualized = format::collectTokenContexts(lines, source);

  EXPECT_TRUE(contains(contextFor(contextualized, "active_value"),
                       Kind::ModuleDeclaration));
  EXPECT_TRUE(contains(contextFor(contextualized, "inactive_value"),
                       Kind::ModuleDeclaration));
}

TEST(TokenContextCollectorTest, ParsesIndependentConditionalGroups) {
  constexpr std::string_view source =
      "module m; initial begin\n"
      "`ifdef FIRST\n"
      "if (a) first_active = 1;\n"
      "`else\n"
      "if (b) first_inactive = 2;\n"
      "`endif\n"
      "`ifdef SECOND\n"
      "if (c) second_active = 3;\n"
      "`else\n"
      "if (d) second_inactive = 4;\n"
      "`endif\n"
      "end endmodule\n";
  LexContext ctx;
  const auto tokens = ctx.lex_string(source);
  const auto lines =
      format::TreeUnwrapper(tokens, format::FormatStyle::defaults(), source)
          .unwrap();
  const auto contextualized = format::collectTokenContexts(lines, source);

  for (const std::string_view name :
       {"first_active", "first_inactive", "second_active", "second_inactive"}) {
    const auto context = contextFor(contextualized, name);
    EXPECT_TRUE(contains(context, Kind::ConditionalStatement)) << name;
    EXPECT_TRUE(contains(context, Kind::ModuleDeclaration)) << name;
  }
}

TEST(TokenContextCollectorTest, InactiveAdjacentIfNodesKeepSeparateSpans) {
  constexpr std::string_view source =
      "module m; initial begin\n"
      "`ifdef FEATURE\n"
      "if (a) active_value = 1;\n"
      "`else\n"
      "if (b) first_inactive = 2;\n"
      "if (c) second_inactive = 3;\n"
      "`endif\n"
      "end endmodule\n";
  LexContext ctx;
  const auto tokens = ctx.lex_string(source);
  const auto lines =
      format::TreeUnwrapper(tokens, format::FormatStyle::defaults(), source)
          .unwrap();
  const auto contextualized = format::collectTokenContexts(lines, source);
  const auto* first = tokenFor(contextualized, "first_inactive");
  const auto* second = tokenFor(contextualized, "second_inactive");
  ASSERT_NE(first, nullptr);
  ASSERT_NE(second, nullptr);
  const auto ifAncestor = [](const format::FormatToken& token) {
    return std::ranges::find_if(token.syntax_ancestors, [](const auto& node) {
      return node.kind == Kind::ConditionalStatement;
    });
  };
  const auto first_if = ifAncestor(*first);
  const auto second_if = ifAncestor(*second);
  ASSERT_NE(first_if, first->syntax_ancestors.end());
  ASSERT_NE(second_if, second->syntax_ancestors.end());
  EXPECT_NE(*first_if, *second_if);
  EXPECT_LT(first_if->end, second_if->start);
}

}  // namespace
