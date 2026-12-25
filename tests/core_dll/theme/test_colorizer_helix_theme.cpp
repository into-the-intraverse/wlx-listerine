#include <doctest/doctest.h>
#include "core_dll/theme/helix_theme.h"
#include <fstream>
#include <filesystem>
#include <cstdio>

using namespace wlx::core::theme;

// ===========================================================================
// HelixTheme::make_default
// ===========================================================================

TEST_CASE("HelixTheme::make_default dark has keyword color") {
    auto theme = HelixTheme::make_default(true);
    CHECK(!theme.empty());
    CHECK(theme.resolve_fg("keyword", 0) == 0xC586C0);
}

TEST_CASE("HelixTheme::make_default light has keyword color") {
    auto theme = HelixTheme::make_default(false);
    CHECK(!theme.empty());
    CHECK(theme.resolve_fg("keyword", 0) == 0xAF00DB);
}

TEST_CASE("HelixTheme::make_default covers core scopes") {
    auto dark = HelixTheme::make_default(true);
    // All these should resolve to non-zero colors
    CHECK(dark.resolve_fg("keyword", 0) != 0);
    CHECK(dark.resolve_fg("function", 0) != 0);
    CHECK(dark.resolve_fg("string", 0) != 0);
    CHECK(dark.resolve_fg("comment", 0) != 0);
    CHECK(dark.resolve_fg("type", 0) != 0);
    CHECK(dark.resolve_fg("variable", 0) != 0);
    CHECK(dark.resolve_fg("constant", 0) != 0);
    CHECK(dark.resolve_fg("operator", 0) != 0);
    CHECK(dark.resolve_fg("punctuation", 0) != 0);
    CHECK(dark.resolve_fg("tag", 0) != 0);
    CHECK(dark.resolve_fg("attribute", 0) != 0);
    CHECK(dark.resolve_fg("property", 0) != 0);
    CHECK(dark.resolve_fg("namespace", 0) != 0);
    CHECK(dark.resolve_fg("constructor", 0) != 0);
}

TEST_CASE("HelixTheme::make_default dark and light differ") {
    auto dark = HelixTheme::make_default(true);
    auto light = HelixTheme::make_default(false);

    // At least some scopes must have different colors
    bool any_differs =
        dark.resolve_fg("keyword", 0) != light.resolve_fg("keyword", 0) ||
        dark.resolve_fg("string", 0) != light.resolve_fg("string", 0) ||
        dark.resolve_fg("function", 0) != light.resolve_fg("function", 0);
    CHECK(any_differs);
}

// ===========================================================================
// Hierarchical scope resolution
// ===========================================================================

TEST_CASE("HelixTheme resolve: exact match") {
    auto theme = HelixTheme::make_default(true);
    CHECK(theme.resolve_fg("function.builtin", 0) == 0xDCDCAA);
}

TEST_CASE("HelixTheme resolve: prefix fallback") {
    auto theme = HelixTheme::make_default(true);
    // "keyword.control.conditional" not defined -> falls back to "keyword"
    CHECK(theme.resolve_fg("keyword.control.conditional", 0) == 0xC586C0);
}

TEST_CASE("HelixTheme resolve: two-level fallback") {
    auto theme = HelixTheme::make_default(true);
    // "function.method.private" -> "function.method" -> "function"
    CHECK(theme.resolve_fg("function.method.private", 0) == 0xDCDCAA);
}

TEST_CASE("HelixTheme resolve: unknown scope returns fallback") {
    auto theme = HelixTheme::make_default(true);
    CHECK(theme.resolve_fg("totally_unknown", 0x123456) == 0x123456);
}

TEST_CASE("HelixTheme resolve: empty scope returns fallback") {
    auto theme = HelixTheme::make_default(true);
    CHECK(theme.resolve_fg("", 0x111111) == 0x111111);
}

TEST_CASE("HelixTheme resolve returns nullopt for unknown") {
    auto theme = HelixTheme::make_default(true);
    CHECK(!theme.resolve("zzz_nonexistent").has_value());
}

TEST_CASE("HelixTheme resolve returns style for known scope") {
    auto theme = HelixTheme::make_default(true);
    auto style = theme.resolve("keyword");
    REQUIRE(style.has_value());
    CHECK(style->has_fg);
    CHECK(style->fg == 0xC586C0);
}

