#pragma once

#include <slang/syntax/SyntaxNode.h>

#include <concepts>
#include <cstdint>
#include <iostream>
#include <optional>
#include <string>
#include <vector>

#include "format_style.h"

namespace format {

enum class PartitionPolicy : uint8_t {
  kAlwaysExpand,
  kFitOnLineElseExpand,
  kTabularAlignment,
  kAlreadyFormatted,
  kAssignmentAlignment,
};

template <typename Token>
struct UnwrappedLine {
  std::vector<Token> tokens{};
  std::string raw_text;
  bool is_opaque = false;
  // Byte offset of raw_text in the original source (opaque lines only).
  // Lets the printer map diagnostics inside verbatim regions to output lines.
  std::optional<size_t> source_offset = std::nullopt;

  IndentLevel indentation_spaces = 0;
  // Syntactic nesting survives even when the style prints no indentation.
  size_t nesting_level = 0;
  // Parsing recovered without recognizing a complete supported construct.
  // Layout policies must not erase this provenance.
  bool is_fallback = false;
  // UDP truth table symbols are columns, not expression operators.
  bool is_udp_table_row = false;
  PartitionPolicy partition_policy = PartitionPolicy::kAlwaysExpand;
  // Index of the ':' that terminates a case-item label (set by
  // TreeUnwrapper::parseCaseItem). Survives the label/begin merge because the
  // merge moves the whole label line.
  std::optional<size_t> case_label_colon = std::nullopt;

  auto map(std::invocable<Token&&> auto&& func) && -> UnwrappedLine<
      std::invoke_result_t<decltype(func), Token&&>> {
    using T = std::invoke_result_t<decltype(func), Token&&>;
    std::vector<T> tokens{};
    std::transform(
        std::make_move_iterator(this->tokens.begin()),
        std::make_move_iterator(this->tokens.end()), std::back_inserter(tokens),
        [&func](Token&& token) -> auto {
          return std::forward<decltype(func)>(func)(std::move(token));
        });
    return {
        .tokens = std::move(tokens),
        .raw_text = std::move(this->raw_text),
        .is_opaque = this->is_opaque,
        .source_offset = this->source_offset,
        .indentation_spaces = this->indentation_spaces,
        .nesting_level = this->nesting_level,
        .is_fallback = this->is_fallback,
        .is_udp_table_row = this->is_udp_table_row,
        .partition_policy = this->partition_policy,
        .case_label_colon = this->case_label_colon,
    };
  }

  auto map(std::invocable<const Token&> auto&& func) const
      -> UnwrappedLine<std::invoke_result_t<decltype(func), const Token&>> {
    using T = std::invoke_result_t<decltype(func), const Token&>;
    std::vector<T> tokens{};
    std::transform(this->tokens.begin(), this->tokens.end(),
                   std::back_inserter(tokens),
                   [&func](const Token& token) -> auto {
                     return std::forward<decltype(func)>(func)(token);
                   });
    return {
        .tokens = std::move(tokens),
        .raw_text = this->raw_text,
        .is_opaque = this->is_opaque,
        .source_offset = this->source_offset,
        .indentation_spaces = this->indentation_spaces,
        .nesting_level = this->nesting_level,
        .is_fallback = this->is_fallback,
        .is_udp_table_row = this->is_udp_table_row,
        .partition_policy = this->partition_policy,
        .case_label_colon = this->case_label_colon,
    };
  }
};

auto printUnwrappedLine(const UnwrappedLine<slang::parsing::Token>& line,
                        size_t depth = 0, std::ostream& os = std::cout) -> void;

// Prints debug representation: includes token kinds, indices, and indentation
// metadata — not the formatted source text.
auto printUnwrappedLines(
    const std::vector<UnwrappedLine<slang::parsing::Token>>& lines,
    std::ostream& os = std::cout) -> void;

}  // namespace format
