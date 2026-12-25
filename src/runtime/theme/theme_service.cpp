#include "runtime/theme/theme_service.h"
#include "runtime/util/string_util.h"
#include <toml++/toml.hpp>
#include <functional>

namespace wlx::runtime::theme {

using namespace wlx::runtime::util;

// --- read_palette (file-local) ---

static ColorPalette read_palette(const toml::table& tbl, const ColorPalette& defaults) {
    ColorPalette pal = defaults;
    auto read = [&](const char* key, uint32_t& out) {
        if (auto v = tbl[key].value<std::string>())
            out = ThemeService::parse_hex_color(*v, out);
    };
    read("background",   pal.background);
    read("text",         pal.text);
    read("heading",      pal.heading);
    read("muted",        pal.muted);
    read("link",         pal.link);
    read("link_hover",   pal.link_hover);
    read("code_bg",      pal.code_bg);
    read("quote_border", pal.quote_border);
    read("rule",         pal.rule);
    read("selection",    pal.selection);
    read("search_highlight",         pal.search_highlight);
    read("search_highlight_current", pal.search_highlight_current);
    return pal;
}

// Reads a number, keeping the default when it is missing or outside [lo, hi]
// (NaN fails the comparison too): zero or huge sizes break layout.
template <class Node>
static void read_bounded(Node&& node, float lo, float hi, float& out) {
    if (auto v = node.template value<double>(); v && *v >= lo && *v <= hi)
        out = static_cast<float>(*v);
}

// --- ThemeService implementation ---

ThemeService::ThemeService()
    : config_(default_config()) {}

ThemeConfig ThemeService::default_config() {
    ThemeConfig cfg;
    // version, detect_string, extensions use struct defaults

    // Light palette (GitHub-inspired)
    cfg.light.background   = 0xFFFFFF;
    cfg.light.text         = 0x1F2328;
    cfg.light.heading      = 0x1F2328;
    cfg.light.muted        = 0x57606A;
    cfg.light.link         = 0x0969DA;
    cfg.light.link_hover   = 0x0550AE;
    cfg.light.code_bg      = 0xE8ECF0;
    cfg.light.quote_border = 0xD0D7DE;
    cfg.light.rule         = 0xD8DEE4;
    cfg.light.selection    = 0xDDEBFF;
    cfg.light.search_highlight          = 0xFFE066;  // soft yellow
    cfg.light.search_highlight_current  = 0xFFA500;  // orange — distinct from selection

    // Dark palette (neutral gray, matches TC dark mode)
    cfg.dark.background   = 0x1E1E1E;
    cfg.dark.text         = 0xD4D4D4;
    cfg.dark.heading      = 0xE0E0E0;
    cfg.dark.muted        = 0x808080;
    cfg.dark.link         = 0x58A6FF;
    cfg.dark.link_hover   = 0x79C0FF;
    cfg.dark.code_bg      = 0x2D2D2D;
    cfg.dark.quote_border = 0x404040;
    cfg.dark.rule         = 0x404040;
    cfg.dark.selection    = 0x264F78;
    cfg.dark.search_highlight           = 0xA87800;  // amber — bright enough to read at 30% alpha on dark bg
    cfg.dark.search_highlight_current   = 0xE89820;  // vivid amber — stands out against dim matches at 60% alpha

    return cfg;
}

const ColorPalette& ThemeService::palette(bool dark_mode) const {
    return dark_mode ? config_.dark : config_.light;
}

uint32_t ThemeService::parse_hex_color(const std::string& hex, uint32_t fallback) {
    return wlx::runtime::util::parse_hex_color(hex, fallback);
}

D2D1_COLOR_F ThemeService::to_d2d_color(uint32_t rgb, float alpha) {
    return D2D1::ColorF(
        static_cast<float>((rgb >> 16) & 0xFF) / 255.0f,
        static_cast<float>((rgb >> 8) & 0xFF) / 255.0f,
        static_cast<float>(rgb & 0xFF) / 255.0f,
        alpha
    );
}

void ThemeService::load(const std::wstring& toml_path) {
    config_ = default_config();
    try {
        std::string utf8_path = wstring_to_utf8(toml_path);
        auto tbl = toml::parse_file(utf8_path);

        // [general]
        if (auto v = tbl["general"]["detect_string"].value<std::string>())
            config_.detect_string = utf8_to_wstring(*v);

        if (auto arr = tbl["general"]["extensions"].as_array()) {
            config_.extensions.clear();
            for (auto& e : *arr) {
                if (auto s = e.value<std::string>())
                    config_.extensions.push_back(utf8_to_wstring(*s));
            }
        }

        if (auto v = tbl["general"]["line_numbers"].value<bool>())
            config_.line_numbers = *v;

        // [fonts]
        if (auto v = tbl["fonts"]["body"].value<std::string>())
            config_.fonts.body_family = utf8_to_wstring(*v);
        read_bounded(tbl["fonts"]["body_size"], 4.0f, 200.0f, config_.fonts.body_size);
        if (auto v = tbl["fonts"]["code"].value<std::string>())
            config_.fonts.code_family = utf8_to_wstring(*v);
        read_bounded(tbl["fonts"]["code_size"], 4.0f, 200.0f, config_.fonts.code_size);
        if (auto v = tbl["fonts"]["emoji"].value<std::string>())
            config_.fonts.emoji_family = utf8_to_wstring(*v);

        // [spacing]
        auto read_spacing = [&](const char* key, float& out) {
            read_bounded(tbl["spacing"][key], 0.0f, 500.0f, out);
        };
        read_spacing("paragraph",            config_.spacing.paragraph_spacing);
        read_spacing("heading_above",        config_.spacing.heading_spacing_above);
        read_spacing("heading_below",        config_.spacing.heading_spacing_below);
        read_spacing("list_indent",          config_.spacing.list_indent);
        read_spacing("quote_indent",         config_.spacing.quote_indent);
        read_spacing("quote_border_width",   config_.spacing.quote_border_width);
        read_spacing("code_padding",         config_.spacing.code_padding);
        read_bounded(tbl["spacing"]["line_height_factor"], 0.5f, 5.0f,
                     config_.spacing.line_height_factor);

        // [colors.light] and [colors.dark]
        if (auto lt = tbl["colors"]["light"].as_table())
            config_.light = read_palette(*lt, config_.light);
        if (auto dk = tbl["colors"]["dark"].as_table())
            config_.dark = read_palette(*dk, config_.dark);

        // [code]
        if (auto v = tbl["code"]["default_language"].value<std::string>())
            config_.code_default_language = *v;

    } catch (...) {
        // Parse failure or missing file -- defaults already set above
    }
}

uint64_t ThemeService::theme_hash() const {
    std::hash<uint64_t> h64;
    std::hash<float> hf;
    std::hash<std::wstring> hws;

    // Combine key fields that affect layout/rendering
    uint64_t hash = 0;
    auto combine = [&](uint64_t val) {
        hash ^= h64(val) + 0x9e3779b97f4a7c15ULL + (hash << 6) + (hash >> 2);
    };
    auto combine_f = [&](float val) {
        hash ^= hf(val) + 0x9e3779b97f4a7c15ULL + (hash << 6) + (hash >> 2);
    };

    // Fonts
    combine(hws(config_.fonts.body_family));
    combine(hws(config_.fonts.code_family));
    combine(hws(config_.fonts.emoji_family));
    combine_f(config_.fonts.body_size);
    combine_f(config_.fonts.code_size);

    // Spacing
    combine_f(config_.spacing.paragraph_spacing);
    combine_f(config_.spacing.heading_spacing_above);
    combine_f(config_.spacing.heading_spacing_below);
    combine_f(config_.spacing.list_indent);
    combine_f(config_.spacing.quote_indent);
    combine_f(config_.spacing.quote_border_width);
    combine_f(config_.spacing.code_padding);
    combine_f(config_.spacing.line_height_factor);

    // Code default language (drives fence highlighting baked into the layout)
    combine(std::hash<std::string>{}(config_.code_default_language));

    // All light palette colors
    combine(config_.light.background);
    combine(config_.light.text);
    combine(config_.light.heading);
    combine(config_.light.muted);
    combine(config_.light.link);
    combine(config_.light.link_hover);
    combine(config_.light.code_bg);
    combine(config_.light.quote_border);
    combine(config_.light.rule);
    combine(config_.light.selection);
    combine(config_.light.search_highlight);
    combine(config_.light.search_highlight_current);

    // All dark palette colors
    combine(config_.dark.background);
    combine(config_.dark.text);
    combine(config_.dark.heading);
    combine(config_.dark.muted);
    combine(config_.dark.link);
    combine(config_.dark.link_hover);
    combine(config_.dark.code_bg);
    combine(config_.dark.quote_border);
    combine(config_.dark.rule);
    combine(config_.dark.selection);
    combine(config_.dark.search_highlight);
    combine(config_.dark.search_highlight_current);

    return hash;
}

}  // namespace wlx::runtime::theme
