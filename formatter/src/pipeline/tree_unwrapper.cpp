#include "pipeline/tree_unwrapper.h"

#include <slang/parsing/LexerFacts.h>
#include <slang/parsing/Token.h>
#include <slang/parsing/TokenKind.h>

#include <algorithm>
#include <cstdint>
#include <functional>
#include <gsl/span>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "data/format_warning.h"
#include "data/unwrapped_line.h"
#include "pipeline/compiler_directives.h"

namespace format {

namespace {

using Token = slang::parsing::Token;
using TK = slang::parsing::TokenKind;
using TriviaKind = slang::parsing::TriviaKind;
using Line = UnwrappedLine<Token>;

[[nodiscard]] auto startsWithCompilerDirective(const Line& line) -> bool {
  return !line.tokens.empty() && isCompilerDirective(line.tokens.front());
}

[[nodiscard]] auto isConditionalStartDirective(Token tok) -> bool {
  if (tok.kind != TK::Directive) {
    return false;
  }
  const std::string_view text = tok.rawText();
  return text == "`ifdef" || text == "`ifndef";
}

[[nodiscard]] auto isConditionalAlternativeDirective(Token tok) -> bool {
  if (tok.kind != TK::Directive) {
    return false;
  }
  const std::string_view text = tok.rawText();
  return text == "`else" || text == "`elsif";
}

[[nodiscard]] auto isConditionalEndDirective(Token tok) -> bool {
  return tok.kind == TK::Directive && tok.rawText() == "`endif";
}

[[nodiscard]] auto isConditionalBoundaryDirective(Token tok) -> bool {
  return isConditionalAlternativeDirective(tok) ||
         isConditionalEndDirective(tok);
}

class SVParser {
 public:
  SVParser(gsl::span<const Token> tokens, const FormatStyle& style,
           std::string_view source)
      : tokens_(tokens),
        style_(style),
        source_(source),
        recovery_enabled_(!source.empty()) {}

  auto parse() -> UnwrapResult {
    parseLevel(TK::EndOfFile);
    addLine();
    if (!tokens_.empty() && tokens_.back().kind == TK::EndOfFile) {
      Line eof_line;
      eof_line.tokens.push_back(tokens_.back());
      lines_.push_back(std::move(eof_line));
    }
    return {
        .lines = std::move(lines_),
        .warnings = std::move(warnings_),
    };
  }

 private:
  struct BlockFrame {
    TK close_kind;
    size_t extra_dedent_after_close = 0;

    auto operator==(const BlockFrame&) const -> bool = default;
  };

  enum class ListKind : uint8_t {
    kPortDeclarations,
    kFormalParameters,
    kActualParameters,
    kPortConnections,
  };

  struct ParserState {
    size_t pos = 0;
    Line line;
    size_t indent_level = 0;
    std::vector<BlockFrame> block_stack;
  };

  struct BranchResult {
    ParserState state;
    std::vector<Line> lines;
    std::vector<FormatWarning> warnings;
    size_t preserved_source_end = 0;
  };

  gsl::span<const Token> tokens_;
  std::reference_wrapper<const FormatStyle> style_;
  std::string_view source_;
  size_t pos_ = 0;
  Line line_;
  std::vector<Line> lines_;
  std::vector<FormatWarning> warnings_;
  size_t preserved_source_end_ = 0;
  size_t indent_level_ = 0;
  std::vector<BlockFrame> block_stack_;
  bool stop_at_conditional_boundary_ = false;
  bool recovery_enabled_ = true;

  // ---- token access ----

  [[nodiscard]] auto peek(size_t offset = 0) const -> Token {
    size_t idx = pos_ + offset;
    return (idx < tokens_.size()) ? tokens_[idx] : tokens_.back();
  }

  [[nodiscard]] auto at(TK kind, size_t offset = 0) const -> bool {
    return peek(offset).kind == kind;
  }

  auto consume() -> Token {
    return (pos_ < tokens_.size()) ? tokens_[pos_++] : tokens_.back();
  }

  auto consumeInto(Line& line) -> void { line.tokens.push_back(consume()); }

  // ---- line management ----

  auto addLine(size_t continuationIndent = 0) -> void {
    if (line_.tokens.empty()) {
      return;
    }
    line_.nesting_level = indent_level_;
    size_t indentation_levels = indent_level_;
    if (style_.get().module_body_indentation == ModuleBodyIndentation::kNone) {
      for (const auto& frame : block_stack_) {
        if (frame.close_kind == TK::EndModuleKeyword &&
            indentation_levels > 0) {
          --indentation_levels;
        }
      }
    }
    line_.indentation_spaces =
        startsWithCompilerDirective(line_)
            ? 0
            : indentation_levels * style_.get().indentation_spaces +
                  continuationIndent;
    lines_.push_back(std::move(line_));
    line_ = Line{};
  }

  // ---- helpers ----

  auto consumeBalancedInto(TK open, TK close, Line& line) -> void {
    if (!at(open)) {
      return;
    }
    consumeInto(line);
    int depth = 1;
    while (pos_ < tokens_.size() && !at(TK::EndOfFile) && depth > 0) {
      if (at(open)) {
        ++depth;
      } else if (at(close)) {
        --depth;
      }
      consumeInto(line);
    }
  }

  auto consumeUntilSemi() -> void {
    while (pos_ < tokens_.size() && !at(TK::Semicolon) && !at(TK::EndOfFile)) {
      if (stop_at_conditional_boundary_ &&
          isConditionalBoundaryDirective(peek())) {
        break;
      }
      if (isCompilerDirective(peek())) {
        addLine();
        if (isConditionalStartDirective(peek()) &&
            (stop_at_conditional_boundary_ || shouldParseConditionalRegion())) {
          parseConditionalRegion();
        } else {
          parseDirectiveLine();
        }
        continue;
      }
      consumeInto(line_);
    }
    if (at(TK::Semicolon)) {
      consumeInto(line_);
    }
    addLine();
  }

  // Look-ahead scan of one typedef statement. std::nullopt means the
  // statement boundary is not a plain depth-0 semicolon (missing close,
  // compiler directive, conditional boundary) and the caller must fall back
  // to consumeUntilSemi().
  struct TypedefScan {
    size_t end = 0;        // offset of the terminating ';'
    size_t body_open = 0;  // offset of the depth-0 '{'
    bool has_brace = false;
    bool is_struct_union = false;
  };

  [[nodiscard]] auto scanTypedef() const -> std::optional<TypedefScan> {
    TypedefScan scan;
    size_t paren = 0;
    size_t bracket = 0;
    size_t brace = 0;
    bool seen_struct_union = false;
    for (size_t i = 0;; ++i) {
      const Token tok = peek(i);
      if (tok.kind == TK::EndOfFile || isCompilerDirective(tok) ||
          isConditionalBoundaryDirective(tok)) {
        return std::nullopt;
      }
      switch (tok.kind) {
        case TK::StructKeyword:
        case TK::UnionKeyword:
          seen_struct_union = true;
          break;
        case TK::Semicolon:
          if (paren == 0 && bracket == 0 && brace == 0) {
            scan.end = i;
            return scan;
          }
          break;
        case TK::OpenParenthesis:
          ++paren;
          break;
        case TK::CloseParenthesis:
          if (paren == 0) {
            return std::nullopt;
          }
          --paren;
          break;
        case TK::OpenBracket:
          ++bracket;
          break;
        case TK::CloseBracket:
          if (bracket == 0) {
            return std::nullopt;
          }
          --bracket;
          break;
        case TK::OpenBrace:
          if (brace == 0 && paren == 0 && bracket == 0 && !scan.has_brace) {
            scan.has_brace = true;
            scan.body_open = i;
            scan.is_struct_union = seen_struct_union;
          }
          ++brace;
          break;
        case TK::ApostropheOpenBrace:
          ++brace;
          break;
        case TK::CloseBrace:
          if (brace == 0) {
            return std::nullopt;
          }
          --brace;
          break;
        default:
          break;
      }
    }
  }

