#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif

#include <windows.h>
#include <windowsx.h>
#include <shellapi.h>
#include <dwmapi.h>
#include <uxtheme.h>
#include <d2d1.h>
#include <dwrite.h>
#include <wrl/client.h>
#include <algorithm>
#include <vector>

// WLX_TRACE_TAG must be defined before any project header includes
// runtime/diagnostics/wlx_trace.h — link_actions.h transitively pulls
// it in, and the macro fallback would otherwise lock to L"wlx".
#define WLX_TRACE_TAG L"wlx-md"
#include "runtime/diagnostics/wlx_trace.h"

#include "listerplugin.h"
#include "runtime/io/file_service.h"
#include "runtime/parser/markdown_parser.h"
#include "runtime/interaction/text_selection.h"
#include "runtime/layout/layout_engine.h"
#include "runtime/render/render_engine.h"
#include "runtime/interaction/interaction_engine.h"
#include "runtime/theme/theme_service.h"
#include "runtime/cache/cache_service.h"
#include "wlx_core/abi.h"
#include "runtime/search/search_index.h"
#include "runtime/search/search_ops.h"
#include "runtime/search/search_hud.h"
#include "runtime/host/clipboard.h"
#include "runtime/host/context_menu.h"
#include "runtime/host/dark_mode.h"
#include "runtime/host/factories.h"
#include "runtime/host/async_loader.h"
#include "runtime/host/grammar_menu.h"
#include "runtime/host/hit_test.h"
#include "runtime/host/host_integration.h"
#include "runtime/host/module_path.h"
#include "runtime/host/scroll_handler.h"
#include "runtime/host/selection_helpers.h"
#include "runtime/layout/line_index.h"
#include "runtime/layout/md_materialize.h"
#include "runtime/host/goto_line.h"
#include "runtime/host/view_actions.h"
#include "runtime/host/link_actions.h"
#include "runtime/host/web_search.h"
#include "runtime/host/window_class.h"

using namespace wlx::runtime::cache;
using namespace wlx::runtime::diagnostics;
using namespace wlx::runtime::host;
using namespace wlx::runtime::interaction;
using namespace wlx::runtime::io;
using namespace wlx::runtime::layout;
using namespace wlx::runtime::parser;
using namespace wlx::runtime::render;
using namespace wlx::runtime::search;
using namespace wlx::runtime::theme;

using Microsoft::WRL::ComPtr;

namespace wlx::plugin_md::window {

// ---------- per-window state ----------

struct ViewState {
    HWND hwnd = nullptr;
    HWND parent = nullptr;
    HWND subclass_target = nullptr;  // window we subclassed (menu owner)
    bool dark_mode = false;
    bool wrap_text = false;
    std::wstring file_path;
    ParseCacheKey parse_key;     // identity of the loaded file (layout cache key)
    std::wstring pending_anchor; // "#fragment" of the followed link; applied once loaded
    int source_line_count = 0;   // cheap gutter-size estimate (source '\n' + 1)

    std::shared_ptr<Document> document;
    std::shared_ptr<LayoutDocument> layout;
    std::shared_ptr<wlx::runtime::layout::MdMaterializeCtx> md_ctx;  // non-null only for fresh (non-cache) lazy layouts
    std::unique_ptr<RenderEngine> renderer;
    std::unique_ptr<InteractionEngine> interaction;
    std::unique_ptr<SearchHud> hud;

    double scroll_y = 0;
    double max_scroll_y = 0;
    int hovered_span = -1;

    // Selection
    TextPosition sel_anchor;
    TextPosition sel_active;
    bool selecting = false;
    int hovered_code_block = -1;

    // Triple-click detection
    DWORD last_dblclk_time = 0;
    int last_dblclk_block = -1;
    int copied_code_block = -1;

    SearchIndex search_index;
    std::vector<SearchMatch> matches;
    int current_match = -1;
    SearchQuery last_query;
    bool index_dirty = true;

    wlx::runtime::host::GotoPrompt goto_prompt;

