#include <gtest/gtest.h>
#include <slang/parsing/Token.h>
#include <slang/parsing/TokenKind.h>

#include <cstddef>
#include <ostream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "data/format_style.h"
#include "data/lex_context.h"
#include "data/unwrapped_line.h"
#include "pipeline/tree_unwrapper.h"

namespace {

using TK = slang::parsing::TokenKind;
using Line = format::UnwrappedLine<slang::parsing::Token>;
using PP = format::PartitionPolicy;

constexpr size_t kColumnLimit = 100;
constexpr size_t kIndent = 2;

// ---------------------------------------------------------------------------
// Snapshot types — a lightweight copy of the tree that supports operator==
// and can be built by hand for expected values.
// ---------------------------------------------------------------------------

struct TokSnap {
  TK kind;
  std::string text;
  auto operator==(const TokSnap&) const -> bool = default;
};

struct LineSnap {
  std::vector<TokSnap> tokens;
  size_t indent = 0;
  auto operator==(const LineSnap& other) const -> bool = default;
};

// Converters from real lines to snapshots.

auto snap(const slang::parsing::Token& t) -> TokSnap {
  return {.kind = t.kind, .text = std::string(t.rawText())};
}

auto snap(const Line& l) -> LineSnap {
  LineSnap s{.indent = l.indentation_spaces};
  for (const auto& token : l.tokens) {
    s.tokens.push_back(snap(token));
  }
  return s;
}

auto snap(const std::vector<Line>& lines) -> std::vector<LineSnap> {
  std::vector<LineSnap> result;
  result.reserve(lines.size());
  for (const auto& l : lines) {
    // These snapshots describe source constructs; EOF is tested separately.
    if (l.tokens.size() == 1 && l.tokens.front().kind == TK::EndOfFile) {
      continue;
    }
    result.push_back(snap(l));
  }
  return result;
}

// Builders for constructing expected snapshots by hand.

// N — build a token snapshot from its kind and raw text.
auto N(TK kind, std::string_view text) -> TokSnap {
  return {.kind = kind, .text = std::string(text)};
}

// L — build a line snapshot from indent level, partition policy, and tokens.
auto L(size_t indent, PP policy, std::vector<TokSnap> tokens) -> LineSnap {
  return {.tokens = std::move(tokens), .indent = indent};
}

auto policyName(PP policy) -> std::string_view {
  switch (policy) {
    case PP::kAlwaysExpand:
      return "AlwaysExpand";
    case PP::kFitOnLineElseExpand:
      return "FitOnLineElseExpand";
    case PP::kAssignmentAlignment:
      return "AssignmentAlignment";
    case PP::kTabularAlignment:
      return "TabularAlignment";
    case PP::kAlreadyFormatted:
      return "AlreadyFormatted";
  }
  return "Unknown";
}

auto operator<<(std::ostream& os, const TokSnap& tok) -> std::ostream& {
  return os << slang::parsing::toString(tok.kind) << "(" << tok.text << ")";
}

auto operator<<(std::ostream& os, const LineSnap& line) -> std::ostream& {
  os << "{indent=" << line.indent << ", tokens=";
  ::testing::internal::UniversalPrint(line.tokens, &os);
  return os << "}";
}

// ---------------------------------------------------------------------------
// Fixture — keeps LexContext alive so token memory outlives UnwrappedLine.
// GTest creates a fresh instance per TEST_F, so no shared state between tests.
// ---------------------------------------------------------------------------

class TreeUnwrapperTest : public ::testing::Test {
 protected:
  auto parse(std::string_view src) -> std::vector<Line> {
    tokens_ = ctx_.lex_string(src);
    const format::FormatStyle style = {.column_limit = kColumnLimit,
                                       .indentation_spaces = kIndent};
    return format::TreeUnwrapper(tokens_, style, ctx_.source_text()).unwrap();
  }

  auto parseWithDiagnostics(std::string_view src) -> format::UnwrapResult {
    tokens_ = ctx_.lex_string(src);
    const format::FormatStyle style = {.column_limit = kColumnLimit,
                                       .indentation_spaces = kIndent};
    return format::TreeUnwrapper(tokens_, style, ctx_.source_text())
        .unwrapWithDiagnostics();
  }

 private:
  LexContext ctx_;
  std::vector<slang::parsing::Token> tokens_;
};

}  // namespace

// NOLINTBEGIN(misc-use-internal-linkage,bugprone-throwing-static-initialization,cert-err58-cpp,cppcoreguidelines-owning-memory,modernize-use-trailing-return-type)

// ---- module header ----------------------------------------------------------

TEST_F(TreeUnwrapperTest, KeepsEofTriviaAfterLastStatement) {
  auto lines = parse("x = 1; // trailing comment");
  ASSERT_EQ(lines.size(), 2);
  ASSERT_EQ(lines.back().tokens.size(), 1);
  const auto& eof = lines.back().tokens.front();
  EXPECT_EQ(eof.kind, TK::EndOfFile);
  ASSERT_EQ(eof.trivia().size(), 2);
  EXPECT_EQ(eof.trivia().back().getRawText(), "// trailing comment");
}

TEST_F(TreeUnwrapperTest, EmptyFileContainsOnlyEof) {
  const auto lines = parse("");
  ASSERT_EQ(lines.size(), 1);
  ASSERT_EQ(lines.front().tokens.size(), 1);
  EXPECT_EQ(lines.front().tokens.front().kind, TK::EndOfFile);
}

TEST_F(TreeUnwrapperTest, UnclosedParenthesisDoesNotConsumeEof) {
  const auto lines = parse("if (a // unfinished");
  ASSERT_EQ(lines.size(), 2);
  EXPECT_EQ(lines.front().tokens.back().kind, TK::Identifier);
  ASSERT_EQ(lines.back().tokens.size(), 1);
  EXPECT_EQ(lines.back().tokens.front().kind, TK::EndOfFile);
}

TEST_F(TreeUnwrapperTest, ModuleHeaderWithoutPorts) {
  auto lines = parse("module foo (); endmodule");

  const std::vector<LineSnap> expected = {
      L(0, PP::kFitOnLineElseExpand,
        {
            N(TK::ModuleKeyword, "module"),
            N(TK::Identifier, "foo"),
            N(TK::OpenParenthesis, "("),
            N(TK::CloseParenthesis, ")"),
            N(TK::Semicolon, ";"),
        }),
      L(0, PP::kAlwaysExpand,
        {
            N(TK::EndModuleKeyword, "endmodule"),
        }),
  };

  EXPECT_EQ(snap(lines), expected);
}

