#include <doctest/doctest.h>
#include "runtime/interaction/percent_decode.h"

using wlx::runtime::interaction::percent_decode;

TEST_CASE("percent_decode") {
    CHECK(percent_decode(L"my%20file.md") == L"my file.md");
    CHECK(percent_decode(L"%D0%BF%d1%80.md") == L"\u043F\u0440.md");
    CHECK(percent_decode(L"plain.md") == L"plain.md");
    CHECK(percent_decode(L"") == L"");
    // Not escapes, or not decodable: kept as written.
    CHECK(percent_decode(L"100%") == L"100%");
    CHECK(percent_decode(L"50%2") == L"50%2");
    CHECK(percent_decode(L"a%zzb") == L"a%zzb");
    CHECK(percent_decode(L"a%00b") == L"a%00b");
    CHECK(percent_decode(L"%FF.md") == L"%FF.md");
}
