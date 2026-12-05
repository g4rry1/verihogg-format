#include <gtest/gtest.h>

#include <string>
#include <string_view>
#include <vector>

#include "data/format_style.h"
#include "data/lex_context.h"
#include "formatter.h"

namespace {

class TabularAlignerTest : public ::testing::Test {
 protected:
  auto formatText(std::string_view source,
                  format::FormatStyle style = format::FormatStyle::defaults())
      -> std::string {
    tokens_ = ctx_.lex_string(source);
    return format::format(tokens_, style, ctx_.source_text()).formatted_text;
  }

 private:
  LexContext ctx_;
  std::vector<slang::parsing::Token> tokens_;
};

}  // namespace

// ---------------------------------------------------------------------------
// Port list — direction / type / name columns
// ---------------------------------------------------------------------------

TEST_F(TabularAlignerTest, TwoPortsSameStructureAlignColumns) {
  const std::string result =
      formatText("module m (input logic clk, input logic rst); endmodule");
  auto col_of = [&](std::string::size_type pos) -> size_t {
    auto nl = result.rfind('\n', pos);
    return pos - (nl == std::string::npos ? 0 : nl + 1);
  };
  auto p_clk = result.find("clk");
  auto p_rst = result.find("rst");

  ASSERT_NE(p_clk, std::string::npos);
  ASSERT_NE(p_rst, std::string::npos);

  EXPECT_EQ(col_of(p_clk), col_of(p_rst))
      << "Port names 'clk' and 'rst' must start at the same column\n"
      << result;
}

TEST_F(TabularAlignerTest, PortAlignmentPolicyUsesAnsiPortContext) {
  constexpr std::string_view source =
      "module m (input   logic      a, output  logic bb); "
      "logic x; bit yy; endmodule\n";
  auto style = format::FormatStyle::defaults();
  style.port_declarations_alignment = format::AlignmentPolicy::kFlushLeft;
  const auto flushLeft = formatText(source, style);
  EXPECT_NE(flushLeft.find("input logic a,"), std::string::npos);
  EXPECT_NE(flushLeft.find("output logic bb"), std::string::npos);
  EXPECT_NE(flushLeft.find("logic    x;"), std::string::npos);

  style.port_declarations_alignment = format::AlignmentPolicy::kPreserve;
  const auto preserved = formatText(source, style);
  EXPECT_NE(preserved.find("input   logic      a,"), std::string::npos);
  EXPECT_NE(preserved.find("output  logic bb"), std::string::npos);
  EXPECT_EQ(formatText(preserved, style), preserved);
}

TEST_F(TabularAlignerTest, ExplicitPortAlignAlsoFormatsSinglePort) {
  auto style = format::FormatStyle::defaults();
  const auto inferred =
      formatText("module m (input logic a); endmodule\n", style);
  style.port_declarations_alignment = format::AlignmentPolicy::kAlign;
  const auto aligned =
      formatText("module m (input logic a); endmodule\n", style);
  EXPECT_NE(inferred.find("input logic a"), std::string::npos);
  EXPECT_NE(aligned.find("input  logic        a"), std::string::npos);
}

TEST_F(TabularAlignerTest, ModuleVariableAndAssignmentPoliciesStaySeparate) {
  constexpr std::string_view source =
      "module m;\nlogic a;\nbit bb;\nlogic cc=1;\nlogic d=2;\n"
      "always_comb begin\na=1;\nbb=2;\nend\nendmodule\n";
  auto style = format::FormatStyle::defaults();
  style.module_net_variable_alignment = format::AlignmentPolicy::kFlushLeft;
  const auto variables_flush_left = formatText(source, style);
  EXPECT_NE(variables_flush_left.find("logic a;"), std::string::npos);
  EXPECT_NE(variables_flush_left.find("logic cc = 1;"), std::string::npos);
  EXPECT_NE(variables_flush_left.find("a  = 1;"), std::string::npos);
  EXPECT_NE(variables_flush_left.find("bb = 2;"), std::string::npos);

  style.module_net_variable_alignment = format::AlignmentPolicy::kInfer;
  style.assignment_statement_alignment = format::AlignmentPolicy::kFlushLeft;
  const auto assignments_flush_left = formatText(source, style);
  EXPECT_NE(assignments_flush_left.find("logic    a;"), std::string::npos);
  EXPECT_NE(assignments_flush_left.find("logic d  = 2;"), std::string::npos);
  EXPECT_NE(assignments_flush_left.find("a = 1;"), std::string::npos);
  EXPECT_NE(assignments_flush_left.find("bb = 2;"), std::string::npos);
}

