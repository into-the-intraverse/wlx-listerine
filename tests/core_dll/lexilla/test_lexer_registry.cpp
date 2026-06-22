#include <doctest/doctest.h>

#include "core_dll/lexilla/lexilla_highlighter.h"
#include "core_dll/lexilla/lexer_registry.h"
#include "core_dll/theme/helix_theme.h"

#include <string>
#include <vector>

using namespace wlx::core;

namespace {
const colorizer::ColorSpan* span_covering(
    const std::vector<colorizer::ColorSpan>& spans, uint32_t off) {
    for (const auto& s : spans)
        if (off >= s.start && off < s.start + s.length) return &s;
    return nullptr;
}
}  // namespace

TEST_CASE("lexer registry: covered languages produce spans") {
    const auto thm = theme::HelixTheme::make_default(true);
    struct Case { const char* lang; std::string src; };
    const Case cases[] = {
        {"cpp",        "int x = 1; // c\n"},
        {"javascript", "function f(){ return 1; } // c\n"},
        {"typescript", "const x: number = 1; // c\n"},
        {"java",       "class A { int x = 1; } // c\n"},
        {"c-sharp",    "class A { int x = 1; } // c\n"},
        {"python",     "def f():\n    return 1  # c\n"},
        {"bash",       "if true; then echo hi; fi # c\n"},
        {"json",       "{\"a\": 42, \"b\": \"hi\"}\n"},
        {"rust",       "fn main() { let x = 1; } // c\n"},
        {"lua",        "local x = 1 -- c\n"},
        {"css",        "a { color: red; } /* c */\n"},
        {"yaml",       "key: 1 # c\n"},
        {"toml",       "[t]\nkey = 1 # c\n"},
        {"sql",        "SELECT * FROM t -- c\n"},
        {"powershell", "if ($x) { 1 } # c\n"},
        {"html",       "<div class=\"x\">hi</div><!-- c -->\n"},
        {"xml",        "<a x=\"1\">t</a>\n"},
        {"php",        "<?php $x = 1; // c\n?>\n"},
        {"cmake",      "# c\nadd_library(foo STATIC a.c)\nif(X)\nendif()\n"},
    };
    for (const auto& c : cases) {
        CAPTURE(c.lang);
        const auto* spec = lexilla::lexer_spec_for(c.lang);
        REQUIRE(spec != nullptr);
        const auto spans = lexilla::highlight(*spec, c.src, thm);
        CHECK(!spans.empty());
    }
}

TEST_CASE("lexer registry: keyword/comment/number coloring lands") {
    const auto thm = theme::HelixTheme::make_default(true);

    // python: 'def' keyword at offset 0.
    {
        const std::string src = "def f():\n    return 1  # c\n";
        const auto spans = lexilla::highlight(*lexilla::lexer_spec_for("python"), src, thm);
        CHECK(span_covering(spans, 0) != nullptr);
    }
    // json: property "a" (offset 1) and number 42 (offset 6) both colored.
    {
        const std::string src = "{\"a\": 42}";
        const auto spans = lexilla::highlight(*lexilla::lexer_spec_for("json"), src, thm);
        CHECK(span_covering(spans, 1) != nullptr);
        CHECK(span_covering(spans, 6) != nullptr);
    }
}

TEST_CASE("lexer registry: semantic identifier coloring beyond keywords") {
    // Resolve the Helix scope assigned to the source byte at `off`.
    auto scope_at = [](const char* lang, const std::string& src, size_t off) {
        const auto lexed = lexilla::lex(*lexilla::lexer_spec_for(lang), src);
        return lexed.style_scope[static_cast<unsigned char>(lexed.styles[off])];
    };

    SUBCASE("python def/class names, builtins, exceptions") {
        const std::string src =
            "class Worker:\n"
            "    def run(self):\n"
            "        print(len(x))\n"
            "        raise ValueError\n";
        CHECK(scope_at("python", src, src.find("Worker"))     == "type");
        CHECK(scope_at("python", src, src.find("run"))        == "function");
        CHECK(scope_at("python", src, src.find("print"))      == "function.builtin");
        CHECK(scope_at("python", src, src.find("len"))        == "function.builtin");
        CHECK(scope_at("python", src, src.find("ValueError")) == "function.builtin");
    }
    SUBCASE("lua stdlib") {
        const std::string src = "print(string.format(math.floor(x)))\n";
        CHECK(scope_at("lua", src, src.find("print"))  == "function.builtin");
        CHECK(scope_at("lua", src, src.find("string")) == "function.builtin");
        CHECK(scope_at("lua", src, src.find("format")) == "function.builtin");
        CHECK(scope_at("lua", src, src.find("math"))   == "function.builtin");
    }
    SUBCASE("rust types") {
        const std::string src = "fn f(v: Vec<u32>) -> String { v }\n";
        CHECK(scope_at("rust", src, src.find("Vec"))    == "type");
        CHECK(scope_at("rust", src, src.find("u32"))    == "type");
        CHECK(scope_at("rust", src, src.find("String")) == "type");
    }
    SUBCASE("bash scalar variables") {
        // Bare scalars color; $vars inside double-quoted strings stay string
        // (LexBash's tokenization, which our SCALAR override cannot change).
        const std::string src = "echo $name\ncp $f /tmp\n";
        CHECK(scope_at("bash", src, src.find("$name") + 1) == "variable");
        CHECK(scope_at("bash", src, src.find("$f") + 1)    == "variable");
    }
}

TEST_CASE("lexer registry: gap languages have no spec (plain text)") {
    for (const char* lang : {"go", "vim", "dockerfile", "gitignore",
                             "git-config", "git_rebase", "gitattributes"}) {
        CAPTURE(lang);
        CHECK(lexilla::lexer_spec_for(lang) == nullptr);
    }
}