TEST_F(TreeUnwrapperTest, ThreePortsBecomeThreeLines) {
  auto lines = parse(
      "module counter (input logic clk, input logic rst_n, output logic [3:0] "
      "count);"
      " endmodule");

  const std::vector<LineSnap> expected = {
      L(0, PP::kFitOnLineElseExpand,
        {
            N(TK::ModuleKeyword, "module"),
            N(TK::Identifier, "counter"),
            N(TK::OpenParenthesis, "("),
        }),
      // port 0: input logic clk ,
      L(kIndent, PP::kTabularAlignment,
        {
            N(TK::InputKeyword, "input"),
            N(TK::LogicKeyword, "logic"),
            N(TK::Identifier, "clk"),
            N(TK::Comma, ","),
        }),
      // port 1: input logic rst_n ,
      L(kIndent, PP::kTabularAlignment,
        {
            N(TK::InputKeyword, "input"),
            N(TK::LogicKeyword, "logic"),
            N(TK::Identifier, "rst_n"),
            N(TK::Comma, ","),
        }),
      // port 2: output logic [3:0] count  — no trailing comma
      L(kIndent, PP::kTabularAlignment,
        {
            N(TK::OutputKeyword, "output"),
            N(TK::LogicKeyword, "logic"),
            N(TK::OpenBracket, "["),
            N(TK::IntegerLiteral, "3"),
            N(TK::Colon, ":"),
            N(TK::IntegerLiteral, "0"),
            N(TK::CloseBracket, "]"),
            N(TK::Identifier, "count"),
        }),
      L(0, PP::kFitOnLineElseExpand,
        {
            N(TK::CloseParenthesis, ")"),
            N(TK::Semicolon, ";"),
        }),
      L(0, PP::kAlwaysExpand,
        {
            N(TK::EndModuleKeyword, "endmodule"),
        }),
  };

  EXPECT_EQ(snap(lines), expected);
}

TEST_F(TreeUnwrapperTest, BodyDeclarationsWithKeywordsUseTabularAlignment) {
  auto lines = parse("module m (); logic a; output logic y; endmodule");

  const std::vector<LineSnap> expected = {
      L(0, PP::kFitOnLineElseExpand,
        {
            N(TK::ModuleKeyword, "module"),
            N(TK::Identifier, "m"),
            N(TK::OpenParenthesis, "("),
            N(TK::CloseParenthesis, ")"),
            N(TK::Semicolon, ";"),
        }),
      L(kIndent, PP::kTabularAlignment,
        {
            N(TK::LogicKeyword, "logic"),
            N(TK::Identifier, "a"),
            N(TK::Semicolon, ";"),
        }),
      L(kIndent, PP::kTabularAlignment,
        {
            N(TK::OutputKeyword, "output"),
            N(TK::LogicKeyword, "logic"),
            N(TK::Identifier, "y"),
            N(TK::Semicolon, ";"),
        }),
      L(0, PP::kAlwaysExpand,
        {
            N(TK::EndModuleKeyword, "endmodule"),
        }),
  };

  EXPECT_EQ(snap(lines), expected);
}

TEST_F(TreeUnwrapperTest, ParameterizedInstantiationIsParsedBeforeFallback) {
  auto lines = parse("module m (); child #(8) u_child (clk, rst_n); endmodule");

  const std::vector<LineSnap> expected = {
      L(0, PP::kFitOnLineElseExpand,
        {
            N(TK::ModuleKeyword, "module"),
            N(TK::Identifier, "m"),
            N(TK::OpenParenthesis, "("),
            N(TK::CloseParenthesis, ")"),
            N(TK::Semicolon, ";"),
        }),
      L(kIndent, PP::kFitOnLineElseExpand,
        {
            N(TK::Identifier, "child"),
            N(TK::Hash, "#"),
            N(TK::OpenParenthesis, "("),
        }),
      L(kIndent, PP::kFitOnLineElseExpand,
        {
            N(TK::IntegerLiteral, "8"),
        }),
      L(kIndent, PP::kFitOnLineElseExpand,
        {
            N(TK::CloseParenthesis, ")"),
            N(TK::Identifier, "u_child"),
            N(TK::OpenParenthesis, "("),
        }),
      L(kIndent, PP::kTabularAlignment,
        {
            N(TK::Identifier, "clk"),
            N(TK::Comma, ","),
        }),
      L(kIndent, PP::kTabularAlignment,
        {
            N(TK::Identifier, "rst_n"),
        }),
      L(kIndent, PP::kFitOnLineElseExpand,
        {
            N(TK::CloseParenthesis, ")"),
            N(TK::Semicolon, ";"),
        }),
      L(0, PP::kAlwaysExpand,
        {
            N(TK::EndModuleKeyword, "endmodule"),
        }),
  };

  EXPECT_EQ(snap(lines), expected);
}

TEST_F(TreeUnwrapperTest, MprfConditionalPortsKeepDirectivesAsLines) {
  auto lines = parse(
      "`include \"scr1_arch_description.svh\"\n"
      "module scr1_pipe_mprf (\n"
      "`ifdef SCR1_MPRF_RST_EN\n"
      "input logic rst_n,\n"
      "`endif\n"
      "input logic clk\n"
      ");"
      "endmodule : scr1_pipe_mprf");

  const std::vector<LineSnap> expected = {
      L(0, PP::kAlwaysExpand,
        {
            N(TK::Directive, "`include"),
            N(TK::StringLiteral, "\"scr1_arch_description.svh\""),
        }),
      L(0, PP::kFitOnLineElseExpand,
        {
            N(TK::ModuleKeyword, "module"),
            N(TK::Identifier, "scr1_pipe_mprf"),
            N(TK::OpenParenthesis, "("),
        }),
      L(0, PP::kAlwaysExpand,
        {
            N(TK::Directive, "`ifdef"),
            N(TK::Identifier, "SCR1_MPRF_RST_EN"),
        }),
      L(kIndent, PP::kTabularAlignment,
        {
            N(TK::InputKeyword, "input"),
            N(TK::LogicKeyword, "logic"),
            N(TK::Identifier, "rst_n"),
            N(TK::Comma, ","),
        }),
      L(0, PP::kAlwaysExpand,
        {
            N(TK::Directive, "`endif"),
        }),
      L(kIndent, PP::kTabularAlignment,
        {
            N(TK::InputKeyword, "input"),
            N(TK::LogicKeyword, "logic"),
            N(TK::Identifier, "clk"),
        }),
      L(0, PP::kFitOnLineElseExpand,
        {
            N(TK::CloseParenthesis, ")"),
            N(TK::Semicolon, ";"),
        }),
      L(0, PP::kAlwaysExpand,
        {
            N(TK::EndModuleKeyword, "endmodule"),
            N(TK::Colon, ":"),
            N(TK::Identifier, "scr1_pipe_mprf"),
        }),
  };

  EXPECT_EQ(snap(lines), expected);
}

