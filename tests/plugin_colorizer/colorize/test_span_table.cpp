// tests/plugin_colorizer/colorize/test_span_table.cpp
#include <doctest/doctest.h>

#include "plugin_colorizer/colorize/span_table.h"

using wlx::core::colorizer::ColorSpan;
using wlx::core::colorizer::ColorizeResult;
using wlx::plugin_colorizer::colorize::SpanTable;

static ColorSpan span(uint32_t start, uint32_t len, uint32_t color = 0xABCDEF) {
    ColorSpan s;
    s.start = start;
    s.length = len;
    s.color = color;
    return s;
}

TEST_CASE("span table: append + slice round-trips a single chunk") {
    SpanTable t;
    ColorizeResult chunk;
    chunk.spans = {span(0, 5), span(10, 4), span(20, 6)};
    t.append_chunk(chunk, 0, 30);
    CHECK(t.swept_hi() == 30);
    CHECK(t.size() == 3);
    auto all = t.slice(0, 30);
    REQUIRE(all.spans.size() == 3);
    CHECK(all.spans[1].start == 10);
}

TEST_CASE("span table: boundary-crossing span is not duplicated across chunks") {
    // highlight_range returns every span OVERLAPPING the window, so a span
    // crossing a chunk edge comes back from BOTH chunks. append_chunk keeps
    // only spans whose START is inside the chunk window.
    SpanTable t;
    ColorizeResult c1;
    c1.spans = {span(0, 5), span(28, 10)};   // 28..38 crosses the 0..30 edge
    t.append_chunk(c1, 0, 30);
    ColorizeResult c2;
    c2.spans = {span(28, 10), span(40, 3)};  // 28-starter repeats; must be dropped
    t.append_chunk(c2, 30, 60);
    CHECK(t.size() == 3);
    auto s = t.slice(0, 60);
    REQUIRE(s.spans.size() == 3);
    CHECK(s.spans[1].start == 28);
    CHECK(s.spans[2].start == 40);
}

TEST_CASE("span table: slice includes the predecessor span overlapping lo") {
    SpanTable t;
    ColorizeResult chunk;
    chunk.spans = {span(0, 5), span(8, 10), span(30, 2)};  // 8..18 overlaps lo=12
    t.append_chunk(chunk, 0, 40);
    auto s = t.slice(12, 31);
    REQUIRE(s.spans.size() == 2);
    CHECK(s.spans[0].start == 8);
    CHECK(s.spans[1].start == 30);
}

TEST_CASE("span table: slice excludes spans entirely outside [lo,hi)") {
    SpanTable t;
    ColorizeResult chunk;
    chunk.spans = {span(0, 5), span(10, 5), span(20, 5)};
    t.append_chunk(chunk, 0, 30);
    CHECK(t.slice(5, 10).spans.empty());     // gap between spans
    CHECK(t.slice(25, 30).spans.empty());    // past the last span end
    auto s = t.slice(10, 11);
    REQUIRE(s.spans.size() == 1);
    CHECK(s.spans[0].start == 10);
}

TEST_CASE("span table: completeness watermark") {
    SpanTable t;
    CHECK(t.complete(0));          // empty file is trivially complete
    CHECK(!t.complete(100));
    t.append_chunk({}, 0, 60);     // chunk with no spans still advances the watermark
    CHECK(t.swept_hi() == 60);
    CHECK(!t.complete(100));
    t.append_chunk({}, 60, 100);
    CHECK(t.complete(100));
    t.clear();
    CHECK(!t.complete(100));
    CHECK(t.size() == 0);
}
