#include "config/config_loader.h"

#include <gtest/gtest.h>

#include <array>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>

#include "cli/format_args.h"
#include "data/format_style.h"
#include "data/lex_context.h"
#include "formatter.h"

namespace {

namespace fs = std::filesystem;

using format::AlignmentGroupBoundary;
using format::AlignmentPolicy;
using format::DimensionSpacing;
using format::FormatStyle;
using format::IndentationPolicy;
using format::LineTerminator;
using format::ListCommaPlacement;
using format::ListOpening;
using format::ModuleBodyIndentation;
using format::ParenAlignment;
using format::ParenPadding;
using format::config::ConfigResolver;
using format::config::loadConfigFile;

constexpr std::string_view kAllOptionsConfig = R"(
version: "0.1.0"
$schema: "https://example.com/schema.json"
style: default
column_limit: 120
indentation_spaces: 4
wrap_spaces: 8
line_terminator: crlf
line_break_penalty: 3
over_column_limit_penalty: 50
port_declarations_alignment: flush-left
module_net_variable_alignment: align
assignment_statement_alignment: preserve
formal_parameters_alignment: infer
named_parameter_alignment: align
named_port_alignment: flush-left
named_port_paren_alignment: both
named_parameter_paren_alignment: opening
parameter_declaration_alignment: preserve
case_items_alignment: infer
enum_assignment_statement_alignment: align
struct_union_members_alignment: flush-left
class_member_variable_alignment: preserve
distribution_items_alignment: infer
module_body_indentation: none
port_declarations_indentation: indent
formal_parameters_indentation: wrap
named_parameter_indentation: indent
named_port_indentation: wrap
module_parameter_list_opening: next-line
module_port_list_opening: preserve
port_list_comma_placement: leading
parameter_list_comma_placement: preserve
break_after_parameter_override: true
alignment_group_boundary: blank-lines-and-separator-comments
port_declarations_right_align_packed_dimensions: true
port_declarations_right_align_unpacked_dimensions: true
packed_dimension_separator: space
spacing_before_unpacked_dimensions: preserve
named_port_paren_padding: spaced
named_parameter_paren_padding: compact
compact_indexing_and_selections: false
class_parameter_space: true
expand_coverpoints: true
try_wrap_long_lines: true
wrap_end_else_clauses: true
)";

class ConfigLoaderTest : public ::testing::Test {
 protected:
  void SetUp() override {
    std::array<char, L_tmpnam> name{};
    fs::path candidate;
    bool created = false;
    // Generate a fresh name before each attempt to claim the directory.
    // NOLINTNEXTLINE(cppcoreguidelines-avoid-do-while)
    do {
      // GoogleTest runs cases sequentially within each process.
      // NOLINTNEXTLINE(concurrency-mt-unsafe)
      ASSERT_NE(std::tmpnam(name.data()), nullptr);
      candidate = name.data();
      std::error_code code;
      created = fs::create_directory(candidate, code);
      ASSERT_TRUE(!code || code == std::errc::file_exists) << code.message();
    } while (!created);
    dir_ = candidate;
  }

  void TearDown() override {
    std::error_code code;
    fs::remove_all(dir_, code);
  }

  auto writeFile(const fs::path& relative, std::string_view content)
      -> fs::path {
    const fs::path path = dir_ / relative;
    fs::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << content;
    return path;
  }

  [[nodiscard]] auto dir() const -> const fs::path& { return dir_; }

 private:
  fs::path dir_;
};

TEST_F(ConfigLoaderTest, LongLineWrappingAffectsOutputAndAllowsCliOverride) {
  const auto path = writeFile("cfg.yaml",
                              "version: \"0.1.0\"\n"
                              "column_limit: 40\n"
                              "try_wrap_long_lines: true\n");
  auto style = loadConfigFile(path);
  constexpr std::string_view kSource =
      "module m;\n"
      "  assign result=alpha_long+beta_long+gamma_long;\n"
      "endmodule\n";
  LexContext ctx;
  const auto tokens = ctx.lex_string(kSource);
  const auto wrapped = format::format(tokens, style, ctx.source_text());
  EXPECT_TRUE(wrapped.warnings.empty());
  EXPECT_EQ(wrapped.formatted_text,
            "module m;\n"
            "  assign result = alpha_long +\n"
            "      beta_long + gamma_long;\n"
            "endmodule\n");

  format::FormatArgsBinder binder;
  std::string program = "formatter";
  std::string flag = "--no_try_wrap_long_lines";
  std::array<char*, 2> argv{program.data(), flag.data()};
  binder.parse(static_cast<int>(argv.size()), argv.data());
  binder.applyStyleOverrides(style);
  const auto unwrapped = format::format(tokens, style, ctx.source_text());
  EXPECT_TRUE(unwrapped.warnings.empty());
  EXPECT_EQ(unwrapped.formatted_text, kSource);
}

