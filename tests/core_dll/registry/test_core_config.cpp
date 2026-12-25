#include <doctest/doctest.h>
#include "core_dll/registry/core_config.h"
#include <fstream>
#include <filesystem>
#include <string>

using namespace wlx::core::registry;

namespace fs = std::filesystem;

static std::wstring make_temp_toml(const std::string& body) {
    auto dir = fs::temp_directory_path() / "wlx_core_cfg_test";
    fs::create_directories(dir);
    auto p = dir / "wlx-listerine-core.toml";
    std::ofstream(p) << body;
    return p.parent_path().wstring() + L"\\";
}

TEST_CASE("CoreConfig falls back on parse failure") {
    auto dir = make_temp_toml("this is not :: valid TOML\n");
    auto cfg = CoreConfig::load(dir);
    CHECK(cfg.theme == "default");
}

TEST_CASE("CoreConfig parses theme names") {
    auto dir = make_temp_toml(
        "[theme]\ndark = \"my-theme\"\nlight = \"my-theme-light\"\n");
    auto cfg = CoreConfig::load(dir);
    CHECK(cfg.theme == "my-theme");
    CHECK(cfg.theme_light == "my-theme-light");
}

TEST_CASE("CoreConfig defaults theme when missing") {
    auto cfg = CoreConfig::load(L"definitely_does_not_exist\\");
    CHECK(cfg.theme == "default");
    CHECK(cfg.theme_light == "");
}

TEST_CASE("CoreConfig empty dark theme keeps default") {
    auto dir = make_temp_toml("[theme]\ndark = \"\"\n");
    auto cfg = CoreConfig::load(dir);
    CHECK(cfg.theme == "default");
}