TEST_F(TabularAlignerTest, AssignmentPreserveKeepsSourceOperatorGaps) {
  constexpr std::string_view source =
      "module m;\nalways_comb begin\na  =   1;\nb=2;\nend\nendmodule\n";
  auto style = format::FormatStyle::defaults();
  style.assignment_statement_alignment = format::AlignmentPolicy::kPreserve;
  const auto result = formatText(source, style);
  EXPECT_NE(result.find("a  =   1;"), std::string::npos);
  EXPECT_NE(result.find("b = 2;"), std::string::npos);
  EXPECT_EQ(formatText(result, style), result);
}

TEST_F(TabularAlignerTest, FormalAndBodyParameterPoliciesAreIndependent) {
  constexpr std::string_view source =
      "module m #(parameter int A=1, parameter int LONG=2) ();\n"
      "parameter int X=3; localparam int WIDE=4; endmodule\n";
  auto style = format::FormatStyle::defaults();
  style.formal_parameters_alignment = format::AlignmentPolicy::kFlushLeft;
  const auto formal_flush_left = formatText(source, style);
  EXPECT_NE(formal_flush_left.find("parameter int A = 1,"), std::string::npos);
  EXPECT_NE(formal_flush_left.find("parameter int X     = 3;"),
            std::string::npos);

  style.formal_parameters_alignment = format::AlignmentPolicy::kInfer;
  style.parameter_declaration_alignment = format::AlignmentPolicy::kFlushLeft;
  const auto body_flush_left = formatText(source, style);
  EXPECT_NE(body_flush_left.find("parameter int A    = 1,"), std::string::npos);
  EXPECT_NE(body_flush_left.find("parameter int X = 3;"), std::string::npos);
}

TEST_F(TabularAlignerTest, NamedParameterAndPortAlignmentUseOwnLists) {
  constexpr std::string_view source =
      "module child #(parameter int A=1, parameter int LONG=2)"
      "(input logic a, input logic long_port); endmodule\n"
      "module m; logic x; logic y;"
      "child #(.A(1), .LONG(2)) u (.a(x), .long_port(y)); endmodule\n";
  auto style = format::FormatStyle::defaults();
  style.named_parameter_alignment = format::AlignmentPolicy::kAlign;
  const auto parameters_aligned = formatText(source, style);
  EXPECT_NE(parameters_aligned.find(".A    (1)"), std::string::npos);
  EXPECT_NE(parameters_aligned.find(".LONG (2)"), std::string::npos);
  EXPECT_NE(parameters_aligned.find(".a(x)"), std::string::npos);

  style.named_parameter_alignment = format::AlignmentPolicy::kInfer;
  style.named_port_alignment = format::AlignmentPolicy::kAlign;
  const auto ports_aligned = formatText(source, style);
  EXPECT_NE(ports_aligned.find(".A(1)"), std::string::npos);
  EXPECT_NE(ports_aligned.find(".a         (x)"), std::string::npos);
  EXPECT_NE(ports_aligned.find(".long_port (y)"), std::string::npos);
  EXPECT_EQ(formatText(ports_aligned, style), ports_aligned);
}