TEST_F(ConfigLoaderTest, MinimalConfigKeepsDefaults) {
  const fs::path path = writeFile("cfg.yaml", "version: \"0.1.0\"\n");

  const FormatStyle style = loadConfigFile(path);
  const FormatStyle defaults = FormatStyle::defaults();

  EXPECT_EQ(style.column_limit, defaults.column_limit);
  EXPECT_EQ(style.indentation_spaces, defaults.indentation_spaces);
  EXPECT_EQ(style.wrap_spaces, defaults.wrap_spaces);
  EXPECT_EQ(style.line_break_penalty, defaults.line_break_penalty);
  EXPECT_EQ(style.over_column_limit_penalty,
            defaults.over_column_limit_penalty);
  EXPECT_EQ(style.line_terminator, LineTerminator::kAuto);
  EXPECT_EQ(style.port_declarations_alignment, AlignmentPolicy::kInfer);
  EXPECT_EQ(style.alignment_group_boundary, AlignmentGroupBoundary::kNone);
  EXPECT_TRUE(style.compact_indexing_and_selections);
}

TEST_F(ConfigLoaderTest, AllSchemaOptionsAreApplied) {
  const fs::path path = writeFile("cfg.yaml", kAllOptionsConfig);

  const FormatStyle style = loadConfigFile(path);

  EXPECT_EQ(style.column_limit, 120U);
  EXPECT_EQ(style.indentation_spaces, 4U);
  EXPECT_EQ(style.wrap_spaces, 8U);
  EXPECT_EQ(style.line_terminator, LineTerminator::kCrLf);
  EXPECT_EQ(style.line_break_penalty, 3U);
  EXPECT_EQ(style.over_column_limit_penalty, 50U);

  EXPECT_EQ(style.port_declarations_alignment, AlignmentPolicy::kFlushLeft);
  EXPECT_EQ(style.module_net_variable_alignment, AlignmentPolicy::kAlign);
  EXPECT_EQ(style.assignment_statement_alignment, AlignmentPolicy::kPreserve);
  EXPECT_EQ(style.formal_parameters_alignment, AlignmentPolicy::kInfer);
  EXPECT_EQ(style.named_parameter_alignment, AlignmentPolicy::kAlign);
  EXPECT_EQ(style.named_port_alignment, AlignmentPolicy::kFlushLeft);
  EXPECT_EQ(style.named_port_paren_alignment, ParenAlignment::kBoth);
  EXPECT_EQ(style.named_parameter_paren_alignment, ParenAlignment::kOpening);
  EXPECT_EQ(style.parameter_declaration_alignment, AlignmentPolicy::kPreserve);
  EXPECT_EQ(style.case_items_alignment, AlignmentPolicy::kInfer);
  EXPECT_EQ(style.enum_assignment_statement_alignment, AlignmentPolicy::kAlign);
  EXPECT_EQ(style.struct_union_members_alignment, AlignmentPolicy::kFlushLeft);
  EXPECT_EQ(style.class_member_variable_alignment, AlignmentPolicy::kPreserve);
  EXPECT_EQ(style.distribution_items_alignment, AlignmentPolicy::kInfer);

  EXPECT_EQ(style.module_body_indentation, ModuleBodyIndentation::kNone);
  EXPECT_EQ(style.port_declarations_indentation, IndentationPolicy::kIndent);
  EXPECT_EQ(style.formal_parameters_indentation, IndentationPolicy::kWrap);
  EXPECT_EQ(style.named_parameter_indentation, IndentationPolicy::kIndent);
  EXPECT_EQ(style.named_port_indentation, IndentationPolicy::kWrap);

  EXPECT_EQ(style.module_parameter_list_opening, ListOpening::kNextLine);
  EXPECT_EQ(style.module_port_list_opening, ListOpening::kPreserve);
  EXPECT_EQ(style.port_list_comma_placement, ListCommaPlacement::kLeading);
  EXPECT_EQ(style.parameter_list_comma_placement,
            ListCommaPlacement::kPreserve);
  EXPECT_TRUE(style.break_after_parameter_override);
  EXPECT_EQ(style.alignment_group_boundary,
            AlignmentGroupBoundary::kBlankLinesAndSeparatorComments);

  EXPECT_TRUE(style.port_declarations_right_align_packed_dimensions);
  EXPECT_TRUE(style.port_declarations_right_align_unpacked_dimensions);
  EXPECT_EQ(style.packed_dimension_separator, DimensionSpacing::kSpace);
  EXPECT_EQ(style.spacing_before_unpacked_dimensions,
            DimensionSpacing::kPreserve);
  EXPECT_EQ(style.named_port_paren_padding, ParenPadding::kSpaced);
  EXPECT_EQ(style.named_parameter_paren_padding, ParenPadding::kCompact);
  EXPECT_FALSE(style.compact_indexing_and_selections);
  EXPECT_TRUE(style.class_parameter_space);
  EXPECT_TRUE(style.expand_coverpoints);
  EXPECT_TRUE(style.try_wrap_long_lines);
  EXPECT_TRUE(style.wrap_end_else_clauses);
}

