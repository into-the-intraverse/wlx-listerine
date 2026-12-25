#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "runtime/layout/color_range.h"

#include <d2d1.h>
#include <dwrite.h>

#include <cstdint>
#include <functional>
#include <vector>

namespace wlx::runtime::render {

// Draws `layout` like ID2D1RenderTarget::DrawTextLayout (color fonts on), but
// takes text colors straight from `ranges` instead of drawing effects.
// IDWriteTextLayout walks a list on every SetDrawingEffect, so coloring n
// ranges costs O(n^2); this is O(text length). Later ranges win where they
// overlap. Only what intersects `view` (render target's current coordinate
// space) is drawn.
void draw_dense_text(ID2D1RenderTarget* rt, IDWriteFactory* dwrite, IDWriteTextLayout* layout,
                     D2D1_POINT_2F origin, const D2D1_RECT_F& view, uint32_t text_length,
                     uint32_t default_color, const std::vector<layout::ColorRange>& ranges,
                     const std::function<ID2D1SolidColorBrush*(uint32_t)>& brush_for);

}  // namespace wlx::runtime::render