TEST_F(TabularAlignerTest, EnumStructAndClassPoliciesChangeOnlyTheirRows) {
  auto style = format::FormatStyle::defaults();
  style.enum_assignment_statement_alignment =
      format::AlignmentPolicy::kFlushLeft;
  const auto enum_result = formatText(
      "module m; typedef enum int {A=1,LONG=2} e_t; endmodule\n", style);
  EXPECT_NE(enum_result.find("A = 1,"), std::string::npos);
  EXPECT_NE(enum_result.find("LONG = 2"), std::string::npos);

  style = format::FormatStyle::defaults();
  style.struct_union_members_alignment = format::AlignmentPolicy::kFlushLeft;
  const auto struct_result = formatText(
      "module m; typedef struct packed {logic a; bit [3:0] long_name;} "
      "s_t; endmodule\n",
      style);
  EXPECT_NE(struct_result.find("logic a;"), std::string::npos);
  EXPECT_NE(struct_result.find("bit [3:0] long_name;"), std::string::npos);

  style = format::FormatStyle::defaults();
  style.class_member_variable_alignment = format::AlignmentPolicy::kFlushLeft;
  const auto class_result = formatText(
      "class C; int a; bit bb; int c=1; bit dd=2; endclass\n", style);
  EXPECT_NE(class_result.find("int a;"), std::string::npos);
  EXPECT_NE(class_result.find("bit bb;"), std::string::npos);
  EXPECT_NE(class_result.find("int c = 1;"), std::string::npos);
  EXPECT_NE(class_result.find("bit dd = 2;"), std::string::npos);
}

TEST_F(TabularAlignerTest, CaseItemAlignmentAndPreserveHandleLabelColon) {
  constexpr std::string_view source =
      "module m; always_comb begin case (a)"
      "1  : x=1; 100: x=2; endcase end endmodule\n";
  auto style = format::FormatStyle::defaults();
  style.case_items_alignment = format::AlignmentPolicy::kAlign;
  const auto aligned = formatText(source, style);
  EXPECT_NE(aligned.find("1   : x = 1;"), std::string::npos);
  EXPECT_NE(aligned.find("100 : x = 2;"), std::string::npos);

  style.case_items_alignment = format::AlignmentPolicy::kPreserve;
  const auto preserved = formatText(source, style);
  EXPECT_NE(preserved.find("1  : x = 1;"), std::string::npos);
  EXPECT_NE(preserved.find("100: x = 2;"), std::string::npos);
  EXPECT_EQ(formatText(preserved, style), preserved);
}

TEST_F(TabularAlignerTest, NamedParenthesisBothAlignmentPadsClosingSide) {
  constexpr std::string_view source =
      "module m; foo #(.A(1), .LONG(12345)) u "
      "(.a(x), .long_port(x+y)); endmodule\n";
  auto style = format::FormatStyle::defaults();
  style.named_parameter_alignment = format::AlignmentPolicy::kAlign;
  style.named_port_alignment = format::AlignmentPolicy::kAlign;
  const auto openings_only = formatText(source, style);
  EXPECT_NE(openings_only.find(".A    (1)"), std::string::npos);
  EXPECT_NE(openings_only.find(".a         (x)"), std::string::npos);

  style.named_parameter_paren_alignment = format::ParenAlignment::kBoth;
  const auto parameter_both = formatText(source, style);
  EXPECT_NE(parameter_both.find(".A    (1    )"), std::string::npos);
  EXPECT_NE(parameter_both.find(".a         (x)"), std::string::npos);

  style.named_port_paren_alignment = format::ParenAlignment::kBoth;
  const auto both = formatText(source, style);
  EXPECT_NE(both.find(".a         (x    )"), std::string::npos);
  EXPECT_EQ(formatText(both, style), both);
}