TEST_F(TreeUnwrapperTest, PortListKeepsUnknownBacktickAsMacroUsage) {
  auto lines = parse(
      "module m (`SCR1_PORT(input logic a, b), input logic c); endmodule");

  const std::vector<LineSnap> expected = {
      L(0, PP::kFitOnLineElseExpand,
        {
            N(TK::ModuleKeyword, "module"),
            N(TK::Identifier, "m"),
            N(TK::OpenParenthesis, "("),
        }),
      L(kIndent, PP::kTabularAlignment,
        {
            N(TK::Directive, "`SCR1_PORT"),
            N(TK::OpenParenthesis, "("),
            N(TK::InputKeyword, "input"),
            N(TK::LogicKeyword, "logic"),
            N(TK::Identifier, "a"),
            N(TK::Comma, ","),
            N(TK::Identifier, "b"),
            N(TK::CloseParenthesis, ")"),
            N(TK::Comma, ","),
        }),
      L(kIndent, PP::kTabularAlignment,
        {
            N(TK::InputKeyword, "input"),
            N(TK::LogicKeyword, "logic"),
            N(TK::Identifier, "c"),
        }),
      L(0, PP::kFitOnLineElseExpand,
        {
            N(TK::CloseParenthesis, ")"),
            N(TK::Semicolon, ";"),
        }),
      L(0, PP::kAlwaysExpand,
        {
            N(TK::EndModuleKeyword, "endmodule"),
        }),
  };

  EXPECT_EQ(snap(lines), expected);
}

TEST_F(TreeUnwrapperTest, MprfRamAttributeDeclarationsStayFlat) {
  auto lines = parse(
      "module m ();\n"
      "`ifdef SCR1_TRGT_FPGA_INTEL_MAX10\n"
      "(* ramstyle = \"M9K\" *) logic [`SCR1_XLEN-1:0] mprf_int "
      "[1:`SCR1_MPRF_SIZE-1];\n"
      "`else\n"
      "type_scr1_mprf_v [1:`SCR1_MPRF_SIZE-1] mprf_int;\n"
      "`endif\n"
      "endmodule");

  const std::vector<LineSnap> expected = {
      L(0, PP::kFitOnLineElseExpand,
        {
            N(TK::ModuleKeyword, "module"),
            N(TK::Identifier, "m"),
            N(TK::OpenParenthesis, "("),
            N(TK::CloseParenthesis, ")"),
            N(TK::Semicolon, ";"),
        }),
      L(0, PP::kAlwaysExpand,
        {
            N(TK::Directive, "`ifdef"),
            N(TK::Identifier, "SCR1_TRGT_FPGA_INTEL_MAX10"),
        }),
      L(kIndent, PP::kTabularAlignment,
        {
            N(TK::OpenParenthesis, "("),
            N(TK::Star, "*"),
            N(TK::Identifier, "ramstyle"),
            N(TK::Equals, "="),
            N(TK::StringLiteral, "\"M9K\""),
            N(TK::Star, "*"),
            N(TK::CloseParenthesis, ")"),
            N(TK::LogicKeyword, "logic"),
            N(TK::OpenBracket, "["),
            N(TK::Directive, "`SCR1_XLEN"),
            N(TK::Minus, "-"),
            N(TK::IntegerLiteral, "1"),
            N(TK::Colon, ":"),
            N(TK::IntegerLiteral, "0"),
            N(TK::CloseBracket, "]"),
            N(TK::Identifier, "mprf_int"),
            N(TK::OpenBracket, "["),
            N(TK::IntegerLiteral, "1"),
            N(TK::Colon, ":"),
            N(TK::Directive, "`SCR1_MPRF_SIZE"),
            N(TK::Minus, "-"),
            N(TK::IntegerLiteral, "1"),
            N(TK::CloseBracket, "]"),
            N(TK::Semicolon, ";"),
        }),
      L(0, PP::kAlwaysExpand,
        {
            N(TK::Directive, "`else"),
        }),
      L(kIndent, PP::kAlwaysExpand,
        {
            N(TK::Identifier, "type_scr1_mprf_v"),
            N(TK::OpenBracket, "["),
            N(TK::IntegerLiteral, "1"),
            N(TK::Colon, ":"),
            N(TK::Directive, "`SCR1_MPRF_SIZE"),
            N(TK::Minus, "-"),
            N(TK::IntegerLiteral, "1"),
            N(TK::CloseBracket, "]"),
            N(TK::Identifier, "mprf_int"),
            N(TK::Semicolon, ";"),
        }),
      L(0, PP::kAlwaysExpand,
        {
            N(TK::Directive, "`endif"),
        }),
      L(0, PP::kAlwaysExpand,
        {
            N(TK::EndModuleKeyword, "endmodule"),
        }),
  };

  EXPECT_EQ(snap(lines), expected);
}

TEST_F(TreeUnwrapperTest, ConditionalModuleBranchesShareEndmodule) {
  auto result = parseWithDiagnostics(
      "`ifdef USE_A\n"
      "module m_a ();\n"
      "`else\n"
      "module m_b ();\n"
      "`endif\n"
      "logic x;\n"
      "endmodule");

  const std::vector<LineSnap> expected = {
      L(0, PP::kAlwaysExpand,
        {
            N(TK::Directive, "`ifdef"),
            N(TK::Identifier, "USE_A"),
        }),
      L(0, PP::kFitOnLineElseExpand,
        {
            N(TK::ModuleKeyword, "module"),
            N(TK::Identifier, "m_a"),
            N(TK::OpenParenthesis, "("),
            N(TK::CloseParenthesis, ")"),
            N(TK::Semicolon, ";"),
        }),
      L(0, PP::kAlwaysExpand,
        {
            N(TK::Directive, "`else"),
        }),
      L(0, PP::kFitOnLineElseExpand,
        {
            N(TK::ModuleKeyword, "module"),
            N(TK::Identifier, "m_b"),
            N(TK::OpenParenthesis, "("),
            N(TK::CloseParenthesis, ")"),
            N(TK::Semicolon, ";"),
        }),
      L(0, PP::kAlwaysExpand,
        {
            N(TK::Directive, "`endif"),
        }),
      L(kIndent, PP::kTabularAlignment,
        {
            N(TK::LogicKeyword, "logic"),
            N(TK::Identifier, "x"),
            N(TK::Semicolon, ";"),
        }),
      L(0, PP::kAlwaysExpand,
        {
            N(TK::EndModuleKeyword, "endmodule"),
        }),
  };

  EXPECT_TRUE(result.warnings.empty());
  EXPECT_EQ(snap(result.lines), expected);
}

