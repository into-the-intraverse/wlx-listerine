#include "runtime/render/dense_text_renderer.h"

#include <dwrite_2.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>

using Microsoft::WRL::ComPtr;

namespace wlx::runtime::render {
namespace {

// Lives on the stack for one Draw call, so reference counting is a no-op.
class DenseTextRenderer final : public IDWriteTextRenderer {
public:
    DenseTextRenderer(ID2D1RenderTarget* rt, IDWriteFactory* dwrite, const D2D1_RECT_F& view,
                      std::vector<uint32_t> colors, uint32_t default_color,
                      const std::function<ID2D1SolidColorBrush*(uint32_t)>& brush_for)
        : rt_(rt), view_(view), colors_(std::move(colors)),
          default_color_(default_color), brush_for_(brush_for) {
        dwrite->QueryInterface(IID_PPV_ARGS(&factory2_));
    }

    // Underlines and strikethroughs carry no text position, so they take their
    // color from the glyphs drawn above them, once those are all known.
    void draw_lines() {
        for (const Line& line : lines_) {
            for (const Segment& s : segments_) {
                if (std::fabs(s.baseline - line.baseline) > 0.5f) continue;
                const float left = std::max(s.left, line.left);
                const float right = std::min(s.right, line.right);
                if (left >= right) continue;
                if (auto* brush = brush_for_(s.color))
                    rt_->FillRectangle(D2D1::RectF(left, line.top, right, line.bottom), brush);
            }
        }
    }

