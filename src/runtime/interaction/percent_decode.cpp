#include "runtime/interaction/percent_decode.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace wlx::runtime::interaction {

namespace {

int hex_value(wchar_t c) {
    if (c >= L'0' && c <= L'9') return c - L'0';
    if (c >= L'a' && c <= L'f') return c - L'a' + 10;
    if (c >= L'A' && c <= L'F') return c - L'A' + 10;
    return -1;
}

}  // namespace

std::wstring percent_decode(std::wstring_view text) {
    std::wstring out;
    out.reserve(text.size());
    size_t i = 0;
    while (i < text.size()) {
        // Collect a whole run of escapes: one character may span several bytes.
        std::string bytes;
        size_t j = i;
        while (j + 2 < text.size() && text[j] == L'%') {
            const int hi = hex_value(text[j + 1]);
            const int lo = hex_value(text[j + 2]);
            if (hi < 0 || lo < 0 || (hi | lo) == 0) break;
            bytes += static_cast<char>(hi * 16 + lo);
            j += 3;
        }
        if (bytes.empty()) {
            out += text[i++];
            continue;
        }
        const int len = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, bytes.data(),
                                            static_cast<int>(bytes.size()), nullptr, 0);
        if (len <= 0) {
            out += text.substr(i, j - i);
        } else {
            const size_t at = out.size();
            out.resize(at + static_cast<size_t>(len));
            MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, bytes.data(),
                                static_cast<int>(bytes.size()), out.data() + at, len);
        }
        i = j;
    }
    return out;
}

}  // namespace wlx::runtime::interaction