TEST_F(TreeUnwrapperTest,
       ConditionalModuleBranchesCanHavePreludeBeforeSharedEndmodule) {
  auto result = parseWithDiagnostics(
      "`ifdef USE_A\n"
      "localparam int SELECTED = 0;\n"
      "module m_a ();\n"
      "`else\n"
      "localparam int SELECTED = 1;\n"
      "module m_b ();\n"
      "`endif\n"
      "logic x;\n"
      "endmodule");

  const std::vector<LineSnap> expected = {
      L(0, PP::kAlwaysExpand,
        {
            N(TK::Directive, "`ifdef"),
            N(TK::Identifier, "USE_A"),
        }),
      L(0, PP::kAlwaysExpand,
        {
            N(TK::LocalParamKeyword, "localparam"),
            N(TK::IntKeyword, "int"),
            N(TK::Identifier, "SELECTED"),
            N(TK::Equals, "="),
            N(TK::IntegerLiteral, "0"),
            N(TK::Semicolon, ";"),
        }),
      L(0, PP::kFitOnLineElseExpand,
        {
            N(TK::ModuleKeyword, "module"),
            N(TK::Identifier, "m_a"),
            N(TK::OpenParenthesis, "("),
            N(TK::CloseParenthesis, ")"),
            N(TK::Semicolon, ";"),
        }),
      L(0, PP::kAlwaysExpand,
        {
            N(TK::Directive, "`else"),
        }),
      L(0, PP::kAlwaysExpand,
        {
            N(TK::LocalParamKeyword, "localparam"),
            N(TK::IntKeyword, "int"),
            N(TK::Identifier, "SELECTED"),
            N(TK::Equals, "="),
            N(TK::IntegerLiteral, "1"),
            N(TK::Semicolon, ";"),
        }),
      L(0, PP::kFitOnLineElseExpand,
        {
            N(TK::ModuleKeyword, "module"),
            N(TK::Identifier, "m_b"),
            N(TK::OpenParenthesis, "("),
            N(TK::CloseParenthesis, ")"),
            N(TK::Semicolon, ";"),
        }),
      L(0, PP::kAlwaysExpand,
        {
            N(TK::Directive, "`endif"),
        }),
      L(kIndent, PP::kTabularAlignment,
        {
            N(TK::LogicKeyword, "logic"),
            N(TK::Identifier, "x"),
            N(TK::Semicolon, ";"),
        }),
      L(0, PP::kAlwaysExpand,
        {
            N(TK::EndModuleKeyword, "endmodule"),
        }),
  };

  EXPECT_TRUE(result.warnings.empty());
  EXPECT_EQ(snap(result.lines), expected);
}

// ---- always_ff --------------------------------------------------------------

TEST_F(TreeUnwrapperTest, AlwaysFFHeaderOnOwnLine) {
  auto lines =
      parse("module m (); always_ff @(posedge clk) begin end endmodule");

  const std::vector<LineSnap> expected = {
      // module m ();
      L(0, PP::kFitOnLineElseExpand,
        {
            N(TK::ModuleKeyword, "module"),
            N(TK::Identifier, "m"),
            N(TK::OpenParenthesis, "("),
            N(TK::CloseParenthesis, ")"),
            N(TK::Semicolon, ";"),
        }),
      // always_ff @(posedge clk) begin  — indent 1*kIndent
      L(kIndent, PP::kAlwaysExpand,
        {
            N(TK::AlwaysFFKeyword, "always_ff"),
            N(TK::At, "@"),
            N(TK::OpenParenthesis, "("),
            N(TK::PosEdgeKeyword, "posedge"),
            N(TK::Identifier, "clk"),
            N(TK::CloseParenthesis, ")"),
            N(TK::BeginKeyword, "begin"),
        }),
      // end  — indent 1*kIndent
      L(kIndent, PP::kAlwaysExpand,
        {
            N(TK::EndKeyword, "end"),
        }),
      // endmodule
      L(0, PP::kAlwaysExpand,
        {
            N(TK::EndModuleKeyword, "endmodule"),
        }),
  };

  EXPECT_EQ(snap(lines), expected);
}

TEST_F(TreeUnwrapperTest, ProceduralDelayKeepsNestedBlockBoundaries) {
  auto result = parseWithDiagnostics(
      "module m; initial begin\n"
      "  #1 if (ready) begin\n"
      "    $display(\"ready\");\n"
      "  end\n"
      "  #(2) begin\n"
      "    done = 1;\n"
      "  end\n"
      "end endmodule\n");

  EXPECT_TRUE(result.warnings.empty());
  const auto lines = snap(result.lines);
  ASSERT_EQ(lines.size(), 10);
  EXPECT_EQ(lines.at(2).tokens.front(), N(TK::Hash, "#"));
  EXPECT_EQ(lines.at(2).tokens.at(2), N(TK::IfKeyword, "if"));
  EXPECT_EQ(lines.at(2).tokens.back(), N(TK::BeginKeyword, "begin"));
  EXPECT_EQ(lines.at(4).tokens.front(), N(TK::EndKeyword, "end"));
  EXPECT_EQ(lines.at(5).tokens.front(), N(TK::Hash, "#"));
  EXPECT_EQ(lines.at(5).tokens.back(), N(TK::BeginKeyword, "begin"));
  EXPECT_EQ(lines.at(7).tokens.front(), N(TK::EndKeyword, "end"));
  EXPECT_EQ(lines.at(8).tokens.front(), N(TK::EndKeyword, "end"));
  EXPECT_EQ(lines.at(9).tokens.front(), N(TK::EndModuleKeyword, "endmodule"));
}

TEST_F(TreeUnwrapperTest, ConstraintItemsStayWithinBraceBoundaries) {
  auto result = parseWithDiagnostics(
      "class a; rand int x; extern constraint ext; "
      "constraint c { x == 0; if (x) { x < 5; } } endclass "
      "constraint a::ext { x == 1; }");

  EXPECT_TRUE(result.warnings.empty());
  const auto lines = snap(result.lines);
  ASSERT_EQ(lines.size(), 11);
  EXPECT_EQ(lines.at(2).tokens.front(), N(TK::ExternKeyword, "extern"));
  EXPECT_EQ(lines.at(3).tokens.front(), N(TK::ConstraintKeyword, "constraint"));
  EXPECT_EQ(lines.at(3).tokens.back(), N(TK::OpenBrace, "{"));
  EXPECT_EQ(lines.at(4).tokens.back(), N(TK::Semicolon, ";"));
  EXPECT_EQ(lines.at(5).tokens.front(), N(TK::IfKeyword, "if"));
  EXPECT_EQ(lines.at(5).tokens.back(), N(TK::CloseBrace, "}"));
  EXPECT_EQ(lines.at(6).tokens.front(), N(TK::CloseBrace, "}"));
  EXPECT_EQ(lines.at(8).tokens.front(), N(TK::ConstraintKeyword, "constraint"));
  EXPECT_EQ(lines.at(10).tokens.front(), N(TK::CloseBrace, "}"));
}

TEST_F(TreeUnwrapperTest, DistributionItemsSplitAtTopLevelCommas) {
  auto result = parseWithDiagnostics(
      "class c; constraint d { "
      "x dist {[1:4] :/ 2, 9 := 3}; "
      "} endclass");

  EXPECT_TRUE(result.warnings.empty());
  const auto lines = snap(result.lines);
  ASSERT_EQ(lines.size(), 8U);
  EXPECT_EQ(lines.at(2).tokens.at(1), N(TK::DistKeyword, "dist"));
  EXPECT_EQ(lines.at(2).tokens.back(), N(TK::OpenBrace, "{"));
  EXPECT_EQ(lines.at(3).tokens.back(), N(TK::Comma, ","));
  EXPECT_EQ(lines.at(4).tokens.front(), N(TK::IntegerLiteral, "9"));
  EXPECT_EQ(lines.at(5).tokens.front(), N(TK::CloseBrace, "}"));
}