    // IUnknown
    IFACEMETHODIMP QueryInterface(REFIID iid, void** out) override {
        if (iid == __uuidof(IUnknown) || iid == __uuidof(IDWritePixelSnapping) ||
            iid == __uuidof(IDWriteTextRenderer)) {
            *out = this;
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    IFACEMETHODIMP_(ULONG) AddRef() override { return 1; }
    IFACEMETHODIMP_(ULONG) Release() override { return 1; }

    // IDWritePixelSnapping
    IFACEMETHODIMP IsPixelSnappingDisabled(void*, BOOL* disabled) override {
        *disabled = FALSE;
        return S_OK;
    }
    IFACEMETHODIMP GetCurrentTransform(void*, DWRITE_MATRIX* m) override {
        D2D1_MATRIX_3X2_F t;
        rt_->GetTransform(&t);
        *m = {t._11, t._12, t._21, t._22, t._31, t._32};
        return S_OK;
    }
    IFACEMETHODIMP GetPixelsPerDip(void*, FLOAT* value) override {
        float dpi_x = 96.0f, dpi_y = 96.0f;
        rt_->GetDpi(&dpi_x, &dpi_y);
        *value = dpi_x / 96.0f;
        return S_OK;
    }

    // IDWriteTextRenderer
    IFACEMETHODIMP DrawGlyphRun(void*, FLOAT x, FLOAT y, DWRITE_MEASURING_MODE mode,
                                const DWRITE_GLYPH_RUN* run,
                                const DWRITE_GLYPH_RUN_DESCRIPTION* desc, IUnknown*) override {
        if (!run || run->glyphCount == 0) return S_OK;
        const float em = run->fontEmSize;
        if (y + 2 * em < view_.top || y - 2 * em > view_.bottom) return S_OK;

        if (!run->glyphAdvances || !desc || !desc->clusterMap || desc->stringLength == 0) {
            draw_part(x, y, mode, *run, 0, run->glyphCount, 0.0f, color_at(desc ? desc->textPosition : 0));
            return S_OK;
        }
        // Split the run where the color changes, at cluster boundaries.
        const UINT32 base = desc->textPosition;
        UINT32 part_glyph = 0;
        uint32_t part_color = color_at(base);
        float pen = 0.0f;
        for (UINT32 i = 1; i < desc->stringLength; ++i) {
            const UINT32 glyph = desc->clusterMap[i];
            if (glyph == desc->clusterMap[i - 1]) continue;
            const uint32_t color = color_at(base + i);
            if (color == part_color) continue;
            pen += draw_part(x, y, mode, *run, part_glyph, glyph, pen, part_color);
            part_glyph = glyph;
            part_color = color;
        }
        draw_part(x, y, mode, *run, part_glyph, run->glyphCount, pen, part_color);
        return S_OK;
    }

    IFACEMETHODIMP DrawUnderline(void*, FLOAT x, FLOAT y, const DWRITE_UNDERLINE* u,
                                 IUnknown*) override {
        add_line(x, y, u->width, u->offset, u->thickness);
        return S_OK;
    }
    IFACEMETHODIMP DrawStrikethrough(void*, FLOAT x, FLOAT y, const DWRITE_STRIKETHROUGH* s,
                                     IUnknown*) override {
        add_line(x, y, s->width, s->offset, s->thickness);
        return S_OK;
    }
    IFACEMETHODIMP DrawInlineObject(void*, FLOAT, FLOAT, IDWriteInlineObject*, BOOL, BOOL,
                                    IUnknown*) override {
        return S_OK;  // the layouts never contain any
    }

private:
    struct Segment { float left, right, baseline; uint32_t color; };
    struct Line { float left, right, top, bottom, baseline; };

    uint32_t color_at(UINT32 pos) const {
        return pos < colors_.size() ? colors_[pos] : default_color_;
    }

    // `x` is the left edge, for right-to-left text too.
    void add_line(float x, float y, float width, float offset, float thickness) {
        if (y + offset > view_.bottom || y + offset + thickness < view_.top) return;
        lines_.push_back({x, x + width, y + offset, y + offset + thickness, y});
    }

    // Draws glyphs [first, last), which start `pen` DIPs into the run along its
    // reading direction. Returns their total advance.
    float draw_part(float x, float y, DWRITE_MEASURING_MODE mode, const DWRITE_GLYPH_RUN& run,
                    UINT32 first, UINT32 last, float pen, uint32_t color) {
        float width = 0.0f;
        if (run.glyphAdvances)
            for (UINT32 g = first; g < last; ++g) width += run.glyphAdvances[g];
        const bool rtl = (run.bidiLevel & 1) != 0;
        const float start = rtl ? x - pen : x + pen;
        const float left = rtl ? start - width : start;
        const float em = run.fontEmSize;
        if (run.glyphAdvances && (left + width + em < view_.left || left - em > view_.right))
            return width;
        segments_.push_back({left, left + width, y, color});

        DWRITE_GLYPH_RUN part = run;
        part.glyphCount = last - first;
        part.glyphIndices += first;
        if (part.glyphAdvances) part.glyphAdvances += first;
        if (part.glyphOffsets) part.glyphOffsets += first;
        const D2D1_POINT_2F at = {start, y};
        if (auto* brush = brush_for_(color)) {
            if (!draw_color_glyphs(at, mode, part, brush))
                rt_->DrawGlyphRun(at, &part, brush, mode);
        }
        return width;
    }

    // Emoji and other layered color glyphs. False: `run` has none.
    bool draw_color_glyphs(D2D1_POINT_2F at, DWRITE_MEASURING_MODE mode,
                           const DWRITE_GLYPH_RUN& run, ID2D1SolidColorBrush* brush) {
        ComPtr<IDWriteFontFace2> face;
        if (!factory2_ || !run.fontFace || FAILED(run.fontFace->QueryInterface(IID_PPV_ARGS(&face))) ||
            !face->IsColorFont())
            return false;
        ComPtr<IDWriteColorGlyphRunEnumerator> layers;
        if (FAILED(factory2_->TranslateColorGlyphRun(at.x, at.y, &run, nullptr, mode, nullptr, 0,
                                                     &layers)))
            return false;  // DWRITE_E_NOCOLOR included
        BOOL more = FALSE;
        while (SUCCEEDED(layers->MoveNext(&more)) && more) {
            const DWRITE_COLOR_GLYPH_RUN* layer = nullptr;
            if (FAILED(layers->GetCurrentRun(&layer))) break;
            ComPtr<ID2D1SolidColorBrush> own;
            ID2D1SolidColorBrush* use = brush;
            if (layer->paletteIndex != 0xFFFF) {
                const auto& c = layer->runColor;
                if (FAILED(rt_->CreateSolidColorBrush(D2D1::ColorF(c.r, c.g, c.b, c.a), &own)))
                    continue;
                use = own.Get();
            }
            rt_->DrawGlyphRun({layer->baselineOriginX, layer->baselineOriginY}, &layer->glyphRun,
                              use, mode);
        }
        return true;
    }

    ID2D1RenderTarget* rt_;
    ComPtr<IDWriteFactory2> factory2_;
    D2D1_RECT_F view_;
    std::vector<uint32_t> colors_;  // one per UTF-16 unit
    uint32_t default_color_;
    const std::function<ID2D1SolidColorBrush*(uint32_t)>& brush_for_;
    std::vector<Segment> segments_;
    std::vector<Line> lines_;
};

}  // namespace

void draw_dense_text(ID2D1RenderTarget* rt, IDWriteFactory* dwrite, IDWriteTextLayout* layout,
                     D2D1_POINT_2F origin, const D2D1_RECT_F& view, uint32_t text_length,
                     uint32_t default_color, const std::vector<layout::ColorRange>& ranges,
                     const std::function<ID2D1SolidColorBrush*(uint32_t)>& brush_for) {
    std::vector<uint32_t> colors(text_length, default_color);
    for (const auto& r : ranges) {
        const uint32_t first = std::min(r.start, text_length);
        const uint32_t count = std::min(r.length, text_length - first);
        std::fill_n(colors.begin() + first, count, r.color);
    }
    DenseTextRenderer renderer(rt, dwrite, view, std::move(colors), default_color, brush_for);
    layout->Draw(nullptr, &renderer, origin.x, origin.y);
    renderer.draw_lines();
}

}  // namespace wlx::runtime::render