TEST_F(ConfigLoaderTest, ContextSpacingOptionsAffectFormattedOutput) {
  const fs::path path = writeFile("cfg.yaml",
                                  "version: \"0.1.0\"\n"
                                  "named_port_paren_padding: spaced\n"
                                  "named_parameter_paren_padding: spaced\n"
                                  "packed_dimension_separator: space\n"
                                  "spacing_before_unpacked_dimensions: space\n"
                                  "compact_indexing_and_selections: false\n");
  const FormatStyle style = loadConfigFile(path);
  constexpr std::string_view source =
      "module m; logic [7:0][1:0] a[3:0]; assign y = a[2+1:0]; "
      "foo #(.P(x+1)) inst (.port(x+y)); endmodule\n";
  LexContext ctx;
  const auto tokens = ctx.lex_string(source);
  const std::string output =
      format::format(tokens, style, ctx.source_text()).formatted_text;
  EXPECT_NE(output.find("[7:0] [1:0]"), std::string::npos);
  EXPECT_NE(output.find("a [3:0]"), std::string::npos);
  EXPECT_NE(output.find("a[2 + 1 : 0]"), std::string::npos);
  EXPECT_NE(output.find(".P( x + 1 )"), std::string::npos);
  EXPECT_NE(output.find(".port( x + y )"), std::string::npos);
  LexContext again;
  const auto output_tokens = again.lex_string(output);
  EXPECT_EQ(
      format::format(output_tokens, style, again.source_text()).formatted_text,
      output);
}

TEST_F(ConfigLoaderTest, ModuleIndentationAndClassSpacingAffectOutput) {
  const fs::path path = writeFile("cfg.yaml",
                                  "version: \"0.1.0\"\n"
                                  "module_body_indentation: none\n"
                                  "class_parameter_space: true\n");
  const FormatStyle style = loadConfigFile(path);
  constexpr std::string_view source =
      "module m; typedef C#(bit) C_bit; always_comb begin x = 1; end "
      "endmodule\n";
  LexContext ctx;
  const auto tokens = ctx.lex_string(source);
  const std::string output =
      format::format(tokens, style, ctx.source_text()).formatted_text;
  EXPECT_NE(output.find("\ntypedef C #(bit) C_bit;"), std::string::npos);
  EXPECT_NE(output.find("\nalways_comb begin"), std::string::npos);
  EXPECT_NE(output.find("\n  x = 1;"), std::string::npos);
}

