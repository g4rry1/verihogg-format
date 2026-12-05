#include "formatter.h"

#include <slang/parsing/Token.h>
#include <slang/util/BumpAllocator.h>

#include <gsl/span>
#include <iterator>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "data/format_style.h"
#include "pipeline/line_joiner.h"
#include "pipeline/line_wrap_searcher.h"
#include "pipeline/policy_assigner.h"
#include "pipeline/printer.h"
#include "pipeline/tabular_aligner.h"
#include "pipeline/token_annotator.h"
#include "pipeline/token_context_collector.h"
#include "pipeline/token_normalizer.h"
#include "pipeline/tree_unwrapper.h"

namespace format {

auto format(gsl::span<const slang::parsing::Token> tokens, FormatStyle style,
            std::string_view original_source) -> FormatResult {
  slang::BumpAllocator normalizer_allocator;
  auto normalized_tokens = normalizeTokens(tokens, normalizer_allocator);
  auto unwrapped = TreeUnwrapper(normalized_tokens, style, original_source)
                       .unwrapWithDiagnostics();
  auto contextualized = collectTokenContexts(unwrapped.lines, original_source);
  auto annotated = TokenAnnotator(style).annotateWithDiagnostics(
      contextualized, original_source);
  PolicyAssigner(style).assign(annotated.lines);
  LineJoiner(style).join(annotated.lines);
  align(annotated.lines, style);
  applyLineWraps(annotated.lines, style);

  std::ostringstream output;
  const std::vector<SourceOutputAnchor> anchors =
      Printer(style).print(annotated.lines, output);
  unwrapped.warnings.insert(unwrapped.warnings.end(),
                            std::make_move_iterator(annotated.warnings.begin()),
                            std::make_move_iterator(annotated.warnings.end()));
  for (auto& warning : unwrapped.warnings) {
    if (warning.location.valid()) {
      warning.formatted_line =
          mapToOutputLine(anchors, warning.location.offset());
    }
  }
  return FormatResult{.formatted_text = output.str(),
                      .warnings = std::move(unwrapped.warnings)};
}

}  // namespace format