  // Layout per the lowRISC style guide:
  //   - simple typedef: one line;
  //   - struct/union and enum: always split — header, body, close;
  //     every struct member and every enum entry goes on its own line
  //     (the tabular aligner then lines up '=' in valued enums).
  auto parseTypedef() -> void {
    const std::optional<TypedefScan> scan = scanTypedef();
    if (!scan) {
      consumeUntilSemi();
      return;
    }
    const bool split = scan->has_brace;
    if (!split) {
      for (size_t i = 0; i <= scan->end; ++i) {
        consumeInto(line_);
      }
      addLine();
      return;
    }

    // Header: typedef ... {
    for (size_t i = 0; i <= scan->body_open; ++i) {
      consumeInto(line_);
    }
    addLine();
    ++indent_level_;

    size_t paren = 0;
    size_t bracket = 0;
    size_t brace = 0;
    if (scan->is_struct_union) {
      // One member declaration per line, terminated by a depth-0 ';'.
      while (!at(TK::EndOfFile)) {
        if (at(TK::CloseBrace) && brace == 0) {
          break;
        }
        if (at(TK::OpenParenthesis)) {
          ++paren;
        } else if (at(TK::CloseParenthesis)) {
          --paren;
        } else if (at(TK::OpenBracket)) {
          ++bracket;
        } else if (at(TK::CloseBracket)) {
          --bracket;
        } else if (at(TK::OpenBrace) || at(TK::ApostropheOpenBrace)) {
          ++brace;
        } else if (at(TK::CloseBrace)) {
          --brace;
        } else if (at(TK::Semicolon) && paren == 0 && bracket == 0 &&
                   brace == 0) {
          consumeInto(line_);
          addLine();
          continue;
        }
        consumeInto(line_);
      }
    } else {
      // One enum entry per line, terminated by a depth-0 ','.
      while (!at(TK::EndOfFile)) {
        if (at(TK::CloseBrace) && brace == 0) {
          break;
        }
        if (at(TK::OpenParenthesis)) {
          ++paren;
        } else if (at(TK::CloseParenthesis)) {
          --paren;
        } else if (at(TK::OpenBracket)) {
          ++bracket;
        } else if (at(TK::CloseBracket)) {
          --bracket;
        } else if (at(TK::OpenBrace) || at(TK::ApostropheOpenBrace)) {
          ++brace;
        } else if (at(TK::CloseBrace)) {
          --brace;
        } else if (at(TK::Comma) && paren == 0 && bracket == 0 && brace == 0) {
          consumeInto(line_);
          addLine();
          continue;
        }
        consumeInto(line_);
      }
    }
    addLine();
    --indent_level_;

    // Close: } name;
    while (!at(TK::EndOfFile)) {
      consumeInto(line_);
      if (line_.tokens.back().kind == TK::Semicolon) {
        break;
      }
    }
    addLine();
  }

  auto warnUnsupported(Token tok, std::string_view construct) -> void {
    warnings_.push_back({
        .location = tok.location(),
        .code = "unsupported-construct",
        .message = "unsupported SystemVerilog construct '" +
                   std::string(construct) +
                   (recovery_enabled_ ? "'; original text preserved"
                                      : "'; original source unavailable"),
        .construct = std::string(construct),
    });
  }

  [[nodiscard]] static auto unsupportedConstructName(Token tok)
      -> std::string_view {
    if (!tok.rawText().empty()) {
      return tok.rawText();
    }
    return "unknown";
  }

  enum class BlockLayout : std::uint8_t {
    Structural,
    Named,
    Simple,
    BeginEnd,
    Fork,
    Case,
    Opaque,
  };

  struct BlockSpec {
    TK close_kind;
    BlockLayout layout;
  };

  // Every keyword-delimited block enters the parser through this table. A
  // block may have a known boundary even when its contents are not supported.
  [[nodiscard]] static auto blockSpec(TK kind) -> std::optional<BlockSpec> {
    switch (kind) {
      case TK::ModuleKeyword:
      case TK::MacromoduleKeyword:
        return BlockSpec{.close_kind = TK::EndModuleKeyword,
                         .layout = BlockLayout::Structural};
      case TK::InterfaceKeyword:
        return BlockSpec{.close_kind = TK::EndInterfaceKeyword,
                         .layout = BlockLayout::Structural};
      case TK::PackageKeyword:
        return BlockSpec{.close_kind = TK::EndPackageKeyword,
                         .layout = BlockLayout::Structural};
      case TK::ProgramKeyword:
        return BlockSpec{.close_kind = TK::EndProgramKeyword,
                         .layout = BlockLayout::Structural};
      case TK::ClassKeyword:
        return BlockSpec{.close_kind = TK::EndClassKeyword,
                         .layout = BlockLayout::Named};
      case TK::FunctionKeyword:
        return BlockSpec{.close_kind = TK::EndFunctionKeyword,
                         .layout = BlockLayout::Named};
      case TK::TaskKeyword:
        return BlockSpec{.close_kind = TK::EndTaskKeyword,
                         .layout = BlockLayout::Named};
      case TK::GenerateKeyword:
        return BlockSpec{.close_kind = TK::EndGenerateKeyword,
                         .layout = BlockLayout::Simple};
      case TK::BeginKeyword:
        return BlockSpec{.close_kind = TK::EndKeyword,
                         .layout = BlockLayout::BeginEnd};
      case TK::ForkKeyword:
        return BlockSpec{.close_kind = TK::JoinKeyword,
                         .layout = BlockLayout::Fork};
      case TK::CaseKeyword:
      case TK::CaseXKeyword:
      case TK::CaseZKeyword:
        return BlockSpec{.close_kind = TK::EndCaseKeyword,
                         .layout = BlockLayout::Case};
      case TK::CoverGroupKeyword:
        return BlockSpec{.close_kind = TK::EndGroupKeyword,
                         .layout = BlockLayout::Opaque};
      case TK::PropertyKeyword:
        return BlockSpec{.close_kind = TK::EndPropertyKeyword,
                         .layout = BlockLayout::Opaque};
      case TK::SequenceKeyword:
        return BlockSpec{.close_kind = TK::EndSequenceKeyword,
                         .layout = BlockLayout::Opaque};
      case TK::ClockingKeyword:
        return BlockSpec{.close_kind = TK::EndClockingKeyword,
                         .layout = BlockLayout::Opaque};
      case TK::CheckerKeyword:
        return BlockSpec{.close_kind = TK::EndCheckerKeyword,
                         .layout = BlockLayout::Opaque};
      case TK::SpecifyKeyword:
        return BlockSpec{.close_kind = TK::EndSpecifyKeyword,
                         .layout = BlockLayout::Opaque};
      case TK::PrimitiveKeyword:
        return BlockSpec{.close_kind = TK::EndPrimitiveKeyword,
                         .layout = BlockLayout::Opaque};
      case TK::ConfigKeyword:
        return BlockSpec{.close_kind = TK::EndConfigKeyword,
                         .layout = BlockLayout::Opaque};
      case TK::TableKeyword:
        return BlockSpec{.close_kind = TK::EndTableKeyword,
                         .layout = BlockLayout::Opaque};
      default:
        return std::nullopt;
    }
  }

  [[nodiscard]] static auto matchesBlockClose(TK expected, TK actual) -> bool {
    return actual == expected ||
           (expected == TK::JoinKeyword &&
            (actual == TK::JoinAnyKeyword || actual == TK::JoinNoneKeyword));
  }

  [[nodiscard]] static auto nestedClose(TK kind) -> std::optional<TK> {
    switch (kind) {
      case TK::OpenParenthesis:
        return TK::CloseParenthesis;
      case TK::OpenBracket:
        return TK::CloseBracket;
      case TK::OpenBrace:
      case TK::ApostropheOpenBrace:
        return TK::CloseBrace;
      case TK::BeginKeyword:
        return TK::EndKeyword;
      case TK::CaseKeyword:
      case TK::CaseXKeyword:
      case TK::CaseZKeyword:
        return TK::EndCaseKeyword;
      default:
        return std::nullopt;
    }
  }