TEST_F(ConfigLoaderTest, ModuleAndInstanceOpeningOptionsAffectOutput) {
  const fs::path path = writeFile("cfg.yaml",
                                  "version: \"0.1.0\"\n"
                                  "module_parameter_list_opening: next-line\n"
                                  "module_port_list_opening: preserve\n"
                                  "break_after_parameter_override: true\n");
  const FormatStyle style = loadConfigFile(path);
  constexpr std::string_view source =
      "module m #(parameter int W = 8)\n(input logic a); "
      "foo #(.P(1)) u (.a(a)); endmodule\n";
  LexContext ctx;
  const auto tokens = ctx.lex_string(source);
  const std::string output =
      format::format(tokens, style, ctx.source_text()).formatted_text;
  EXPECT_NE(output.find("module m\n#(\n"), std::string::npos);
  EXPECT_NE(output.find(")\n(\n"), std::string::npos);
  EXPECT_NE(output.find("  )\n  u (\n"), std::string::npos);
}

TEST_F(ConfigLoaderTest, ModuleCommaOptionsAffectOutput) {
  const fs::path path = writeFile("cfg.yaml",
                                  "version: \"0.1.0\"\n"
                                  "parameter_list_comma_placement: preserve\n"
                                  "port_list_comma_placement: leading\n");
  const FormatStyle style = loadConfigFile(path);
  constexpr std::string_view source =
      "module m #(parameter int W=8\n, parameter int D=4) "
      "(input logic a, output logic b); endmodule\n";
  LexContext ctx;
  const auto tokens = ctx.lex_string(source);
  const std::string output =
      format::format(tokens, style, ctx.source_text()).formatted_text;
  EXPECT_NE(output.find("8\n  , parameter"), std::string::npos);
  EXPECT_NE(output.find("a\n  , output"), std::string::npos);
}

TEST_F(ConfigLoaderTest, PortAlignmentAndGroupBoundaryAffectOutput) {
  const fs::path path = writeFile("cfg.yaml",
                                  "version: \"0.1.0\"\n"
                                  "port_declarations_alignment: flush-left\n"
                                  "alignment_group_boundary: blank-lines\n");
  const FormatStyle style = loadConfigFile(path);
  constexpr std::string_view source =
      "module m (input logic a, output logic bb);\n"
      "logic x;\nbit yy;\n\ninteger z;\nbit q;\nendmodule\n";
  LexContext ctx;
  const auto tokens = ctx.lex_string(source);
  const std::string output =
      format::format(tokens, style, ctx.source_text()).formatted_text;
  EXPECT_NE(output.find("input logic a,"), std::string::npos);
  EXPECT_NE(output.find("logic    x;"), std::string::npos);
}

TEST_F(ConfigLoaderTest, UnknownOptionReportsKeyAndPosition) {
  const fs::path path =
      writeFile("cfg.yaml", "version: \"0.1.0\"\ncolumn_limitt: 100\n");

  try {
    (void)loadConfigFile(path);
    FAIL() << "expected loadConfigFile to throw";
  } catch (const std::runtime_error& e) {
    const std::string message = e.what();
    EXPECT_NE(message.find("unknown option 'column_limitt'"), std::string::npos)
        << message;
    EXPECT_NE(message.find(":2:"), std::string::npos) << message;
  }
}

TEST_F(ConfigLoaderTest, WrongOptionTypeFails) {
  const fs::path path =
      writeFile("cfg.yaml", "version: \"0.1.0\"\ncolumn_limit: abc\n");

  try {
    (void)loadConfigFile(path);
    FAIL() << "expected loadConfigFile to throw";
  } catch (const std::runtime_error& e) {
    EXPECT_NE(std::string(e.what()).find("column_limit"), std::string::npos);
    EXPECT_NE(std::string(e.what()).find(":2:"), std::string::npos);
  }
}

TEST_F(ConfigLoaderTest, UnknownEnumValueFails) {
  const fs::path path =
      writeFile("cfg.yaml", "version: \"0.1.0\"\nline_terminator: bogus\n");

  try {
    (void)loadConfigFile(path);
    FAIL() << "expected loadConfigFile to throw";
  } catch (const std::runtime_error& e) {
    EXPECT_NE(std::string(e.what()).find("line_terminator"), std::string::npos);
  }
}

TEST_F(ConfigLoaderTest, MissingVersionFails) {
  const fs::path path = writeFile("cfg.yaml", "column_limit: 100\n");

  try {
    (void)loadConfigFile(path);
    FAIL() << "expected loadConfigFile to throw";
  } catch (const std::runtime_error& e) {
    EXPECT_NE(std::string(e.what()).find("version"), std::string::npos);
  }
}