TEST_F(TabularAlignerTest, PortDimensionRightAlignmentOptionsAreIndependent) {
  constexpr std::string_view source =
      "module m (input logic [7:0] a[3:0], "
      "input logic [15:0] long_name[7:0], "
      "output logic [1:0] x[15:0]); endmodule\n";
  auto style = format::FormatStyle::defaults();
  style.port_declarations_right_align_packed_dimensions = true;
  const auto packed = formatText(source, style);
  EXPECT_NE(packed.find("logic  [7:0]"), std::string::npos);
  EXPECT_NE(packed.find("logic [15:0]"), std::string::npos);
  EXPECT_NE(packed.find("a[3:0]"), std::string::npos);

  style.port_declarations_right_align_packed_dimensions = false;
  style.port_declarations_right_align_unpacked_dimensions = true;
  const auto unpacked = formatText(source, style);
  EXPECT_NE(unpacked.find("logic [7:0]"), std::string::npos);
  EXPECT_NE(unpacked.find("a         [3:0]"), std::string::npos);
  EXPECT_NE(unpacked.find("long_name [7:0]"), std::string::npos);
  EXPECT_EQ(formatText(unpacked, style), unpacked);
}

TEST_F(TabularAlignerTest, DistributionAlignmentUsesDistItemContext) {
  constexpr std::string_view source =
      "class C; rand int x; constraint c { x dist "
      "{1 := 1, [2:4] := 10}; } endclass\n";
  auto style = format::FormatStyle::defaults();
  style.distribution_items_alignment = format::AlignmentPolicy::kFlushLeft;
  const auto flush_left = formatText(source, style);
  EXPECT_NE(flush_left.find("1 := 1,"), std::string::npos);
  EXPECT_NE(flush_left.find("[2:4] := 10"), std::string::npos);

  style.distribution_items_alignment = format::AlignmentPolicy::kAlign;
  const auto aligned = formatText(source, style);
  EXPECT_NE(aligned.find("1     := 1,"), std::string::npos);
  EXPECT_NE(aligned.find("[2:4] := 10"), std::string::npos);
  EXPECT_EQ(formatText(aligned, style), aligned);
}

TEST_F(TabularAlignerTest, BlankLineBoundarySplitsDeclarationGroups) {
  constexpr std::string_view source =
      "module m;\nlogic a;\nbit b;\n\ninteger c;\nbit d;\nendmodule\n";
  auto style = format::FormatStyle::defaults();
  const auto continuous = formatText(source, style);
  style.alignment_group_boundary = format::AlignmentGroupBoundary::kBlankLines;
  const auto split = formatText(source, style);
  EXPECT_NE(continuous.find("logic      a;"), std::string::npos);
  EXPECT_NE(split.find("logic    a;"), std::string::npos);
  EXPECT_NE(split.find("integer    c;"), std::string::npos);
}

TEST_F(TabularAlignerTest, StandaloneCommentBoundarySplitsGroups) {
  constexpr std::string_view source =
      "module m;\nlogic a;\nbit b;\n// section\n"
      "integer c;\nbit d;\nendmodule\n";
  auto style = format::FormatStyle::defaults();
  style.alignment_group_boundary =
      format::AlignmentGroupBoundary::kSeparatorComments;
  const auto split = formatText(source, style);
  EXPECT_NE(split.find("logic    a;"), std::string::npos);
  EXPECT_NE(split.find("// section"), std::string::npos);
  style.alignment_group_boundary =
      format::AlignmentGroupBoundary::kBlankLinesAndSeparatorComments;
  EXPECT_EQ(formatText(source, style), split);

  style.alignment_group_boundary =
      format::AlignmentGroupBoundary::kSeparatorComments;
  const auto trailingComment = formatText(
      "module m;\nlogic a; // note\nbit b;\n"
      "integer c;\nbit d;\nendmodule\n",
      style);
  EXPECT_NE(trailingComment.find("logic      a;"), std::string::npos);
}