  [[nodiscard]] auto sourceLineStart(size_t index) const -> size_t {
    const size_t offset =
        std::min(tokens_[index].location().offset(), source_.size());
    if (offset == 0) {
      return 0;
    }
    const size_t newline = source_.find_last_of("\r\n", offset - 1);
    return newline == std::string_view::npos ? 0 : newline + 1;
  }

  [[nodiscard]] auto cleanLineStart(size_t index, size_t after) const -> bool {
    if (index >= tokens_.size() || tokens_[index].kind == TK::EndOfFile) {
      return false;
    }
    const size_t start = sourceLineStart(index);
    const size_t offset =
        std::min(tokens_[index].location().offset(), source_.size());
    if (start <= tokens_[after].location().offset()) {
      return false;
    }
    const auto leading = source_.substr(start, offset - start);
    return std::ranges::all_of(leading,
                               [](char ch) { return ch == ' ' || ch == '\t'; });
  }

  [[nodiscard]] auto isKnownStart(size_t index) const -> bool {
    const TK kind = tokens_[index].kind;
    if (block_stack_.empty()) {
      return kind == TK::ModuleKeyword || kind == TK::MacromoduleKeyword ||
             kind == TK::InterfaceKeyword || kind == TK::PackageKeyword ||
             kind == TK::ProgramKeyword || kind == TK::ImportKeyword ||
             kind == TK::ExportKeyword || kind == TK::StaticKeyword ||
             kind == TK::Directive;
    }
    switch (kind) {
      case TK::InputKeyword:
      case TK::OutputKeyword:
      case TK::InOutKeyword:
      case TK::RefKeyword:
      case TK::WireKeyword:
      case TK::RegKeyword:
      case TK::LogicKeyword:
      case TK::BitKeyword:
      case TK::IntKeyword:
      case TK::IntegerKeyword:
      case TK::GenVarKeyword:
      case TK::ParameterKeyword:
      case TK::LocalParamKeyword:
      case TK::TypedefKeyword:
      case TK::AssignKeyword:
      case TK::ImportKeyword:
      case TK::ExportKeyword:
      case TK::StaticKeyword:
      case TK::InterfaceKeyword:
      case TK::AlwaysKeyword:
      case TK::AlwaysCombKeyword:
      case TK::AlwaysFFKeyword:
      case TK::AlwaysLatchKeyword:
      case TK::InitialKeyword:
      case TK::FinalKeyword:
      case TK::BeginKeyword:
      case TK::IfKeyword:
      case TK::CaseKeyword:
      case TK::CaseXKeyword:
      case TK::CaseZKeyword:
      case TK::ForKeyword:
      case TK::ForeachKeyword:
      case TK::WhileKeyword:
      case TK::RepeatKeyword:
      case TK::ForeverKeyword:
      case TK::FunctionKeyword:
      case TK::TaskKeyword:
      case TK::ClassKeyword:
      case TK::GenerateKeyword:
      case TK::Directive:
        return true;
      default:
        return kind == TK::Identifier;
    }
  }

  // An identifier or literal can complete an expression; an operator needs
  // another operand even if that operand starts on the next source line.
  [[nodiscard]] static auto canEndExpression(TK kind) -> bool {
    switch (kind) {
      case TK::Identifier:
      case TK::SystemIdentifier:
      case TK::IntegerLiteral:
      case TK::RealLiteral:
      case TK::TimeLiteral:
      case TK::StringLiteral:
      case TK::UnbasedUnsizedLiteral:
      case TK::CloseParenthesis:
      case TK::CloseBracket:
      case TK::CloseBrace:
        return true;
      default:
        return false;
    }
  }

  // Skip an unsupported block using the same delimiter table as the normal
  // parser. Inner blocks cannot terminate the outer unsupported block.
  [[nodiscard]] auto findPairedEnd(size_t start, TK close) const
      -> std::optional<size_t> {
    std::vector<TK> expected{close};
    for (size_t i = start + 1;
         i < tokens_.size() && tokens_[i].kind != TK::EndOfFile; ++i) {
      if (stop_at_conditional_boundary_ &&
          isConditionalBoundaryDirective(tokens_[i])) {
        return std::nullopt;
      }
      if (auto nested = blockSpec(tokens_[i].kind)) {
        expected.push_back(nested->close_kind);
      } else if (matchesBlockClose(expected.back(), tokens_[i].kind)) {
        expected.pop_back();
        if (expected.empty()) {
          size_t after = i + 1;
          if (after + 1 < tokens_.size() && tokens_[after].kind == TK::Colon &&
              tokens_[after + 1].kind == TK::Identifier) {
            after += 2;
          }
          return after;
        }
      }
    }
    return std::nullopt;
  }

  // A construct with no known delimiter can only be skipped up to the
  // enclosing block's closing token (or a conditional branch boundary).
  [[nodiscard]] auto findOuterBoundary(size_t start) const -> size_t {
    std::vector<TK> nested;
    for (size_t i = start + 1;
         i < tokens_.size() && tokens_[i].kind != TK::EndOfFile; ++i) {
      const TK kind = tokens_[i].kind;
      if (stop_at_conditional_boundary_ &&
          isConditionalBoundaryDirective(tokens_[i]) &&
          cleanLineStart(i, start)) {
        return i;
      }
      if (auto block = blockSpec(kind)) {
        nested.push_back(block->close_kind);
        continue;
      }
      if (!nested.empty() && matchesBlockClose(nested.back(), kind)) {
        nested.pop_back();
        continue;
      }
      if (nested.empty() && !block_stack_.empty() &&
          matchesBlockClose(block_stack_.back().close_kind, kind) &&
          cleanLineStart(i, start)) {
        return i;
      }
    }
    return tokens_.size() - 1;
  }

  auto appendOpaqueRange(size_t begin, size_t end) -> void {
    begin = std::max(std::min(begin, source_.size()), preserved_source_end_);
    end = std::min(end, source_.size());
    if (end <= begin) {
      return;
    }
    lines_.push_back(
        Line{.tokens = {},
             .raw_text = std::string(source_.substr(begin, end - begin)),
             .is_opaque = true,
             .source_offset = begin,
             .case_label_colon = std::nullopt});
    preserved_source_end_ = end;
  }

  // Include trivia after the previous formatted token. When resuming on a
  // clean source line, leave that line's indentation to the printer.
  auto emitOpaque(size_t begin, size_t resume) -> void {
    addLine();
    const size_t raw_begin =
        begin == 0 ? 0
                   : std::min(tokens_[begin - 1].location().offset() +
                                  tokens_[begin - 1].rawText().size(),
                              source_.size());
    const size_t raw_end =
        resume == tokens_.size() - 1 ? source_.size()
        : cleanLineStart(resume, begin)
            ? sourceLineStart(resume)
            : std::min(tokens_[resume].location().offset(), source_.size());
    appendOpaqueRange(raw_begin, raw_end);
    pos_ = resume;
  }

  // Identifier-led declarations and assignments end at a semicolon. A line
  // break after an operator still belongs to the same expression; a new
  // statement after a complete expression may require recovery.
  auto parseIdentifierStatement() -> void {
    const size_t start = pos_;
    std::vector<TK> nesting;
    for (size_t i = start + 1;
         i < tokens_.size() && tokens_[i].kind != TK::EndOfFile; ++i) {
      const TK kind = tokens_[i].kind;
      if (nesting.empty()) {
        if (kind == TK::Directive &&
            sourceLineStart(i) == sourceLineStart(start)) {
          consumeUntilSemi();
          return;
        }
        if (kind == TK::Semicolon) {
          consumeUntilSemi();
          return;
        }
        if (cleanLineStart(i, start) &&
            ((!block_stack_.empty() &&
              matchesBlockClose(block_stack_.back().close_kind, kind)) ||
             (stop_at_conditional_boundary_ &&
              isConditionalBoundaryDirective(tokens_[i])) ||
             (isKnownStart(i) &&
              (kind == TK::Directive || blockSpec(kind).has_value() ||
               canEndExpression(tokens_[i - 1].kind))))) {
          warnUnsupported(peek(), unsupportedConstructName(peek()));
          emitOpaque(start, findOuterBoundary(start));
          return;
        }
      }
      if (auto close = nestedClose(kind)) {
        nesting.push_back(*close);
      } else if (!nesting.empty() && kind == nesting.back()) {
        nesting.pop_back();
      }
    }
    warnUnsupported(peek(), unsupportedConstructName(peek()));
    emitOpaque(start, findOuterBoundary(start));
  }