// ===========================================================================
// Loading from TOML files
// ===========================================================================

TEST_CASE("HelixTheme load: default dark theme from config/themes") {
    if (!std::filesystem::exists("config/themes/default.toml")) return;

    auto theme = HelixTheme::load("default", "config/themes");
    CHECK(!theme.empty());
    CHECK(theme.resolve_fg("keyword", 0) != 0);
    CHECK(theme.resolve_fg("function", 0) != 0);
    CHECK(theme.resolve_fg("string", 0) != 0);
}

TEST_CASE("HelixTheme load: default light theme from config/themes") {
    if (!std::filesystem::exists("config/themes/default_light.toml")) return;

    auto theme = HelixTheme::load("default_light", "config/themes");
    CHECK(!theme.empty());
    CHECK(theme.resolve_fg("keyword", 0) != 0);

    // Verify punctuation and comment resolve
    auto punc = theme.resolve("punctuation");
    CHECK(punc.has_value());
    if (punc) CHECK(punc->has_fg);

    auto punc_delim = theme.resolve("punctuation.delimiter");
    CHECK(punc_delim.has_value());
    if (punc_delim) CHECK(punc_delim->has_fg);

    auto comment = theme.resolve("comment");
    CHECK(comment.has_value());
    if (comment) CHECK(comment->has_fg);
    CHECK(theme.resolve_fg("comment", 999) == 0x008000);
}

TEST_CASE("HelixTheme load: missing theme falls back to built-in") {
    auto theme = HelixTheme::load("nonexistent_theme_name", "nonexistent_dir");
    CHECK(!theme.empty());
    // Should fall back to make_default(true)
    CHECK(theme.resolve_fg("keyword", 0) == 0xC586C0);
}

TEST_CASE("HelixTheme load: failed load falls back to the requested mode") {
    // Regression: a failed LIGHT theme load used to substitute the DARK
    // defaults — dark colors on a light background.
    auto theme = HelixTheme::load("nonexistent_theme_name", "nonexistent_dir",
                                  /*dark_fallback=*/false);
    CHECK(!theme.empty());
    CHECK(theme.resolve_fg("keyword", 0) == 0xAF00DB);  // light default, not dark
}

// ===========================================================================
// TOML parsing: palette, styles, hex colors
// ===========================================================================

class TempThemeDir {
public:
    TempThemeDir() : dir_("_test_themes_tmp") {
        std::filesystem::create_directories(dir_);
    }
    ~TempThemeDir() {
        std::filesystem::remove_all(dir_);
    }
    const std::filesystem::path& path() const { return dir_; }

    void write(const std::string& name, const std::string& content) {
        std::ofstream f(dir_ / (name + ".toml"));
        f << content;
    }
private:
    std::filesystem::path dir_;
};

TEST_CASE("HelixTheme load: simple string style (fg color)") {
    TempThemeDir tmp;
    tmp.write("test1", R"(
        "keyword" = "#FF0000"
        "string"  = "#00FF00"
    )");

    auto theme = HelixTheme::load("test1", tmp.path().string());
    CHECK(theme.resolve_fg("keyword", 0) == 0xFF0000);
    CHECK(theme.resolve_fg("string", 0) == 0x00FF00);
}

TEST_CASE("HelixTheme load: table style with fg and bg") {
    TempThemeDir tmp;
    tmp.write("test2", R"(
        "keyword" = { fg = "#AABBCC", bg = "#112233" }
    )");

    auto theme = HelixTheme::load("test2", tmp.path().string());
    auto style = theme.resolve("keyword");
    REQUIRE(style.has_value());
    CHECK(style->has_fg);
    CHECK(style->fg == 0xAABBCC);
    CHECK(style->has_bg);
    CHECK(style->bg == 0x112233);
}

TEST_CASE("HelixTheme load: palette color resolution") {
    TempThemeDir tmp;
    tmp.write("test3", R"(
        "keyword" = "my_red"
        "string"  = "blue"

        [palette]
        my_red = "#DD0000"
    )");

    auto theme = HelixTheme::load("test3", tmp.path().string());
    CHECK(theme.resolve_fg("keyword", 0) == 0xDD0000);
    // "blue" is a built-in ANSI color
    CHECK(theme.resolve_fg("string", 0) == 0x3465A4);
}

