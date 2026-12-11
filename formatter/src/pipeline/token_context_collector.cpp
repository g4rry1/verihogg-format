#include "pipeline/token_context_collector.h"

#include <slang/syntax/SyntaxNode.h>
#include <slang/syntax/SyntaxTree.h>
#include <slang/text/SourceManager.h>

#include <algorithm>
#include <cstddef>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace format {
namespace {

using Token = slang::parsing::Token;
using TK = slang::parsing::TokenKind;
using Kind = slang::syntax::SyntaxKind;
using Line = UnwrappedLine<FormatToken>;

struct Branch {
  size_t start = 0;
  size_t end = 0;
};

struct Group {
  size_t start = 0;
  size_t end = 0;
  size_t nesting_level = 0;
  size_t parent = 0;
  size_t parent_branch = 0;
  std::vector<Branch> branches;
};

struct Directive {
  size_t offset;
  std::string_view text;
  size_t nesting_level;
};

struct ParseRegion {
  size_t start = 0;
  size_t end = 0;
  Kind kind = Kind::Unknown;
  std::vector<FormatToken::SyntaxAncestor> outer_ancestors;
};

[[nodiscard]] auto lineEnd(std::string_view source, size_t offset) -> size_t {
  const size_t newline = source.find('\n', offset);
  return newline == std::string_view::npos ? source.size() : newline + 1;
}

[[nodiscard]] auto conditionalGroups(const std::vector<Line>& lines,
                                     std::string_view source)
    -> std::pair<std::vector<Group>, std::vector<std::pair<size_t, size_t>>> {
  std::vector<Directive> directives;
  for (const auto& line : lines) {
    for (const auto& ft : line.tokens) {
      const Token token = ft.token;
      if (token.kind == TK::Directive && token.location().valid() &&
          token.location().offset() < source.size()) {
        const auto text = token.rawText();
        if (text == "`ifdef" || text == "`ifndef" || text == "`elsif" ||
            text == "`else" || text == "`endif") {
          directives.push_back(
              {token.location().offset(), text, line.nesting_level});
        }
      }
    }
  }
  std::ranges::sort(directives, {}, &Directive::offset);
  std::vector<Group> groups;
  std::vector<size_t> stack;
  std::vector<std::pair<size_t, size_t>> directive_lines;
  for (const auto& directive : directives) {
    const size_t after_line = lineEnd(source, directive.offset);
    directive_lines.emplace_back(directive.offset, after_line);
    if (directive.text == "`ifdef" || directive.text == "`ifndef") {
      Group group;
      group.start = directive.offset;
      group.end = source.size();
      group.nesting_level = directive.nesting_level;
      if (!stack.empty()) {
        group.parent = stack.back();
        group.parent_branch = groups.at(stack.back()).branches.size() - 1;
      } else {
        group.parent = groups.size();
      }
      group.branches.push_back({after_line, source.size()});
      groups.push_back(std::move(group));
      stack.push_back(groups.size() - 1);
    } else if (directive.text == "`elsif" || directive.text == "`else") {
      if (!stack.empty()) {
        auto& branches = groups.at(stack.back()).branches;
        branches.back().end = directive.offset;
        branches.push_back({after_line, source.size()});
      }
    } else if (directive.text == "`endif" && !stack.empty()) {
      groups.at(stack.back()).branches.back().end = directive.offset;
      groups.at(stack.back()).end = after_line;
      stack.pop_back();
    }
  }
  return {std::move(groups), std::move(directive_lines)};
}

auto maskRange(std::string& text, size_t first, size_t last) -> void {
  for (size_t i = first; i < last && i < text.size(); ++i) {
    if (text.at(i) != '\n' && text.at(i) != '\r') {
      text.at(i) = ' ';
    }
  }
}

[[nodiscard]] auto sourceVariant(
    std::string_view source, const std::vector<Group>& groups,
    const std::vector<std::pair<size_t, size_t>>& directive_lines,
    const std::vector<size_t>& choices, const ParseRegion& region)
    -> std::string {
  std::string result(source.substr(region.start, region.end - region.start));
  const auto maskLocal = [&](size_t first, size_t last) {
    if (last > region.start && first < region.end) {
      maskRange(result, std::max(first, region.start) - region.start,
                std::min(last, region.end) - region.start);
    }
  };
  for (const auto& [first, last] : directive_lines) {
    maskLocal(first, last);
  }
  for (size_t group_index = 0; group_index < groups.size(); ++group_index) {
    const auto& branches = groups.at(group_index).branches;
    for (size_t branch_index = 0; branch_index < branches.size();
         ++branch_index) {
      if (branch_index != choices.at(group_index)) {
        maskLocal(branches.at(branch_index).start,
                  branches.at(branch_index).end);
      }
    }
  }
  return result;
}

using TokenIndex = std::map<size_t, std::vector<FormatToken*>>;

[[nodiscard]] auto branchNeedsContext(const Branch& branch,
                                      const TokenIndex& index) -> bool {
  for (auto it = index.lower_bound(branch.start);
       it != index.end() && it->first < branch.end; ++it) {
    if (std::ranges::any_of(it->second, [](const FormatToken* token) {
          return token->syntax_context.empty();
        })) {
      return true;
    }
  }
  return false;
}

[[nodiscard]] auto activeBranchChoices(const std::vector<Group>& groups,
                                       const TokenIndex& index)
    -> std::vector<size_t> {
  std::vector<size_t> choices(groups.size(), 0);
  for (size_t group_index = 0; group_index < groups.size(); ++group_index) {
    size_t best_count = 0;
    for (size_t branch_index = 0;
         branch_index < groups.at(group_index).branches.size();
         ++branch_index) {
      const auto& branch = groups.at(group_index).branches.at(branch_index);
      size_t count = 0;
      for (auto it = index.lower_bound(branch.start);
           it != index.end() && it->first < branch.end; ++it) {
        count +=
            std::ranges::count_if(it->second, [](const FormatToken* token) {
              return !token->syntax_context.empty();
            });
      }
      if (count > best_count) {
        best_count = count;
        choices.at(group_index) = branch_index;
      }
    }
  }
  return choices;
}

auto collectFromNode(
    const slang::syntax::SyntaxNode& node,
    std::vector<FormatToken::SyntaxAncestor>& ancestors, TokenIndex& index,
    slang::BufferID source_buffer, size_t source_base,
    const std::vector<FormatToken::SyntaxAncestor>& outer_ancestors) -> void {
  const auto range = node.sourceRange();
  ancestors.push_back({node.kind, source_base + range.start().offset(),
                       source_base + range.end().offset()});
  for (size_t i = 0; i < node.getChildCount(); ++i) {
    if (const auto* child = node.childNode(i)) {
      collectFromNode(*child, ancestors, index, source_buffer, source_base,
                      outer_ancestors);
      continue;
    }
    const Token leaf = node.childToken(i);
    if (!leaf || leaf.isMissing() ||
        leaf.location().buffer() != source_buffer) {
      continue;
    }
    const auto found = index.find(source_base + leaf.location().offset());
    if (found == index.end()) {
      continue;
    }
    for (FormatToken* target : found->second) {
      if (target->syntax_context.empty() && target->token.kind == leaf.kind) {
        target->syntax_ancestors.assign(ancestors.rbegin(), ancestors.rend());
        target->syntax_ancestors.insert(target->syntax_ancestors.end(),
                                        outer_ancestors.begin(),
                                        outer_ancestors.end());
        for (const auto& ancestor : target->syntax_ancestors) {
          target->syntax_context.push_back(ancestor.kind);
        }
      }
    }
  }
  ancestors.pop_back();
}

[[nodiscard]] auto canParseAsRegion(Kind kind) -> bool {
  switch (kind) {
    case Kind::ModuleDeclaration:
    case Kind::InterfaceDeclaration:
    case Kind::ProgramDeclaration:
    case Kind::PackageDeclaration:
    case Kind::ClassDeclaration:
    case Kind::FunctionDeclaration:
    case Kind::TaskDeclaration:
    case Kind::SequentialBlockStatement:
    case Kind::ConditionalStatement:
    case Kind::CaseStatement:
    case Kind::ForLoopStatement:
      return true;
    default:
      return false;
  }
}

auto collectRegions(const slang::syntax::SyntaxNode& node,
                    std::vector<FormatToken::SyntaxAncestor>& ancestors,
                    slang::BufferID source_buffer,
                    std::vector<ParseRegion>& regions) -> void {
  if (canParseAsRegion(node.kind)) {
    const auto range = node.sourceRange();
    if (range.start().buffer() == source_buffer &&
        range.end().buffer() == source_buffer &&
        range.end().offset() > range.start().offset()) {
      ParseRegion region{.start = range.start().offset(),
                         .end = range.end().offset(),
                         .kind = node.kind,
                         .outer_ancestors = {}};
      region.outer_ancestors.assign(ancestors.rbegin(), ancestors.rend());
      regions.push_back(std::move(region));
    }
  }
  const auto range = node.sourceRange();
  ancestors.push_back(
      {node.kind, range.start().offset(), range.end().offset()});
  for (size_t i = 0; i < node.getChildCount(); ++i) {
    if (const auto* child = node.childNode(i)) {
      collectRegions(*child, ancestors, source_buffer, regions);
    }
  }
  ancestors.pop_back();
}

[[nodiscard]] auto collectFromOriginalTree(std::string_view source,
                                           TokenIndex& index)
    -> std::vector<ParseRegion> {
  slang::SourceManager source_manager;
  const auto buffer = source_manager.assignText(source);
  auto tree = slang::syntax::SyntaxTree::fromBuffer(buffer, source_manager);
  std::vector<FormatToken::SyntaxAncestor> ancestors;
  collectFromNode(tree->root(), ancestors, index, buffer.id, 0, {});
  std::vector<ParseRegion> regions;
  collectRegions(tree->root(), ancestors, buffer.id, regions);
  return regions;
}

auto collectFromLocalTree(std::string_view source, const ParseRegion& region,
                          TokenIndex& index) -> void {
  slang::SourceManager source_manager;
  std::shared_ptr<slang::syntax::SyntaxTree> tree;
  if (region.kind == Kind::CompilationUnit) {
    const auto buffer = source_manager.assignText(source);
    tree = slang::syntax::SyntaxTree::fromBuffer(buffer, source_manager);
  } else {
    tree = slang::syntax::SyntaxTree::fromText(source, source_manager);
  }
  const Token first = tree->root().getFirstToken();
  if (!first || first.isMissing() || tree->root().kind != region.kind) {
    return;
  }
  std::vector<FormatToken::SyntaxAncestor> ancestors;
  collectFromNode(tree->root(), ancestors, index, first.location().buffer(),
                  region.start, region.outer_ancestors);
}

}  // namespace