  auto parseOpaqueBlock(TK close) -> void {
    const size_t start = pos_;
    warnUnsupported(peek(), unsupportedConstructName(peek()));
    if (!recovery_enabled_) {
      consumeUntilSemi();
      return;
    }
    const auto after = findPairedEnd(start, close);
    const size_t resume = after ? *after : findOuterBoundary(start);
    emitOpaque(start, resume);
  }

  auto parseUnsupportedConstruct() -> void {
    const size_t start = pos_;
    warnUnsupported(peek(), unsupportedConstructName(peek()));
    if (!recovery_enabled_) {
      const size_t first_line = lines_.size();
      consumeUntilSemi();
      for (size_t i = first_line; i < lines_.size(); ++i) {
        lines_.at(i).is_fallback = true;
      }
      return;
    }
    emitOpaque(start, findOuterBoundary(start));
  }

  struct DistributionConstraint {
    size_t inner_close = 0;
    size_t semicolon = 0;
    size_t outer_close = 0;
    std::vector<size_t> item_commas;
  };

  [[nodiscard]] auto scanDistributionConstraint() const
      -> std::optional<DistributionConstraint> {
    size_t i = pos_;
    constexpr size_t kMinimumRemainingTokens = 5;
    if (i + kMinimumRemainingTokens >= tokens_.size() ||
        tokens_[i].kind != TK::ConstraintKeyword ||
        tokens_[i + 1].kind != TK::Identifier ||
        tokens_[i + 2].kind != TK::OpenBrace) {
      return std::nullopt;
    }
    i += 3;
    const size_t expression_start = i;
    for (; i < tokens_.size() && tokens_[i].kind != TK::DistKeyword; ++i) {
      if (tokens_[i].kind == TK::EndOfFile ||
          tokens_[i].kind == TK::Directive ||
          tokens_[i].kind == TK::OpenBrace ||
          tokens_[i].kind == TK::CloseBrace ||
          tokens_[i].kind == TK::Semicolon) {
        return std::nullopt;
      }
    }
    if (i == expression_start || i + 1 >= tokens_.size() ||
        tokens_[i + 1].kind != TK::OpenBrace) {
      return std::nullopt;
    }
    i += 2;
    DistributionConstraint scan;
    size_t item_start = i;
    std::vector<TK> closes;
    bool has_weight = false;
    for (; i < tokens_.size(); ++i) {
      const TK kind = tokens_[i].kind;
      if (kind == TK::Directive || kind == TK::EndOfFile ||
          kind == TK::Unknown) {
        return std::nullopt;
      }
      if (kind == TK::OpenBracket || kind == TK::OpenParenthesis ||
          kind == TK::OpenBrace) {
        closes.push_back(kind == TK::OpenBracket ? TK::CloseBracket
                                                 : (kind == TK::OpenParenthesis
                                                        ? TK::CloseParenthesis
                                                        : TK::CloseBrace));
      } else if (kind == TK::CloseBrace && closes.empty()) {
        if (i == item_start || !has_weight) {
          return std::nullopt;
        }
        scan.inner_close = i;
        break;
      } else if (kind == TK::CloseBracket || kind == TK::CloseParenthesis ||
                 kind == TK::CloseBrace) {
        if (closes.empty() || closes.back() != kind) {
          return std::nullopt;
        }
        closes.pop_back();
      } else if (closes.empty() &&
                 (kind == TK::ColonEquals || kind == TK::ColonSlash)) {
        has_weight = true;
      } else if (closes.empty() && kind == TK::Comma) {
        if (i == item_start || !has_weight) {
          return std::nullopt;
        }
        scan.item_commas.push_back(i);
        item_start = i + 1;
        has_weight = false;
      }
    }
    if (i + 2 >= tokens_.size() || tokens_[i + 1].kind != TK::Semicolon ||
        tokens_[i + 2].kind != TK::CloseBrace) {
      return std::nullopt;
    }
    scan.semicolon = i + 1;
    scan.outer_close = i + 2;
    return scan;
  }

  auto parseDistributionConstraint(const DistributionConstraint& scan) -> void {
    while (!at(TK::OpenBrace)) {
      consumeInto(line_);
    }
    consumeInto(line_);
    addLine();
    ++indent_level_;
    while (!at(TK::OpenBrace)) {
      consumeInto(line_);
    }
    consumeInto(line_);
    addLine();
    ++indent_level_;
    for (const size_t comma : scan.item_commas) {
      while (pos_ <= comma) {
        consumeInto(line_);
      }
      addLine();
    }
    while (pos_ < scan.inner_close) {
      consumeInto(line_);
    }
    addLine();
    --indent_level_;
    consumeInto(line_);
    consumeInto(line_);
    addLine();
    --indent_level_;
    consumeInto(line_);
    addLine();
  }

  struct SimpleCoverpoint {
    size_t header_end = 0;
    std::optional<size_t> body_close;
    std::vector<size_t> bin_semicolons;
  };

  struct SimpleCovergroup {
    size_t header_end = 0;
    size_t endgroup = 0;
    std::vector<SimpleCoverpoint> points;
  };

  [[nodiscard]] auto scanSimpleCovergroup() const
      -> std::optional<SimpleCovergroup> {
    size_t i = pos_;
    constexpr size_t kMinimumRemainingTokens = 3;
    if (i + kMinimumRemainingTokens >= tokens_.size() ||
        tokens_[i].kind != TK::CoverGroupKeyword ||
        tokens_[i + 1].kind != TK::Identifier ||
        tokens_[i + 2].kind != TK::Semicolon) {
      return std::nullopt;
    }
    SimpleCovergroup scan;
    scan.header_end = i + 2;
    i += 3;
    while (i < tokens_.size() && tokens_[i].kind != TK::EndGroupKeyword) {
      if (i + 2 < tokens_.size() && tokens_[i].kind == TK::Identifier &&
          tokens_[i + 1].kind == TK::Colon) {
        i += 2;
      }
      if (i >= tokens_.size() || tokens_[i].kind != TK::CoverPointKeyword) {
        return std::nullopt;
      }
      ++i;
      SimpleCoverpoint point;
      size_t parentheses = 0;
      for (; i < tokens_.size(); ++i) {
        const TK kind = tokens_[i].kind;
        if (kind == TK::OpenParenthesis) {
          ++parentheses;
        } else if (kind == TK::CloseParenthesis) {
          if (parentheses == 0) {
            return std::nullopt;
          }
          --parentheses;
        } else if (parentheses == 0 &&
                   (kind == TK::OpenBrace || kind == TK::Semicolon)) {
          point.header_end = i++;
          break;
        } else if (kind == TK::Directive || kind == TK::EndOfFile ||
                   kind == TK::Unknown || kind == TK::EndGroupKeyword) {
          return std::nullopt;
        }
      }
      if (parentheses != 0 || point.header_end == 0) {
        return std::nullopt;
      }
      if (tokens_[point.header_end].kind == TK::OpenBrace) {
        while (i < tokens_.size() && tokens_[i].kind != TK::CloseBrace) {
          const TK first = tokens_[i].kind;
          if (first != TK::BinsKeyword && first != TK::IgnoreBinsKeyword &&
              first != TK::IllegalBinsKeyword) {
            return std::nullopt;
          }
          std::vector<TK> closes;
          bool found_semi = false;
          for (; i < tokens_.size(); ++i) {
            const TK kind = tokens_[i].kind;
            if (kind == TK::Directive || kind == TK::EndOfFile ||
                kind == TK::Unknown) {
              return std::nullopt;
            }
            if (kind == TK::OpenBrace || kind == TK::OpenBracket ||
                kind == TK::OpenParenthesis) {
              closes.push_back(kind == TK::OpenBrace
                                   ? TK::CloseBrace
                                   : (kind == TK::OpenBracket
                                          ? TK::CloseBracket
                                          : TK::CloseParenthesis));
            } else if (kind == TK::CloseBrace || kind == TK::CloseBracket ||
                       kind == TK::CloseParenthesis) {
              if (closes.empty() || closes.back() != kind) {
                return std::nullopt;
              }
              closes.pop_back();
            } else if (kind == TK::Semicolon && closes.empty()) {
              point.bin_semicolons.push_back(i++);
              found_semi = true;
              break;
            }
          }
          if (!found_semi) {
            return std::nullopt;
          }
        }
        if (i >= tokens_.size() || tokens_[i].kind != TK::CloseBrace) {
          return std::nullopt;
        }
        point.body_close = i++;
      }
      scan.points.push_back(std::move(point));
    }
    if (scan.points.empty() || i >= tokens_.size() ||
        tokens_[i].kind != TK::EndGroupKeyword) {
      return std::nullopt;
    }
    scan.endgroup = i;
    return scan;
  }