TEST_F(TreeUnwrapperTest, RandsequenceProductionsKeepActionBlocksIntact) {
  auto result = parseWithDiagnostics(
      "function int F(); randsequence(main) "
      "main: first second; first: { x = 1; }; "
      "second: { x = x + 2; }; endsequence "
      "return x; endfunction");

  EXPECT_TRUE(result.warnings.empty());
  const auto lines = snap(result.lines);
  ASSERT_EQ(lines.size(), 8);
  EXPECT_EQ(lines.at(1).tokens.front(),
            N(TK::RandSequenceKeyword, "randsequence"));
  EXPECT_EQ(lines.at(2).tokens.back(), N(TK::Semicolon, ";"));
  EXPECT_EQ(lines.at(3).tokens.front(), N(TK::Identifier, "first"));
  EXPECT_EQ(lines.at(3).tokens.back(), N(TK::Semicolon, ";"));
  EXPECT_EQ(lines.at(4).tokens.front(), N(TK::Identifier, "second"));
  EXPECT_EQ(lines.at(5).tokens.front(),
            N(TK::EndSequenceKeyword, "endsequence"));
  EXPECT_EQ(lines.at(6).tokens.front(), N(TK::ReturnKeyword, "return"));
  EXPECT_EQ(lines.at(7).tokens.front(),
            N(TK::EndFunctionKeyword, "endfunction"));
}

TEST_F(TreeUnwrapperTest, ConditionalAlwaysFFBranchesShareBeginEndBody) {
  auto result = parseWithDiagnostics(
      "module m ();\n"
      "`ifndef USE_ALT_CLK\n"
      "always_ff @(posedge clk) begin\n"
      "`else\n"
      "always_ff @(posedge alt_clk) begin\n"
      "`endif\n"
      "if (rst) begin\n"
      "q <= d;\n"
      "end\n"
      "end\n"
      "endmodule");

  const std::vector<LineSnap> expected = {
      L(0, PP::kFitOnLineElseExpand,
        {
            N(TK::ModuleKeyword, "module"),
            N(TK::Identifier, "m"),
            N(TK::OpenParenthesis, "("),
            N(TK::CloseParenthesis, ")"),
            N(TK::Semicolon, ";"),
        }),
      L(0, PP::kAlwaysExpand,
        {
            N(TK::Directive, "`ifndef"),
            N(TK::Identifier, "USE_ALT_CLK"),
        }),
      L(kIndent, PP::kAlwaysExpand,
        {
            N(TK::AlwaysFFKeyword, "always_ff"),
            N(TK::At, "@"),
            N(TK::OpenParenthesis, "("),
            N(TK::PosEdgeKeyword, "posedge"),
            N(TK::Identifier, "clk"),
            N(TK::CloseParenthesis, ")"),
            N(TK::BeginKeyword, "begin"),
        }),
      L(0, PP::kAlwaysExpand,
        {
            N(TK::Directive, "`else"),
        }),
      L(kIndent, PP::kAlwaysExpand,
        {
            N(TK::AlwaysFFKeyword, "always_ff"),
            N(TK::At, "@"),
            N(TK::OpenParenthesis, "("),
            N(TK::PosEdgeKeyword, "posedge"),
            N(TK::Identifier, "alt_clk"),
            N(TK::CloseParenthesis, ")"),
            N(TK::BeginKeyword, "begin"),
        }),
      L(0, PP::kAlwaysExpand,
        {
            N(TK::Directive, "`endif"),
        }),
      L(kIndent * 2, PP::kAlwaysExpand,
        {
            N(TK::IfKeyword, "if"),
            N(TK::OpenParenthesis, "("),
            N(TK::Identifier, "rst"),
            N(TK::CloseParenthesis, ")"),
            N(TK::BeginKeyword, "begin"),
        }),
      L(kIndent * 3, PP::kAlwaysExpand,
        {
            N(TK::Identifier, "q"),
            N(TK::LessThanEquals, "<="),
            N(TK::Identifier, "d"),
            N(TK::Semicolon, ";"),
        }),
      L(kIndent * 2, PP::kAlwaysExpand,
        {
            N(TK::EndKeyword, "end"),
        }),
      L(kIndent, PP::kAlwaysExpand,
        {
            N(TK::EndKeyword, "end"),
        }),
      L(0, PP::kAlwaysExpand,
        {
            N(TK::EndModuleKeyword, "endmodule"),
        }),
  };

  EXPECT_TRUE(result.warnings.empty());
  EXPECT_EQ(snap(result.lines), expected);
}

TEST_F(TreeUnwrapperTest, MprfResetAlwaysFFWithAggregateLiteral) {
  auto lines = parse(
      "module m ();\n"
      "`ifdef SCR1_MPRF_RST_EN\n"
      "always_ff @(posedge clk, negedge rst_n) begin "
      "if (~rst_n) begin "
      "mprf_int <= '{default: '0}; "
      "end else if (wr_req_vd) begin "
      "mprf_int[exu2mprf_rd_addr_i] <= exu2mprf_rd_data_i; "
      "end "
      "end\n"
      "`endif\n"
      "endmodule");

  const std::vector<LineSnap> expected = {
      L(0, PP::kFitOnLineElseExpand,
        {
            N(TK::ModuleKeyword, "module"),
            N(TK::Identifier, "m"),
            N(TK::OpenParenthesis, "("),
            N(TK::CloseParenthesis, ")"),
            N(TK::Semicolon, ";"),
        }),
      L(0, PP::kAlwaysExpand,
        {
            N(TK::Directive, "`ifdef"),
            N(TK::Identifier, "SCR1_MPRF_RST_EN"),
        }),
      L(kIndent, PP::kAlwaysExpand,
        {
            N(TK::AlwaysFFKeyword, "always_ff"),
            N(TK::At, "@"),
            N(TK::OpenParenthesis, "("),
            N(TK::PosEdgeKeyword, "posedge"),
            N(TK::Identifier, "clk"),
            N(TK::Comma, ","),
            N(TK::NegEdgeKeyword, "negedge"),
            N(TK::Identifier, "rst_n"),
            N(TK::CloseParenthesis, ")"),
            N(TK::BeginKeyword, "begin"),
        }),
      L(kIndent * 2, PP::kAlwaysExpand,
        {
            N(TK::IfKeyword, "if"),
            N(TK::OpenParenthesis, "("),
            N(TK::Tilde, "~"),
            N(TK::Identifier, "rst_n"),
            N(TK::CloseParenthesis, ")"),
            N(TK::BeginKeyword, "begin"),
        }),
      L(kIndent * 3, PP::kAlwaysExpand,
        {
            N(TK::Identifier, "mprf_int"),
            N(TK::LessThanEquals, "<="),
            N(TK::ApostropheOpenBrace, "'{"),
            N(TK::DefaultKeyword, "default"),
            N(TK::Colon, ":"),
            N(TK::UnbasedUnsizedLiteral, "'0"),
            N(TK::CloseBrace, "}"),
            N(TK::Semicolon, ";"),
        }),
      L(kIndent * 2, PP::kAlwaysExpand,
        {
            N(TK::EndKeyword, "end"),
            N(TK::ElseKeyword, "else"),
            N(TK::IfKeyword, "if"),
            N(TK::OpenParenthesis, "("),
            N(TK::Identifier, "wr_req_vd"),
            N(TK::CloseParenthesis, ")"),
            N(TK::BeginKeyword, "begin"),
        }),
      L(kIndent * 3, PP::kAlwaysExpand,
        {
            N(TK::Identifier, "mprf_int"),
            N(TK::OpenBracket, "["),
            N(TK::Identifier, "exu2mprf_rd_addr_i"),
            N(TK::CloseBracket, "]"),
            N(TK::LessThanEquals, "<="),
            N(TK::Identifier, "exu2mprf_rd_data_i"),
            N(TK::Semicolon, ";"),
        }),
      L(kIndent * 2, PP::kAlwaysExpand,
        {
            N(TK::EndKeyword, "end"),
        }),
      L(kIndent, PP::kAlwaysExpand,
        {
            N(TK::EndKeyword, "end"),
        }),
      L(0, PP::kAlwaysExpand,
        {
            N(TK::Directive, "`endif"),
        }),
      L(0, PP::kAlwaysExpand,
        {
            N(TK::EndModuleKeyword, "endmodule"),
        }),
  };

  EXPECT_EQ(snap(lines), expected);
}