    // Async load (Lever 2): the live token is shared with in-flight parse workers
    // so a late worker can safely read generation/closed after the ViewState dies.
    std::shared_ptr<wlx::runtime::host::ViewLiveToken> live;
    uint64_t current_gen = 0;
    wlx::runtime::host::LoadState state = wlx::runtime::host::LoadState::Loading;
};

static_assert(SearchState<ViewState>);

// Process-unique message id used to hand a completed parse result from a worker
// thread back to ViewWndProc on the UI thread. RegisterWindowMessageW guarantees
// a value distinct from any other plugin's — a foreign WndProc can never mishandle
// it (it's also a runtime value, so it can't be a switch `case` label).
static UINT wm_md_parse_done() {
    static const UINT m = RegisterWindowMessageW(L"WlxListerineMd.ParseDone");
    return m;
}

// Plugin-local async parse result. Carries ONLY copyable, COM-free data: built on
// the worker thread, adopted on the UI thread. There is no shared ParseResult base
// type — each plugin has its own; the unique RegisterWindowMessageW value above
// makes cross-plugin (foreign-WndProc) delivery impossible, so no common layout is
// needed.
struct ParseResultMd {
    uint64_t generation = 0;
    std::shared_ptr<wlx::runtime::host::ViewLiveToken> live;  // same control block as the spawning view
    bool failed = false;
    wlx::runtime::io::FileIdentity identity;   // adopt recomputes ParseCacheKey + store_parse
    int source_line_count = 0;                 // counted in the worker (source '\n' + 1)
    std::shared_ptr<Document> document;
};

// ---------- globals ----------

static HMODULE g_hModule = nullptr;
static ThemeService g_theme;
static bool g_theme_loaded = false;
using wlx::runtime::host::d2d_factory;
using wlx::runtime::host::dwrite_factory;
using wlx::runtime::host::ensure_factories;
static CacheService g_cache;
static FileService g_file_service;
static std::unordered_map<HWND, ViewState*> g_views;
static ATOM g_window_class = 0;
static std::string g_default_ini_path;
static WlxCore*   g_colorizer_handle = nullptr;

// Forward decl so the HostView<ViewState> concept is satisfied at the point
// where HostIntegration<ViewState> is instantiated (below).
static void reload_view(ViewState& vs, const wchar_t* path);

static HostIntegration<ViewState> g_integration;

// ---------- helpers ----------

using wlx::runtime::host::apply_dark_mode;

static std::wstring get_module_dir() {
    return wlx::runtime::host::get_module_dir(g_hModule);
}


// Phase 4 (Task 4.9 audit): NOT lifted to runtime/host. The md and colorizer
// versions diverge — colorizer overrides the default detect_string and parses
// a [display] section that this plugin doesn't have. The shared portion
// (load TOML + set loaded flag) isn't large enough to justify the parameter
// surface a lifted version would need (filename + post-load callback).
static void ensure_theme() {
    if (!g_theme_loaded) {
        std::wstring cfg_path = get_module_dir() + L"wlx-listerine-md.toml";
        g_theme.load(cfg_path);
        g_theme_loaded = true;

        // The core DLL owns the colorizer singleton and discovers its install
        // dir via GetModuleFileNameW. Plugins just acquire a handle.
        g_colorizer_handle = wlx_core::acquire_compatible();
    }
}

static void update_scrollbar(ViewState* vs) {
    wlx::runtime::host::update_scrollbar(*vs);
}

static void do_layout(ViewState* vs) {
    if (!vs->document || !dwrite_factory()) return;

    // Use DIP width — IDWriteTextLayout measures in DIPs, not physical pixels
    float viewport_width = vs->renderer ? vs->renderer->dip_width() : 1.0f;
    const bool line_numbers = g_theme.config().line_numbers;

    // Lazy layout opt-in: build skeleton blocks (estimated rects, deferred
    // IDWriteTextLayouts) and materialize the visible window on demand in
    // WM_PAINT. Line numbers work in lazy mode: build_line_index counts hard
    // breaks from run.text (always populated eagerly) so the logical-line COUNT
    // (gutter numbers) is always exact. Off-screen line POSITIONS are estimated
    // and refine to hit-tested values once the block materializes. Consequence:
    // goto-line (Ctrl+G) to an unmaterialized target lands at an estimated Y
    // and snaps exact on arrival as the block scrolls into view.
    const bool lazy = true;  // line numbers now work in lazy mode (see build_line_index)

    // Layout cache: a full relayout (one IDWriteTextLayout per block, plus a
    // wlx_core_colorize per fenced code block) is skippable when the same file
    // is re-laid at the same width bucket/theme/dark/wrap/line-number state —
    // e.g. revisiting a file, toggling dark/wrap then back, or a resize that
    // stays in the same width bucket. The key must capture every layout-
    // affecting input (theme_hash does NOT encode dark/wrap/line_numbers).
    LayoutCacheKey lk;
    lk.parse_key = vs->parse_key;
    lk.viewport_width_bucket = CacheService::bucket_width(static_cast<int>(viewport_width));
    lk.theme_hash = g_theme.theme_hash();
    lk.dark_mode = vs->dark_mode;
    lk.wrap_text = vs->wrap_text;
    lk.line_numbers = line_numbers;

    if (auto hit = g_cache.lookup_layout(lk)) {
        vs->layout = hit;
        // cache-served layouts keep their ctx inside the materialize closure;
        // no host handle -> no eviction (memory parity with the pre-eviction behavior).
        vs->md_ctx.reset();
        vs->interaction = std::make_unique<InteractionEngine>(*vs->layout);
        update_scrollbar(vs);
        vs->index_dirty = true;
        return;
    }

    // Lay out at the CANONICAL bucket width, not the exact viewport width: the
    // key quantizes to the bucket, so the cached content must too — an exact-
    // width layout would be served to every other width in the same bucket
    // (persistent right-edge clip/blank, since entries outlive the resize).
    // bucket_width FLOORS, so the layout is never wider than the viewport;
    // the cost is a blank right strip of < 50 DIPs within a bucket (never a
    // clip). Clamped to >= 1 (bucket 0 covers degenerate viewports < 50),
    // matching the no-renderer fallback above.
    const float layout_width = std::max(1.0f, static_cast<float>(lk.viewport_width_bucket));

    LayoutEngine engine(dwrite_factory(), g_theme, vs->dark_mode, g_colorizer_handle);

    auto gutter_for = [&](int lines) -> float {
        if (!line_numbers || lines <= 0) return 0.0f;
        int digits = static_cast<int>(std::to_wstring(lines).size());
        return 16.0f + g_theme.fonts().code_size * 0.62f * digits + 8.0f;
    };

    // Single pass: size the gutter from a cheap source-line estimate. The
    // logical line count (line_tops.size(), hard breaks only) is width-
    // independent, so the gutter's digit count is stable; we only re-lay if the
    // estimate's digit count was off (rare: it straddled a power of 10). This
    // replaces the old unconditional two full layout passes.
    int est_lines = vs->source_line_count > 0 ? vs->source_line_count : 1;
    float gutter_w = gutter_for(est_lines);
    auto layout = std::make_shared<LayoutDocument>(
        engine.layout(*vs->document, layout_width, vs->wrap_text, gutter_w, lazy));
    if (auto ctx = engine.take_md_ctx()) {  // lazy only; keeps recipe-pointed Document alive
        ctx->document = vs->document;
        vs->md_ctx = ctx;
    } else {
        vs->md_ctx.reset();
    }
    wlx::runtime::layout::build_line_index(*layout);

    if (line_numbers && !layout->line_tops.empty()) {
        int real = static_cast<int>(layout->line_tops.size());
        if (std::to_wstring(real).size() != std::to_wstring(std::max(1, est_lines)).size()) {
            gutter_w = gutter_for(real);
            layout = std::make_shared<LayoutDocument>(
                engine.layout(*vs->document, layout_width, vs->wrap_text, gutter_w, lazy));
            if (auto ctx = engine.take_md_ctx()) {  // gutter-resize pass is lazy too -> required
                ctx->document = vs->document;
                vs->md_ctx = ctx;
            } else {
                vs->md_ctx.reset();
            }
            wlx::runtime::layout::build_line_index(*layout);
        }
    }

    g_cache.store_layout(lk, layout);
    vs->layout = layout;
    vs->interaction = std::make_unique<InteractionEngine>(*vs->layout);

    update_scrollbar(vs);
    vs->index_dirty = true;
}

// Build the real IDWriteTextLayout for blocks in (or just below) the viewport and
// reflow: when a materialized block's measured height differs from its estimate,
// translate all later blocks down by the delta. For eager (non-lazy) layouts
// (materialize_block == null) this is a no-op. Call before each paint.
//
// In lazy mode the line_tops COUNT is exact (build_line_index counts hard breaks
// from run.text), so gutter numbers are correct and stable; only off-screen line
// POSITIONS are estimated and refine as blocks materialize — so goto-line to an
// as-yet-unmaterialized target lands at an estimated Y and snaps exact on arrival.
static void materialize_viewport(ViewState* vs) {
    if (!vs->layout || !vs->renderer) return;
    float vp_h = vs->renderer->dip_height();
    const std::vector<wlx::runtime::layout::BlockRecipe>* recipes =
        vs->md_ctx ? &vs->md_ctx->recipes : nullptr;
    if (wlx::runtime::layout::materialize_viewport(*vs->layout, static_cast<float>(vs->scroll_y), vp_h, recipes))
        update_scrollbar(vs);                     // total_height changed -> max_scroll_y, clamp
}

static constexpr UINT_PTR TIMER_AUTOSCROLL = 1;
static constexpr UINT_PTR TIMER_COPY_FEEDBACK = 2;

// Repaint soon after a failed frame: a lost device can need a moment before a
// new render target can be created, and nothing else would invalidate the view.
static constexpr UINT_PTR TIMER_REPAINT = 3;
static constexpr UINT kRepaintDelayMs = 200;

// Jump to the "#fragment" the followed link carried, now that a layout exists.
static void apply_pending_anchor(ViewState* vs) {
    if (vs->pending_anchor.empty() || !vs->interaction) return;
    if (auto y = vs->interaction->anchor_y(vs->pending_anchor)) {
        vs->scroll_y = std::clamp<double>(*y, 0.0, vs->max_scroll_y);
        update_scrollbar(vs);
    }
    vs->pending_anchor.clear();
}

// The SINGLE load funnel (Lever 2). Runs on the UI thread. "Non-blocking" here
// means no md4c PARSE on the UI thread — a cheap stat for the parse-cache fast
// path still happens synchronously. On a cache hit we adopt inline; on a miss we
// spawn a detached worker that reads + parses off-thread and PostMessages the
// result back to ViewWndProc (wm_md_parse_done) for UI-thread adoption.
// INVARIANT: EVERY load path (ListLoadW, ListLoadNextW, reload, link ReloadDocument)
// MUST enter here, so the generation bumps (superseding stale workers) and the
// per-load state reset always happen. Do not parse/relayout a new file elsewhere.
// It always arranges a repaint (loading frame on a miss, content on a hit).
// `path` is taken BY VALUE on purpose: reload paths pass vs->file_path.c_str(),
// and the first reset below reassigns vs->file_path — a pointer parameter would
// dangle through that alias.
static void begin_async_load(ViewState* vs, std::wstring path, std::wstring anchor = {}) {
    // Bump the generation: supersede any in-flight worker for this view, and stamp
    // the live token so a running worker self-cancels at its next gate.
    vs->current_gen = ++wlx::runtime::host::g_load_gen;
    vs->live->generation.store(vs->current_gen, std::memory_order_release);
    vs->state = wlx::runtime::host::LoadState::Loading;

    // Per-load UI-side reset (same as the old load_document head). The renderer's
    // search_matches_ still holds SearchMatch objects whose block_index values
    // point into the previous file's layout; clear them so a repaint before the
    // next F7 doesn't walk them against the new layout and draw spurious rects.
    vs->file_path = std::move(path);
    vs->pending_anchor = std::move(anchor);
    vs->scroll_y = 0;
    vs->sel_anchor = TextPosition{};
    vs->sel_active = TextPosition{};
    if (vs->selecting) {   // load started mid-drag (F2): end the drag cleanly
        ReleaseCapture();
        KillTimer(vs->hwnd, TIMER_AUTOSCROLL);
    }
    vs->selecting = false;
    vs->hovered_span = -1;
    vs->hovered_code_block = -1;
    vs->copied_code_block = -1;
    vs->matches.clear();
    vs->current_match = -1;
    vs->last_query = SearchQuery{};
    vs->index_dirty = true;
    vs->goto_prompt = {};
    if (vs->renderer) vs->renderer->set_search_matches({}, -1);
    if (vs->hud) vs->hud->clear();

    // Parse-cache fast path: cheap stat (NOT a full read) -> ParseCacheKey ->
    // lookup. A hit means an instant revisit — adopt synchronously, no worker.
    if (auto id = g_file_service.identity(vs->file_path.c_str())) {
        ParseCacheKey pk;
        pk.path = id->path;
        pk.size = id->size;
        pk.mtime = id->mtime;
        pk.parser_version = MarkdownParser::parser_version();
        if (auto cached = g_cache.lookup_parse(pk)) {
            vs->parse_key = pk;
            // Cache-hit path doesn't re-read the bytes, so source_line_count can't
            // be recomputed (the Document carries no source). Reset to 0 (not the
            // previous file's stale count): do_layout's estimate then falls back to
            // 1 digit and self-corrects the gutter against the real line_tops count
            // — so the gutter width is always correct, at worst one extra relayout
            // pass on a parse-hit / layout-miss. The layout cache normally also
            // hits here (same file revisit), making source_line_count irrelevant.
            vs->source_line_count = 0;
            vs->document = cached;
            vs->state = wlx::runtime::host::LoadState::Ready;
            do_layout(vs);
            apply_pending_anchor(vs);
            InvalidateRect(vs->hwnd, nullptr, FALSE);
            return;
        }
    }

    // Miss (or stat failed) -> spawn the parse worker. The closure captures NOTHING
    // but the job: no vs, no this, no COM, no g_cache, no g_views. FileService and
    // MarkdownParser are worker-local + pure.
    auto job = std::make_unique<wlx::runtime::host::ParseJob>();
    job->path = vs->file_path;
    job->generation = vs->current_gen;
    job->live = vs->live;
    job->hwnd = vs->hwnd;
    job->done_msg = wm_md_parse_done();
    wlx::runtime::host::spawn_parse_worker<ParseResultMd>(std::move(job),
        [](const wlx::runtime::host::ParseJob& j) -> std::unique_ptr<ParseResultMd> {
            auto r = std::make_unique<ParseResultMd>();
            r->generation = j.generation;
            r->live = j.live;
            wlx::runtime::io::FileService fs;             // worker-LOCAL, stateless
            auto content = fs.read(j.path.c_str());
            if (!content) { r->failed = true; return r; }
            MarkdownParser parser;                        // worker-LOCAL, pure
            r->identity = content->identity;
            r->document = std::make_shared<Document>(
                parser.parse(content->raw_utf8.c_str(), content->raw_utf8.size()));
            r->source_line_count = static_cast<int>(std::count(
                content->raw_utf8.begin(), content->raw_utf8.end(), '\n')) + 1;
            return r;
        });
    // Worker spawned: paint the loading frame now (the fast path above invalidated
    // for its inline adopt and returned). The worker triggers the real repaint at
    // adoption. So the funnel always arranges a repaint — callers needn't.
    InvalidateRect(vs->hwnd, nullptr, FALSE);
}

// Called from HostIntegration's hook and subclass procs, so nothing may escape.
static void reload_view(ViewState& vs, const wchar_t* path) try {
    begin_async_load(&vs, path);   // funnel arranges the repaint (loading frame / inline adopt)
} catch (...) {
    WLX_TRACE(L"reload failed");
}

static_assert(HostView<ViewState>);

// ---------- WndProc ----------

static void handle_scroll(ViewState* vs, float delta) {
    wlx::runtime::host::handle_scroll(*vs, delta);
}

using wlx::runtime::host::block_text_length;
using wlx::runtime::host::hit_test_position;

using wlx::runtime::host::copy_to_clipboard;

static bool is_in_copy_button(const LayoutBlock& block, float x, float y) {
    if (block.type != BlockType::CodeFence) return false;
    // Geometry shared with RenderEngine::paint_copy_button (copy_button_rect).
    D2D1_RECT_F r = copy_button_rect(block);
    return x >= r.left && x <= r.right && y >= r.top && y <= r.bottom;
}

static void clear_selection(ViewState* vs) {
    wlx::runtime::host::clear_selection(*vs);
}

static void copy_code_block_at_index(ViewState* vs, int index) {
    if (!vs || !vs->layout) return;
    if (index < 0 || index >= static_cast<int>(vs->layout->blocks.size())) return;
    const auto& block = vs->layout->blocks[index];
    std::wstring code_text;
    for (auto& run : block.text_runs) code_text += run.text;
    copy_to_clipboard(vs->hwnd, code_text);
    vs->copied_code_block = index;
    SetTimer(vs->hwnd, TIMER_COPY_FEEDBACK, 1000, nullptr);
    InvalidateRect(vs->hwnd, nullptr, FALSE);
}

static void invoke_link_action(ViewState* vs, const InteractionEngine::LinkAction& action) {
    switch (action.action) {
    case InteractionEngine::Action::ScrollToAnchor:
        vs->scroll_y = std::clamp(action.scroll_y, 0.0, vs->max_scroll_y);
        update_scrollbar(vs);
        InvalidateRect(vs->hwnd, nullptr, FALSE);
        break;
    case InteractionEngine::Action::OpenExternal:
        wlx::runtime::host::open_external_url(action.target);
        break;
    case InteractionEngine::Action::ReloadDocument:
        if (!vs->file_path.empty()) {
            std::wstring dir = vs->file_path;
            auto fpos = dir.find_last_of(L"\\/");
            if (fpos != std::wstring::npos) dir = dir.substr(0, fpos + 1);
            const std::wstring path = dir + action.target;
            // A dead link must not replace the open document with a blank view.
            const DWORD attrs = GetFileAttributesW(path.c_str());
            if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY)) {
                WLX_TRACE(L"link target not found: %s", path.c_str());
                MessageBeep(MB_ICONWARNING);
                break;
            }
            begin_async_load(vs, path, action.fragment);
        }
        break;
    default: break;
    }
}

