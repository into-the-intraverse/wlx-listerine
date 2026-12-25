#pragma once

#include <string>
#include <string_view>

namespace wlx::runtime::interaction {

// Decodes %XX escapes in a link target as UTF-8 ("my%20file.md" -> "my file.md").
// Escapes that are malformed, encode a NUL, or don't form valid UTF-8 are kept
// as written.
std::wstring percent_decode(std::wstring_view text);

}  // namespace wlx::runtime::interaction