  auto parseSimpleCovergroup(const SimpleCovergroup& scan) -> void {
    while (pos_ <= scan.header_end) {
      consumeInto(line_);
    }
    addLine();
    ++indent_level_;
    for (const auto& point : scan.points) {
      while (pos_ <= point.header_end) {
        consumeInto(line_);
      }
      addLine();
      if (point.body_close) {
        ++indent_level_;
        for (const size_t semicolon : point.bin_semicolons) {
          while (pos_ <= semicolon) {
            consumeInto(line_);
          }
          addLine();
        }
        --indent_level_;
        consumeInto(line_);
        addLine();
      }
    }
    --indent_level_;
    consumeInto(line_);
    if (at(TK::Colon) && at(TK::Identifier, 1)) {
      consumeInto(line_);
      consumeInto(line_);
    }
    addLine();
  }

  auto warnIncompatibleConditional(Token tok) -> void {
    warnings_.push_back({
        .location = tok.location(),
        .code = "incompatible-conditional-branches",
        .message = "conditional compilation branches leave incompatible parser "
                   "states; continuing with the first branch structure",
        .construct = "incompatible conditional compilation branches",
    });
  }

  // The next token starts on a new source line if its leading trivia has a
  // newline.
  [[nodiscard]] static auto hasLeadingNewline(Token tok) -> bool {
    for (auto trivia : tok.trivia()) {
      if (trivia.kind == TriviaKind::EndOfLine ||
          trivia.kind == TriviaKind::LineComment) {
        return true;
      }
    }
    return false;
  }

  [[nodiscard]] static auto hasLeadingComment(Token tok) -> bool {
    for (auto trivia : tok.trivia()) {
      if (trivia.kind == TriviaKind::LineComment ||
          trivia.kind == TriviaKind::BlockComment) {
        return true;
      }
    }
    return false;
  }

  // Optional `: label` after end/endmodule/endfunction/etc.
  auto consumeLabel() -> void {
    if (at(TK::Colon)) {
      consumeInto(line_);
      if (!at(TK::EndOfFile)) {
        consumeInto(line_);
      }
    }
  }

  [[nodiscard]] auto skipBalancedLookahead(size_t& offset, TK open,
                                           TK close) const -> bool {
    if (!at(open, offset)) {
      return false;
    }

    int depth = 0;
    while (pos_ + offset < tokens_.size() && !at(TK::EndOfFile, offset)) {
      if (at(open, offset)) {
        ++depth;
      } else if (at(close, offset)) {
        --depth;
        ++offset;
        if (depth == 0) {
          return true;
        }
        continue;
      }
      ++offset;
    }
    return false;
  }

  [[nodiscard]] auto afterDirectiveLine(size_t index) const -> size_t {
    ++index;
    while (index < tokens_.size() && tokens_[index].kind != TK::EndOfFile) {
      if (hasLeadingNewline(tokens_[index])) {
        break;
      }
      ++index;
    }
    return index;
  }

  [[nodiscard]] auto looksLikeInstantiation() const -> bool {
    if (!at(TK::Identifier)) {
      return false;
    }

    size_t offset = 1;
    if (at(TK::Hash, offset)) {
      ++offset;
      if (!skipBalancedLookahead(offset, TK::OpenParenthesis,
                                 TK::CloseParenthesis)) {
        return false;
      }
    }

    return at(TK::Identifier, offset) && at(TK::OpenParenthesis, offset + 1);
  }

  [[nodiscard]] auto looksLikePropertyAssertion(size_t offset = 0) const
      -> bool {
    return at(TK::AssertKeyword, offset) && at(TK::PropertyKeyword, offset + 1);
  }

  [[nodiscard]] auto looksLikeSupportedLabeledStatement() const -> bool {
    if (!at(TK::Identifier) || !at(TK::Colon, 1)) {
      return false;
    }

    if (looksLikePropertyAssertion(2)) {
      return true;
    }

    switch (peek(2).kind) {
      case TK::BeginKeyword:
      case TK::IfKeyword:
      case TK::CaseKeyword:
      case TK::CaseXKeyword:
      case TK::CaseZKeyword:
      case TK::ForKeyword:
      case TK::ForeachKeyword:
      case TK::WhileKeyword:
      case TK::RepeatKeyword:
      case TK::ForeverKeyword:
        return true;
      default:
        return false;
    }
  }

  [[nodiscard]] auto snapshotState() const -> ParserState {
    return {
        .pos = pos_,
        .line = line_,
        .indent_level = indent_level_,
        .block_stack = block_stack_,
    };
  }

  auto restoreState(const ParserState& state) -> void {
    pos_ = state.pos;
    line_ = state.line;
    indent_level_ = state.indent_level;
    block_stack_ = state.block_stack;
  }

  [[nodiscard]] auto structuralStateCompatible(const ParserState& lhs,
                                               const ParserState& rhs) const
      -> bool {
    return lhs.indent_level == rhs.indent_level &&
           lhs.block_stack == rhs.block_stack;
  }

  [[nodiscard]] auto joinStates(const std::vector<ParserState>& states) const
      -> std::optional<ParserState> {
    if (states.empty()) {
      return std::nullopt;
    }

    ParserState joined = states.front();
    joined.pos = pos_;
    joined.line = Line{};
    for (const auto& state : states) {
      if (!structuralStateCompatible(joined, state)) {
        return std::nullopt;
      }
    }
    return joined;
  }

  [[nodiscard]] auto parseBranch(const ParserState& state) const
      -> BranchResult {
    SVParser branch(tokens_, style_.get(), source_);
    branch.preserved_source_end_ = preserved_source_end_;
    branch.restoreState(state);
    branch.lines_.clear();
    branch.warnings_.clear();
    branch.stop_at_conditional_boundary_ = true;
    branch.parseLevel(TK::EndOfFile);
    return {
        .state = branch.snapshotState(),
        .lines = std::move(branch.lines_),
        .warnings = std::move(branch.warnings_),
        .preserved_source_end = branch.preserved_source_end_,
    };
  }

