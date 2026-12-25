#include "runtime/parser/markdown_parser.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <algorithm>
#include <cstring>
#include <string_view>

namespace wlx::runtime::parser {

namespace {

// Deepest List/ListItem/BlockQuote chain kept in the tree (a list level takes
// two nodes). Layout and ~BlockNode recurse per level on the host's UI-thread
// stack, so untrusted input must not control the depth. Every level also
// indents: 32 nodes (16 list levels or 32 quotes) take ~400-500 DIP by default
// (layout stops indenting once the text would get too narrow).
constexpr size_t kMaxBlockDepth = 32;

bool is_container(MD_BLOCKTYPE type) {
    return type == MD_BLOCK_UL || type == MD_BLOCK_OL ||
           type == MD_BLOCK_LI || type == MD_BLOCK_QUOTE;
}

}  // namespace

// --------------- static callbacks ---------------

int MarkdownParser::cb_enter_block(MD_BLOCKTYPE type, void* detail, void* ud) {
    static_cast<MarkdownParser*>(ud)->enter_block(type, detail);
    return 0;
}

int MarkdownParser::cb_leave_block(MD_BLOCKTYPE type, void* detail, void* ud) {
    static_cast<MarkdownParser*>(ud)->leave_block(type, detail);
    return 0;
}

int MarkdownParser::cb_enter_span(MD_SPANTYPE type, void* detail, void* ud) {
    static_cast<MarkdownParser*>(ud)->enter_span(type, detail);
    return 0;
}

int MarkdownParser::cb_leave_span(MD_SPANTYPE type, void* detail, void* ud) {
    static_cast<MarkdownParser*>(ud)->leave_span(type, detail);
    return 0;
}

int MarkdownParser::cb_text(MD_TEXTTYPE type, const MD_CHAR* text, MD_SIZE size, void* ud) {
    static_cast<MarkdownParser*>(ud)->on_text(type, text, size);
    return 0;
}

// --------------- helpers ---------------

std::wstring MarkdownParser::utf8_to_wstring(const char* text, size_t len) {
    if (len == 0) return {};
    int wide_len = MultiByteToWideChar(CP_UTF8, 0, text, static_cast<int>(len), nullptr, 0);
    if (wide_len <= 0) return {};
    std::wstring result(static_cast<size_t>(wide_len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text, static_cast<int>(len), &result[0], wide_len);
    return result;
}

LinkTarget MarkdownParser::classify_link(const char* href, size_t len) {
    // Classify over a non-owning view of the md4c href bytes; only the wide
    // string the matching branch actually returns gets materialized (the old
    // code built both a std::string and a std::wstring up front, discarding one).
    std::string_view u(href, len);

    // Use u[0], NOT u.front(): md4c can emit a zero-length href (e.g. "[x]()"),
    // and front() on an empty view is undefined behavior.
    if (!u.empty() && u[0] == '#') {
        // Internal anchor: #section
        return LinkTarget{
            LinkKind::InternalAnchor,
            L"",
            utf8_to_wstring(href + 1, len - 1)
        };
    }

    // Check for absolute URLs: an RFC 3986 scheme ([A-Za-z][A-Za-z0-9+.-]*)
    // terminated by ':' before any '/', '#' or '?'. Schemes are
    // case-insensitive, so this also catches "HTTP://", "mailto:", "ftp://".
    auto colon = u.find_first_of(":/#?");
    if (colon != std::string_view::npos && colon > 0 && u[colon] == ':') {
        auto alpha = [](char c) {
            return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
        };
        bool scheme = alpha(u[0]);
        for (size_t i = 1; scheme && i < colon; i++) {
            char c = u[i];
            scheme = alpha(c) || (c >= '0' && c <= '9') ||
                     c == '+' || c == '.' || c == '-';
        }
        if (scheme) {
            return LinkTarget{
                LinkKind::ExternalUrl,
                utf8_to_wstring(href, len),
                L""
            };
        }
    }

    // Relative doc - may contain anchor fragment
    auto hash_pos = u.find('#');
    if (hash_pos != std::string_view::npos) {
        return LinkTarget{
            LinkKind::RelativeDoc,
            utf8_to_wstring(href, hash_pos),
            utf8_to_wstring(href + hash_pos + 1, len - hash_pos - 1)
        };
    }

    // Plain relative doc
    return LinkTarget{
        LinkKind::RelativeDoc,
        utf8_to_wstring(href, len),
        L""
    };
}

// Memory-safety invariant for the raw BlockNode* in block_stack_:
// a node is pushed only as the back of the vector it lives in, and we only ever
// grow the *top* node's children (or doc_.blocks while the stack is empty). So
// no push_back here can reallocate a vector that an ancestor pointer points
// into — every block_stack_ entry stays valid. Appending to a non-top entry,
// or storing a sibling pointer across a sibling push, would break this.
void MarkdownParser::push_block(BlockType type) {
    BlockNode node;
    node.type = type;

    if (block_stack_.empty()) {
        doc_.blocks.push_back(std::move(node));
        block_stack_.push_back(&doc_.blocks.back());
    } else {
        block_stack_.back()->children.push_back(std::move(node));
        block_stack_.push_back(&block_stack_.back()->children.back());
    }
}

void MarkdownParser::pop_block() {
    if (!block_stack_.empty()) {
        block_stack_.pop_back();
    }
}

void MarkdownParser::add_inline(InlineNode node) {
    // Apply current style state
    node.bold = node.bold || (bold_depth_ > 0);
    node.italic = node.italic || (italic_depth_ > 0);
    node.strikethrough = node.strikethrough || (strikethrough_depth_ > 0);
    node.code = node.code || (code_depth_ > 0);
    if (pending_link_.has_value()) {
        node.link = pending_link_;
    }

    if (block_stack_.empty()) return;
    BlockNode& top = *block_stack_.back();
    const bool is_item =
        top.type == BlockType::ListItem || top.type == BlockType::TaskList;
    if ((is_item && !top.children.empty()) ||
        (suppressed_containers_ > 0 && (is_item || top.type == BlockType::BlockQuote))) {
        // Text of a tight item after a child block (a code fence, a heading): the
        // item's own inlines render above its children, so it needs a paragraph
        // to stay in place. Same for loose text of a suppressed container: the
        // kept container may not render its own inlines (BlockQuote), and would
        // merge separate items.
        if (!flat_paragraph_open_) {
            top.children.emplace_back();  // defaults to BlockType::Paragraph
            flat_paragraph_open_ = true;
        }
        top.children.back().inlines.push_back(std::move(node));
        return;
    }
    top.inlines.push_back(std::move(node));
}

// --------------- block handlers ---------------

void MarkdownParser::enter_block(MD_BLOCKTYPE type, void* detail) {
    flat_paragraph_open_ = false;
    // An LI is only ever suppressed together with its list, so a kept List
    // always has its items.
    if (is_container(type) &&
        (suppressed_containers_ > 0 ||
         (type != MD_BLOCK_LI && block_stack_.size() >= kMaxBlockDepth))) {
        suppressed_containers_++;
        return;
    }

    switch (type) {
    case MD_BLOCK_DOC:
        // no-op: document is implicit
        break;

    case MD_BLOCK_H: {
        push_block(BlockType::Heading);
        auto* h = static_cast<MD_BLOCK_H_DETAIL*>(detail);
        block_stack_.back()->heading_level = static_cast<int>(h->level);
        break;
    }

    case MD_BLOCK_P:
        push_block(BlockType::Paragraph);
        break;

    case MD_BLOCK_UL:
        push_block(BlockType::List);
        block_stack_.back()->list_style = ListStyle::Unordered;
        break;

    case MD_BLOCK_OL: {
        push_block(BlockType::List);
        auto* ol = static_cast<MD_BLOCK_OL_DETAIL*>(detail);
        block_stack_.back()->list_style = ListStyle::Ordered;
        block_stack_.back()->list_start = static_cast<int>(ol->start);
        break;
    }

    case MD_BLOCK_LI: {
        auto* li = static_cast<MD_BLOCK_LI_DETAIL*>(detail);
        if (li->is_task) {
            push_block(BlockType::TaskList);
            block_stack_.back()->task_checked =
                (li->task_mark == 'x' || li->task_mark == 'X');
        } else {
            push_block(BlockType::ListItem);
        }
        break;
    }

    case MD_BLOCK_QUOTE:
        push_block(BlockType::BlockQuote);
        break;

    case MD_BLOCK_HR:
        push_block(BlockType::HorizontalRule);
        break;

    case MD_BLOCK_CODE: {
        push_block(BlockType::CodeFence);
        auto* code = static_cast<MD_BLOCK_CODE_DETAIL*>(detail);
        if (code->lang.text && code->lang.size > 0) {
            block_stack_.back()->code_language =
                utf8_to_wstring(code->lang.text, code->lang.size);
        }
        break;
    }

    case MD_BLOCK_HTML:
        // Raw HTML block: no node is pushed. on_text drops the MD_TEXT_HTML
        // chunks inside (tags/comments aren't rendered, but markdown between
        // them still is).
        in_html_block_ = true;
        break;

    case MD_BLOCK_TABLE: {
        push_block(BlockType::Table);
        auto* tbl = static_cast<MD_BLOCK_TABLE_DETAIL*>(detail);
        block_stack_.back()->table_columns = static_cast<int>(tbl->col_count);
        break;
    }

    case MD_BLOCK_THEAD:
        // no-op: rows inside will be marked via TH cells
        break;

    case MD_BLOCK_TBODY:
        // no-op
        break;

    case MD_BLOCK_TR:
        push_block(BlockType::TableRow);
        break;

    case MD_BLOCK_TH: {
        push_block(BlockType::TableCell);
        block_stack_.back()->is_header = true;
        auto* td = static_cast<MD_BLOCK_TD_DETAIL*>(detail);
        if (td->align == MD_ALIGN_CENTER) block_stack_.back()->cell_align = BlockNode::CellAlign::Center;
        else if (td->align == MD_ALIGN_RIGHT) block_stack_.back()->cell_align = BlockNode::CellAlign::Right;
        else if (td->align == MD_ALIGN_LEFT) block_stack_.back()->cell_align = BlockNode::CellAlign::Left;
        break;
    }

    case MD_BLOCK_TD: {
        push_block(BlockType::TableCell);
        auto* td = static_cast<MD_BLOCK_TD_DETAIL*>(detail);
        if (td->align == MD_ALIGN_CENTER) block_stack_.back()->cell_align = BlockNode::CellAlign::Center;
        else if (td->align == MD_ALIGN_RIGHT) block_stack_.back()->cell_align = BlockNode::CellAlign::Right;
        else if (td->align == MD_ALIGN_LEFT) block_stack_.back()->cell_align = BlockNode::CellAlign::Left;
        break;
    }

    default:
        break;
    }
}

void MarkdownParser::leave_block(MD_BLOCKTYPE type, void* /*detail*/) {
    flat_paragraph_open_ = false;
    if (is_container(type) && suppressed_containers_ > 0) {
        suppressed_containers_--;
        return;
    }

    switch (type) {
    case MD_BLOCK_DOC:
    case MD_BLOCK_THEAD:
    case MD_BLOCK_TBODY:
        // no-op
        break;

    case MD_BLOCK_HTML:
        // Symmetric with enter_block: nothing was pushed, so popping here
        // would pop the parent container instead.
        in_html_block_ = false;
        break;

    default:
        pop_block();
        break;
    }
}

// --------------- span handlers ---------------

void MarkdownParser::enter_span(MD_SPANTYPE type, void* detail) {
    switch (type) {
    case MD_SPAN_STRONG:
        bold_depth_++;
        break;

    case MD_SPAN_EM:
        italic_depth_++;
        break;

    case MD_SPAN_DEL:
        strikethrough_depth_++;
        break;

    case MD_SPAN_CODE:
        code_depth_++;
        break;

    case MD_SPAN_A: {
        auto* a = static_cast<MD_SPAN_A_DETAIL*>(detail);
        pending_link_ = classify_link(a->href.text, a->href.size);
        break;
    }

    case MD_SPAN_IMG: {
        // Render placeholder icon for images
        InlineNode icon;
        icon.type = InlineType::Text;
        icon.text = L"\U0001F5BC ";  // 🖼 FRAME WITH PICTURE
        add_inline(std::move(icon));
        break;
    }

    default:
        break;
    }
}

void MarkdownParser::leave_span(MD_SPANTYPE type, void* /*detail*/) {
    switch (type) {
    case MD_SPAN_STRONG:
        bold_depth_--;
        break;

    case MD_SPAN_EM:
        italic_depth_--;
        break;

    case MD_SPAN_DEL:
        strikethrough_depth_--;
        break;

    case MD_SPAN_CODE:
        code_depth_--;
        break;

    case MD_SPAN_A:
        pending_link_ = std::nullopt;
        break;

    default:
        break;
    }
}

// --------------- text handler ---------------

// Decode a common HTML entity to its character(s).
// Returns empty wstring if the entity is not recognized.
static std::wstring decode_entity(const char* text, size_t size) {
    // text includes the leading '&' and trailing ';'. A view suffices — every
    // use below is an == against a literal; the numeric path reads text/size.
    std::string_view entity(text, size);

    if (entity == "&amp;")    return L"&";
    if (entity == "&lt;")     return L"<";
    if (entity == "&gt;")     return L">";
    if (entity == "&quot;")   return L"\"";
    if (entity == "&apos;")   return L"'";
    if (entity == "&nbsp;")   return L"\u00A0";
    if (entity == "&copy;")   return L"\u00A9";
    if (entity == "&reg;")    return L"\u00AE";
    if (entity == "&trade;")  return L"\u2122";
    if (entity == "&mdash;")  return L"\u2014";
    if (entity == "&ndash;")  return L"\u2013";
    if (entity == "&laquo;")  return L"\u00AB";
    if (entity == "&raquo;")  return L"\u00BB";
    if (entity == "&lsquo;")  return L"\u2018";
    if (entity == "&rsquo;")  return L"\u2019";
    if (entity == "&ldquo;")  return L"\u201C";
    if (entity == "&rdquo;")  return L"\u201D";
    if (entity == "&bull;")   return L"\u2022";
    if (entity == "&hellip;") return L"\u2026";
    if (entity == "&rarr;")   return L"\u2192";
    if (entity == "&larr;")   return L"\u2190";
    if (entity == "&uarr;")   return L"\u2191";
    if (entity == "&darr;")   return L"\u2193";
    if (entity == "&times;")  return L"\u00D7";
    if (entity == "&divide;") return L"\u00F7";
    if (entity == "&plusmn;") return L"\u00B1";
    if (entity == "&infin;")  return L"\u221E";
    if (entity == "&ne;")     return L"\u2260";
    if (entity == "&le;")     return L"\u2264";
    if (entity == "&ge;")     return L"\u2265";
    if (entity == "&deg;")    return L"\u00B0";
    if (entity == "&micro;")  return L"\u00B5";
    if (entity == "&para;")   return L"\u00B6";
    if (entity == "&sect;")   return L"\u00A7";
    if (entity == "&cent;")   return L"\u00A2";
    if (entity == "&pound;")  return L"\u00A3";
    if (entity == "&euro;")   return L"\u20AC";
    if (entity == "&yen;")    return L"\u00A5";

    // Numeric entities: &#nnnn; or &#xhhhh;
    if (size >= 4 && text[0] == '&' && text[1] == '#') {
        uint32_t codepoint = 0;
        if (text[2] == 'x' || text[2] == 'X') {
            // Hex: &#xHHHH;
            for (size_t i = 3; i < size - 1; i++) {
                char c = text[i];
                codepoint <<= 4;
                if (c >= '0' && c <= '9')      codepoint += static_cast<uint32_t>(c - '0');
                else if (c >= 'a' && c <= 'f') codepoint += static_cast<uint32_t>(c - 'a' + 10);
                else if (c >= 'A' && c <= 'F') codepoint += static_cast<uint32_t>(c - 'A' + 10);
                else return {};  // invalid
            }
        } else {
            // Decimal: &#NNNN;
            for (size_t i = 2; i < size - 1; i++) {
                char c = text[i];
                if (c >= '0' && c <= '9')
                    codepoint = codepoint * 10 + static_cast<uint32_t>(c - '0');
                else return {};  // invalid
            }
        }

        if (codepoint == 0) return {};

        // Convert codepoint to wstring
        if (codepoint <= 0xFFFF) {
            return std::wstring(1, static_cast<wchar_t>(codepoint));
        } else if (codepoint <= 0x10FFFF) {
            // Surrogate pair for supplementary plane
            codepoint -= 0x10000;
            wchar_t hi = static_cast<wchar_t>(0xD800 + (codepoint >> 10));
            wchar_t lo = static_cast<wchar_t>(0xDC00 + (codepoint & 0x3FF));
            std::wstring result;
            result += hi;
            result += lo;
            return result;
        }
        return {};
    }

    // Unrecognized named entity: pass through as-is
    return {};
}

void MarkdownParser::on_text(MD_TEXTTYPE type, const MD_CHAR* text, MD_SIZE size) {
    switch (type) {
    case MD_TEXT_NORMAL: {
        InlineNode node;
        node.type = InlineType::Text;
        node.text = utf8_to_wstring(text, size);
        add_inline(std::move(node));
        break;
    }

    case MD_TEXT_CODE: {
        InlineNode node;
        node.type = InlineType::InlineCode;
        node.text = utf8_to_wstring(text, size);
        node.code = true;
        add_inline(std::move(node));
        break;
    }

    case MD_TEXT_SOFTBR: {
        InlineNode node;
        node.type = InlineType::SoftBreak;
        node.text = L"\n";
        add_inline(std::move(node));
        break;
    }

    case MD_TEXT_BR: {
        InlineNode node;
        node.type = InlineType::HardBreak;
        node.text = L"\n";
        add_inline(std::move(node));
        break;
    }

    case MD_TEXT_NULLCHAR:
        // skip
        break;

    case MD_TEXT_ENTITY: {
        std::wstring decoded = decode_entity(text, size);
        InlineNode node;
        node.type = InlineType::Text;
        if (!decoded.empty()) {
            node.text = std::move(decoded);
        } else {
            // Pass through unrecognized entities as-is
            node.text = utf8_to_wstring(text, size);
        }
        add_inline(std::move(node));
        break;
    }

    case MD_TEXT_HTML: {
        // Raw HTML inside an HTML block is dropped; inline raw HTML in a
        // paragraph still shows as literal text.
        if (in_html_block_) break;
        InlineNode node;
        node.type = InlineType::Text;
        node.text = utf8_to_wstring(text, size);
        add_inline(std::move(node));
        break;
    }

    default: {
        // MD_TEXT_LATEXMATH, etc. - treat as normal text
        InlineNode node;
        node.type = InlineType::Text;
        node.text = utf8_to_wstring(text, size);
        add_inline(std::move(node));
        break;
    }
    }
}

// --------------- parse ---------------

Document MarkdownParser::parse(const char* markdown, size_t length) {
    // Reset state
    doc_ = Document{};
    block_stack_.clear();
    bold_depth_ = 0;
    italic_depth_ = 0;
    strikethrough_depth_ = 0;
    code_depth_ = 0;
    pending_link_ = std::nullopt;
    in_html_block_ = false;
    suppressed_containers_ = 0;
    flat_paragraph_open_ = false;

    MD_PARSER parser = {};
    parser.abi_version = 0;
    parser.flags = MD_FLAG_STRIKETHROUGH | MD_FLAG_TASKLISTS | MD_FLAG_TABLES;
    parser.enter_block = cb_enter_block;
    parser.leave_block = cb_leave_block;
    parser.enter_span  = cb_enter_span;
    parser.leave_span  = cb_leave_span;
    parser.text        = cb_text;
    parser.debug_log   = nullptr;
    parser.syntax      = nullptr;

    md_parse(markdown, static_cast<MD_SIZE>(length), &parser, this);

    return std::move(doc_);
}

}  // namespace wlx::runtime::parser
