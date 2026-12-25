#pragma once

#include <cstddef>

namespace wlx::runtime::layout {

// DirectWrite walks a list on every per-range Set* call, so n styled ranges
// cost O(n^2). Past this many in one text layout the rest keep their color (and
// stay clickable) but lose bold, italic, underline and font changes.
inline constexpr size_t kMaxStyledRanges = 2000;

}  // namespace wlx::runtime::layout
