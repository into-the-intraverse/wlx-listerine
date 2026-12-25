#include <doctest/doctest.h>

#include "runtime/layout/layout_document.h"
#include "runtime/render/render_engine.h"
#include "runtime/theme/theme_service.h"

#include <d2d1.h>
#include <dwrite.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <chrono>
#include <cstdlib>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;
using namespace wlx::runtime::layout;
using wlx::runtime::render::RenderEngine;
using wlx::runtime::theme::ThemeService;

namespace {

constexpr int kWidth = 400;
constexpr int kHeight = 100;

// One no-wrap run, one token per 4 chars, colors alternating red / blue —
// the shape the colorizer produces for a minified one-line file.
LayoutDocument token_document(IDWriteFactory* dwrite, int tokens, wchar_t separator) {
    ComPtr<IDWriteTextFormat> fmt;
    REQUIRE(SUCCEEDED(dwrite->CreateTextFormat(
        L"Consolas", nullptr, DWRITE_FONT_WEIGHT_REGULAR, DWRITE_FONT_STYLE_NORMAL,
        DWRITE_FONT_STRETCH_NORMAL, 16.0f, L"", fmt.GetAddressOf())));
    fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);

    TextRun run;
    run.color = 0x00FF00;
    for (int i = 0; i < tokens; ++i) {
        run.color_ranges.push_back({static_cast<uint32_t>(run.text.size()), 3,
                                    i % 2 == 0 ? 0xFF0000u : 0x0000FFu});
        run.text += L"\u2588\u2588\u2588";  // full blocks: solid pixels
        run.text += separator;
    }
    REQUIRE(SUCCEEDED(dwrite->CreateTextLayout(
        run.text.c_str(), static_cast<UINT32>(run.text.size()), fmt.Get(),
        static_cast<float>(kWidth), 20.0f, run.layout.GetAddressOf())));
    DWRITE_TEXT_METRICS tm{};
    REQUIRE(SUCCEEDED(run.layout->GetMetrics(&tm)));
    run.rect = D2D1::RectF(0, 0, static_cast<float>(kWidth), tm.height);

    LayoutDocument doc;
    LayoutBlock block;
    block.rect = run.rect;
    block.text_runs.push_back(std::move(run));
    doc.blocks.push_back(std::move(block));
    doc.total_height = tm.height;
    return doc;
}

struct Counts { int red = 0; int blue = 0; int uncolored = 0; };

// save_to_png + decode is the engine's only read-back path.
std::vector<BYTE> read_pixels(RenderEngine& engine, IWICImagingFactory* wic) {
    const std::wstring path = L"test_render_engine_" + std::to_wstring(GetCurrentProcessId()) + L".png";
    REQUIRE(SUCCEEDED(engine.save_to_png(wic, path.c_str())));
    std::vector<BYTE> px(kWidth * kHeight * 4);
    {
        ComPtr<IWICBitmapDecoder> dec;
        REQUIRE(SUCCEEDED(wic->CreateDecoderFromFilename(
            path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnLoad,
            dec.GetAddressOf())));
        ComPtr<IWICBitmapFrameDecode> frame;
        REQUIRE(SUCCEEDED(dec->GetFrame(0, frame.GetAddressOf())));
        ComPtr<IWICBitmapSource> bgra;
        REQUIRE(SUCCEEDED(WICConvertBitmapSource(GUID_WICPixelFormat32bppBGRA, frame.Get(),
                                                 bgra.GetAddressOf())));
        REQUIRE(SUCCEEDED(bgra->CopyPixels(nullptr, kWidth * 4,
                                           static_cast<UINT>(px.size()), px.data())));
    }
    DeleteFileW(path.c_str());
    return px;
}

Counts count_pixels(RenderEngine& engine, IWICImagingFactory* wic) {
    Counts c;
    const std::vector<BYTE> px = read_pixels(engine, wic);
    for (size_t i = 0; i < px.size(); i += 4) {
        const bool b = px[i] > 200, g = px[i + 1] > 200, r = px[i + 2] > 200;
        if (r && !g && !b) ++c.red;
        if (b && !g && !r) ++c.blue;
        if (g && !r && !b) ++c.uncolored;
    }
    return c;
}

struct Fixture {
    ComPtr<ID2D1Factory> d2d;
    ComPtr<IDWriteFactory> dwrite;
    ComPtr<IWICImagingFactory> wic;
    ThemeService theme;
    HRESULT co = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    Fixture() {
        REQUIRE(SUCCEEDED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, d2d.GetAddressOf())));
        REQUIRE(SUCCEEDED(DWriteCreateFactory(
            DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
            reinterpret_cast<IUnknown**>(dwrite.GetAddressOf()))));
        REQUIRE(SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                           IID_PPV_ARGS(wic.GetAddressOf()))));
    }
    ~Fixture() {
        wic.Reset();
        if (SUCCEEDED(co)) CoUninitialize();
    }
};

}  // namespace