  [[nodiscard]] auto shouldParseConditionalRegion() const -> bool {
    if (!isConditionalStartDirective(peek())) {
      return false;
    }

    ParserState branch_entry = snapshotState();
    branch_entry.pos = afterDirectiveLine(pos_);
    branch_entry.line = Line{};

    std::vector<ParserState> branch_states;
    bool saw_alternative = false;
    bool saw_structural_change = false;

    while (branch_entry.pos < tokens_.size()) {
      ParserState branch_start = branch_entry;
      branch_start.line = Line{};

      BranchResult branch = parseBranch(branch_start);
      if (branch.state.pos >= tokens_.size() ||
          tokens_[branch.state.pos].kind == TK::EndOfFile) {
        return false;
      }

      if (!isConditionalBoundaryDirective(tokens_[branch.state.pos])) {
        return false;
      }

      saw_structural_change =
          saw_structural_change ||
          !structuralStateCompatible(branch_entry, branch.state);
      branch_states.push_back(branch.state);

      if (isConditionalAlternativeDirective(tokens_[branch.state.pos])) {
        saw_alternative = true;
        branch_entry.pos = afterDirectiveLine(branch.state.pos);
        branch_entry.line = Line{};
        continue;
      }

      if (isConditionalEndDirective(tokens_[branch.state.pos])) {
        if (!saw_alternative) {
          ParserState empty_branch = branch_entry;
          empty_branch.pos = branch.state.pos;
          empty_branch.line = Line{};
          branch_states.push_back(empty_branch);
        }
        return saw_structural_change && joinStates(branch_states).has_value();
      }

      return false;
    }

    return false;
  }

  auto appendBranchResult(BranchResult& branch) -> void {
    lines_.insert(lines_.end(), std::make_move_iterator(branch.lines.begin()),
                  std::make_move_iterator(branch.lines.end()));
    warnings_.insert(warnings_.end(),
                     std::make_move_iterator(branch.warnings.begin()),
                     std::make_move_iterator(branch.warnings.end()));
    preserved_source_end_ = branch.preserved_source_end;
  }

  [[nodiscard]] auto matchingOpenFrame(TK kind) const -> bool {
    return !block_stack_.empty() &&
           matchesBlockClose(block_stack_.back().close_kind, kind);
  }

  auto parseOpenFrameClose() -> void {
    if (block_stack_.empty()) {
      parseUnsupportedConstruct();
      return;
    }

    const BlockFrame frame = block_stack_.back();
    block_stack_.pop_back();
    if (indent_level_ > 0) {
      --indent_level_;
    }
    consumeInto(line_);
    consumeLabel();
    addLine();
    indent_level_ = (indent_level_ >= frame.extra_dedent_after_close)
                        ? indent_level_ - frame.extra_dedent_after_close
                        : 0;
  }

  auto pushOpenFrame(TK closeKind) -> void {
    block_stack_.push_back(BlockFrame{.close_kind = closeKind});
  }

  auto parseDelimitedBody(TK closeKind) -> void {
    pushOpenFrame(closeKind);
    ++indent_level_;
    parseLevel(closeKind);
    if (matchesBlockClose(closeKind, peek().kind)) {
      parseOpenFrameClose();
    }
  }

  auto parseIndentedStatement() -> void {
    if (at(TK::BeginKeyword) && !lines_.empty()) {
      line_ = std::move(lines_.back());
      lines_.pop_back();
      parseStatement();
      return;
    }
    const size_t stack_size_before = block_stack_.size();
    ++indent_level_;
    parseStatement();
    if (block_stack_.size() == stack_size_before) {
      --indent_level_;
    } else if (!block_stack_.empty()) {
      ++block_stack_.back().extra_dedent_after_close;
    }
  }

  // ---- grammar ----

  // NOLINTBEGIN(misc-no-recursion)

  auto parseLevel(TK stopKind) -> void {
    while (pos_ < tokens_.size()) {
      auto kind = peek().kind;
      if (matchesBlockClose(stopKind, kind) || kind == TK::EndOfFile) {
        break;
      }
      if (stop_at_conditional_boundary_ &&
          isConditionalBoundaryDirective(peek())) {
        break;
      }
      parseStatement();
    }
  }

  auto parseStatement() -> void {
    if (stop_at_conditional_boundary_ &&
        isConditionalBoundaryDirective(peek())) {
      return;
    }

    if (matchingOpenFrame(peek().kind)) {
      parseOpenFrameClose();
      return;
    }

    if (looksLikeSupportedLabeledStatement()) {
      parseLabeledStatement();
      return;
    }

    // Module/interface instantiations are identifier-led, so they cannot be
    // dispatched by TokenKind in the switch below.
    if (looksLikeInstantiation()) {
      parseInstantiation();
      return;
    }

    // `interface class` is a class-like block closed by `endclass`, not by
    // `endinterface`, so it must not be dispatched through the interface spec.
    if (at(TK::InterfaceKeyword) && at(TK::ClassKeyword, 1)) {
      parseNamedBlock(TK::EndClassKeyword);
      return;
    }

    if (const auto block = blockSpec(peek().kind)) {
      switch (block->layout) {
        case BlockLayout::Structural:
          parseStructuralBlock(block->close_kind);
          break;
        case BlockLayout::Named:
          parseNamedBlock(block->close_kind);
          break;
        case BlockLayout::Simple:
          parseSimpleBlock(block->close_kind);
          break;
        case BlockLayout::BeginEnd:
          parseBeginEnd(block->close_kind);
          break;
        case BlockLayout::Fork:
          parseFork(block->close_kind);
          break;
        case BlockLayout::Case:
          parseCase(block->close_kind);
          break;
        case BlockLayout::Opaque:
          if (block->close_kind == TK::EndGroupKeyword &&
              style_.get().expand_coverpoints) {
            if (const auto scan = scanSimpleCovergroup()) {
              parseSimpleCovergroup(*scan);
              break;
            }
          }
          parseOpaqueBlock(block->close_kind);
          break;
      }
      return;
    }

    switch (peek().kind) {
      case TK::StaticKeyword:
        consumeInto(line_);
        parseStatement();
        break;

      case TK::AlwaysKeyword:
      case TK::AlwaysCombKeyword:
      case TK::AlwaysFFKeyword:
      case TK::AlwaysLatchKeyword:
      case TK::InitialKeyword:
      case TK::FinalKeyword:
        parseProceduralBlock();
        break;

      case TK::IfKeyword:
        parseIf();
        break;

      case TK::AssertKeyword:
        if (looksLikePropertyAssertion()) {
          parseAssertionStatement();
        } else {
          parseUnsupportedConstruct();
        }
        break;

      case TK::ForKeyword:
      case TK::ForeachKeyword:
      case TK::WhileKeyword:
      case TK::RepeatKeyword:
      case TK::ForeverKeyword:
        parseLoop();
        break;

      // All backtick directives (`ifdef, `define, `include, ...) come through
      // the raw Lexer as TokenKind::Directive.  Each occupies its own line.
      case TK::Directive:
        if (isConditionalStartDirective(peek()) &&
            (stop_at_conditional_boundary_ || shouldParseConditionalRegion())) {
          parseConditionalRegion();
        } else {
          parseDirectiveLine();
        }
        break;

      case TK::AssignKeyword:
      case TK::ImportKeyword:
      case TK::ExportKeyword:
      case TK::InputKeyword:
      case TK::OutputKeyword:
      case TK::InOutKeyword:
      case TK::RefKeyword:
      case TK::WireKeyword:
      case TK::RegKeyword:
      case TK::BitKeyword:
      case TK::BreakKeyword:
      case TK::ByteKeyword:
      case TK::GenVarKeyword:
      case TK::IntKeyword:
      case TK::IntegerKeyword:
      case TK::LocalParamKeyword:
      case TK::LogicKeyword:
      case TK::ParameterKeyword:
      case TK::ReturnKeyword:
      case TK::RandKeyword:
      case TK::RandCKeyword:
      case TK::StringKeyword:
      case TK::TimeKeyword:
      case TK::VoidKeyword:
        consumeUntilSemi();
        break;

      case TK::TypedefKeyword:
        parseTypedef();
        break;

      case TK::ConstraintKeyword:
        if (style_.get().distribution_items_alignment !=
            AlignmentPolicy::kInfer) {
          if (const auto scan = scanDistributionConstraint()) {
            parseDistributionConstraint(*scan);
            break;
          }
        }
        parseUnsupportedConstruct();
        break;

      default:
        if (slang::parsing::LexerFacts::isKeyword(peek().kind) ||
            peek().kind == TK::Unknown || peek().kind == TK::Question ||
            peek().kind == TK::CloseParenthesis ||
            peek().kind == TK::CloseBracket) {
          parseUnsupportedConstruct();
        } else if (peek().kind == TK::Identifier && recovery_enabled_) {
          parseIdentifierStatement();
        } else {
          consumeUntilSemi();
        }
        break;
    }
  }