TEST_F(ConfigLoaderTest, UnsupportedVersionFails) {
  const fs::path path = writeFile("cfg.yaml", "version: \"1.0\"\n");

  EXPECT_THROW((void)loadConfigFile(path), std::runtime_error);
}

TEST_F(ConfigLoaderTest, SyntaxErrorReportsPosition) {
  const fs::path path = writeFile("cfg.yaml", "version: [0.1.0\n");

  try {
    (void)loadConfigFile(path);
    FAIL() << "expected loadConfigFile to throw";
  } catch (const std::runtime_error& e) {
    const std::string message = e.what();
    EXPECT_NE(message.find(path.string()), std::string::npos) << message;
    EXPECT_NE(message.find(":1:"), std::string::npos) << message;
  }
}

TEST_F(ConfigLoaderTest, SchemaKeyIsAccepted) {
  const fs::path path = writeFile(
      "cfg.yaml",
      "version: \"0.1.0\"\n$schema: \"https://example.com/schema.json\"\n");

  const FormatStyle style = loadConfigFile(path);
  EXPECT_EQ(style.column_limit, 100U);
}

TEST_F(ConfigLoaderTest, ProfilePlaceholderAndOverrides) {
  const fs::path path = writeFile(
      "cfg.yaml", "version: \"0.1.0\"\nstyle: scr1\ncolumn_limit: 120\n");

  const FormatStyle style = loadConfigFile(path);
  EXPECT_EQ(style.column_limit, 120U);
  EXPECT_EQ(style.wrap_spaces, 4U);
}

TEST_F(ConfigLoaderTest, UnknownProfileFails) {
  const fs::path path =
      writeFile("cfg.yaml", "version: \"0.1.0\"\nstyle: nope\n");

  EXPECT_THROW((void)loadConfigFile(path), std::runtime_error);
}

TEST_F(ConfigLoaderTest, QuotedNumbersAreAccepted) {
  const fs::path path =
      writeFile("cfg.yaml", "version: \"0.1.0\"\ncolumn_limit: \"120\"\n");

  const FormatStyle style = loadConfigFile(path);
  EXPECT_EQ(style.column_limit, 120U);
}

TEST_F(ConfigLoaderTest, QuotedBooleansAreAccepted) {
  const fs::path path = writeFile(
      "cfg.yaml",
      "version: \"0.1.0\"\ncompact_indexing_and_selections: \"false\"\n");

  const FormatStyle style = loadConfigFile(path);
  EXPECT_FALSE(style.compact_indexing_and_selections);
}

TEST_F(ConfigLoaderTest, InvalidScalarValuesReportOptionAndPosition) {
  struct InvalidOption {
    std::string_view name;
    std::string_view value;
  };
  for (const auto& option : {
           InvalidOption{"column_limit", "1.5"},
           InvalidOption{"column_limit", "0"},
           InvalidOption{"column_limit", "true"},
           InvalidOption{"indentation_spaces", "-1"},
           InvalidOption{"line_break_penalty", "-1"},
           InvalidOption{"compact_indexing_and_selections", "abc"},
           InvalidOption{"compact_indexing_and_selections", "1"},
           InvalidOption{"module_body_indentation", "wrap"},
           InvalidOption{"module_parameter_list_opening", "inside"},
           InvalidOption{"packed_dimension_separator", "spaced"},
           InvalidOption{"named_port_paren_alignment", "closing"},
           InvalidOption{"named_parameter_paren_padding", "space"},
           InvalidOption{"parameter_list_comma_placement", "start"},
       }) {
    SCOPED_TRACE(std::string(option.name) + ": " + std::string(option.value));
    const fs::path path = writeFile(
        "cfg.yaml", "version: \"0.1.0\"\n" + std::string(option.name) + ": " +
                        std::string(option.value) + "\n");

    try {
      (void)loadConfigFile(path);
      FAIL() << "expected loadConfigFile to throw";
    } catch (const std::runtime_error& e) {
      const std::string message = e.what();
      EXPECT_NE(message.find(option.name), std::string::npos) << message;
      EXPECT_NE(message.find(path.string() + ":2:"), std::string::npos)
          << message;
    }
  }
}

