#pragma once

#include <logonomic_cli_addon/json_utilities.h>

#include <optional>
#include <string_view>

namespace grok {

using Json = logonomic::cli_addon::Json_value;

// A message between this package's own processes, or a line of Grok's, is as
// long as what a person or the model wrote. Its nesting stays bounded.
inline std::optional<Json> parse_message(std::string_view text)
{
    logonomic::cli_addon::Json_parse_limits limits;
    limits.max_bytes        = text.size();
    limits.max_string_bytes = text.size();
    return logonomic::cli_addon::parse_json(text, limits, nullptr);
}

} // namespace grok
