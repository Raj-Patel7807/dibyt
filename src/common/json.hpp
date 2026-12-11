#pragma once

#include <string>
#include <string_view>

namespace dibyt::json {

// Escapes text for use inside a JSON string literal (quotes not included).
// Control characters become \u00XX, so any input yields valid JSON.
[[nodiscard]] std::string escape(std::string_view in);

// `"<escaped text>"`
[[nodiscard]] std::string quote(std::string_view in);

} // namespace dibyt::json
