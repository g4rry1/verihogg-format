#pragma once

#include <slang/parsing/Token.h>

#include <string_view>
#include <vector>

#include "data/format_token.h"
#include "data/unwrapped_line.h"

namespace format {

// Runs immediately after unwrapping. Matches lexer tokens to CST leaves by
// source offset and kind, then stores their ancestor kinds on FormatToken.
// Inactive conditional branches are parsed within the nearest complete CST
// construct; ancestors above that construct come from the original parse.
[[nodiscard]] auto collectTokenContexts(
    const std::vector<UnwrappedLine<slang::parsing::Token>>& lines,
    std::string_view source) -> std::vector<UnwrappedLine<FormatToken>>;

}  // namespace format