  auto parseLabeledStatement() -> void {
    consumeInto(line_);  // label identifier
    consumeInto(line_);  // colon
    parseStatement();
  }

  auto parseAssertionStatement() -> void {
    consumeInto(line_);  // assert
    consumeInto(line_);  // property
    consumeBalancedInto(TK::OpenParenthesis, TK::CloseParenthesis, line_);

    if (at(TK::Semicolon)) {
      consumeInto(line_);
      addLine();
      return;
    }

    if (at(TK::EndOfFile) || (stop_at_conditional_boundary_ &&
                              isConditionalBoundaryDirective(peek()))) {
      addLine();
      return;
    }

    if (!at(TK::ElseKeyword) && !at(TK::EndOfFile)) {
      parseStatement();
    }

    if (at(TK::ElseKeyword)) {
      consumeInto(line_);
      if (at(TK::EndOfFile)) {
        addLine();
        return;
      }
      parseStatement();
    }
  }

  // TypeName [#(...)] InstanceName (...);
  auto parseInstantiation() -> void {
    consumeInto(line_);  // type name
    while (at(TK::Directive)) {
      addLine();
      parseDirectiveLine();
    }
    if (at(TK::Hash)) {
      consumeInto(line_);
      parseParenthesizedList(ListKind::kActualParameters);
      while (at(TK::Directive)) {
        addLine();
        parseDirectiveLine();
      }
      if (style_.get().break_after_parameter_override) {
        addLine();
      }
    }
    consumeInto(line_);  // instance name
    parseParenthesizedList(ListKind::kPortConnections);
    if (at(TK::Semicolon)) {
      consumeInto(line_);
    }
    addLine();
  }

  // `ifdef / `define / `include / ... — consume to end of source line
  auto parseDirectiveLine() -> void {
    // Preserve directives whose spacing or keyword text can affect parsing.
    // Macro definitions can also contain line continuations.
    const auto directive = peek().rawText();
    if (recovery_enabled_ &&
        (directive == "`define" || directive == "`pragma" ||
         directive == "`timescale")) {
      addLine();
      const size_t start = pos_;
      const size_t source_end =
          std::min(tokens_.back().location().offset(), source_.size());
      const size_t raw_begin =
          start == 0 ? 0
                     : std::min(tokens_[start - 1].location().offset() +
                                    tokens_[start - 1].rawText().size(),
                                source_end);

      size_t raw_end = std::min(tokens_[start].location().offset(), source_end);
      while (raw_end < source_end) {
        const size_t newline = source_.find_first_of("\r\n", raw_end);
        if (newline == std::string_view::npos || newline >= source_end) {
          raw_end = source_end;
          break;
        }
        const bool continued =
            newline > raw_end && source_.at(newline - 1) == '\\';
        raw_end = newline + 1;
        if (source_.at(newline) == '\r' && raw_end < source_end &&
            source_.at(raw_end) == '\n') {
          ++raw_end;
        }
        if (!continued) {
          break;
        }
      }

      while (!at(TK::EndOfFile) &&
             tokens_[pos_].location().offset() < raw_end) {
        ++pos_;
      }
      // The printer skips the next token's leading trivia after an opaque
      // line, so include intervening comments and blank lines here.
      raw_end = at(TK::EndOfFile) ? source_end : sourceLineStart(pos_);
      appendOpaqueRange(raw_begin, raw_end);
      return;
    }

    consumeInto(line_);
    while (pos_ < tokens_.size() && !at(TK::EndOfFile)) {
      if (hasLeadingNewline(peek())) {
        break;
      }
      consumeInto(line_);
    }
    addLine();
  }

  auto parseConditionalRegion() -> void {
    const Token start = peek();
    ParserState branch_entry = snapshotState();

    parseDirectiveLine();
    branch_entry = snapshotState();
    branch_entry.line = Line{};

    std::vector<ParserState> branch_states;
    bool saw_alternative = false;

    while (!at(TK::EndOfFile)) {
      ParserState branch_start = branch_entry;
      branch_start.pos = pos_;
      branch_start.line = Line{};

      BranchResult branch = parseBranch(branch_start);
      branch_states.push_back(branch.state);
      pos_ = branch.state.pos;
      appendBranchResult(branch);

      restoreState(branch_entry);
      pos_ = branch_states.back().pos;
      line_ = Line{};

      if (isConditionalAlternativeDirective(peek())) {
        saw_alternative = true;
        parseDirectiveLine();
        branch_entry.pos = pos_;
        branch_entry.line = Line{};
        continue;
      }

      if (isConditionalEndDirective(peek())) {
        if (!saw_alternative) {
          ParserState empty_branch = branch_entry;
          empty_branch.pos = pos_;
          empty_branch.line = Line{};
          branch_states.push_back(empty_branch);
        }

        parseDirectiveLine();
        auto joined = joinStates(branch_states);
        if (!joined.has_value()) {
          warnIncompatibleConditional(start);
          joined = branch_states.front();
        }
        joined->pos = pos_;
        joined->line = Line{};
        restoreState(*joined);
        return;
      }

      return;
    }
  }

  [[nodiscard]] auto listItemIndentation(ListKind kind) const -> size_t {
    if (line_.tokens.empty()) {
      return 0;
    }
    // The named actual options must not change positional arguments.
    if ((kind == ListKind::kActualParameters ||
         kind == ListKind::kPortConnections) &&
        line_.tokens.front().kind != TK::Dot) {
      return 0;
    }

    const auto& style = style_.get();
    IndentationPolicy policy = defaults::kIndentationPolicy;
    switch (kind) {
      case ListKind::kPortDeclarations:
        policy = style.port_declarations_indentation;
        break;
      case ListKind::kFormalParameters:
        policy = style.formal_parameters_indentation;
        break;
      case ListKind::kActualParameters:
        policy = style.named_parameter_indentation;
        break;
      case ListKind::kPortConnections:
        policy = style.named_port_indentation;
        break;
    }
    return policy == IndentationPolicy::kIndent ? style.indentation_spaces
                                                : style.wrap_spaces;
  }

  // Each top-level comma-separated item gets its own UnwrappedLine.
  // Continuation indentation belongs to items, not the surrounding block.
  auto parseParenthesizedList(ListKind kind) -> void {
    if (!at(TK::OpenParenthesis)) {
      return;
    }
    consumeInto(line_);

    // Empty list: keep "()" on the current line instead of splitting.
    if (at(TK::CloseParenthesis)) {
      consumeInto(line_);
      return;
    }

    addLine();
    int parenDepth = 0;
    int bracketDepth = 0;
    int braceDepth = 0;

    auto atTopLevel = [&]() -> bool {
      return parenDepth == 0 && bracketDepth == 0 && braceDepth == 0;
    };

    ListCommaPlacement commaPlacement = ListCommaPlacement::kTrailing;
    if (kind == ListKind::kPortDeclarations) {
      commaPlacement = style_.get().port_list_comma_placement;
    } else if (kind == ListKind::kFormalParameters) {
      commaPlacement = style_.get().parameter_list_comma_placement;
    }

    while (!at(TK::EndOfFile)) {
      if (at(TK::CloseParenthesis) && atTopLevel()) {
        break;
      }

      if (atTopLevel() && isCompilerDirective(peek()) &&
          (line_.tokens.empty() || hasLeadingNewline(peek()))) {
        addLine(listItemIndentation(kind));

        consumeInto(line_);
        while (pos_ < tokens_.size() && !at(TK::EndOfFile)) {
          if (hasLeadingNewline(peek())) {
            break;
          }
          consumeInto(line_);
        }
        addLine();
        continue;
      }

      if (at(TK::Comma) && atTopLevel()) {
        // A comment before a comma belongs to that token's leading trivia.
        // Moving the token to the previous unwrapped line cannot move it
        // across the comment in the printed source.
        const bool commentBarrier =
            hasLeadingNewline(peek()) && hasLeadingComment(peek());
        const bool leading = commentBarrier ||
                             commaPlacement == ListCommaPlacement::kLeading ||
                             (commaPlacement == ListCommaPlacement::kPreserve &&
                              hasLeadingNewline(peek()));
        if (leading) {
          addLine(listItemIndentation(kind));
          consumeInto(line_);
        } else {
          consumeInto(line_);
          addLine(listItemIndentation(kind));
        }
        continue;
      }

      switch (peek().kind) {
        case TK::OpenParenthesis:
          ++parenDepth;
          break;
        case TK::CloseParenthesis:
          if (parenDepth > 0) {
            --parenDepth;
          }
          break;
        case TK::OpenBracket:
          ++bracketDepth;
          break;
        case TK::CloseBracket:
          if (bracketDepth > 0) {
            --bracketDepth;
          }
          break;
        case TK::ApostropheOpenBrace:
        case TK::OpenBrace:
          ++braceDepth;
          break;
        case TK::CloseBrace:
          if (braceDepth > 0) {
            --braceDepth;
          }
          break;
        default:
          break;
      }
      consumeInto(line_);
    }
    addLine(listItemIndentation(kind));
    if (at(TK::CloseParenthesis)) {
      consumeInto(line_);
    }
  }