TEST_F(ConfigLoaderTest, NearestConfigWins) {
  writeFile("root/.verihogg-format.yaml",
            "version: \"0.1.0\"\ncolumn_limit: 120\n");
  writeFile("root/sub/.verihogg-format.yaml",
            "version: \"0.1.0\"\ncolumn_limit: 80\n");

  ConfigResolver resolver(std::nullopt);

  EXPECT_EQ(resolver.resolve(dir() / "root/sub/deep/file.sv").column_limit,
            80U);
  EXPECT_EQ(resolver.resolve(dir() / "root/file.sv").column_limit, 120U);
}

TEST_F(ConfigLoaderTest, MissingConfigKeepsDefaults) {
  ConfigResolver resolver(std::nullopt);

  EXPECT_EQ(resolver.resolve(dir() / "nowhere/file.sv").column_limit, 100U);
}

TEST_F(ConfigLoaderTest, ExplicitConfigBeatsSearch) {
  const fs::path explicit_config =
      writeFile("other/custom.yaml", "version: \"0.1.0\"\ncolumn_limit: 90\n");
  writeFile("root/.verihogg-format.yaml",
            "version: \"0.1.0\"\ncolumn_limit: 120\n");

  ConfigResolver resolver(explicit_config);

  EXPECT_EQ(resolver.resolve(dir() / "root/file.sv").column_limit, 90U);
}

TEST_F(ConfigLoaderTest, MissingExplicitConfigFails) {
  EXPECT_THROW(ConfigResolver(dir() / "missing.yaml"), std::runtime_error);
}

TEST_F(ConfigLoaderTest, YmlExtensionIsSupported) {
  writeFile("root/.verihogg-format.yml",
            "version: \"0.1.0\"\ncolumn_limit: 110\n");

  ConfigResolver resolver(std::nullopt);

  EXPECT_EQ(resolver.resolve(dir() / "root/file.sv").column_limit, 110U);
}

TEST_F(ConfigLoaderTest, ListIndentationAffectsOutputAndAllowsCliOverride) {
  const fs::path path = writeFile("cfg.yaml", R"(
version: "0.1.0"
indentation_spaces: 3
wrap_spaces: 7
port_declarations_indentation: indent
formal_parameters_indentation: indent
named_parameter_indentation: indent
named_port_indentation: indent
)");
  FormatStyle style = loadConfigFile(path);
  const auto formatText = [&style]() {
    LexContext ctx;
    const auto tokens = ctx.lex_string(
        "module m #(parameter WIDTH = 8)(input logic clk);"
        "child #(.WIDTH(WIDTH)) inst(.clk(clk)); endmodule");
    const auto result = format::format(tokens, style, ctx.source_text());
    EXPECT_TRUE(result.warnings.empty());
    return result.formatted_text;
  };

  const auto configured = formatText();
  EXPECT_NE(configured.find("\n   parameter WIDTH"), std::string::npos);
  EXPECT_NE(configured.find("\n   input logic clk"), std::string::npos);
  EXPECT_NE(configured.find("\n      .WIDTH"), std::string::npos);
  EXPECT_NE(configured.find("\n      .clk"), std::string::npos);

  format::FormatArgsBinder binder;
  std::array<std::string, 3> args = {"formatter", "--named_port_indentation",
                                     "wrap"};
  std::array<char*, 3> argv = {args.at(0).data(), args.at(1).data(),
                               args.at(2).data()};
  binder.parse(static_cast<int>(argv.size()), argv.data());
  binder.applyStyleOverrides(style);
  const auto overridden = formatText();
  EXPECT_NE(overridden.find("\n          .clk"), std::string::npos);
  EXPECT_NE(overridden.find("\n      .WIDTH"), std::string::npos);
  EXPECT_NE(overridden.find("\n   parameter WIDTH"), std::string::npos);
  EXPECT_NE(overridden.find("\n   input logic clk"), std::string::npos);
}

TEST_F(ConfigLoaderTest, ResolveForStdinUsesWorkingDirectory) {
  writeFile(".verihogg-format.yaml", "version: \"0.1.0\"\ncolumn_limit: 111\n");

  const fs::path old_cwd = fs::current_path();
  fs::current_path(dir());
  FormatStyle style;
  try {
    ConfigResolver resolver(std::nullopt);
    style = resolver.resolveForStdin();
  } catch (...) {
    fs::current_path(old_cwd);
    throw;
  }
  fs::current_path(old_cwd);

  EXPECT_EQ(style.column_limit, 111U);
}

}  // namespace