// Three ports — all three name tokens must start at the same column.
TEST_F(TabularAlignerTest, ThreePortsNameColumnAligned) {
  const std::string result = formatText(
      "module counter ("
      "input  logic       clk,"
      "input  logic       rst_n,"
      "output logic [3:0] count"
      "); endmodule");

  auto col_of = [&](std::string::size_type pos) -> size_t {
    auto nl = result.rfind('\n', pos);
    return pos - (nl == std::string::npos ? 0 : nl + 1);
  };

  auto p_clk = result.find(" clk,");
  auto p_rst = result.find(" rst_n,");
  auto p_count = result.find(" count\n");

  ASSERT_NE(p_clk, std::string::npos);
  ASSERT_NE(p_rst, std::string::npos);
  ASSERT_NE(p_count, std::string::npos);

  EXPECT_EQ(col_of(p_clk + 1), col_of(p_rst + 1))
      << "clk and rst_n must be in the same column\n"
      << result;
  EXPECT_EQ(col_of(p_clk + 1), col_of(p_count + 1))
      << "clk and count must be in the same column\n"
      << result;
}

// ---------------------------------------------------------------------------
// Module-body variable declarations
// ---------------------------------------------------------------------------

// Two declarations with the same column count.
TEST_F(TabularAlignerTest, BodyDeclarationsAlignTypeAndName) {
  const std::string result = formatText(
      "module m ();"
      "logic      a;"
      "logic      bb;"
      "endmodule");

  auto col_of = [&](std::string::size_type pos) -> size_t {
    auto nl = result.rfind('\n', pos);
    return pos - (nl == std::string::npos ? 0 : nl + 1);
  };

  auto p_a = result.find(" a;");
  auto p_bb = result.find(" bb;");

  ASSERT_NE(p_a, std::string::npos);
  ASSERT_NE(p_bb, std::string::npos);

  EXPECT_EQ(col_of(p_a + 1), col_of(p_bb + 1))
      << "Identifiers 'a' and 'bb' must start at the same column\n"
      << result;
}

// Declaration with and without direction keyword → different column counts →
// must NOT be merged into one group.
TEST_F(TabularAlignerTest, DifferentColumnCountsFormSeparateGroups) {
  const std::string result = formatText(
      "module m ();"
      "logic a;"
      "output logic b;"
      "endmodule");

  EXPECT_NE(result.find("logic a"), std::string::npos) << result;
  EXPECT_NE(result.find("logic b"), std::string::npos) << result;

  auto col_of = [&](std::string::size_type pos) -> size_t {
    auto nl = result.rfind('\n', pos);
    return pos - (nl == std::string::npos ? 0 : nl + 1);
  };

  auto p_a = result.find(" a;");
  auto p_b = result.find(" b;");
  ASSERT_NE(p_a, std::string::npos);
  ASSERT_NE(p_b, std::string::npos);
  EXPECT_NE(col_of(p_a + 1), col_of(p_b + 1))
      << "Identifiers from separate groups must NOT be in the same column\n"
      << result;
}

// ---------------------------------------------------------------------------
// Minimum group size — a single kTabularAlignment line is NOT aligned
// ---------------------------------------------------------------------------

TEST_F(TabularAlignerTest, SinglePortNotAligned) {
  const std::string result =
      formatText("module m (input logic clk); endmodule");
  EXPECT_NE(result.find("input logic clk"), std::string::npos) << result;
}

TEST_F(TabularAlignerTest, SingleBodyDeclarationNotAligned) {
  const std::string result = formatText("module m (); logic a; endmodule");

  EXPECT_NE(result.find("logic a"), std::string::npos) << result;
  EXPECT_NE(result.find("logic a;"), std::string::npos) << result;
}

// ---------------------------------------------------------------------------
// Bracket content forms a single cell (packed dimensions)
// ---------------------------------------------------------------------------