  // module foo #(...) (...); ... endmodule
  auto parseStructuralBlock(TK closeKw) -> void {
    const bool isModule = closeKw == TK::EndModuleKeyword;
    const auto startModuleList = [this](ListOpening opening) {
      if (opening == ListOpening::kNextLine ||
          (opening == ListOpening::kPreserve && hasLeadingNewline(peek()))) {
        addLine();
      }
    };
    consumeInto(line_);  // module / interface / ...
    if (at(TK::AutomaticKeyword) || at(TK::StaticKeyword)) {
      consumeInto(line_);
    }
    // name
    if (!at(closeKw) && !at(TK::Semicolon) && !at(TK::EndOfFile)) {
      consumeInto(line_);
    }
    // optional #(formal parameter list)
    if (at(TK::Hash)) {
      if (isModule) {
        startModuleList(style_.get().module_parameter_list_opening);
      }
      consumeInto(line_);
      parseParenthesizedList(ListKind::kFormalParameters);
    }
    if (isModule && at(TK::OpenParenthesis)) {
      startModuleList(style_.get().module_port_list_opening);
    }
    parseParenthesizedList(ListKind::kPortDeclarations);
    if (at(TK::Semicolon)) {
      consumeInto(line_);
    }
    addLine();

    parseDelimitedBody(closeKw);
  }

  // class / function / task ... endclass / endfunction / endtask
  auto parseNamedBlock(TK closeKw) -> void {
    consumeInto(line_);  // keyword
    if (closeKw == TK::EndClassKeyword) {
      if (at(TK::AutomaticKeyword) || at(TK::StaticKeyword)) {
        consumeInto(line_);
      }
      if (at(TK::Identifier)) {
        consumeInto(line_);  // class name
      }
      if (at(TK::Hash)) {
        consumeInto(line_);
        parseParenthesizedList(ListKind::kFormalParameters);
      }
    }
    while (!at(TK::Semicolon) && !at(TK::EndOfFile) && !at(closeKw)) {
      if (at(TK::OpenParenthesis)) {
        consumeBalancedInto(TK::OpenParenthesis, TK::CloseParenthesis, line_);
      } else {
        consumeInto(line_);
      }
    }
    if (at(TK::Semicolon)) {
      consumeInto(line_);
    }
    addLine();

    parseDelimitedBody(closeKw);
  }

  // generate ... endgenerate
  auto parseSimpleBlock(TK closeKw) -> void {
    consumeInto(line_);
    if (at(TK::Semicolon)) {
      consumeInto(line_);
    }
    addLine();

    parseDelimitedBody(closeKw);
  }

  // begin [:label] ... end [:label]
  auto parseBeginEnd(TK closeKw) -> void {
    consumeInto(line_);  // begin
    consumeLabel();
    addLine();

    parseDelimitedBody(closeKw);
  }

  // fork ... join / join_any / join_none
  auto parseFork(TK closeKw) -> void {
    consumeInto(line_);
    consumeLabel();
    addLine();
    parseDelimitedBody(closeKw);
  }

  // always / always_comb / always_ff / always_latch / initial / final
  auto parseProceduralBlock() -> void {
    consumeInto(line_);  // keyword
    // optional @(sensitivity list)
    if (at(TK::At)) {
      consumeInto(line_);
      consumeBalancedInto(TK::OpenParenthesis, TK::CloseParenthesis, line_);
    }
    addLine();

    parseIndentedStatement();
  }

  // if (...) stmt [else [if (...)] stmt]
  auto parseIf() -> void {
    consumeInto(line_);  // if
    consumeBalancedInto(TK::OpenParenthesis, TK::CloseParenthesis, line_);
    addLine();

    parseIndentedStatement();

    if (at(TK::ElseKeyword)) {
      if (!style_.get().wrap_end_else_clauses && !lines_.empty() &&
          !lines_.back().tokens.empty() && lines_.back().tokens.size() == 1 &&
          lines_.back().tokens.front().kind == TK::EndKeyword) {
        line_ = std::move(lines_.back());
        lines_.pop_back();
      }
      consumeInto(line_);  // else
      if (at(TK::IfKeyword)) {
        // else if: `if (...)` is added into the same line_ that already has
        // `else`
        parseIf();
        return;
      }
      addLine();
      parseIndentedStatement();
    }
  }

  // case/casex/casez (...) ... endcase
  auto parseCase(TK closeKw) -> void {
    consumeInto(line_);  // case / casex / casez
    consumeBalancedInto(TK::OpenParenthesis, TK::CloseParenthesis, line_);
    addLine();

    pushOpenFrame(closeKw);
    ++indent_level_;
    while (!at(closeKw) && !at(TK::EndOfFile)) {
      if (stop_at_conditional_boundary_ &&
          isConditionalBoundaryDirective(peek())) {
        return;
      }
      if (at(TK::Directive)) {
        if (isConditionalStartDirective(peek()) &&
            (stop_at_conditional_boundary_ || shouldParseConditionalRegion())) {
          parseConditionalRegion();
        } else {
          parseDirectiveLine();
        }
      } else {
        parseCaseItem();
      }
    }

    if (at(closeKw)) {
      parseOpenFrameClose();
    }
  }

  auto parseCaseItem() -> void {
    if (at(TK::DefaultKeyword)) {
      consumeInto(line_);
      if (at(TK::Colon)) {
        consumeInto(line_);
        line_.case_label_colon = line_.tokens.size() - 1;
      }
    } else {
      while (!at(TK::Colon) && !at(TK::Directive) && !at(TK::EndOfFile) &&
             !at(TK::EndCaseKeyword)) {
        consumeInto(line_);
      }
      if (at(TK::Colon)) {
        consumeInto(line_);
        line_.case_label_colon = line_.tokens.size() - 1;
      }
    }
    addLine();

    parseIndentedStatement();
  }

  // for / foreach / while / repeat / forever
  auto parseLoop() -> void {
    consumeInto(line_);  // keyword
    if (at(TK::OpenParenthesis)) {
      consumeBalancedInto(TK::OpenParenthesis, TK::CloseParenthesis, line_);
    }
    addLine();

    parseIndentedStatement();
  }

  // NOLINTEND(misc-no-recursion)
};

}  // namespace

[[nodiscard]] auto TreeUnwrapper::unwrap() const
    -> std::vector<UnwrappedLine<slang::parsing::Token>> {
  return unwrapWithDiagnostics().lines;
}

[[nodiscard]] auto TreeUnwrapper::unwrapWithDiagnostics() const
    -> UnwrapResult {
  SVParser parser(tokens, style.get(), original_source);
  return parser.parse();
}

}  // namespace format
