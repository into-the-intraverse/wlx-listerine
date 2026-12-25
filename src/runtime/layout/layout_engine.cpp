#include "runtime/layout/layout_engine.h"
#include "runtime/layout/code_fence_layout.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <algorithm>
#include <cwctype>
#include <cmath>

namespace wlx::runtime::layout {

using namespace wlx::runtime::parser;
using namespace wlx::runtime::theme;

// Nested lists and quotes stop indenting when less than this would be left for
// the text, so deep nesting in a narrow window stays readable.
constexpr float kMinTextWidth = 120.0f;

static float limit_indent(float indented, float left, float right) {
    return std::max(left, std::min(indented, right - kMinTextWidth));
}

static const float kHeadingSizes[] = {28.0f, 24.0f, 20.0f, 17.0f, 14.0f, 12.0f};

LayoutEngine::LayoutEngine(IDWriteFactory* dwrite, const ThemeService& theme, bool dark_mode,
                           WlxCore* core)
    : dwrite_(dwrite)
    , theme_(theme)
    , colors_(theme.palette(dark_mode))
    , spacing_(theme.spacing())
    , fonts_(theme.fonts())
    , core_(core)
    , dark_mode_(dark_mode) {
    // Create cached text formats
    dwrite_->CreateTextFormat(
        fonts_.body_family.c_str(), nullptr,
        DWRITE_FONT_WEIGHT_REGULAR, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
        fonts_.body_size, L"", body_format_.GetAddressOf());

    dwrite_->CreateTextFormat(
        fonts_.code_family.c_str(), nullptr,
        DWRITE_FONT_WEIGHT_REGULAR, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
        fonts_.code_size, L"", code_format_.GetAddressOf());

    if (body_format_) {
        body_format_->SetLineSpacing(DWRITE_LINE_SPACING_METHOD_UNIFORM,
                                     fonts_.body_size * spacing_.line_height_factor,
                                     fonts_.body_size * spacing_.line_height_factor * 0.8f);
        body_format_->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
    }
    if (code_format_) {
        code_format_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    }
}

ComPtr<IDWriteTextFormat> LayoutEngine::get_body_format(float size) {
    if (std::abs(size - fonts_.body_size) < 0.1f && body_format_)
        return body_format_;

    ComPtr<IDWriteTextFormat> fmt;
    dwrite_->CreateTextFormat(
        fonts_.body_family.c_str(), nullptr,
        DWRITE_FONT_WEIGHT_REGULAR, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
        size, L"", fmt.GetAddressOf());
    if (fmt)
        fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
    return fmt;
}

ComPtr<IDWriteTextFormat> LayoutEngine::get_code_format(float size) {
    if (std::abs(size - fonts_.code_size) < 0.1f && code_format_)
        return code_format_;

    ComPtr<IDWriteTextFormat> fmt;
    dwrite_->CreateTextFormat(
        fonts_.code_family.c_str(), nullptr,
        DWRITE_FONT_WEIGHT_REGULAR, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
        size, L"", fmt.GetAddressOf());
    if (fmt)
        fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    return fmt;
}

// ---------- slugify ----------

std::wstring LayoutEngine::slugify(const std::vector<InlineNode>& inlines) {
    // Filter characters straight into the slug — same per-character mapping the
    // old two-pass version applied (break -> space -> '-'), without the
    // intermediate concatenated `text` wstring.
    std::wstring slug;
    auto emit = [&](wchar_t c) {
        if (c == L' ' || c == L'\t')
            slug += L'-';
        else if (iswalnum(c) || c == L'-' || c == L'_')
            slug += static_cast<wchar_t>(towlower(c));
    };
    for (auto& n : inlines) {
        if (n.type == InlineType::SoftBreak || n.type == InlineType::HardBreak)
            emit(L' ');
        else
            for (wchar_t c : n.text) emit(c);
    }

    // Remove leading/trailing hyphens
    while (!slug.empty() && slug.front() == L'-') slug.erase(slug.begin());
    while (!slug.empty() && slug.back() == L'-') slug.pop_back();

    return slug;
}

// ---------- create_text_layout ----------

LayoutEngine::TextLayoutResult LayoutEngine::create_text_layout(
    const std::vector<InlineNode>& inlines, float max_width, uint32_t default_color,
    IDWriteTextFormat* format, bool force_bold, DWRITE_TEXT_ALIGNMENT alignment) {
    IDWriteTextFormat* fmt = format ? format : body_format_.Get();
    return build_inline_layout(dwrite_, inlines, max_width, default_color, fmt,
                               force_bold, fonts_, colors_, alignment);
}

// ---------- layout entry point ----------

LayoutDocument LayoutEngine::layout(const Document& doc, float viewport_width, bool wrap_code,
                                    float gutter_width, bool lazy) {
    result_ = LayoutDocument{};
    result_.viewport_width = viewport_width;
    result_.gutter_width = gutter_width;
    wrap_code_ = wrap_code;
    lazy_ = lazy;

    if (lazy_) {
        md_ctx_ = std::make_shared<MdMaterializeCtx>();
        md_ctx_->dwrite = dwrite_;
        md_ctx_->fonts = fonts_;
        md_ctx_->colors = colors_;
        md_ctx_->body_format = body_format_;
        md_ctx_->code_format = code_format_;
        md_ctx_->core = core_;
        md_ctx_->dark_mode = dark_mode_;
        md_ctx_->default_language = theme_.config().code_default_language;
        md_ctx_->recipes.reserve(doc.blocks.size());
        // NOTE: md_ctx_->document is set by the host via take_md_ctx() after this
        // returns — the engine does not own a shared_ptr<Document>.
        code_unit_lh_ = 0.0f;  // reset per layout
    }

    float content_padding = 16.0f;
    float y = content_padding;
    float left = (gutter_width > 0.0f) ? gutter_width : content_padding;
    float right = viewport_width - content_padding;

    layout_blocks(doc.blocks, y, left, right, 0);

    if (lazy_) {
        auto ctx = md_ctx_;
        result_.materialize_block = [ctx](LayoutBlock& lb, int idx) {
            md_materialize(*ctx, lb, idx);
        };
    }

    result_.total_height = y + content_padding;
    return std::move(result_);
}

void LayoutEngine::layout_block_dispatch(const BlockNode& block, float& y,
                                          float left, float right, int list_depth) {
    switch (block.type) {
    case BlockType::Heading:
        layout_heading(block, y, left, right);
        break;
    case BlockType::Paragraph:
        layout_paragraph(block, y, left, right);
        break;
    case BlockType::List:
        layout_list(block, y, left, right, list_depth);
        break;
    case BlockType::BlockQuote:
        layout_blockquote(block, y, left, right);
        break;
    case BlockType::HorizontalRule:
        layout_hr(y, left, right);
        break;
    case BlockType::CodeFence:
        layout_code_fence(block, y, left, right);
        break;
    case BlockType::Table:
        layout_table(block, y, left, right);
        break;
    default:
        // ListItem, TaskList, TableRow, TableCell handled by parent
        break;
    }
}

void LayoutEngine::layout_blocks(const std::vector<BlockNode>& blocks, float& y,
                                  float left, float right, int list_depth) {
    for (auto& block : blocks) {
        if (lazy_ && emit_lazy_block(block, y, left, right))
            continue;  // emitted a lazy skeleton + recipe
        layout_block_dispatch(block, y, left, right, list_depth);
        // Eager top-level blocks (list/quote/table/HR) may push >1 block; keep
        // recipes index-aligned with result_.blocks (None for eager blocks).
        if (lazy_ && md_ctx_ && md_ctx_->recipes.size() < result_.blocks.size())
            md_ctx_->recipes.resize(result_.blocks.size());
    }
}

// ---------- lazy estimate pass ----------

float LayoutEngine::code_unit_line_height() {
    if (code_unit_lh_ > 0.0f) return code_unit_lh_;
    code_unit_lh_ = fonts_.code_size * 1.3f;  // fallback estimate if the probe fails
    ComPtr<IDWriteTextLayout> probe;
    dwrite_->CreateTextLayout(L"X", 1, code_format_.Get(), 1000.0f, 1000.0f, probe.GetAddressOf());
    if (probe) {
        DWRITE_TEXT_METRICS m;
        probe->GetMetrics(&m);
        if (m.height > 0) code_unit_lh_ = m.height;
    }
    return code_unit_lh_;
}

bool LayoutEngine::emit_lazy_block(const BlockNode& block, float& y, float left, float right) {
    const float lh = fonts_.body_size * spacing_.line_height_factor;
    // ~0.5 em average glyph advance for body text — a rough estimate only; the
    // real wrapped height replaces it when the block is materialized.
    const float avg_body = fonts_.body_size * 0.5f;
    auto concat = [](const std::vector<InlineNode>& ins) {
        std::wstring s;
        for (auto& n : ins) {
            if (n.type == InlineType::SoftBreak) s += L' ';
            else if (n.type == InlineType::HardBreak) s += L'\n';
            else s += n.text;
        }
        return s;
    };
    auto push_recipe = [&](BlockRecipe&& rcp) {
        md_ctx_->recipes.resize(result_.blocks.size() + 1);
        md_ctx_->recipes[result_.blocks.size()] = std::move(rcp);
    };

    if (block.type == BlockType::Paragraph) {
        // Mirrors layout_paragraph()'s spacing/structure (estimate only).
        std::wstring text = concat(block.inlines);
        float max_width = right - left;
        float est_h = estimate_inline_height(static_cast<int>(text.size()), avg_body, max_width, lh);
        LayoutBlock lb;
        lb.type = BlockType::Paragraph;
        lb.rect = D2D1::RectF(left, y, right, y + est_h);
        TextRun run; run.text = std::move(text); run.rect = lb.rect; run.color = colors_.text;
        lb.text_runs.push_back(std::move(run));
        BlockRecipe rcp;
        rcp.kind = BlockRecipe::Kind::Inline;
        rcp.inlines = &block.inlines; rcp.max_width = max_width;
        rcp.default_color = colors_.text; rcp.force_bold = false;
        rcp.left = left; rcp.right = right;
        push_recipe(std::move(rcp));
        y += est_h + spacing_.paragraph_spacing;
        result_.blocks.push_back(std::move(lb));
        return true;
    }

    if (block.type == BlockType::Heading) {
        // Mirrors layout_heading()'s spacing/structure (estimate only).
        int level = std::clamp(block.heading_level, 1, 6);
        float font_size = kHeadingSizes[level - 1];
        auto fmt = get_body_format(font_size);
        // Match eager layout_heading: bail on a null format BEFORE advancing y, so
        // the eager fallback (which advances y then bails) doesn't double-count
        // heading_spacing_above. (Format creation effectively never fails here.)
        if (!fmt) return false;
        y += spacing_.heading_spacing_above;
        float head_lh = font_size * spacing_.line_height_factor;
        std::wstring text = concat(block.inlines);
        float max_width = right - left;
        float est_h = estimate_inline_height(static_cast<int>(text.size()),
                                             font_size * 0.55f,  // ~0.55 em avg advance (estimate)
                                             max_width, head_lh);
        LayoutBlock lb;
        lb.type = BlockType::Heading; lb.heading_level = level;
        lb.rect = D2D1::RectF(left, y, right, y + est_h);
        if (level <= 2) { lb.has_bottom_rule = true; lb.bottom_rule_color = colors_.rule; }
        TextRun run; run.text = std::move(text); run.rect = lb.rect; run.color = colors_.heading;
        lb.text_runs.push_back(std::move(run));
        std::wstring slug = slugify(block.inlines);
        if (!slug.empty())
            result_.anchors.push_back({slug, y, static_cast<int>(result_.blocks.size())});
        BlockRecipe rcp;
        rcp.kind = BlockRecipe::Kind::Inline;
        rcp.inlines = &block.inlines; rcp.max_width = max_width;
        rcp.default_color = colors_.heading; rcp.force_bold = true;
        rcp.format = fmt; rcp.left = left; rcp.right = right;
        push_recipe(std::move(rcp));
        y += est_h + spacing_.heading_spacing_below;
        result_.blocks.push_back(std::move(lb));
        return true;
    }

    if (block.type == BlockType::CodeFence) {
        // Mirrors layout_code_fence()'s spacing/structure (estimate only).
        float padding = spacing_.code_padding;
        std::wstring code_text;
        for (auto& n : block.inlines) code_text += n.text;
        if (!code_text.empty() && code_text.back() == L'\n') code_text.pop_back();
        int line_count = 1 + static_cast<int>(std::count(code_text.begin(), code_text.end(), L'\n'));
        float code_lh = code_unit_line_height();
        float est_h = estimate_code_fence_height(line_count, code_lh, padding);
        LayoutBlock lb;
        lb.type = BlockType::CodeFence;
        lb.rect = D2D1::RectF(left, y, right, y + est_h);
        lb.has_background = true; lb.background_color = colors_.code_bg;
        TextRun run; run.text = code_text;
        run.rect = D2D1::RectF(left + padding, y + padding, right - padding, y + est_h - padding);
        run.color = colors_.text; run.is_code = true;
        lb.text_runs.push_back(std::move(run));
        BlockRecipe rcp;
        rcp.kind = BlockRecipe::Kind::CodeFence;
        rcp.code_text = std::move(code_text);
        for (wchar_t wc : block.code_language) rcp.code_language += static_cast<char>(wc);
        rcp.wrap_code = wrap_code_;
        rcp.code_left = left; rcp.code_right = right; rcp.code_padding = padding;
        push_recipe(std::move(rcp));
        y += est_h + spacing_.paragraph_spacing;
        result_.blocks.push_back(std::move(lb));
        return true;
    }

    return false;  // List / BlockQuote / Table / HR -> eager
}

void LayoutEngine::set_eager_inline_recipe(const std::vector<InlineNode>* inlines,
        float max_width, uint32_t default_color, bool force_bold,
        ComPtr<IDWriteTextFormat> format, DWRITE_TEXT_ALIGNMENT alignment) {
    if (!lazy_ || !md_ctx_) return;
    // The block was just pushed; recipes.back() is its index-aligned slot. resize
    // fills any preceding eager blocks that took no recipe (no layout) with None.
    md_ctx_->recipes.resize(result_.blocks.size());
    BlockRecipe& rcp = md_ctx_->recipes.back();
    rcp.kind = BlockRecipe::Kind::InlineFixed;
    rcp.inlines = inlines;
    rcp.max_width = max_width;
    rcp.default_color = default_color;
    rcp.force_bold = force_bold;
    rcp.format = std::move(format);
    rcp.alignment = alignment;
}

// ---------- heading ----------

void LayoutEngine::layout_heading(const BlockNode& node, float& y, float left, float right) {
    y += spacing_.heading_spacing_above;

    int level = std::clamp(node.heading_level, 1, 6);
    float font_size = kHeadingSizes[level - 1];

    auto fmt = get_body_format(font_size);
    if (!fmt) return;

    float max_width = right - left;
    // force_bold=true bolds the whole heading inside create_text_layout, before
    // it measures and computes span/code-background rects — so those rects match
    // the bold glyph positions (height/width also reflect the bold layout).
    auto tlr = create_text_layout(node.inlines, max_width, colors_.heading, fmt.Get(),
                                  /*force_bold=*/true);
    if (!tlr.layout) return;

    LayoutBlock lb;
    lb.type = BlockType::Heading;
    lb.heading_level = level;
    lb.rect = D2D1::RectF(left, y, right, y + tlr.height);

    TextRun run;
    run.text = std::move(tlr.full_text);
    run.rect = lb.rect;
    run.layout = tlr.layout;
    run.color = colors_.heading;
    run.color_ranges = std::move(tlr.color_ranges);
    run.code_bg_rects = std::move(tlr.code_bg_rects);
    lb.text_runs.push_back(std::move(run));

    // Offset interactive span rects to document coordinates and append.
    for (auto& s : tlr.spans) {
        s.rect.left  += left;
        s.rect.right += left;
        s.rect.top   += y;
        s.rect.bottom += y;
        lb.spans.push_back(std::move(s));
    }

    // H1/H2 bottom border
    if (level <= 2) {
        lb.has_bottom_rule = true;
        lb.bottom_rule_color = colors_.rule;
    }

    // Anchor — record the owning block index (the block pushed below) so lazy
    // reflow can re-derive y_offset; eager headings inside a lazy document take
    // this path too and would otherwise go stale once earlier blocks reflow.
    std::wstring slug = slugify(node.inlines);
    if (!slug.empty()) {
        result_.anchors.push_back({slug, y, static_cast<int>(result_.blocks.size())});
    }

    y += tlr.height + spacing_.heading_spacing_below;
    result_.blocks.push_back(std::move(lb));
    // Eager (nested) heading inside a lazy doc -> make it evictable.
    set_eager_inline_recipe(&node.inlines, max_width, colors_.heading, /*force_bold=*/true,
                            fmt, DWRITE_TEXT_ALIGNMENT_LEADING);
}

// ---------- paragraph ----------

void LayoutEngine::layout_paragraph(const BlockNode& node, float& y, float left, float right) {
    float max_width = right - left;
    auto tlr = create_text_layout(node.inlines, max_width, colors_.text);
    if (!tlr.layout) return;

    LayoutBlock lb;
    lb.type = BlockType::Paragraph;
    lb.rect = D2D1::RectF(left, y, right, y + tlr.height);

    TextRun run;
    run.text = std::move(tlr.full_text);
    run.rect = lb.rect;
    run.layout = tlr.layout;
    run.color = colors_.text;
    run.color_ranges = std::move(tlr.color_ranges);
    run.code_bg_rects = std::move(tlr.code_bg_rects);
    lb.text_runs.push_back(std::move(run));

    // Offset interactive span rects to document coordinates
    for (auto& s : tlr.spans) {
        s.rect.left += left;
        s.rect.right += left;
        s.rect.top += y;
        s.rect.bottom += y;
        lb.spans.push_back(std::move(s));
    }

    y += tlr.height + spacing_.paragraph_spacing;
    result_.blocks.push_back(std::move(lb));
    // Eager (nested) paragraph inside a lazy doc -> make it evictable.
    set_eager_inline_recipe(&node.inlines, max_width, colors_.text, /*force_bold=*/false,
                            nullptr, DWRITE_TEXT_ALIGNMENT_LEADING);
}

// ---------- list ----------

void LayoutEngine::layout_list(const BlockNode& node, float& y, float left, float right,
                                int list_depth) {
    bool ordered = (node.list_style == ListStyle::Ordered);
    int counter = node.list_start;

    for (auto& child : node.children) {
        if (child.type == BlockType::ListItem || child.type == BlockType::TaskList) {
            layout_list_item(child, y, left, right, list_depth, ordered, counter);
        }
    }
}

void LayoutEngine::layout_list_item(const BlockNode& node, float& y, float left, float right,
                                     int list_depth, bool ordered, int& counter) {
    float indent = limit_indent(left + spacing_.list_indent * (list_depth + 1), left, right);
    float bullet_x = indent - spacing_.list_indent * 0.75f;

    // Bullet/number text
    std::wstring bullet;
    if (node.type == BlockType::TaskList) {
        bullet = node.task_checked ? L"\u2611 " : L"\u2610 ";
    } else if (ordered) {
        bullet = std::to_wstring(counter) + L". ";
        counter++;
    } else {
        bullet = L"\u2022 ";
    }

    // For loose lists, node.inlines is empty and content is in child Paragraphs.
    // Use a leading child paragraph's inlines for the bullet line. Only the
    // first child qualifies: pulling a later one up would render it above the
    // heading / code fence / table it follows.
    const std::vector<InlineNode>* first_inlines = &node.inlines;
    size_t first_child_consumed = node.children.size();  // sentinel: none consumed
    if (node.inlines.empty() && !node.children.empty() &&
        node.children[0].type == BlockType::Paragraph) {
        first_inlines = &node.children[0].inlines;
        first_child_consumed = 0;
    }

    // Layout inline content
    float max_width = right - indent;
    auto tlr = create_text_layout(*first_inlines, max_width, colors_.text);

    float item_height = tlr.layout ? tlr.height : fonts_.body_size;

    LayoutBlock lb;
    lb.type = node.type;
    lb.rect = D2D1::RectF(left, y, right, y + item_height);
    lb.bullet_text = bullet;
    lb.bullet_pos = D2D1::Point2F(bullet_x, y);
    lb.bullet_color = colors_.text;

    if (tlr.layout) {
        TextRun run;
        run.text = std::move(tlr.full_text);
        run.rect = D2D1::RectF(indent, y, right, y + tlr.height);
        run.layout = tlr.layout;
        run.color = colors_.text;
        run.color_ranges = std::move(tlr.color_ranges);
        run.code_bg_rects = std::move(tlr.code_bg_rects);
        lb.text_runs.push_back(std::move(run));

        for (auto& s : tlr.spans) {
            s.rect.left += indent;
            s.rect.right += indent;
            s.rect.top += y;
            s.rect.bottom += y;
            lb.spans.push_back(std::move(s));
        }
    }

    y += item_height + spacing_.paragraph_spacing * 0.5f;
    result_.blocks.push_back(std::move(lb));
    // Eager list item -> make its (off-screen) layout evictable. Only blocks that
    // actually built a run carry a recipe; the bullet line uses the body format.
    if (tlr.layout)
        set_eager_inline_recipe(first_inlines, max_width, colors_.text, /*force_bold=*/false,
                                nullptr, DWRITE_TEXT_ALIGNMENT_LEADING);

    // Layout children (nested lists, continuation paragraphs, code fences,
    // quotes, tables, …) — everything except the child consumed as the bullet
    // line. The parser nests e.g. MD_BLOCK_CODE under MD_BLOCK_LI, so an
    // unhandled type here would silently never render.
    for (size_t i = 0; i < node.children.size(); i++) {
        if (i == first_child_consumed) continue;
        auto& child = node.children[i];
        if (child.type == BlockType::List)
            layout_list(child, y, left, right, list_depth + 1);
        else
            layout_block_dispatch(child, y, indent, right, list_depth);
    }
}

// ---------- blockquote ----------

void LayoutEngine::layout_blockquote(const BlockNode& node, float& y, float left, float right) {
    float quote_left = limit_indent(left + spacing_.quote_indent, left, right);

    float start_y = y;

    // Reserve the bordered container's slot BEFORE its children so block tops
    // stay ascending (the paint cull and build_line_index rely on that); the
    // rect is patched once the children's extent is known. Re-index by position
    // after the children — they push into result_.blocks and may reallocate it.
    size_t container_idx = result_.blocks.size();
    {
        LayoutBlock lb;
        lb.type = BlockType::BlockQuote;
        lb.has_left_border = true;
        lb.left_border_color = colors_.quote_border;
        result_.blocks.push_back(std::move(lb));
    }
    // The container's spanning rect makes block BOTTOMS non-monotonic, which
    // the paint cull's lower_bound seek can't tolerate — register it so the
    // renderer paints it in its dedicated container pass.
    result_.border_containers.push_back(static_cast<int>(container_idx));

    // Layout children (paragraphs, etc.)
    for (auto& child : node.children) {
        switch (child.type) {
        case BlockType::Paragraph:
            layout_paragraph(child, y, quote_left, right);
            break;
        case BlockType::BlockQuote:
            layout_blockquote(child, y, quote_left, right);
            break;
        default:
            layout_block_dispatch(child, y, quote_left, right, 0);
            break;
        }
    }

    result_.blocks[container_idx].rect = D2D1::RectF(left, start_y, right, y);
}

// ---------- horizontal rule ----------

void LayoutEngine::layout_hr(float& y, float left, float right) {
    float rule_height = 2.0f;
    y += spacing_.paragraph_spacing;

    LayoutBlock lb;
    lb.type = BlockType::HorizontalRule;
    lb.rect = D2D1::RectF(left, y, right, y + rule_height);
    lb.has_bottom_rule = true;
    lb.bottom_rule_color = colors_.rule;

    y += rule_height + spacing_.paragraph_spacing;
    result_.blocks.push_back(std::move(lb));
}

// ---------- code fence ----------

void LayoutEngine::layout_code_fence(const BlockNode& node, float& y, float left, float right) {
    float padding = spacing_.code_padding;

    // Concatenate code text
    std::wstring code_text;
    for (auto& n : node.inlines)
        code_text += n.text;

    // Remove trailing newline if present
    if (!code_text.empty() && code_text.back() == L'\n')
        code_text.pop_back();

    CodeFenceInput in;
    in.code_text = code_text;
    for (wchar_t wc : node.code_language) in.code_language += static_cast<char>(wc);
    in.default_language = theme_.config().code_default_language;
    in.max_width = right - left - padding * 2;
    in.wrap_code = wrap_code_;
    in.dark_mode = dark_mode_;
    in.core = core_;
    auto res = build_code_fence_layout(dwrite_, code_format_.Get(), in);
    if (!res.layout) return;

    float block_height = res.height + padding * 2;
    LayoutBlock lb;
    lb.type = BlockType::CodeFence;
    lb.rect = D2D1::RectF(left, y, right, y + block_height);
    lb.has_background = true;
    lb.background_color = colors_.code_bg;
    TextRun run;
    run.text = code_text;
    run.rect = D2D1::RectF(left + padding, y + padding, right - padding, y + padding + res.height);
    run.layout = res.layout;
    run.color = colors_.text;
    run.is_code = true;
    run.color_ranges = std::move(res.color_ranges);
    lb.text_runs.push_back(std::move(run));
    y += block_height + spacing_.paragraph_spacing;
    result_.blocks.push_back(std::move(lb));
}

// ---------- table ----------

void LayoutEngine::layout_table(const BlockNode& node, float& y, float left, float right) {
    if (node.children.empty()) return;

    int col_count = node.table_columns > 0 ? node.table_columns : 1;
    float table_width = right - left;
    float col_width = std::max(1.0f, table_width / static_cast<float>(col_count));
    // Many columns in a narrow window: give up padding before text width.
    const float cell_pad = std::min(spacing_.code_padding, col_width / 4.0f);

    for (auto& row : node.children) {
        if (row.type != BlockType::TableRow) continue;

        float row_height = 0;
        // Carry each cell's recipe inputs (inlines / header / alignment) from the
        // measuring pass into the emit pass so the eager cell can be made evictable.
        struct CellBuild {
            TextLayoutResult tlr;
            const std::vector<InlineNode>* inlines;
            bool is_header;
            DWRITE_TEXT_ALIGNMENT alignment;
        };
        std::vector<CellBuild> cells_built;

        int col = 0;
        for (auto& cell : row.children) {
            if (cell.type != BlockType::TableCell || col >= col_count) break;

            float cell_width = col_width - cell_pad * 2;
            // Header cells bold via force_bold, and column alignment goes in as
            // a parameter, so span/code-bg rects (and the measured height)
            // reflect the final glyph positions — same as headings.
            DWRITE_TEXT_ALIGNMENT cell_alignment = DWRITE_TEXT_ALIGNMENT_LEADING;
            if (cell.cell_align == BlockNode::CellAlign::Center)
                cell_alignment = DWRITE_TEXT_ALIGNMENT_CENTER;
            else if (cell.cell_align == BlockNode::CellAlign::Right)
                cell_alignment = DWRITE_TEXT_ALIGNMENT_TRAILING;
            auto tlr = create_text_layout(cell.inlines, cell_width, colors_.text,
                                          nullptr, /*force_bold=*/cell.is_header,
                                          cell_alignment);

            if (tlr.height > row_height) row_height = tlr.height;
            cells_built.push_back({std::move(tlr), &cell.inlines, cell.is_header, cell_alignment});
            col++;
        }

        if (row_height < fonts_.body_size)
            row_height = fonts_.body_size;

        row_height += spacing_.code_padding * 2;

        // Emit cell blocks
        col = 0;
        for (auto& cb : cells_built) {
            auto& tlr = cb.tlr;
            float cell_left = left + col * col_width;
            float cell_x = cell_left + cell_pad;
            float cell_y = y + spacing_.code_padding;

            LayoutBlock lb;
            lb.type = BlockType::TableCell;
            lb.rect = D2D1::RectF(cell_left, y, cell_left + col_width, y + row_height);
            lb.has_bottom_rule = true;
            lb.bottom_rule_color = colors_.rule;

            if (tlr.layout) {
                TextRun run;
                run.text = std::move(tlr.full_text);
                run.rect = D2D1::RectF(cell_x, cell_y,
                                       cell_x + (col_width - cell_pad * 2),
                                       cell_y + tlr.height);
                run.layout = tlr.layout;
                run.color = colors_.text;
                run.color_ranges = std::move(tlr.color_ranges);
                run.code_bg_rects = std::move(tlr.code_bg_rects);
                lb.text_runs.push_back(std::move(run));

                // Offset interactive span rects to document coordinates so
                // links in cells are hit-testable.
                for (auto& s : tlr.spans) {
                    s.rect.left += cell_x;
                    s.rect.right += cell_x;
                    s.rect.top += cell_y;
                    s.rect.bottom += cell_y;
                    lb.spans.push_back(std::move(s));
                }
            }

            result_.blocks.push_back(std::move(lb));
            // Eager cell -> make its layout evictable (alignment must match the
            // measuring-pass build, hence carried via CellBuild).
            if (tlr.layout)
                set_eager_inline_recipe(cb.inlines, col_width - cell_pad * 2,
                                        colors_.text, cb.is_header, nullptr, cb.alignment);
            col++;
        }

        y += row_height;
    }

    y += spacing_.paragraph_spacing;
}

}  // namespace wlx::runtime::layout