TEST_F(TreeUnwrapperTest, MprfSimulationAssertionStaysSingleStatementLine) {
  auto lines = parse(
      "module m ();\n"
      "`ifdef SCR1_TRGT_SIMULATION\n"
      "SCR1_SVA_MPRF_WRITEX : assert property ("
      "@(negedge clk) disable iff (~rst_n) "
      "exu2mprf_w_req_i |-> !$isunknown({exu2mprf_rd_addr_i, "
      "(|exu2mprf_rd_addr_i ? exu2mprf_rd_data_i : `SCR1_XLEN'd0)})"
      ") else $error(\"MPRF error: unknown values\");\n"
      "`endif\n"
      "endmodule");

  const std::vector<LineSnap> expected = {
      L(0, PP::kFitOnLineElseExpand,
        {
            N(TK::ModuleKeyword, "module"),
            N(TK::Identifier, "m"),
            N(TK::OpenParenthesis, "("),
            N(TK::CloseParenthesis, ")"),
            N(TK::Semicolon, ";"),
        }),
      L(0, PP::kAlwaysExpand,
        {
            N(TK::Directive, "`ifdef"),
            N(TK::Identifier, "SCR1_TRGT_SIMULATION"),
        }),
      L(kIndent, PP::kAlwaysExpand,
        {
            N(TK::Identifier, "SCR1_SVA_MPRF_WRITEX"),
            N(TK::Colon, ":"),
            N(TK::AssertKeyword, "assert"),
            N(TK::PropertyKeyword, "property"),
            N(TK::OpenParenthesis, "("),
            N(TK::At, "@"),
            N(TK::OpenParenthesis, "("),
            N(TK::NegEdgeKeyword, "negedge"),
            N(TK::Identifier, "clk"),
            N(TK::CloseParenthesis, ")"),
            N(TK::DisableKeyword, "disable"),
            N(TK::IffKeyword, "iff"),
            N(TK::OpenParenthesis, "("),
            N(TK::Tilde, "~"),
            N(TK::Identifier, "rst_n"),
            N(TK::CloseParenthesis, ")"),
            N(TK::Identifier, "exu2mprf_w_req_i"),
            N(TK::OrMinusArrow, "|->"),
            N(TK::Exclamation, "!"),
            N(TK::SystemIdentifier, "$isunknown"),
            N(TK::OpenParenthesis, "("),
            N(TK::OpenBrace, "{"),
            N(TK::Identifier, "exu2mprf_rd_addr_i"),
            N(TK::Comma, ","),
            N(TK::OpenParenthesis, "("),
            N(TK::Or, "|"),
            N(TK::Identifier, "exu2mprf_rd_addr_i"),
            N(TK::Question, "?"),
            N(TK::Identifier, "exu2mprf_rd_data_i"),
            N(TK::Colon, ":"),
            N(TK::Directive, "`SCR1_XLEN"),
            N(TK::IntegerBase, "'d"),
            N(TK::IntegerLiteral, "0"),
            N(TK::CloseParenthesis, ")"),
            N(TK::CloseBrace, "}"),
            N(TK::CloseParenthesis, ")"),
            N(TK::CloseParenthesis, ")"),
            N(TK::ElseKeyword, "else"),
            N(TK::SystemIdentifier, "$error"),
            N(TK::OpenParenthesis, "("),
            N(TK::StringLiteral, "\"MPRF error: unknown values\""),
            N(TK::CloseParenthesis, ")"),
            N(TK::Semicolon, ";"),
        }),
      L(0, PP::kAlwaysExpand,
        {
            N(TK::Directive, "`endif"),
        }),
      L(0, PP::kAlwaysExpand,
        {
            N(TK::EndModuleKeyword, "endmodule"),
        }),
  };

  EXPECT_EQ(snap(lines), expected);
}

TEST_F(TreeUnwrapperTest, LabeledAssertionElseBeginParsesActionBlock) {
  auto result = parseWithDiagnostics(
      "module m ();\n"
      "`ifdef SIM\n"
      "A_CHECK : assert property (@(posedge clk) ok) else begin\n"
      "$error(\"bad\");\n"
      "end\n"
      "`endif\n"
      "endmodule");

  const std::vector<LineSnap> expected = {
      L(0, PP::kFitOnLineElseExpand,
        {
            N(TK::ModuleKeyword, "module"),
            N(TK::Identifier, "m"),
            N(TK::OpenParenthesis, "("),
            N(TK::CloseParenthesis, ")"),
            N(TK::Semicolon, ";"),
        }),
      L(0, PP::kAlwaysExpand,
        {
            N(TK::Directive, "`ifdef"),
            N(TK::Identifier, "SIM"),
        }),
      L(kIndent, PP::kAlwaysExpand,
        {
            N(TK::Identifier, "A_CHECK"),
            N(TK::Colon, ":"),
            N(TK::AssertKeyword, "assert"),
            N(TK::PropertyKeyword, "property"),
            N(TK::OpenParenthesis, "("),
            N(TK::At, "@"),
            N(TK::OpenParenthesis, "("),
            N(TK::PosEdgeKeyword, "posedge"),
            N(TK::Identifier, "clk"),
            N(TK::CloseParenthesis, ")"),
            N(TK::Identifier, "ok"),
            N(TK::CloseParenthesis, ")"),
            N(TK::ElseKeyword, "else"),
            N(TK::BeginKeyword, "begin"),
        }),
      L(kIndent * 2, PP::kAlwaysExpand,
        {
            N(TK::SystemIdentifier, "$error"),
            N(TK::OpenParenthesis, "("),
            N(TK::StringLiteral, "\"bad\""),
            N(TK::CloseParenthesis, ")"),
            N(TK::Semicolon, ";"),
        }),
      L(kIndent, PP::kAlwaysExpand,
        {
            N(TK::EndKeyword, "end"),
        }),
      L(0, PP::kAlwaysExpand,
        {
            N(TK::Directive, "`endif"),
        }),
      L(0, PP::kAlwaysExpand,
        {
            N(TK::EndModuleKeyword, "endmodule"),
        }),
  };

  EXPECT_TRUE(result.warnings.empty());
  EXPECT_EQ(snap(result.lines), expected);
}