auto collectTokenContexts(
    const std::vector<UnwrappedLine<slang::parsing::Token>>& lines,
    std::string_view source) -> std::vector<UnwrappedLine<FormatToken>> {
  std::vector<Line> result;
  result.reserve(lines.size());
  for (const auto& line : lines) {
    result.push_back(line.map([](const Token& token) -> FormatToken {
      return FormatToken{
          .token = token, .syntax_context = {}, .syntax_ancestors = {}};
    }));
  }
  if (source.empty()) {
    return result;
  }

  TokenIndex index;
  for (auto& line : result) {
    for (auto& ft : line.tokens) {
      if (ft.token.location().valid() && ft.token.kind != TK::EndOfFile) {
        index[ft.token.location().offset()].push_back(&ft);
      }
    }
  }
  if (index.empty()) {
    return result;
  }

  // The ordinary CST gives the most faithful context for the active branch,
  // including the preprocessor's macro semantics.
  const auto regions = collectFromOriginalTree(source, index);

  const auto [groups, directive_lines] = conditionalGroups(result, source);
  if (groups.empty()) {
    return result;
  }
  const auto default_choices = activeBranchChoices(groups, index);

  // Reparse only the smallest enclosing complete construct for each branch.
  // The ordinary CST supplies ancestor kinds above that construct.
  std::set<std::tuple<size_t, size_t, Kind, std::vector<size_t>>>
      parsed_variants;
  for (size_t group_index = 0; group_index < groups.size(); ++group_index) {
    const Group& group = groups.at(group_index);
    std::vector<const ParseRegion*> candidates;
    for (const auto& region : regions) {
      if (region.start <= group.start && region.end >= group.end &&
          region.end <= source.size()) {
        candidates.push_back(&region);
      }
    }
    ParseRegion conditional_region;
    if (candidates.empty()) {
      size_t enclosing = group_index;
      while (groups.at(enclosing).parent != enclosing) {
        enclosing = groups.at(enclosing).parent;
      }
      if (groups.at(enclosing).nesting_level == 0) {
        conditional_region = {.start = groups.at(enclosing).start,
                              .end = groups.at(enclosing).end,
                              .kind = Kind::CompilationUnit,
                              .outer_ancestors = {}};
        candidates.push_back(&conditional_region);
      }
    }
    std::ranges::sort(candidates,
                      [](const ParseRegion* lhs, const ParseRegion* rhs) {
                        return lhs->end - lhs->start < rhs->end - rhs->start;
                      });
    for (size_t branch_index = 0; branch_index < group.branches.size();
         ++branch_index) {
      const Branch& branch = group.branches.at(branch_index);
      if (!branchNeedsContext(branch, index)) {
        continue;
      }
      std::vector<size_t> choices = default_choices;
      choices.at(group_index) = branch_index;
      size_t child = group_index;
      while (groups.at(child).parent != child) {
        const Group& group = groups.at(child);
        child = group.parent;
        choices.at(child) = group.parent_branch;
      }
      for (const ParseRegion* region : candidates) {
        if (!branchNeedsContext(branch, index)) {
          break;
        }
        if (!parsed_variants
                 .emplace(region->start, region->end, region->kind, choices)
                 .second) {
          continue;
        }
        const std::string variant =
            sourceVariant(source, groups, directive_lines, choices, *region);
        collectFromLocalTree(variant, *region, index);
      }
    }
  }
  return result;
}

}  // namespace format