TEST_CASE("paint: a very long tokenized line paints fast and in color") {
    Fixture f;
    RenderEngine engine(f.d2d.Get(), f.dwrite.Get(), f.theme, true);
    REQUIRE(SUCCEEDED(engine.create_bitmap_resources(f.wic.Get(), kWidth, kHeight)));
    auto doc = token_document(f.dwrite.Get(), 100'000, L' ');

    const auto t0 = std::chrono::steady_clock::now();
    REQUIRE(SUCCEEDED(engine.paint(doc, 0.0f)));
    REQUIRE(SUCCEEDED(engine.paint(doc, 0.0f)));
    const double ms = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - t0).count();
    MESSAGE("two paints of 100k ranges: " << ms << " ms");
    CHECK(ms < 5000.0);  // ~0.2 s; the quadratic version took ~15 s

    const Counts c = count_pixels(engine, f.wic.Get());
    CHECK(c.red > 500);
    CHECK(c.blue > 500);
    CHECK(c.uncolored == 0);
}

TEST_CASE("paint: a tall many-range run is colored wherever it is scrolled") {
    Fixture f;
    RenderEngine engine(f.d2d.Get(), f.dwrite.Get(), f.theme, true);
    REQUIRE(SUCCEEDED(engine.create_bitmap_resources(f.wic.Get(), kWidth, kHeight)));
    auto doc = token_document(f.dwrite.Get(), 10'000, L'\n');  // like a big code fence

    for (float frac : {0.0f, 0.5f, 0.999f, 0.25f}) {
        CAPTURE(frac);
        REQUIRE(SUCCEEDED(engine.paint(doc, frac * (doc.total_height - kHeight))));
        const Counts c = count_pixels(engine, f.wic.Get());
        CHECK(c.red > 100);
        CHECK(c.blue > 100);
        CHECK(c.uncolored == 0);
    }
}

TEST_CASE("RenderEngine: a run with many color ranges looks like one with few") {
    Fixture f;
    // Hebrew in the middle, an underline across everything, a strikethrough.
    const std::wstring text = L"int abc \u05E9\u05DC\u05D5\u05DD 42 \u05D0\u05D1 xyz";
    auto render = [&](bool dense) {
        ComPtr<IDWriteTextFormat> fmt;
        REQUIRE(SUCCEEDED(f.dwrite->CreateTextFormat(
            L"Consolas", nullptr, DWRITE_FONT_WEIGHT_REGULAR, DWRITE_FONT_STYLE_NORMAL,
            DWRITE_FONT_STRETCH_NORMAL, 16.0f, L"", fmt.GetAddressOf())));
        TextRun run;
        run.text = text;
        run.color = 0x202020;
        run.color_ranges = {{4, 9, 0xC00000}, {13, 3, 0x0000C0}};
        // Same colors again, enough times to take the other drawing path.
        while (dense && run.color_ranges.size() < 400) run.color_ranges.push_back({13, 3, 0x0000C0});
        REQUIRE(SUCCEEDED(f.dwrite->CreateTextLayout(
            text.c_str(), static_cast<UINT32>(text.size()), fmt.Get(),
            static_cast<float>(kWidth), 40.0f, run.layout.GetAddressOf())));
        run.layout->SetUnderline(TRUE, {6, 8});
        run.layout->SetStrikethrough(TRUE, {14, 6});
        run.rect = D2D1::RectF(10, 5, static_cast<float>(kWidth), 45);
        LayoutDocument doc;
        LayoutBlock block;
        block.rect = run.rect;
        block.text_runs.push_back(std::move(run));
        doc.blocks.push_back(std::move(block));
        RenderEngine engine(f.d2d.Get(), f.dwrite.Get(), f.theme, false);
        REQUIRE(SUCCEEDED(engine.create_bitmap_resources(f.wic.Get(), kWidth, kHeight)));
        REQUIRE(SUCCEEDED(engine.paint(doc, 0)));
        return read_pixels(engine, f.wic.Get());
    };
    const auto few = render(false), many = render(true);
    int different = 0;  // beyond faint antialiasing where an underline is split
    for (size_t i = 0; i < few.size(); ++i)
        if (std::abs(few[i] - many[i]) > 40) ++different;
    CHECK(different == 0);
}