// ---- begin/end --------------------------------------------------------------

TEST_F(TreeUnwrapperTest, BeginAttachesToHeaderLine) {
  auto lines = parse("module m (); always_comb begin end endmodule");

  const std::vector<LineSnap> expected = {
      L(0, PP::kFitOnLineElseExpand,
        {
            N(TK::ModuleKeyword, "module"),
            N(TK::Identifier, "m"),
            N(TK::OpenParenthesis, "("),
            N(TK::CloseParenthesis, ")"),
            N(TK::Semicolon, ";"),
        }),
      // always_comb begin  — indent 1*kIndent
      L(kIndent, PP::kAlwaysExpand,
        {
            N(TK::AlwaysCombKeyword, "always_comb"),
            N(TK::BeginKeyword, "begin"),
        }),
      // end  — indent 1*kIndent
      L(kIndent, PP::kAlwaysExpand,
        {
            N(TK::EndKeyword, "end"),
        }),
      L(0, PP::kAlwaysExpand,
        {
            N(TK::EndModuleKeyword, "endmodule"),
        }),
  };

  EXPECT_EQ(snap(lines), expected);
}

// ---- if ---------------------------------------------------------------------

TEST_F(TreeUnwrapperTest, IfIsOwnLine) {
  auto lines =
      parse("module m (); always_comb begin if (a) b = 1; end endmodule");

  const std::vector<LineSnap> expected = {
      L(0, PP::kFitOnLineElseExpand,
        {
            N(TK::ModuleKeyword, "module"),
            N(TK::Identifier, "m"),
            N(TK::OpenParenthesis, "("),
            N(TK::CloseParenthesis, ")"),
            N(TK::Semicolon, ";"),
        }),
      L(kIndent, PP::kAlwaysExpand,
        {
            N(TK::AlwaysCombKeyword, "always_comb"),
            N(TK::BeginKeyword, "begin"),
        }),
      // if (a)  — indent 2*kIndent (inside begin, inside always_comb, inside
      // module)
      L(kIndent * 2, PP::kAlwaysExpand,
        {
            N(TK::IfKeyword, "if"),
            N(TK::OpenParenthesis, "("),
            N(TK::Identifier, "a"),
            N(TK::CloseParenthesis, ")"),
        }),
      // b = 1;  — indent 3*kIndent
      L(kIndent * 3, PP::kAlwaysExpand,
        {
            N(TK::Identifier, "b"),
            N(TK::Equals, "="),
            N(TK::IntegerLiteral, "1"),
            N(TK::Semicolon, ";"),
        }),
      L(kIndent, PP::kAlwaysExpand,
        {
            N(TK::EndKeyword, "end"),
        }),
      L(0, PP::kAlwaysExpand,
        {
            N(TK::EndModuleKeyword, "endmodule"),
        }),
  };

  EXPECT_EQ(snap(lines), expected);
}

TEST_F(TreeUnwrapperTest, MacroCastDoesNotTriggerIdentifierRecovery) {
  auto result = parseWithDiagnostics(
      "module m;\n"
      "  always_comb begin\n"
      "    data = `WIDTH'(other);\n"
      "  end\n"
      "endmodule\n");
  EXPECT_TRUE(result.warnings.empty());
  for (const auto& line : result.lines) {
    EXPECT_FALSE(line.is_opaque);
  }
}

TEST_F(TreeUnwrapperTest, IdentifierStatementsContinueAcrossSourceLines) {
  auto result = parseWithDiagnostics(
      "module m;\n"
      "  initial begin\n"
      "    value = a &\n"
      "            b +\n"
      "            int'(c);\n"
      "    next = value +\n"
      "           d;\n"
      "    casted =\n"
      "             int'(next);\n"
      "    incremented = ++\n"
      "                  next;\n"
      "  end\n"
      "endmodule\n");

  EXPECT_TRUE(result.warnings.empty());
  size_t assignment_count = 0;
  for (const auto& line : result.lines) {
    EXPECT_FALSE(line.is_opaque);
    if (line.tokens.empty()) {
      continue;
    }
    const auto first = line.tokens.front().rawText();
    if (first == "value" || first == "next" || first == "casted" ||
        first == "incremented") {
      ++assignment_count;
      EXPECT_EQ(line.tokens.back().kind, TK::Semicolon);
      bool saw_continuation = false;
      for (const auto& token : line.tokens) {
        if (token.rawText() == (first == "value"  ? "c"
                                : first == "next" ? "d"
                                                  : "next")) {
          saw_continuation = true;
        }
      }
      EXPECT_TRUE(saw_continuation);
    }
  }
  EXPECT_EQ(assignment_count, 4U);
}

TEST_F(TreeUnwrapperTest, IdentifierRecoveryKeepsUnknownStatement) {
  auto result = parseWithDiagnostics(
      "module m;\n"
      "  mystery words\n"
      "  next = 1;\n"
      "endmodule\n");

  ASSERT_EQ(result.warnings.size(), 1U);
  bool preserved_following_statement = false;
  for (const auto& line : result.lines) {
    if (line.is_opaque &&
        line.raw_text.find("  next = 1;") != std::string::npos) {
      preserved_following_statement = true;
    }
  }
  EXPECT_TRUE(preserved_following_statement);
}

TEST_F(TreeUnwrapperTest, UnsupportedCovergroupPreservesBodyAndResumes) {
  auto result = parseWithDiagnostics(
      "module m;\n"
      "  covergroup cg;\n"
      "    logic should_stay ;\n"
      "  endgroup\n"
      "  logic b;\n"
      "endmodule\n");

  ASSERT_EQ(result.warnings.size(), 1U);
  EXPECT_EQ(result.warnings.front().code, "unsupported-construct");
  EXPECT_NE(result.warnings.front().message.find("covergroup"),
            std::string::npos);

  size_t opaque_count = 0;
  bool resumed = false;
  for (const auto& line : result.lines) {
    if (line.is_opaque) {
      ++opaque_count;
      EXPECT_EQ(line.raw_text,
                "\n  covergroup cg;\n"
                "    logic should_stay ;\n"
                "  endgroup\n");
    } else if (!line.tokens.empty() &&
               line.tokens.front().rawText() == "logic") {
      resumed = true;
    }
  }
  EXPECT_EQ(opaque_count, 1U);
  EXPECT_TRUE(resumed);
}

TEST_F(TreeUnwrapperTest, AdjacentOpaqueRangesDoNotOverlap) {
  auto result = parseWithDiagnostics(
      "module m;\n"
      "  covergroup cg1;\n"
      "  endgroup\n"
      "\n"
      "  covergroup cg2;\n"
      "  endgroup\n"
      "endmodule\n");

  std::vector<std::string> opaque_text;
  for (const auto& line : result.lines) {
    if (line.is_opaque) {
      opaque_text.push_back(line.raw_text);
    }
  }
  EXPECT_EQ(opaque_text, (std::vector<std::string>{
                             "\n  covergroup cg1;\n  endgroup\n\n",
                             "  covergroup cg2;\n  endgroup\n",
                         }));
}