static LRESULT view_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* vs = reinterpret_cast<ViewState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));

    // Async parse adoption (Lever 2). wm_md_parse_done() is a runtime-registered
    // message, so it can't be a switch `case`. Always take ownership of the raw
    // Result* first (every path below frees it on scope exit), then recover the
    // live ViewState via g_views — NOT the top-of-function `vs`, which can dangle
    // for a recycled/late-dispatched message — and gate adoption on identity +
    // generation + closed via should_adopt_result.
    if (msg == wm_md_parse_done()) {
        std::unique_ptr<ParseResultMd> res(reinterpret_cast<ParseResultMd*>(lp));
        auto it = g_views.find(hwnd);
        if (it == g_views.end()) return 0;            // closed/recycled -> drop (res frees)
        ViewState* v = it->second;
        if (!wlx::runtime::host::should_adopt_result(res->live.get(), res->generation,
                                                     v->live.get(), v->current_gen))
            return 0;                                 // superseded/closed -> drop (res frees)
        // Ready means "no longer loading" — NOT "has content". On failure below we
        // leave document/layout null, so a Ready view may still have no layout; every
        // interactive handler must guard `state == Ready && layout`, not state alone.
        v->state = wlx::runtime::host::LoadState::Ready;
        if (res->failed) {
            v->document.reset();
            v->layout.reset();
            v->interaction.reset();   // references the layout just released above
            v->parse_key = {};        // don't let the previous file's key seed a lookup
            wlx::runtime::host::clear_scrollbar(*v);
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        ParseCacheKey pk;
        pk.path = res->identity.path;
        pk.size = res->identity.size;
        pk.mtime = res->identity.mtime;
        pk.parser_version = MarkdownParser::parser_version();
        v->parse_key = pk;
        g_cache.store_parse(pk, res->document);        // cache touched ONLY on the UI thread
        v->source_line_count = res->source_line_count;
        v->document = res->document;
        do_layout(v);                                  // Lever 1 lazy layout
        apply_pending_anchor(v);
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }

    switch (msg) {
    case WM_PAINT: {
        PAINTSTRUCT ps;
        BeginPaint(hwnd, &ps);
        if (vs && vs->renderer && vs->layout) {
            if (vs->renderer->needs_recreate())
                vs->renderer->create_device_resources(hwnd);
            materialize_viewport(vs);     // build visible block layouts + reflow (lazy only)
            vs->renderer->set_hovered_code_block(vs->hovered_code_block);
            vs->renderer->set_copied_code_block(vs->copied_code_block);
            auto sel_lo = std::min(vs->sel_anchor, vs->sel_active);
            auto sel_hi = std::max(vs->sel_anchor, vs->sel_active);
            HRESULT hr = vs->renderer->paint(
                *vs->layout, vs->scroll_y, sel_lo, sel_hi,
                vs->goto_prompt.active ? &vs->goto_prompt.buffer : nullptr,
                static_cast<int>(vs->layout->line_tops.size()));
            if (FAILED(hr)) SetTimer(hwnd, TIMER_REPAINT, kRepaintDelayMs, nullptr);
        } else if (vs && vs->renderer) {
            // No layout yet (async parse in flight): a themed clear, so light mode
            // doesn't flash raw black. Ready without a layout: the load failed.
            if (vs->renderer->needs_recreate())
                vs->renderer->create_device_resources(hwnd);
            HRESULT hr = vs->renderer->paint_message(
                vs->state == LoadState::Ready ? L"Cannot read this file." : L"");
            if (FAILED(hr)) SetTimer(hwnd, TIMER_REPAINT, kRepaintDelayMs, nullptr);
        }
        EndPaint(hwnd, &ps);
        return 0;
    }

    case WM_SIZE: {
        UINT w = LOWORD(lp);
        UINT h = HIWORD(lp);
        if (vs && vs->renderer && w > 0 && h > 0) {
            vs->renderer->resize(w, h);
            do_layout(vs);
            if (vs->hud) vs->hud->on_parent_resize();
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    }

    // The view is a WS_CHILD: per-monitor DPI changes arrive as
    // WM_DPICHANGED_AFTERPARENT (carries no params) — WM_DPICHANGED only goes
    // to top-level windows. Keep both cases; the body uses neither wp nor lp.
    case WM_DPICHANGED:
    case WM_DPICHANGED_AFTERPARENT: {
        if (vs && vs->renderer) {
            vs->renderer->discard_device_resources();
            vs->renderer->create_device_resources(hwnd);
            do_layout(vs);
            if (vs->hud) vs->hud->on_dpi_changed();
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    }

    case WM_VSCROLL: {
        if (!vs) break;
        float page = vs->renderer ? vs->renderer->dip_height() : 100.0f;
        float line = g_theme.fonts().body_size * g_theme.spacing().line_height_factor;

        switch (LOWORD(wp)) {
        case SB_LINEUP:    handle_scroll(vs, -line); break;
        case SB_LINEDOWN:  handle_scroll(vs, line); break;
        case SB_PAGEUP:    handle_scroll(vs, -page); break;
        case SB_PAGEDOWN:  handle_scroll(vs, page); break;
        case SB_THUMBTRACK:
        case SB_THUMBPOSITION: {
            SCROLLINFO si = {};
            si.cbSize = sizeof(si);
            si.fMask = SIF_TRACKPOS;
            GetScrollInfo(hwnd, SB_VERT, &si);
            vs->scroll_y = static_cast<double>(si.nTrackPos);
            vs->scroll_y = std::clamp(vs->scroll_y, 0.0, vs->max_scroll_y);
            update_scrollbar(vs);  // or the thumb snaps back when released
            InvalidateRect(hwnd, nullptr, FALSE);
            break;
        }
        case SB_TOP:    vs->scroll_y = 0; update_scrollbar(vs); InvalidateRect(hwnd, nullptr, FALSE); break;
        case SB_BOTTOM: vs->scroll_y = vs->max_scroll_y; update_scrollbar(vs); InvalidateRect(hwnd, nullptr, FALSE); break;
        }
        return 0;
    }

    case WM_MOUSEWHEEL: {
        if (!vs) break;
        int delta = GET_WHEEL_DELTA_WPARAM(wp);
        float line = g_theme.fonts().body_size * g_theme.spacing().line_height_factor;
        handle_scroll(vs, -static_cast<float>(delta) / 120.0f * line * 3.0f);
        return 0;
    }

    case WM_MOUSEMOVE: {
        if (!vs) break;
        // Re-arm leave tracking so hover state clears on WM_MOUSELEAVE below
        // (re-arming while already armed is a no-op).
        TRACKMOUSEEVENT tme = {};
        tme.cbSize = sizeof(tme);
        tme.dwFlags = TME_LEAVE;
        tme.hwndTrack = hwnd;
        TrackMouseEvent(&tme);
        float px = vs->renderer ? vs->renderer->pixel_to_dip_x(static_cast<float>(GET_X_LPARAM(lp)))
                                : static_cast<float>(GET_X_LPARAM(lp));
        float py = vs->renderer ? vs->renderer->pixel_to_dip_y(static_cast<float>(GET_Y_LPARAM(lp)))
                                : static_cast<float>(GET_Y_LPARAM(lp));
        float doc_x = px;
        float doc_y = static_cast<float>(py + vs->scroll_y);

        if (vs->selecting && vs->layout) {
            auto pos = hit_test_position(*vs->layout, doc_x, doc_y);
            if (pos.valid() && pos != vs->sel_active) {
                vs->sel_active = pos;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            float viewport_h = vs->renderer ? vs->renderer->dip_height() : 100.0f;
            if (py < 0 || py > viewport_h)
                SetTimer(hwnd, TIMER_AUTOSCROLL, 50, nullptr);
            else
                KillTimer(hwnd, TIMER_AUTOSCROLL);
        } else if (vs->layout) {
            // Link hover
            if (vs->interaction) {
                auto hit = vs->interaction->hit_test(doc_x, doc_y);
                int new_hover = hit.hit ? hit.span_index : -1;
                if (new_hover != vs->hovered_span) {
                    vs->hovered_span = new_hover;
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
            }
            // Code block copy button hover
            int new_code_hover = -1;
            for (int i = 0; i < static_cast<int>(vs->layout->blocks.size()); i++) {
                if (vs->layout->blocks[i].rect.top > doc_y) break;  // blocks are Y-sorted
                if (is_in_copy_button(vs->layout->blocks[i], doc_x, doc_y)) {
                    new_code_hover = i;
                    break;
                }
            }
            if (new_code_hover != vs->hovered_code_block) {
                vs->hovered_code_block = new_code_hover;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            // Cursor
            if (vs->hovered_span >= 0)
                SetCursor(LoadCursorW(nullptr, IDC_HAND));
            else if (new_code_hover >= 0)
                SetCursor(LoadCursorW(nullptr, IDC_ARROW));
            else {
                bool over_text = false;
                for (auto& block : vs->layout->blocks) {
                    if (block.rect.top > doc_y) break;              // blocks are Y-sorted
                    if (block.text_runs.empty()) continue;
                    if (doc_y >= block.rect.top && doc_y <= block.rect.bottom &&
                        doc_x >= block.rect.left && doc_x <= block.rect.right) {
                        over_text = true;
                        break;
                    }
                }
                SetCursor(LoadCursorW(nullptr, over_text ? IDC_IBEAM : IDC_ARROW));
            }
        }
        return 0;
    }

    case WM_MOUSELEAVE: {
        // Cursor left the window: WM_MOUSEMOVE no longer fires, so clear hover
        // state here (the copy button would otherwise stay lit).
        if (!vs) break;
        if (vs->hovered_span != -1 || vs->hovered_code_block != -1) {
            vs->hovered_span = -1;
            vs->hovered_code_block = -1;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    }

    case WM_LBUTTONDOWN: {
        if (!vs || vs->state != LoadState::Ready || !vs->layout) break;
        SetFocus(hwnd);
        float px = vs->renderer ? vs->renderer->pixel_to_dip_x(static_cast<float>(GET_X_LPARAM(lp)))
                                : static_cast<float>(GET_X_LPARAM(lp));
        float py = vs->renderer ? vs->renderer->pixel_to_dip_y(static_cast<float>(GET_Y_LPARAM(lp)))
                                : static_cast<float>(GET_Y_LPARAM(lp));
        float doc_y = static_cast<float>(py + vs->scroll_y);

        auto pos = hit_test_position(*vs->layout, px, doc_y);

        // Triple-click: select entire block (line/paragraph)
        if (pos.valid() && vs->last_dblclk_block >= 0 &&
            pos.block_index == vs->last_dblclk_block &&
            (GetTickCount() - vs->last_dblclk_time) < GetDoubleClickTime()) {
            int len = block_text_length(vs->layout->blocks[pos.block_index]);
            vs->sel_anchor = TextPosition{pos.block_index, 0};
            vs->sel_active = TextPosition{pos.block_index, len};
            vs->selecting = false;
            vs->last_dblclk_block = -1;
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }

        if (pos.valid()) {
            vs->sel_anchor = pos;
            vs->sel_active = pos;
            vs->selecting = true;
            SetCapture(hwnd);
        } else {
            clear_selection(vs);
        }
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }

    case WM_LBUTTONUP: {
        // Drag teardown runs BEFORE the readiness guard: a load can start
        // mid-drag (F2 reload flips state to Loading), and bailing first would
        // leave mouse capture held and the autoscroll timer armed.
        bool was_dragging = vs && vs->selecting;
        if (vs) {
            vs->selecting = false;
            ReleaseCapture();
            KillTimer(hwnd, TIMER_AUTOSCROLL);
        }
        if (!vs || vs->state != LoadState::Ready || !vs->layout) break;

        float px = vs->renderer ? vs->renderer->pixel_to_dip_x(static_cast<float>(GET_X_LPARAM(lp)))
                                : static_cast<float>(GET_X_LPARAM(lp));
        float py = vs->renderer ? vs->renderer->pixel_to_dip_y(static_cast<float>(GET_Y_LPARAM(lp)))
                                : static_cast<float>(GET_Y_LPARAM(lp));
        float doc_x = px;
        float doc_y = static_cast<float>(py + vs->scroll_y);

        // Code block copy button takes priority
        for (int i = 0; i < static_cast<int>(vs->layout->blocks.size()); i++) {
            auto& block = vs->layout->blocks[i];
            if (block.rect.top > doc_y) break;                      // blocks are Y-sorted
            if (is_in_copy_button(block, doc_x, doc_y)) {
                copy_code_block_at_index(vs, i);
                clear_selection(vs);
                return 0;
            }
        }

        // Only update active position if we were dragging (not after double-click word select)
        if (was_dragging) {
            auto pos = hit_test_position(*vs->layout, doc_x, doc_y);
            if (pos.valid()) vs->sel_active = pos;
        }

        if (vs->sel_anchor == vs->sel_active) {
            // No drag — handle links
            clear_selection(vs);
            if (vs->interaction) {
                auto hit = vs->interaction->hit_test(doc_x, doc_y);
                if (hit.hit) {
                    auto action = vs->interaction->resolve(hit.target);
                    invoke_link_action(vs, action);
                }
            }
        }
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }

    case WM_LBUTTONDBLCLK: {
        // Same readiness guard as LBUTTONDOWN/UP: during an async load the old
        // layout is still attached, and a selection built against it would
        // survive adoption as a phantom selection on the new document.
        if (!vs || vs->state != LoadState::Ready || !vs->layout) break;
        float px = vs->renderer ? vs->renderer->pixel_to_dip_x(static_cast<float>(GET_X_LPARAM(lp)))
                                : static_cast<float>(GET_X_LPARAM(lp));
        float py = vs->renderer ? vs->renderer->pixel_to_dip_y(static_cast<float>(GET_Y_LPARAM(lp)))
                                : static_cast<float>(GET_Y_LPARAM(lp));
        float doc_y = static_cast<float>(py + vs->scroll_y);

        auto pos = hit_test_position(*vs->layout, px, doc_y);
        if (pos.valid()) {
            auto& block = vs->layout->blocks[pos.block_index];
            std::wstring full;
            for (auto& run : block.text_runs) full += run.text;
            auto [ws, we] = find_word_boundaries(full, pos.char_offset);
            vs->sel_anchor = TextPosition{pos.block_index, ws};
            vs->sel_active = TextPosition{pos.block_index, we};
            vs->selecting = false;

            // Record for triple-click detection
            vs->last_dblclk_time = GetTickCount();
            vs->last_dblclk_block = pos.block_index;
        }
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }

    case WM_CAPTURECHANGED: {
        // Capture was taken away (WM_CANCELMODE, another SetCapture): end the
        // drag so `selecting` and the autoscroll timer can't outlive it. No-op
        // when we released capture ourselves (selecting is already false).
        if (vs && vs->selecting) {
            vs->selecting = false;
            KillTimer(hwnd, TIMER_AUTOSCROLL);
        }
        return 0;
    }

    case WM_CONTEXTMENU: {
        // Same readiness guard as the mouse handlers: menu actions (select all,
        // copy, link hit-tests) must not run against the old layout mid-load.
        if (!vs || vs->state != LoadState::Ready || !vs->layout) return 0;

        // Commit any in-progress drag-select.
        if (vs->selecting) {
            vs->selecting = false;
            ReleaseCapture();
            KillTimer(hwnd, TIMER_AUTOSCROLL);
        }

        // Convert screen→client→DIP→document for hit-test. lParam==(-1,-1)
        // means the menu was keyboard-invoked (Shift+F10 / menu key) and
        // there is no cursor position; in that case doc_x/doc_y stay 0
        // and we suppress hit-test-derived items below.
        POINT screen_pt = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        const bool keyboard_invoked = (screen_pt.x == -1 && screen_pt.y == -1);
        float doc_x = 0, doc_y = 0;
        if (!keyboard_invoked) {
            POINT client_pt = screen_pt;
            ScreenToClient(hwnd, &client_pt);
            doc_x = vs->renderer ? vs->renderer->pixel_to_dip_x(static_cast<float>(client_pt.x))
                                 : static_cast<float>(client_pt.x);
            float py = vs->renderer ? vs->renderer->pixel_to_dip_y(static_cast<float>(client_pt.y))
                                    : static_cast<float>(client_pt.y);
            doc_y = static_cast<float>(py + vs->scroll_y);
        }

        auto ctx = build_md_menu_context(*vs, doc_x, doc_y);
        if (keyboard_invoked) {
            // No cursor → hit-test at (0,0) would falsely match a link or
            // code block at the document origin. Suppress those items.
            ctx.link = {};
            ctx.code_block = {};
        }
        ctx.config_path = get_module_dir() + L"wlx-listerine-md.toml";

        auto result = show_context_menu(hwnd, screen_pt, ctx);

        switch (result.kind) {
        case MenuResult::Copy:
            copy_selection(*vs, hwnd);
            break;

        case MenuResult::SelectAll:
            if (select_all(*vs))
                InvalidateRect(hwnd, nullptr, FALSE);
            break;

        case MenuResult::SearchGoogle: {
            if (vs->sel_anchor.valid() && vs->sel_anchor != vs->sel_active) {
                auto lo = std::min(vs->sel_anchor, vs->sel_active);
                auto hi = std::max(vs->sel_anchor, vs->sel_active);
                auto text = extract_selected_text(*vs->layout, lo, hi);
                search_with_google(text);
            }
            break;
        }

        case MenuResult::OpenLink: {
            if (vs->interaction) {
                auto hit = vs->interaction->hit_test(doc_x, doc_y);
                if (hit.hit) {
                    auto action = vs->interaction->resolve(hit.target);
                    invoke_link_action(vs, action);
                }
            }
            break;
        }

        case MenuResult::CopyLinkAddress:
            if (!ctx.link.url.empty())
                copy_to_clipboard(hwnd, ctx.link.url);
            break;

        case MenuResult::CopyCodeBlock:
            copy_code_block_at_index(vs, result.code_block_index);
            break;

        case MenuResult::EditConfig:
            // Trusted path: plugin-computed module-dir config, never doc content.
            wlx::runtime::host::open_config_file(ctx.config_path);
            break;

        case MenuResult::SetLanguage:
        case MenuResult::None:
        default:
            break;  // markdown plugin doesn't expose Force Language
        }

        return 0;
    }

    case WM_TIMER: {
        if (wp == TIMER_REPAINT) {
            KillTimer(hwnd, TIMER_REPAINT);
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        if (wp == TIMER_AUTOSCROLL && vs && vs->selecting) {
            float line = g_theme.fonts().body_size * g_theme.spacing().line_height_factor;
            POINT pt;
            GetCursorPos(&pt);
            ScreenToClient(hwnd, &pt);
            float client_y = vs->renderer ? vs->renderer->pixel_to_dip_y(static_cast<float>(pt.y))
                                          : static_cast<float>(pt.y);
            handle_scroll(vs, client_y < 0 ? -line : line);

            if (vs->layout) {
                float doc_x = vs->renderer ? vs->renderer->pixel_to_dip_x(static_cast<float>(pt.x))
                                           : static_cast<float>(pt.x);
                float doc_y = static_cast<float>(client_y + vs->scroll_y);
                auto pos = hit_test_position(*vs->layout, doc_x, doc_y);
                if (pos.valid()) vs->sel_active = pos;
            }
            InvalidateRect(hwnd, nullptr, FALSE);
        } else if (wp == TIMER_AUTOSCROLL) {
            // Orphaned: the drag ended without WM_LBUTTONUP teardown (capture
            // lost, load started mid-drag). Stop it instead of firing forever.
            KillTimer(hwnd, TIMER_AUTOSCROLL);
        } else if (wp == TIMER_COPY_FEEDBACK && vs) {
            KillTimer(hwnd, TIMER_COPY_FEEDBACK);
            vs->copied_code_block = -1;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    }

    case WM_KEYDOWN: {
        WLX_TRACE(L"WndProc WM_KEYDOWN hwnd=%p vk=0x%X", hwnd, (unsigned)wp);
        if (!vs) break;

        // Go-to-line prompt swallows all keystrokes while active.
        if (vs->goto_prompt.active) {
            auto step = wlx::runtime::host::goto_handle_key(vs->goto_prompt, (unsigned)wp);
            if (step.action == wlx::runtime::host::GotoAction::Jump)
                wlx::runtime::host::scroll_to_line(*vs, step.line);
            else if (step.action != wlx::runtime::host::GotoAction::Ignore)
                InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }

        float page = vs->renderer ? vs->renderer->dip_height() : 100.0f;
        float line = g_theme.fonts().body_size * g_theme.spacing().line_height_factor;

        bool handled = false;

        // Ctrl+G — open the go-to-line prompt (no-op while a load is in flight;
        // a Loading view has no layout / line index to jump within).
        if (wp == 'G' && (GetKeyState(VK_CONTROL) & 0x8000) &&
            vs->state == LoadState::Ready) {
            vs->goto_prompt.active = true;
            vs->goto_prompt.buffer.clear();
            InvalidateRect(hwnd, nullptr, FALSE);
            handled = true;
        }
        // Ctrl+C — copy selection
        else if (wp == 'C' && (GetKeyState(VK_CONTROL) & 0x8000)) {
            wlx::runtime::host::copy_selection(*vs, hwnd);
            handled = true;
        }
        // Ctrl+A — select all (no-op mid-load: it would build a selection
        // against the old layout that survives adoption as a phantom).
        else if (wp == 'A' && (GetKeyState(VK_CONTROL) & 0x8000)) {
            if (vs->state == LoadState::Ready &&
                wlx::runtime::host::select_all(*vs))
                InvalidateRect(hwnd, nullptr, FALSE);
            handled = true;
        }
        // Escape — clear selection; if no selection but active matches, clear them;
        // otherwise forward to parent (Lister uses Esc to close the window).
        else if (wp == VK_ESCAPE) {
            if (vs->sel_anchor.valid()) {
                clear_selection(vs);
                InvalidateRect(hwnd, nullptr, FALSE);
                handled = true;
            } else if (!vs->matches.empty()) {
                vs->matches.clear();
                vs->current_match = -1;
                if (vs->renderer) vs->renderer->set_search_matches({}, -1);
                if (vs->hud) vs->hud->clear();
                InvalidateRect(hwnd, nullptr, FALSE);
                handled = true;
            }
            // else fall through -> forwarded to parent
        }
        else {
            switch (wp) {
            case VK_UP:    handle_scroll(vs, -line); handled = true; break;
            case VK_DOWN:  handle_scroll(vs,  line); handled = true; break;
            case VK_PRIOR: handle_scroll(vs, -page); handled = true; break;
            case VK_NEXT:  handle_scroll(vs,  page); handled = true; break;
            case VK_HOME:
                vs->scroll_y = 0;
                update_scrollbar(vs);
                InvalidateRect(hwnd, nullptr, FALSE);
                handled = true;
                break;
            case VK_END:
                vs->scroll_y = vs->max_scroll_y;
                update_scrollbar(vs);
                InvalidateRect(hwnd, nullptr, FALSE);
                handled = true;
                break;
            }
        }

        if (handled) return 0;

        // Unhandled keys fall to DefWindowProcW. TC's TranslateAccelerator runs on
        // the message loop ahead of DispatchMessage, so F5/F7/N/P/W are claimed
        // upstream and never reach this point. F2 is the exception — TC consumes
        // it before TranslateAccelerator, which is why we intercept it via the
        // WH_GETMESSAGE hook (see wlx_host_common.h). If a new accel key ever
        // reaches this branch, the trace below will surface it.
        WLX_TRACE(L"WM_KEYDOWN unhandled, falling through vk=0x%X", (unsigned)wp);
        break;
    }

    case WM_CHAR:
    case WM_SYSKEYDOWN:
        WLX_TRACE(L"WndProc %s hwnd=%p wp=0x%X",
                  wlx_trace_msg_name_(msg), hwnd, (unsigned)wp);
        break;

    case WM_COMMAND:
        // We don't normally handle WM_COMMAND — child windows don't typically
        // receive it. Logged here only to detect whether TC ever routes a menu
        // command (e.g. File > Reload) at us via the plugin window. Falls
        // through to DefWindowProcW.
        WLX_TRACE(L"WndProc WM_COMMAND hwnd=%p id=%u src=0x%X ctrl=%p",
                  hwnd, (unsigned)LOWORD(wp), (unsigned)HIWORD(wp), (HWND)lp);
        break;

    case WM_SETCURSOR:
        if (LOWORD(lp) == HTCLIENT) {
            // WM_MOUSEMOVE only sets a cursor when a layout exists; with none
            // (loading/failed) set one here rather than returning TRUE with
            // whatever cursor happened to be in effect.
            if (!vs || !vs->layout)
                SetCursor(LoadCursorW(nullptr, IDC_ARROW));
            return TRUE;
        }
        break;

    case WM_ERASEBKGND:
        return TRUE;

    case WM_NCDESTROY:
        // Clear the back-pointer so a message dispatched after ListCloseWindow has
        // already deleted the ViewState (e.g. a late wm_md_parse_done) reads a null
        // `vs` at the top instead of a dangling one. (g_views/closed already guard
        // adoption; this hardens every other branch.)
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        break;

    default:
        break;
    }

    return DefWindowProcW(hwnd, msg, wp, lp);
}

// Exceptions must not unwind into the host's message loop: that kills it.
static LRESULT CALLBACK ViewWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    try {
        return view_wnd_proc(hwnd, msg, wp, lp);
    } catch (...) {
        WLX_TRACE(L"exception in message 0x%X", msg);
        if (msg == WM_PAINT) ValidateRect(hwnd, nullptr);  // or it is re-sent forever
        return 0;
    }
}

// ---------- window class ----------

static void ensure_window_class() {
    if (g_window_class) return;
    g_window_class = wlx::runtime::host::ensure_window_class(
        g_hModule, L"WlxListerineMdView", ViewWndProc);
}

}  // namespace wlx::plugin_md::window

using namespace wlx::plugin_md::window;

// ---------- DLL entry ----------

BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID reserved) {
    switch (reason) {
    case DLL_PROCESS_ATTACH:
        g_hModule = hModule;
        DisableThreadLibraryCalls(hModule);
        SearchHud::register_class(hModule);
        break;

    case DLL_PROCESS_DETACH:
        // Signal in-flight parse workers to bail early (best-effort; they gate
        // on this before PostMessage). Detach safety does NOT rest on it:
        // pin_plugin_module_once keeps our code mapped on the FreeLibrary path,
        // and on process exit the OS terminates worker threads before detach
        // runs. We never join — the worker holds no ViewState/COM ref.
        wlx::runtime::host::g_shutting_down.store(true, std::memory_order_release);
        // DLL_PROCESS_DETACH runs under the loader lock.  COM Release() calls
        // here can deadlock (terminated threads hold locks, or DWrite shared
        // factory cleanup waits on internal state).  This applies to BOTH the
        // ExitProcess path (reserved != NULL) and the FreeLibrary path.
        //
        // Safe cleanup happens in ListCloseWindow (outside the loader lock).
        // Here we just move COM-holding objects to leaked heap allocations so
        // static destructors find empty shells.  The OS reclaims on exit;
        // FreeLibrary callers accept the leak (plugin is unloading anyway).
        wlx::runtime::host::leak_factories_on_detach();
        (void)new CacheService(std::move(g_cache));
        // ViewState* raw pointers in g_views are intentionally leaked —
        // their RenderEngine/LayoutDocument COM objects must not Release().
        g_views.clear();

        if (reserved == nullptr) {
            g_integration.emergency_cleanup();
            if (g_window_class) {
                UnregisterClassW(L"WlxListerineMdView", g_hModule);
                g_window_class = 0;
            }
            SearchHud::unregister_class(g_hModule);
        }
        break;
    }
    return TRUE;
}

static void scroll_to_match(ViewState* vs, const SearchMatch& m) {
    wlx::runtime::host::scroll_to_match(*vs, m);
}

// ---------- WLX exports ----------

extern "C" {

// Every export is a barrier: an exception escaping into Total Commander would
// terminate it.

void __stdcall ListCloseWindow(HWND ListWin);

// Body of ListLoadW. `created` lets the caller clean up after an exception.
static HWND open_view(HWND ParentWin, wchar_t* FileToLoad, int ShowFlags, HWND& created) {
    WLX_TRACE(L"ListLoadW parent=%p file=%s flags=0x%X",
              ParentWin, FileToLoad ? FileToLoad : L"(null)", ShowFlags);
    // Refuse null/empty paths — begin_async_load takes std::wstring, and
    // constructing one from null is UB. Returning null makes TC fall back to
    // its default lister.
    if (!FileToLoad || !*FileToLoad)
        return nullptr;
    ensure_factories();
    if (!d2d_factory() || !dwrite_factory())
        return nullptr;

    ensure_theme();
    ensure_window_class();

    bool dark = (ShowFlags & lcp_darkmode) != 0;
    bool wrap = (ShowFlags & lcp_wraptext) != 0;

    RECT rc;
    GetClientRect(ParentWin, &rc);

    HWND hwnd = CreateWindowExW(
        0, L"WlxListerineMdView", L"",
        WS_CHILD | WS_VISIBLE | WS_VSCROLL,
        0, 0, rc.right, rc.bottom,
        ParentWin, nullptr, g_hModule, nullptr);

    if (!hwnd) return nullptr;
    created = hwnd;

    apply_dark_mode(hwnd, dark);

    auto* vs = new ViewState{};
    vs->hwnd = hwnd;
    vs->parent = ParentWin;
    vs->dark_mode = dark;
    vs->wrap_text = wrap;
    // Liveness token: shared with every parse worker this view spawns, so a late
    // worker can read generation/closed safely after the ViewState is gone.
    vs->live = std::make_shared<wlx::runtime::host::ViewLiveToken>();

    SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(vs));
    g_views[hwnd] = vs;

    // Create render engine
    vs->renderer = std::make_unique<RenderEngine>(
        d2d_factory(), dwrite_factory(), g_theme, dark);
    vs->renderer->create_device_resources(hwnd);

    // Create search HUD (initially hidden)
    vs->hud = std::make_unique<SearchHud>(
        hwnd, d2d_factory(), dwrite_factory(), g_theme, dark);
    vs->hud->on_navigate = [vs](bool backwards) {
        if (vs->matches.empty() || !vs->layout) return;
        SearchQuery q = vs->last_query;
        q.backwards = backwards;
        auto r = search_step(*vs, q, /*findfirst=*/false);
        if (!r.has_match) return;
        scroll_to_match(vs, vs->matches[r.cursor]);
        if (vs->renderer) vs->renderer->set_search_matches(vs->matches, r.cursor);
        vs->hud->update(r.cursor + 1, static_cast<int>(vs->matches.size()));
        InvalidateRect(vs->hwnd, nullptr, FALSE);
    };

    // Kick off the async load (returns immediately; parse runs off the UI thread,
    // adopted via wm_md_parse_done). The cache fast path adopts inline. The funnel
    // arranges the repaint (loading frame on a miss, content on a hit).
    begin_async_load(vs, FileToLoad);

    g_integration.attach(vs, ParentWin);

    return hwnd;
}

HWND __stdcall ListLoadW(HWND ParentWin, wchar_t* FileToLoad, int ShowFlags) {
    HWND created = nullptr;
    try {
        return open_view(ParentWin, FileToLoad, ShowFlags, created);
    } catch (...) {
        if (created) ListCloseWindow(created);
        return nullptr;  // TC falls back to its own lister
    }
}

int __stdcall ListLoadNextW(HWND ParentWin, HWND PluginWin, wchar_t* FileToLoad, int ShowFlags) try {
    WLX_TRACE(L"ListLoadNextW parent=%p plugin=%p file=%s flags=0x%X",
              ParentWin, PluginWin, FileToLoad ? FileToLoad : L"(null)", ShowFlags);
    // Same null/empty gate as ListLoadW; LISTPLUGIN_ERROR makes TC close this
    // instance and pick another handler.
    if (!FileToLoad || !*FileToLoad)
        return LISTPLUGIN_ERROR;
    auto it = g_views.find(PluginWin);
    if (it == g_views.end()) return LISTPLUGIN_ERROR;

    auto* vs = it->second;
    bool new_dark = (ShowFlags & lcp_darkmode) != 0;
    bool new_wrap = (ShowFlags & lcp_wraptext) != 0;

    if (new_dark != vs->dark_mode) {
        vs->dark_mode = new_dark;
        vs->renderer->set_dark_mode(new_dark);
        if (vs->hud) vs->hud->set_dark_mode(new_dark);
        apply_dark_mode(vs->hwnd, new_dark);
    }
    vs->wrap_text = new_wrap;

    begin_async_load(vs, FileToLoad);   // funnel arranges the repaint

    return LISTPLUGIN_OK;
} catch (...) {
    return LISTPLUGIN_ERROR;
}

void __stdcall ListCloseWindow(HWND ListWin) try {
    WLX_TRACE(L"ListCloseWindow hwnd=%p", ListWin);
    auto it = g_views.find(ListWin);
    if (it != g_views.end()) {
        ViewState* vs = it->second;
        g_integration.detach(vs);          // must come before delete
        g_views.erase(it);                 // erase BEFORE delete: adopt's g_views.find
                                           // can never see a being-deleted entry
        vs->live->closed.store(true, std::memory_order_release);  // in-flight worker self-cancels
        // Workers gate on live->generation (never the global), so stamp the
        // bumped value into the token: a worker that hasn't started its parse
        // yet sees a stale generation and skips the work entirely.
        vs->live->generation.store(++wlx::runtime::host::g_load_gen,
                                   std::memory_order_release);
        // A result posted before `closed` was set above would be discarded by
        // DestroyWindow WITHOUT freeing its lParam payload — drain and free it
        // now. Residual race: a worker that passed its closed-gate just before
        // the store can still post after this drain; that one result leaks
        // (plain heap, no COM) — accepted.
        MSG m;
        while (PeekMessageW(&m, ListWin, wm_md_parse_done(), wm_md_parse_done(), PM_REMOVE))
            delete reinterpret_cast<ParseResultMd*>(m.lParam);
        SetWindowLongPtrW(ListWin, GWLP_USERDATA, 0);  // clear back-pointer before delete
        delete vs;
    }
    DestroyWindow(ListWin);
} catch (...) {
}

void __stdcall ListGetDetectString(char* DetectString, int maxlen) try {
    ensure_theme();
    const auto& ds = g_theme.config().detect_string;

    // Convert wstring to narrow ANSI for TC
    int len = WideCharToMultiByte(CP_ACP, 0, ds.c_str(), static_cast<int>(ds.size()),
                                   DetectString, maxlen - 1, nullptr, nullptr);
    DetectString[len] = '\0';
} catch (...) {
    if (maxlen > 0) DetectString[0] = '\0';
}

int __stdcall ListSendCommand(HWND ListWin, int Command, int Parameter) try {
    WLX_TRACE(L"ListSendCommand hwnd=%p cmd=%d param=%d", ListWin, Command, Parameter);
    auto it = g_views.find(ListWin);
    if (it == g_views.end()) return LISTPLUGIN_ERROR;

    auto* vs = it->second;

    switch (Command) {
    case lc_copy:
        return copy_selection(*vs, vs->hwnd) ? LISTPLUGIN_OK : LISTPLUGIN_ERROR;

    case lc_selectall:
        if (vs->state != LoadState::Ready || !select_all(*vs)) return LISTPLUGIN_ERROR;
        InvalidateRect(vs->hwnd, nullptr, FALSE);
        return LISTPLUGIN_OK;

    case lc_newparams: {
        bool new_dark = (Parameter & lcp_darkmode) != 0;
        bool new_wrap = (Parameter & lcp_wraptext) != 0;
        bool need_relayout = false;
        if (new_dark != vs->dark_mode) {
            vs->dark_mode = new_dark;
            vs->renderer->set_dark_mode(new_dark);
            if (vs->hud) vs->hud->set_dark_mode(new_dark);
            apply_dark_mode(vs->hwnd, new_dark);
            need_relayout = true;
        }
        if (new_wrap != vs->wrap_text) {
            vs->wrap_text = new_wrap;
            need_relayout = true;
        }
        if (need_relayout) {
            do_layout(vs);
            InvalidateRect(vs->hwnd, nullptr, FALSE);
        }
        return LISTPLUGIN_OK;
    }

    case lc_setpercent: {
        if (vs->layout && vs->max_scroll_y > 0) {
            float pct = static_cast<float>(Parameter) / 100.0f;
            vs->scroll_y = std::clamp(pct * vs->max_scroll_y, 0.0, vs->max_scroll_y);
            update_scrollbar(vs);
            InvalidateRect(vs->hwnd, nullptr, FALSE);
        }
        return LISTPLUGIN_OK;
    }

    default:
        return LISTPLUGIN_ERROR;
    }
} catch (...) {
    return LISTPLUGIN_ERROR;
}

int __stdcall ListSearchTextW(HWND ListWin, wchar_t* SearchString, int SearchParameter) try {
    WLX_TRACE(L"ListSearchTextW hwnd=%p needle=%s param=0x%X",
              ListWin, SearchString ? SearchString : L"(null)", SearchParameter);
    auto it = g_views.find(ListWin);
    if (it == g_views.end()) return LISTPLUGIN_ERROR;
    if (!SearchString || !*SearchString) return LISTPLUGIN_ERROR;

    auto* vs = it->second;
    if (vs->state != LoadState::Ready || !vs->layout) return LISTPLUGIN_ERROR;

    SearchQuery q;
    q.needle       = SearchString;
    q.match_case   = (SearchParameter & lcs_matchcase)  != 0;
    q.whole_words  = (SearchParameter & lcs_wholewords) != 0;
    q.backwards    = (SearchParameter & lcs_backwards)  != 0;
    const bool findfirst = (SearchParameter & lcs_findfirst) != 0;

    auto r = search_step(*vs, q, findfirst);
    if (!r.has_match) {
        if (vs->renderer) vs->renderer->set_search_matches({}, -1);
        if (vs->hud) vs->hud->update(0, 0);
        InvalidateRect(vs->hwnd, nullptr, FALSE);
        return LISTPLUGIN_ERROR;
    }
    scroll_to_match(vs, vs->matches[r.cursor]);
    if (vs->renderer) vs->renderer->set_search_matches(vs->matches, r.cursor);
    if (vs->hud) vs->hud->update(r.cursor + 1, static_cast<int>(vs->matches.size()));
    InvalidateRect(vs->hwnd, nullptr, FALSE);
    return LISTPLUGIN_OK;
} catch (...) {
    return LISTPLUGIN_ERROR;
}

void __stdcall ListSetDefaultParams(ListDefaultParamStruct* dps) try {
    WLX_TRACE(L"ListSetDefaultParams dps=%p size=%d", dps, dps ? dps->size : -1);
    if (dps && dps->size >= sizeof(ListDefaultParamStruct)) {
        g_default_ini_path = dps->DefaultIniName;
    }
} catch (...) {
}

} // extern "C"