// Ports with packed dimensions — the content inside [...] must be treated as
// one cell so it doesn't split the column structure.
TEST_F(TabularAlignerTest, PackedDimensionsTreatedAsSingleCell) {
  const std::string result = formatText(
      "module m ("
      "input  logic [7:0]  data,"
      "input  logic [15:0] wide,"
      "output logic        out"
      "); endmodule");

  // "data", "wide", and "out" must align to the same column.
  auto col_of = [&](std::string::size_type pos) -> size_t {
    auto nl = result.rfind('\n', pos);
    return pos - (nl == std::string::npos ? 0 : nl + 1);
  };

  auto p_data = result.find("data");
  auto p_wide = result.find("wide");
  auto p_out = result.find("out\n");

  ASSERT_NE(p_data, std::string::npos) << result;
  ASSERT_NE(p_wide, std::string::npos) << result;
  ASSERT_NE(p_out, std::string::npos) << result;

  EXPECT_EQ(col_of(p_data), col_of(p_wide))
      << "'data' and 'wide' must be in the same column\n"
      << result;
  EXPECT_EQ(col_of(p_data), col_of(p_out))
      << "'data' and 'out' must be in the same column\n"
      << result;
}

// ---------------------------------------------------------------------------
// Suffix tokens (comma / semicolon) excluded from cells
// ---------------------------------------------------------------------------

// Commas are suffix tokens and must NOT form their own column; the aligner
// should treat them as part of the preceding cell so adding them doesn't
// create an extra alignment column.
TEST_F(TabularAlignerTest, TrailingCommaDoesNotCreateExtraColumn) {
  const std::string result = formatText(
      "module m ("
      "input logic a,"
      "input logic bb"
      "); endmodule");

  auto col_of = [&](std::string::size_type pos) -> size_t {
    auto nl = result.rfind('\n', pos);
    return pos - (nl == std::string::npos ? 0 : nl + 1);
  };

  auto p_a = result.find(" a,");
  auto p_bb = result.find(" bb\n");
  ASSERT_NE(p_a, std::string::npos) << result;
  ASSERT_NE(p_bb, std::string::npos) << result;

  EXPECT_EQ(col_of(p_a + 1), col_of(p_bb + 1))
      << "'a' and 'bb' must be in the same column\n"
      << result;
}

// ---------------------------------------------------------------------------
// Comment column — trailing line comments align to the same column
// ---------------------------------------------------------------------------

TEST_F(TabularAlignerTest, TrailingLineCommentsAlignedAcrossGroup) {
  const std::string result = formatText(
      "module m ();"
      "logic      a;  // short\n"
      "logic      bb; // longer\n"
      "endmodule");

  auto first_comment = result.find("// short");
  auto second_comment = result.find("// longer");

  ASSERT_NE(first_comment, std::string::npos) << result;
  ASSERT_NE(second_comment, std::string::npos) << result;

  auto col_of = [&](std::string::size_type pos) -> size_t {
    auto nl = result.rfind('\n', pos);
    return pos - (nl == std::string::npos ? 0 : nl + 1);
  };

  EXPECT_EQ(col_of(first_comment), col_of(second_comment))
      << "Trailing comments must start at the same column\n"
      << result;
}

// ---------------------------------------------------------------------------
// Lines NOT tagged kTabularAlignment pass through unchanged
// ---------------------------------------------------------------------------

TEST_F(TabularAlignerTest, NonTabularLinesPassThroughUnchanged) {
  const std::string result = formatText(
      "module m ();"
      "always_comb begin"
      "  a = 1;"
      "end"
      "endmodule");

  EXPECT_NE(result.find("always_comb"), std::string::npos) << result;
  EXPECT_NE(result.find("begin"), std::string::npos) << result;
  EXPECT_NE(result.find("end"), std::string::npos) << result;
}

// ---------------------------------------------------------------------------
// Idempotence — formatting already-formatted output must be stable
// ---------------------------------------------------------------------------

