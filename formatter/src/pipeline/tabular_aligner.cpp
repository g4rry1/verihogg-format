#include "pipeline/tabular_aligner.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <ranges>
#include <string_view>

#include "pipeline/alignment_layout.h"

namespace format {

static constexpr size_t kMinColumnGap = 4;
static constexpr size_t kMinGroupSize = 2;
static constexpr size_t kCommentColumnGap = 8;
static constexpr size_t kMinSpacesBeforeAssignment = 1;
static constexpr size_t kMinSpacesAfterAssignment = 1;
static constexpr size_t kMinSpacesCaseItem = 1;
static constexpr size_t kMinSpacesPortDirectionType = 2;
static constexpr size_t kMinSpacesPortTypeName = 8;

struct AlignmentCell {
  size_t start_idx = 0;
  size_t end_idx = 0;
  size_t width = 0;
};

using AlignmentRow = std::vector<AlignmentCell>;

enum class AlignmentContext : std::uint8_t {
  kOther,
  kAnsiPort,
  kFormalParameter,
  kNamedParameter,
  kNamedPort,
  kParameterDeclaration,
  kEnumAssignment,
  kStructUnionMember,
  kClassMemberVariable,
  kDistributionItem,
  kCaseItem,
  kModuleVariable,
  kAssignment,
};

struct AlignmentGroup {
  PartitionPolicy policy = PartitionPolicy::kAlwaysExpand;
  AlignmentPolicy alignment_policy = AlignmentPolicy::kInfer;
  AlignmentContext context = AlignmentContext::kOther;
  std::vector<size_t> line_indices;
  size_t num_columns = 0;
  std::vector<AlignmentRow> table;
  std::vector<size_t> col_max_width;
};

[[nodiscard]] static auto alignment_context(
    const UnwrappedLine<FormatToken>& line) -> AlignmentContext {
  using SK = slang::syntax::SyntaxKind;
  const auto has_ancestor = [&](SK kind) {
    return std::ranges::any_of(line.tokens, [kind](const FormatToken& token) {
      return hasSyntaxAncestor(token, kind);
    });
  };
  if (has_ancestor(SK::AnsiPortList)) {
    return AlignmentContext::kAnsiPort;
  }
  if (has_ancestor(SK::ParameterPortList)) {
    return AlignmentContext::kFormalParameter;
  }
  if (has_ancestor(SK::NamedParamAssignment)) {
    return AlignmentContext::kNamedParameter;
  }
  if (has_ancestor(SK::NamedPortConnection)) {
    return AlignmentContext::kNamedPort;
  }
  if (has_ancestor(SK::ParameterDeclarationStatement)) {
    return AlignmentContext::kParameterDeclaration;
  }
  if (has_ancestor(SK::EnumType)) {
    return AlignmentContext::kEnumAssignment;
  }
  if (has_ancestor(SK::StructUnionMember)) {
    return AlignmentContext::kStructUnionMember;
  }
  if (has_ancestor(SK::ClassPropertyDeclaration)) {
    return AlignmentContext::kClassMemberVariable;
  }
  if (has_ancestor(SK::DistItem)) {
    return AlignmentContext::kDistributionItem;
  }
  if (std::ranges::any_of(line.tokens, [](const FormatToken& token) {
        return token.type == TokenType::kCaseLabelColon;
      })) {
    return AlignmentContext::kCaseItem;
  }
  const bool in_module = has_ancestor(SK::ModuleDeclaration) ||
                         has_ancestor(SK::InterfaceDeclaration);
  const bool variable_declaration =
      has_ancestor(SK::DataDeclaration) || has_ancestor(SK::NetDeclaration) ||
      has_ancestor(SK::UserDefinedNetDeclaration) ||
      has_ancestor(SK::LocalVariableDeclaration);
  if (in_module && variable_declaration) {
    return AlignmentContext::kModuleVariable;
  }
  if (line.partition_policy == PartitionPolicy::kAssignmentAlignment &&
      !variable_declaration &&
      !has_ancestor(SK::ParameterDeclarationStatement)) {
    return AlignmentContext::kAssignment;
  }
  return AlignmentContext::kOther;
}

[[nodiscard]] static auto source_spaces_before(const FormatToken& token)
    -> std::optional<size_t> {
  size_t spaces = 0;
  for (const auto& trivia : token.token.trivia()) {
    if (trivia.kind != slang::parsing::TriviaKind::Whitespace) {
      return std::nullopt;
    }
    spaces += trivia.getRawText().size();
  }
  return spaces;
}

[[nodiscard]] static auto is_assignment_operator(const FormatToken& ft)
    -> bool {
  using TK = slang::parsing::TokenKind;
  return ft.type == TokenType::kAssignmentOperator ||
         ft.token.kind == TK::LessThanEquals;
}

[[nodiscard]] static auto is_directive_line(
    const UnwrappedLine<FormatToken>& line) -> bool {
  if (line.tokens.empty()) {
    return false;
  }
  return line.tokens.front().token.kind == slang::parsing::TokenKind::Directive;
}

[[nodiscard]] static auto starts_new_alignment_group(
    const UnwrappedLine<FormatToken>& line, AlignmentGroupBoundary boundary)
    -> bool {
  if (line.tokens.empty() || boundary == AlignmentGroupBoundary::kNone) {
    return false;
  }

  using Trivia = slang::parsing::TriviaKind;
  size_t consecutive_newlines = 0;
  bool after_newline = false;
  bool standalone_comment = false;
  for (const auto& trivia : line.tokens.front().token.trivia()) {
    if (trivia.kind == Trivia::EndOfLine) {
      if (standalone_comment &&
          (boundary == AlignmentGroupBoundary::kSeparatorComments ||
           boundary ==
               AlignmentGroupBoundary::kBlankLinesAndSeparatorComments)) {
        return true;
      }
      standalone_comment = false;
      after_newline = true;
      ++consecutive_newlines;
      if (consecutive_newlines >= 2 &&
          (boundary == AlignmentGroupBoundary::kBlankLines ||
           boundary ==
               AlignmentGroupBoundary::kBlankLinesAndSeparatorComments)) {
        return true;
      }
    } else if (trivia.kind == Trivia::Whitespace) {
      continue;
    } else {
      if ((trivia.kind == Trivia::LineComment ||
           trivia.kind == Trivia::BlockComment) &&
          after_newline) {
        standalone_comment = true;
      }
      consecutive_newlines = 0;
    }
  }
  return false;
}

[[nodiscard]] auto static range_width(const std::vector<FormatToken>& tokens,
                                      size_t start, size_t end) -> size_t {
  size_t width = 0;
  for (size_t i = start; i < end; ++i) {
    if (i != start) {
      width += tokens.at(i).before.spaces_required;
    }
    width += tokens.at(i).token.rawText().size();
  }
  return width;
}

[[nodiscard]] static auto is_suffix_token(const FormatToken& ft) -> bool {
  if (ft.type != TokenType::kUnknown) {
    return ft.type == TokenType::kComma || ft.type == TokenType::kSemicolon;
  }
  using TK = slang::parsing::TokenKind;
  return ft.token.kind == TK::Comma || ft.token.kind == TK::Semicolon;
}

[[nodiscard]] static auto is_unpacked_port_dimension(const FormatToken& token)
    -> bool {
  using SK = slang::syntax::SyntaxKind;
  return token.token.kind == slang::parsing::TokenKind::OpenBracket &&
         hasSyntaxAncestor(token, SK::VariableDimension) &&
         hasSyntaxAncestor(token, SK::Declarator);
}

[[nodiscard]] static auto is_packed_port_dimension(const FormatToken& token)
    -> bool {
  using SK = slang::syntax::SyntaxKind;
  return token.token.kind == slang::parsing::TokenKind::OpenBracket &&
         hasSyntaxAncestor(token, SK::VariableDimension) &&
         !hasSyntaxAncestor(token, SK::Declarator);
}

[[nodiscard]] auto static build_row(const UnwrappedLine<FormatToken>& line,
                                    bool split_unpacked = false,
                                    bool split_packed = false) -> AlignmentRow {
  AlignmentRow row;
  const auto& tokens = line.tokens;
  if (tokens.empty()) {
    return row;
  }

  size_t cell_start = 0;

  auto close_cell = [&](size_t end) {
    if (end <= cell_start) {
      return;
    }
    row.push_back(AlignmentCell{
        .start_idx = cell_start,
        .end_idx = end,
        .width = range_width(tokens, cell_start, end),
    });
    cell_start = end;
  };

  size_t i = 0;
  while (i < tokens.size()) {
    const FormatToken& ft = tokens.at(i);
    if ((split_unpacked && is_unpacked_port_dimension(ft)) ||
        (split_packed && is_packed_port_dimension(ft))) {
      close_cell(i);
    }
    if (ft.balancing == GroupBalancing::kOpen) {
      if (ft.matching_bracket != nullptr) {
        size_t j = i + 1;
        while (j < tokens.size() && &tokens.at(j) != ft.matching_bracket) {
          ++j;
        }
        i = j + 1;
      } else {
        size_t depth = 1;
        ++i;
        while (i < tokens.size() && depth > 0) {
          if (tokens.at(i).balancing == GroupBalancing::kOpen) {
            ++depth;
          }
          if (tokens.at(i).balancing == GroupBalancing::kClose) {
            --depth;
          }
          ++i;
        }
      }
      continue;
    }
    if (is_suffix_token(ft) || (i > 0 && ft.before.spaces_required == 0)) {
      ++i;
      continue;
    }
    close_cell(i);
    ++i;
  }
  close_cell(tokens.size());
  return row;
}

[[nodiscard]] static auto build_assignment_row(
    const UnwrappedLine<FormatToken>& line) -> AlignmentRow {
  AlignmentRow row;
  auto& tokens = line.tokens;
  if (tokens.empty()) {
    return row;
  }

  size_t op_idx = tokens.size();
  int depth = 0;

  for (size_t i = 0; i < tokens.size(); ++i) {
    const auto& ft = tokens.at(i);

    if (ft.balancing == GroupBalancing::kOpen) {
      ++depth;
      continue;
    }
    if (ft.balancing == GroupBalancing::kClose) {
      --depth;
      continue;
    }
    if (depth > 0) {
      continue;
    }

    if (is_assignment_operator(ft)) {
      op_idx = i;
      break;
    }
  }

  if (op_idx == tokens.size()) {
    return row;
  }

  AlignmentCell left_cell{.start_idx = 0,
                          .end_idx = op_idx,
                          .width = range_width(tokens, 0, op_idx)};

  AlignmentCell right_cell{.start_idx = op_idx,
                           .end_idx = tokens.size(),
                           .width = range_width(tokens, op_idx, tokens.size())};

  row.push_back(left_cell);
  row.push_back(right_cell);
  return row;
}

[[nodiscard]] static auto build_named_row(
    const UnwrappedLine<FormatToken>& line) -> AlignmentRow {
  const auto& tokens = line.tokens;
  if (tokens.empty() ||
      tokens.front().token.kind != slang::parsing::TokenKind::Dot) {
    return {};
  }
  for (size_t i = 1; i < tokens.size(); ++i) {
    if (tokens.at(i).token.kind == slang::parsing::TokenKind::OpenParenthesis) {
      return {
          {.start_idx = 0, .end_idx = i, .width = range_width(tokens, 0, i)},
          {.start_idx = i,
           .end_idx = tokens.size(),
           .width = range_width(tokens, i, tokens.size())}};
    }
  }
  return {};
}

[[nodiscard]] static auto build_case_row(const UnwrappedLine<FormatToken>& line)
    -> AlignmentRow {
  const auto& tokens = line.tokens;
  for (size_t i = 1; i < tokens.size(); ++i) {
    if (tokens.at(i).type == TokenType::kCaseLabelColon) {
      return {
          {.start_idx = 0, .end_idx = i, .width = range_width(tokens, 0, i)},
          {.start_idx = i,
           .end_idx = tokens.size(),
           .width = range_width(tokens, i, tokens.size())}};
    }
  }
  return {};
}

[[nodiscard]] static auto has_comment(
    const std::vector<UnwrappedLine<FormatToken>>& lines, size_t line_idx)
    -> bool {
  const size_t next_idx = line_idx + 1;
  if (next_idx >= lines.size()) {
    return false;
  }

  const auto& next_tokens = lines.at(next_idx).tokens;
  if (next_tokens.empty()) {
    return false;
  }

  for (const auto& trivia : next_tokens.at(0).token.trivia()) {
    using TK = slang::parsing::TriviaKind;
    if (trivia.kind == TK::LineComment || trivia.kind == TK::BlockComment) {
      return true;
    }
    if (trivia.kind == TK::EndOfLine) {
      break;
    }
  }
  return false;
}

[[nodiscard]] static auto is_case_item_group(
    const AlignmentGroup& group,
    const std::vector<UnwrappedLine<FormatToken>>& lines) -> bool {
  if (group.policy != PartitionPolicy::kTabularAlignment ||
      group.num_columns < 2 || group.table.empty()) {
    return false;
  }
  const auto& tokens = lines.at(group.line_indices.front()).tokens;
  const AlignmentCell& second = group.table.front().at(1);
  return (second.end_idx > second.start_idx) &&
         tokens.at(second.start_idx).type == TokenType::kCaseLabelColon;
}

[[nodiscard]] static auto is_port_list_group(
    const AlignmentGroup& group,
    const std::vector<UnwrappedLine<FormatToken>>& lines) -> bool {
  if (group.policy != PartitionPolicy::kTabularAlignment ||
      group.line_indices.empty()) {
    return false;
  }
  const auto& tokens = lines.at(group.line_indices.front()).tokens;
  return !tokens.empty() && tokens.front().type == TokenType::kPortDirection;
}

[[nodiscard]] static auto gap_before_column(
    const AlignmentGroup& group,
    const std::vector<UnwrappedLine<FormatToken>>& lines, size_t column_index)
    -> size_t {
  if (group.policy == PartitionPolicy::kAssignmentAlignment) {
    return kMinSpacesBeforeAssignment;
  }
  if (group.context == AlignmentContext::kNamedParameter ||
      group.context == AlignmentContext::kNamedPort) {
    return 1;
  }
  if (is_case_item_group(group, lines)) {
    return kMinSpacesCaseItem;
  }
  if (is_port_list_group(group, lines)) {
    if (group.context == AlignmentContext::kAnsiPort) {
      const auto& tokens = lines.at(group.line_indices.front()).tokens;
      const auto& row = group.table.front();
      const auto& first = tokens.at(row.at(column_index).start_idx);
      if (is_unpacked_port_dimension(first) ||
          is_packed_port_dimension(first)) {
        return first.before.spaces_required;
      }
      if (column_index > 0 && is_packed_port_dimension(tokens.at(
                                  row.at(column_index - 1).start_idx))) {
        return kMinSpacesPortTypeName;
      }
    }
    if (column_index == 1) {
      return kMinSpacesPortDirectionType;
    }
    if (column_index == 2) {
      return kMinSpacesPortTypeName;
    }
  }
  return kMinColumnGap;
}

[[nodiscard]] static auto dimension_cell_width(
    const std::vector<FormatToken>& tokens, const AlignmentCell& cell)
    -> size_t {
  size_t end = cell.end_idx;
  while (end > cell.start_idx && is_suffix_token(tokens.at(end - 1))) {
    --end;
  }
  return range_width(tokens, cell.start_idx, end);
}

[[nodiscard]] static auto port_dimension_padding(
    const AlignmentGroup& group,
    const std::vector<UnwrappedLine<FormatToken>>& lines,
    const FormatStyle& style, size_t row_index, size_t column_index) -> size_t {
  if (group.context != AlignmentContext::kAnsiPort) {
    return 0;
  }
  const auto& tokens = lines.at(group.line_indices.at(row_index)).tokens;
  const auto& cell = group.table.at(row_index).at(column_index);
  const auto& first = tokens.at(cell.start_idx);
  const bool packed = is_packed_port_dimension(first) &&
                      style.port_declarations_right_align_packed_dimensions;
  const bool unpacked = is_unpacked_port_dimension(first) &&
                        style.port_declarations_right_align_unpacked_dimensions;
  if (!packed && !unpacked) {
    return 0;
  }
  size_t max_width = dimension_cell_width(tokens, cell);
  for (size_t other = 0; other < group.line_indices.size(); ++other) {
    const auto& other_tokens = lines.at(group.line_indices.at(other)).tokens;
    const auto& other_cell = group.table.at(other).at(column_index);
    const auto& other_first = other_tokens.at(other_cell.start_idx);
    if ((packed && is_packed_port_dimension(other_first)) ||
        (unpacked && is_unpacked_port_dimension(other_first))) {
      max_width =
          std::max(max_width, dimension_cell_width(other_tokens, other_cell));
    }
  }
  return max_width - dimension_cell_width(tokens, cell);
}

[[nodiscard]] static auto named_close_index(
    const std::vector<FormatToken>& tokens, size_t open_index)
    -> std::optional<size_t> {
  size_t depth = 0;
  for (size_t i = open_index; i < tokens.size(); ++i) {
    if (tokens.at(i).token.kind == slang::parsing::TokenKind::OpenParenthesis) {
      ++depth;
    } else if (tokens.at(i).token.kind ==
               slang::parsing::TokenKind::CloseParenthesis) {
      if (--depth == 0) {
        return i;
      }
    }
  }
  return std::nullopt;
}

static void apply_group(AlignmentGroup& group,
                        std::vector<UnwrappedLine<FormatToken>>& lines,
                        const FormatStyle& style) {
  if (group.alignment_policy == AlignmentPolicy::kFlushLeft) {
    return;
  }
  if (group.alignment_policy == AlignmentPolicy::kPreserve) {
    for (size_t row_i = 0; row_i < group.line_indices.size(); ++row_i) {
      auto& tokens = lines.at(group.line_indices.at(row_i)).tokens;
      for (size_t c = 1; c < group.table.at(row_i).size(); ++c) {
        auto& first = tokens.at(group.table.at(row_i).at(c).start_idx);
        if (const auto spaces = source_spaces_before(first)) {
          if (*spaces > 0 || first.before.spaces_required == 0) {
            first.before.spaces_required = *spaces;
          }
        }
      }
      if (group.policy == PartitionPolicy::kAssignmentAlignment &&
          group.table.at(row_i).size() > 1) {
        const size_t operator_index = group.table.at(row_i).at(1).start_idx;
        if (operator_index + 1 < tokens.size()) {
          auto& after_operator = tokens.at(operator_index + 1);
          if (const auto spaces = source_spaces_before(after_operator)) {
            if (*spaces > 0 || after_operator.before.spaces_required == 0) {
              after_operator.before.spaces_required = *spaces;
            }
          }
        }
      }
    }
    return;
  }
  if (group.line_indices.size() < kMinGroupSize &&
      group.alignment_policy != AlignmentPolicy::kAlign) {
    return;
  }

  std::vector<size_t> column_offset(group.num_columns, 0);
  std::vector<size_t> column_gap(group.num_columns, 0);
  for (size_t c = 1; c < group.num_columns; ++c) {
    column_gap.at(c) = gap_before_column(group, lines, c);
  }
  const auto layout =
      alignment::calculateLayout(group.col_max_width, column_gap);
  if (!layout) {
    return;
  }
  column_offset = layout->offsets;

  const bool align_named_closing =
      (group.context == AlignmentContext::kNamedParameter &&
       style.named_parameter_paren_alignment == ParenAlignment::kBoth) ||
      (group.context == AlignmentContext::kNamedPort &&
       style.named_port_paren_alignment == ParenAlignment::kBoth);
  std::vector<std::optional<size_t>> closing_indices(group.line_indices.size());
  std::vector<size_t> closing_prefixes(group.line_indices.size(), 0);
  size_t max_closing_prefix = 0;
  if (align_named_closing) {
    for (size_t row_i = 0; row_i < group.line_indices.size(); ++row_i) {
      const auto& tokens = lines.at(group.line_indices.at(row_i)).tokens;
      const size_t open = group.table.at(row_i).at(1).start_idx;
      const auto close_index = named_close_index(tokens, open);
      closing_indices.at(row_i) = close_index;
      if (close_index.has_value()) {
        const size_t close = close_index.value();
        closing_prefixes.at(row_i) = range_width(tokens, open, close) +
                                     tokens.at(close).before.spaces_required;
        max_closing_prefix =
            std::max(max_closing_prefix, closing_prefixes.at(row_i));
      }
    }
  }

  size_t extra_width = 0;
  for (size_t row_i = 0; row_i < group.line_indices.size(); ++row_i) {
    if (closing_indices.at(row_i)) {
      extra_width = std::max(extra_width,
                             max_closing_prefix - closing_prefixes.at(row_i));
    }
    if (group.num_columns > 0) {
      extra_width = std::max(extra_width,
                             port_dimension_padding(group, lines, style, row_i,
                                                    group.num_columns - 1));
    }
  }
  const size_t formatted_code_width =
      column_offset.empty()
          ? 0
          : column_offset.back() + group.col_max_width.back() + extra_width;

  size_t max_total_width = 0;
  for (size_t line_i : group.line_indices) {
    const size_t indent = lines.at(line_i).indentation_spaces;
    max_total_width = std::max(max_total_width, indent + formatted_code_width);
  }

  if (max_total_width > style.column_limit) {
    return;
  }

  const size_t comment_column = max_total_width + kCommentColumnGap;
  bool any_comment = false;
  for (size_t line_i : group.line_indices) {
    if (has_comment(lines, line_i)) {
      any_comment = true;
      break;
    }
  }

  for (size_t row_i = 0; row_i < group.line_indices.size(); ++row_i) {
    const size_t line_i = group.line_indices.at(row_i);
    auto& line = lines.at(line_i);
    auto& tokens = line.tokens;
    const AlignmentRow& row = group.table.at(row_i);

    size_t cursor = line.indentation_spaces;

    for (size_t c = 0; c < row.size(); ++c) {
      const AlignmentCell& cell = row.at(c);

      if (c == 0) {
        cursor = line.indentation_spaces + cell.width;
        continue;
      }
      const size_t target_abs = line.indentation_spaces + column_offset.at(c);
      FormatToken& first = tokens.at(cell.start_idx);
      const bool compact_dimension =
          group.context == AlignmentContext::kAnsiPort &&
          column_gap.at(c) == 0 &&
          (is_unpacked_port_dimension(first) ||
           is_packed_port_dimension(first));
      const size_t spaces =
          ((target_abs > cursor) ? (target_abs - cursor)
                                 : (compact_dimension ? 0 : 1)) +
          port_dimension_padding(group, lines, style, row_i, c);
      first.before.spaces_required = spaces;

      cursor += spaces + cell.width;

      if (group.policy == PartitionPolicy::kAssignmentAlignment && c == 1) {
        if (cell.start_idx + 1 < tokens.size()) {
          tokens.at(cell.start_idx + 1).before.spaces_required =
              kMinSpacesAfterAssignment;
        }
      }
    }
    const auto close_index = closing_indices.at(row_i);
    if (close_index.has_value()) {
      auto& close = tokens.at(close_index.value());
      close.before.spaces_required +=
          max_closing_prefix - closing_prefixes.at(row_i);
    }
    if (any_comment) {
      const size_t next_i = line_i + 1;
      if (next_i < lines.size() && !lines.at(next_i).tokens.empty()) {
        const size_t spaces = (comment_column > cursor)
                                  ? (comment_column - cursor)
                                  : kCommentColumnGap;

        lines.at(next_i).tokens.at(0).before.comment_spaces = spaces;
      }
    }
    line.partition_policy = PartitionPolicy::kAlreadyFormatted;
  }
}

static void process_lines(std::vector<UnwrappedLine<FormatToken>>& lines,
                          const FormatStyle& style) {
  AlignmentGroup current_group;

  auto flush = [&]() {
    apply_group(current_group, lines, style);
    current_group = AlignmentGroup{};
  };

  for (size_t i = 0; i < lines.size(); ++i) {
    auto& line = lines.at(i);

    if (!current_group.line_indices.empty() &&
        starts_new_alignment_group(line, style.alignment_group_boundary)) {
      flush();
    }

    const bool is_tabular =
        (line.partition_policy == PartitionPolicy::kTabularAlignment);
    const bool is_assignment =
        (line.partition_policy == PartitionPolicy::kAssignmentAlignment);
    const AlignmentContext context = alignment_context(line);
    const bool is_named = context == AlignmentContext::kNamedParameter ||
                          context == AlignmentContext::kNamedPort;
    const bool is_case_item = context == AlignmentContext::kCaseItem;

    // Named connections previously kept their compact parentheses by
    // default; an explicit policy enables alignment of those parentheses.
    if ((context == AlignmentContext::kNamedParameter &&
         style.named_parameter_alignment == AlignmentPolicy::kInfer) ||
        (context == AlignmentContext::kNamedPort &&
         style.named_port_alignment == AlignmentPolicy::kInfer)) {
      if (!current_group.line_indices.empty()) {
        flush();
      }
      continue;
    }

    if (!is_tabular && !is_assignment && !is_named && !is_case_item) {
      if (is_directive_line(line)) {
        continue;
      }
      if (!current_group.line_indices.empty()) {
        flush();
      }
      continue;
    }

    if (line.tokens.empty()) {
      if (!current_group.line_indices.empty()) {
        flush();
      }
      continue;
    }

    // A type-body header (typedef ... {) is a layout anchor, not a
    // declaration row: it must not join the alignment group of the members
    // that follow, and its own spacing stays annotated.
    if (is_tabular &&
        line.tokens.back().token.kind == slang::parsing::TokenKind::OpenBrace) {
      if (!current_group.line_indices.empty()) {
        flush();
      }
      continue;
    }

    // Preserve the previous case-label layout for the default policy.
    if (is_case_item && style.case_items_alignment == AlignmentPolicy::kInfer) {
      if (!current_group.line_indices.empty()) {
        flush();
      }
      continue;
    }

    AlignmentRow row;
    if (is_named) {
      row = build_named_row(line);
    } else if (is_case_item) {
      row = build_case_row(line);
    } else if (is_tabular) {
      row =
          build_row(line,
                    context == AlignmentContext::kAnsiPort &&
                        style.port_declarations_right_align_unpacked_dimensions,
                    context == AlignmentContext::kAnsiPort &&
                        style.port_declarations_right_align_packed_dimensions);
    } else {
      row = build_assignment_row(line);
    }

    if (row.empty()) {
      if (!current_group.line_indices.empty()) {
        flush();
      }
      continue;
    }

    const size_t ncols = row.size();
    AlignmentPolicy alignment_policy = AlignmentPolicy::kInfer;
    switch (context) {
      case AlignmentContext::kAnsiPort:
        alignment_policy = style.port_declarations_alignment;
        break;
      case AlignmentContext::kFormalParameter:
        alignment_policy = style.formal_parameters_alignment;
        break;
      case AlignmentContext::kNamedParameter:
        alignment_policy = style.named_parameter_alignment;
        break;
      case AlignmentContext::kNamedPort:
        alignment_policy = style.named_port_alignment;
        break;
      case AlignmentContext::kParameterDeclaration:
        alignment_policy = style.parameter_declaration_alignment;
        break;
      case AlignmentContext::kEnumAssignment:
        alignment_policy = style.enum_assignment_statement_alignment;
        break;
      case AlignmentContext::kStructUnionMember:
        alignment_policy = style.struct_union_members_alignment;
        break;
      case AlignmentContext::kClassMemberVariable:
        alignment_policy = style.class_member_variable_alignment;
        break;
      case AlignmentContext::kDistributionItem:
        alignment_policy = style.distribution_items_alignment;
        break;
      case AlignmentContext::kCaseItem:
        alignment_policy = style.case_items_alignment;
        break;
      case AlignmentContext::kModuleVariable:
        alignment_policy = style.module_net_variable_alignment;
        break;
      case AlignmentContext::kAssignment:
        alignment_policy = style.assignment_statement_alignment;
        break;
      case AlignmentContext::kOther:
        break;
    }

    if (!current_group.line_indices.empty() &&
        (current_group.num_columns != ncols ||
         current_group.policy != line.partition_policy ||
         current_group.context != context ||
         current_group.alignment_policy != alignment_policy)) {
      flush();
    }

    if (current_group.line_indices.empty()) {
      current_group.num_columns = ncols;
      current_group.col_max_width.assign(ncols, 0);
      current_group.policy = line.partition_policy;
      current_group.context = context;
      current_group.alignment_policy = alignment_policy;
    }

    for (size_t c = 0; c < ncols; ++c) {
      current_group.col_max_width.at(c) =
          std::max(current_group.col_max_width.at(c), row.at(c).width);
    }

    current_group.line_indices.push_back(i);
    current_group.table.push_back(std::move(row));
  }
  flush();
}

void align(std::vector<UnwrappedLine<FormatToken>>& lines,
           const FormatStyle& style) {
  process_lines(lines, style);
}

}  // namespace format