TEST_CASE("HelixTheme load: #RGB shorthand expansion") {
    TempThemeDir tmp;
    tmp.write("test4", R"(
        "keyword" = "#F00"
    )");

    auto theme = HelixTheme::load("test4", tmp.path().string());
    CHECK(theme.resolve_fg("keyword", 0) == 0xFF0000);
}

TEST_CASE("HelixTheme load: malformed hex color values are rejected") {
    TempThemeDir tmp;
    tmp.write("test_badhex", R"(
        "keyword" = "#FF0000"
        "string"  = "#12345Z"
        "comment" = "#+12345"
    )");

    auto theme = HelixTheme::load("test_badhex", tmp.path().string());
    CHECK(theme.resolve_fg("keyword", 0) == 0xFF0000);
    // std::stoul used to accept these ("#12345Z" -> 0x12345, "#+12345" ->
    // 0x12345); they must now be rejected, leaving the scope unstyled.
    CHECK(!theme.resolve("string").has_value());
    CHECK(!theme.resolve("comment").has_value());
}

TEST_CASE("HelixTheme load: inherits from parent theme") {
    TempThemeDir tmp;
    tmp.write("parent", R"(
        "keyword" = "#AA0000"
        "string"  = "#00AA00"
    )");
    tmp.write("child", R"(
        inherits = "parent"
        "keyword" = "#FF0000"
    )");

    auto theme = HelixTheme::load("child", tmp.path().string());
    // keyword overridden by child
    CHECK(theme.resolve_fg("keyword", 0) == 0xFF0000);
    // string inherited from parent
    CHECK(theme.resolve_fg("string", 0) == 0x00AA00);
}

TEST_CASE("HelixTheme load: circular inherits does not loop") {
    TempThemeDir tmp;
    tmp.write("a", R"(
        inherits = "b"
        "keyword" = "#AA0000"
    )");
    tmp.write("b", R"(
        inherits = "a"
        "string" = "#00BB00"
    )");

    // Should not infinite loop
    auto theme = HelixTheme::load("a", tmp.path().string());
    CHECK(theme.resolve_fg("keyword", 0) == 0xAA0000);
}

TEST_CASE("HelixTheme load: ui scopes are ignored") {
    TempThemeDir tmp;
    tmp.write("test_ui", R"(
        "keyword"       = "#FF0000"
        "ui.background" = "#000000"
        "ui.cursor"     = "#FFFFFF"
    )");

    auto theme = HelixTheme::load("test_ui", tmp.path().string());
    CHECK(theme.resolve_fg("keyword", 0) == 0xFF0000);
    // ui scopes should not be in the map
    CHECK(!theme.resolve("ui.background").has_value());
    CHECK(!theme.resolve("ui.cursor").has_value());
}

TEST_CASE("HelixTheme load: modifiers are parsed and fg still works") {
    TempThemeDir tmp;
    tmp.write("test_mod", R"(
        "keyword" = { fg = "#CC00CC", modifiers = ["bold", "italic"] }
    )");

    auto theme = HelixTheme::load("test_mod", tmp.path().string());
    CHECK(theme.resolve_fg("keyword", 0) == 0xCC00CC);
    auto s = theme.resolve("keyword");
    REQUIRE(s.has_value());
    CHECK(s->modifiers == (MOD_BOLD | MOD_ITALIC));
}

// ===========================================================================
// Modifier parsing
// ===========================================================================

TEST_CASE("HelixTheme load: modifiers array sets bold/italic/underline/strikethrough") {
    TempThemeDir tmp;
    tmp.write("test_mods", R"(
        "a" = { fg = "#FFFFFF", modifiers = ["bold"] }
        "b" = { fg = "#FFFFFF", modifiers = ["italic"] }
        "c" = { fg = "#FFFFFF", modifiers = ["underlined"] }
        "d" = { fg = "#FFFFFF", modifiers = ["crossed_out"] }
        "e" = { fg = "#FFFFFF", modifiers = ["bold", "italic", "underlined", "crossed_out"] }
    )");

    auto theme = HelixTheme::load("test_mods", tmp.path().string());

    auto a = theme.resolve("a"); REQUIRE(a.has_value());
    auto b = theme.resolve("b"); REQUIRE(b.has_value());
    auto c = theme.resolve("c"); REQUIRE(c.has_value());
    auto d = theme.resolve("d"); REQUIRE(d.has_value());
    auto e = theme.resolve("e"); REQUIRE(e.has_value());

    CHECK(a->modifiers == MOD_BOLD);
    CHECK(b->modifiers == MOD_ITALIC);
    CHECK(c->modifiers == MOD_UNDERLINE);
    CHECK(d->modifiers == MOD_STRIKETHROUGH);
    CHECK(e->modifiers == (MOD_BOLD | MOD_ITALIC | MOD_UNDERLINE | MOD_STRIKETHROUGH));
}

