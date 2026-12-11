#pragma once

#include <slang/parsing/Token.h>
#include <slang/syntax/SyntaxKind.h>

#include <algorithm>
#include <vector>

namespace format {

enum class BreakDecision : uint8_t {
  kMustBreak,
  kMustNotBreak,
  kUndecided,
};

struct InterTokenInfo {
  size_t spaces_required;
  size_t break_penalty;
  size_t comment_spaces;
  BreakDecision break_decision;
};

enum class TokenAction : uint8_t {
  kAppend,    // continue line: insert spaces_before spaces
  kWrap,      // newline + indent
  kPreserve,  // preserve original (disabled_range)
};

struct InterTokenDecision {
  size_t spaces_before;
  TokenAction action;
};

enum class GroupBalancing : uint8_t {
  kNone,
  kOpen,   // ( [ { begin
  kClose,  // ) ] } end
};

enum class TokenType : uint8_t {
  kUnknown,  // no annotation rule; the containing line must be preserved
  kGeneric,  // recognized token handled by the general spacing rules
  kArrayReductionMethod,

  // Operators
  kBinaryOperator,
  kUnaryOperator,
  kAssignmentOperator,

  // Delimiters
  kSemicolon,
  kColon,
  kRangeColon,            // ':' in [...]
  kCaseLabelColon,        // ':' terminating a case-item label line
  kReplicationOpenBrace,  // '{' in {N{...}}
  kIndexedOperator,       // -, +, *, /, ... in [...]
  kComma,
  kDot,
  kHash,
  kAtSign,

  // Identifiers
  kModuleName,
  kPortName,
  kParameterName,
  kTypeName,
  kInstanceName,

  // Keywords — structural
  kModuleKeyword,
  kEndModuleKeyword,
  kFunctionKeyword,
  kEndFunctionKeyword,
  kTaskKeyword,
  kEndTaskKeyword,
  kClassKeyword,
  kEndClassKeyword,
  kGenerateKeyword,
  kEndGenerateKeyword,
  kPackageKeyword,
  kEndPackageKeyword,
  kInterfaceKeyword,
  kEndInterfaceKeyword,

  // Keywords — control flow
  kAlwaysKeyword,
  kBeginKeyword,
  kEndKeyword,
  kIfKeyword,
  kElseKeyword,
  kForKeyword,
  kCaseKeyword,
  kEndCaseKeyword,
  kDefaultKeyword,
  kCaseLabel,

  // Types and directions (for tabular alignment)
  kPortDirection,  // input/output/inout/ref
  kTypeKeyword,    // logic/wire/reg/bit/int...

  // Comments
  kLineComment,
  kBlockComment,

  kIntegerBase,
  kEdgeKeyword,
  kAssignKeyword,
  kImportKeyword,
  kExportKeyword,
  kDirective,   // `ifdef, `define, `include — compiler directive
  kMacroUsage,  // `SCR1_XLEN, `Width — macro invocation (operand)
  kTernaryOperator,
  kSvaBinaryOperator,
  kSvaKeyword
};

struct FormatToken {
  slang::parsing::Token token{};
  struct SyntaxAncestor {
    slang::syntax::SyntaxKind kind;
    size_t start;
    size_t end;
    [[nodiscard]] auto operator==(const SyntaxAncestor&) const
        -> bool = default;
  };
  // CST ancestors from the closest node outward. Values outlive the temporary
  // SyntaxTree; an empty list means no reliable CST match was found.
  std::vector<slang::syntax::SyntaxKind> syntax_context;
  // Source spans distinguish separate nodes of the same kind (for example,
  // adjacent if statements). Offsets refer to the original input.
  std::vector<SyntaxAncestor> syntax_ancestors;
  InterTokenInfo before{};
  InterTokenDecision decision{};
  GroupBalancing balancing{GroupBalancing::kNone};

  TokenType type = TokenType::kUnknown;
  FormatToken* matching_bracket = nullptr;  // matching bracket/begin-end pair
  size_t nesting_level = 0;
};

[[nodiscard]] inline auto hasSyntaxAncestor(const FormatToken& token,
                                            slang::syntax::SyntaxKind kind)
    -> bool {
  return std::ranges::find(token.syntax_context, kind) !=
         token.syntax_context.end();
}

[[nodiscard]] inline auto hasDirectSyntaxParent(const FormatToken& token,
                                                slang::syntax::SyntaxKind kind)
    -> bool {
  return !token.syntax_context.empty() && token.syntax_context.front() == kind;
}

}  // namespace format