TEST_F(TreeUnwrapperTest, AppendsEofWithTrailingCommentTrivia) {
  const auto lines = parse("module m;\nendmodule // tail");
  ASSERT_FALSE(lines.empty());
  const auto& eof_line = lines.back();
  ASSERT_EQ(eof_line.tokens.size(), 1U);
  EXPECT_EQ(eof_line.tokens.front().kind, TK::EndOfFile);
  bool has_comment = false;
  for (const auto& trivia : eof_line.tokens.front().trivia()) {
    has_comment |= trivia.kind == slang::parsing::TriviaKind::LineComment;
  }
  EXPECT_TRUE(has_comment);
}

TEST_F(TreeUnwrapperTest, NestedOpaqueBlocksResumeAfterOuterClose) {
  auto result = parseWithDiagnostics(
      "module m;\n"
      "  covergroup outer;\n"
      "    covergroup inner;\n"
      "    endgroup\n"
      "  endgroup\n"
      "  logic b;\n"
      "endmodule\n");

  ASSERT_EQ(result.warnings.size(), 1U);
  size_t opaque_count = 0;
  bool resumed = false;
  for (const auto& line : result.lines) {
    if (line.is_opaque) {
      ++opaque_count;
      EXPECT_NE(line.raw_text.find("    endgroup\n  endgroup\n"),
                std::string::npos);
    } else if (!line.tokens.empty() &&
               line.tokens.front().rawText() == "logic") {
      resumed = true;
    }
  }
  EXPECT_EQ(opaque_count, 1U);
  EXPECT_TRUE(resumed);
}

TEST_F(TreeUnwrapperTest, UnknownBoundaryPreservesToEnclosingClose) {
  auto result = parseWithDiagnostics(
      "class c;\n"
      "  let rule = x inside {[0:3]};\n"
      "  logic should_stay ;\n"
      "endclass\n"
      "module m;\n"
      "  logic b;\n"
      "endmodule\n");

  ASSERT_EQ(result.warnings.size(), 1U);
  EXPECT_EQ(result.warnings.front().code, "unsupported-construct");
  bool preserved_sibling = false;
  bool resumed_module = false;
  for (const auto& line : result.lines) {
    if (line.is_opaque) {
      preserved_sibling =
          line.raw_text.find("logic should_stay ;") != std::string::npos;
    } else if (!line.tokens.empty() &&
               line.tokens.front().rawText() == "module") {
      resumed_module = true;
    }
  }
  EXPECT_TRUE(preserved_sibling);
  EXPECT_TRUE(resumed_module);
}

TEST_F(TreeUnwrapperTest, UnknownTextSkipsNestedBeginBeforeOuterEnd) {
  auto result = parseWithDiagnostics(
      "module m;\n"
      "  initial begin\n"
      "    ??? unknown\n"
      "    begin\n"
      "      logic inner;\n"
      "    end\n"
      "    logic still_inside;\n"
      "  end\n"
      "  logic after;\n"
      "endmodule\n");

  ASSERT_EQ(result.warnings.size(), 1U);
  bool preserved_inner_end = false;
  bool resumed_after_outer_end = false;
  for (const auto& line : result.lines) {
    if (line.is_opaque) {
      preserved_inner_end =
          line.raw_text.find("    end\n    logic still_inside;") !=
          std::string::npos;
    } else if (!line.tokens.empty() &&
               line.tokens.front().rawText() == "logic" &&
               line.tokens.size() > 1 &&
               line.tokens.at(1).rawText() == "after") {
      resumed_after_outer_end = true;
    }
  }
  EXPECT_TRUE(preserved_inner_end);
  EXPECT_TRUE(resumed_after_outer_end);
}

TEST_F(TreeUnwrapperTest, ForkJoinAnyUsesSharedBlockBoundary) {
  auto result = parseWithDiagnostics(
      "module m;\n"
      "  initial fork\n"
      "    a();\n"
      "  join_any\n"
      "  logic b;\n"
      "endmodule\n");

  EXPECT_TRUE(result.warnings.empty());
  bool resumed = false;
  for (const auto& line : result.lines) {
    if (!line.tokens.empty() && line.tokens.front().rawText() == "logic") {
      resumed = true;
    }
  }
  EXPECT_TRUE(resumed);
}

// ---- typedef ---------------------------------------------------------------

TEST_F(TreeUnwrapperTest, TypedefStructSplitsIntoLines) {
  auto result = parseWithDiagnostics(
      "typedef struct packed { logic [2:0] field; } "
      "baz_t;");

  EXPECT_TRUE(result.warnings.empty());

  const std::vector<LineSnap> expected = {
      L(0, PP::kFitOnLineElseExpand,
        {
            N(TK::TypedefKeyword, "typedef"),
            N(TK::StructKeyword, "struct"),
            N(TK::PackedKeyword, "packed"),
            N(TK::OpenBrace, "{"),
        }),
      L(kIndent, PP::kTabularAlignment,
        {
            N(TK::LogicKeyword, "logic"),
            N(TK::OpenBracket, "["),
            N(TK::IntegerLiteral, "2"),
            N(TK::Colon, ":"),
            N(TK::IntegerLiteral, "0"),
            N(TK::CloseBracket, "]"),
            N(TK::Identifier, "field"),
            N(TK::Semicolon, ";"),
        }),
      L(0, PP::kAlwaysExpand,
        {
            N(TK::CloseBrace, "}"),
            N(TK::Identifier, "baz_t"),
            N(TK::Semicolon, ";"),
        }),
  };

  EXPECT_EQ(snap(result.lines), expected);
}

TEST_F(TreeUnwrapperTest, TypedefEnumOneEntryPerLine) {
  auto result = parseWithDiagnostics("typedef enum logic {A, B} e_t;");

  EXPECT_TRUE(result.warnings.empty());

  const std::vector<LineSnap> expected = {
      L(0, PP::kFitOnLineElseExpand,
        {
            N(TK::TypedefKeyword, "typedef"),
            N(TK::EnumKeyword, "enum"),
            N(TK::LogicKeyword, "logic"),
            N(TK::OpenBrace, "{"),
        }),
      L(kIndent, PP::kAlwaysExpand,
        {
            N(TK::Identifier, "A"),
            N(TK::Comma, ","),
        }),
      L(kIndent, PP::kAlwaysExpand,
        {
            N(TK::Identifier, "B"),
        }),
      L(0, PP::kAlwaysExpand,
        {
            N(TK::CloseBrace, "}"),
            N(TK::Identifier, "e_t"),
            N(TK::Semicolon, ";"),
        }),
  };

  EXPECT_EQ(snap(result.lines), expected);
}

// NOLINTEND(misc-use-internal-linkage,bugprone-throwing-static-initialization,cert-err58-cpp,cppcoreguidelines-owning-memory,modernize-use-trailing-return-type)