TEST_CASE("HelixTheme load: underline table form sets MOD_UNDERLINE") {
    TempThemeDir tmp;
    tmp.write("test_uline", R"(
        "scope_a" = { fg = "#AAAAAA", underline = { color = "#FF0000", style = "curl" } }
    )");

    auto theme = HelixTheme::load("test_uline", tmp.path().string());
    auto s = theme.resolve("scope_a");
    REQUIRE(s.has_value());
    CHECK(s->fg == 0xAAAAAA);
    CHECK((s->modifiers & MOD_UNDERLINE) != 0);
    // color and style are intentionally ignored — no assertion on them.
}

TEST_CASE("HelixTheme load: terminal-only modifiers are silently ignored") {
    TempThemeDir tmp;
    tmp.write("test_term", R"(
        "scope_b" = { fg = "#BBBBBB", modifiers = ["reversed", "dim", "slow_blink", "rapid_blink", "hidden"] }
    )");

    auto theme = HelixTheme::load("test_term", tmp.path().string());
    auto s = theme.resolve("scope_b");
    REQUIRE(s.has_value());
    CHECK(s->fg == 0xBBBBBB);
    CHECK(s->modifiers == 0);
}

TEST_CASE("HelixTheme load: modifier-only entry survives empty-style guard") {
    TempThemeDir tmp;
    tmp.write("test_modonly", R"(
        "scope_c" = { modifiers = ["bold"] }
    )");

    auto theme = HelixTheme::load("test_modonly", tmp.path().string());
    auto s = theme.resolve("scope_c");
    REQUIRE(s.has_value());
    CHECK(!s->has_fg);
    CHECK(!s->has_bg);
    CHECK(s->modifiers == MOD_BOLD);
}

TEST_CASE("HelixTheme load: dotted scope names work") {
    TempThemeDir tmp;
    tmp.write("test_dotted", R"(
        "function.builtin" = "#AABB00"
        "variable.other.member" = "#00CCDD"
    )");

    auto theme = HelixTheme::load("test_dotted", tmp.path().string());
    CHECK(theme.resolve_fg("function.builtin", 0) == 0xAABB00);
    CHECK(theme.resolve_fg("variable.other.member", 0) == 0x00CCDD);
}

TEST_CASE("HelixTheme::make_default: comment is italic, keyword.directive is bold") {
    auto dark  = HelixTheme::make_default(true);
    auto light = HelixTheme::make_default(false);

    auto dc = dark.resolve("comment");           REQUIRE(dc.has_value());
    auto lc = light.resolve("comment");          REQUIRE(lc.has_value());
    auto dd = dark.resolve("keyword.directive"); REQUIRE(dd.has_value());
    auto ld = light.resolve("keyword.directive"); REQUIRE(ld.has_value());

    CHECK((dc->modifiers & MOD_ITALIC) != 0);
    CHECK((lc->modifiers & MOD_ITALIC) != 0);
    CHECK((dd->modifiers & MOD_BOLD)   != 0);
    CHECK((ld->modifiers & MOD_BOLD)   != 0);

    // Unrelated scope still has no modifiers.
    auto ds = dark.resolve("string");
    REQUIRE(ds.has_value());
    CHECK(ds->modifiers == 0);
}

TEST_CASE("HelixTheme::load works from a non-ASCII directory") {
    const auto dir = std::filesystem::temp_directory_path() / L"wlx_\u0442\u0435\u043C\u044B_\u4E2D";
    std::filesystem::create_directories(dir);
    std::ofstream(dir / "probe.toml") << "keyword = \"#123456\"\n";
    auto theme = HelixTheme::load("probe", dir);
    std::filesystem::remove_all(dir);
    CHECK(theme.resolve_fg("keyword", 0) == 0x123456);
}