TEST_F(TabularAlignerTest, FormattingIsIdempotent) {
  const std::string_view src =
      "module counter ("
      "input  logic       clk,"
      "input  logic       rst_n,"
      "output logic [3:0] count"
      "); endmodule";

  const std::string first_pass = formatText(src);
  const std::string second_pass = formatText(first_pass);

  EXPECT_EQ(first_pass, second_pass)
      << "Formatter output must be stable under a second pass";
}

// ---------------------------------------------------------------------------
// Column limit constraint checks
// ---------------------------------------------------------------------------

TEST_F(TabularAlignerTest, ExceedingColumnLimitPreventsAlignment) {
  format::FormatStyle style = format::FormatStyle::defaults();
  constexpr size_t kDefaultColumnLimit = 20;
  style.column_limit = kDefaultColumnLimit;

  const std::string_view src =
      "module m ();\n"
      "logic      very_long_identifier_a;\n"
      "logic      b;\n"
      "endmodule";

  const std::string result = formatText(src, style);

  EXPECT_NE(result.find("logic b;"), std::string::npos)
      << " Alignment should be skipped when exceeding column_limit:\n"
      << result;
}

TEST_F(TabularAlignerTest, WithinColumnLimitAppliesAlignment) {
  constexpr size_t kDefaultColumnLimit = 80;

  format::FormatStyle style = format::FormatStyle::defaults();
  style.column_limit = kDefaultColumnLimit;

  const std::string_view src =
      "module m ();\n"
      "logic      a;\n"
      "logic      bb;\n"
      "endmodule";

  const std::string result = formatText(src, style);

  auto col_of = [&](std::string::size_type pos) -> size_t {
    auto nl = result.rfind('\n', pos);
    return pos - (nl == std::string::npos ? 0 : nl + 1);
  };

  auto p_a = result.find(" a;");
  auto p_bb = result.find(" bb;");

  ASSERT_NE(p_a, std::string::npos);
  ASSERT_NE(p_bb, std::string::npos);

  EXPECT_EQ(col_of(p_a + 1), col_of(p_bb + 1))
      << " Alignment should be applied when within column_limit:\n"
      << result;
}

// Exact output for ports, declarations, assignments, comments, directives,
// and case items, including wrapping under a restrictive column limit.
TEST_F(TabularAlignerTest, PreservesFormattingAcrossPipeline) {
  constexpr std::string_view input = R"sv(module demo (
  input logic a,
  output logic [7:0] value,
  input logic clk
);
logic a; // first
logic longer; // second
assign a = clk;
assign longer = value;
`ifdef FOO
logic x;
logic yyyy;
`endif
always_comb begin
  case (a)
    0: value = 1;
    123: value = 0;
  endcase
end
endmodule
)sv";
  constexpr std::string_view expected = R"sv(module demo (
  input   logic              a,
  output  logic [7:0]        value,
  input   logic              clk
);
  logic    a;             // first
  logic    longer;        // second
  assign a      = clk;
  assign longer = value;
`ifdef FOO
  logic    x;
  logic    yyyy;
`endif
  always_comb begin
    case (a)
      0: value = 1;
      123: value = 0;
    endcase
  end
endmodule
)sv";
  constexpr std::string_view expected_narrow = R"sv(module demo (
  input logic a,
  output logic [7:0]
      value,
  input logic clk
);
  logic    a;             // first
  logic    longer;        // second
  assign a = clk;
  assign longer =
      value;
`ifdef FOO
  logic    x;
  logic    yyyy;
`endif
  always_comb begin
    case (a)
      0: value = 1;
      123:
        value = 0;
    endcase
  end
endmodule
)sv";
  EXPECT_EQ(formatText(input), expected);
  EXPECT_EQ(formatText(expected), expected);
  auto style = format::FormatStyle::defaults();
  constexpr size_t kNarrowColumnLimit = 20;
  style.column_limit = kNarrowColumnLimit;
  style.try_wrap_long_lines = true;
  EXPECT_EQ(formatText(input, style), expected_narrow);
}
