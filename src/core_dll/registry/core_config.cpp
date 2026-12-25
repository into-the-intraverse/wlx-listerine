#include "core_dll/registry/core_config.h"
#define NOMINMAX
#include <windows.h>
#include <toml++/toml.hpp>
#include <filesystem>
#include <string>

namespace wlx::core::registry {


CoreConfig CoreConfig::load(const std::wstring& core_dir) {
    CoreConfig cfg;
    std::filesystem::path path = std::filesystem::path(core_dir) / "wlx-listerine-core.toml";

    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) return cfg;

    try {
        auto tbl = toml::parse_file(path.wstring());

        if (auto v = tbl["theme"]["dark"].value<std::string>()) {
            if (!v->empty()) cfg.theme = *v;
        }
        if (auto v = tbl["theme"]["light"].value<std::string>()) {
            cfg.theme_light = *v;
        }
    } catch (const toml::parse_error& e) {
        std::wstring msg = L"[wlx-core] CoreConfig parse error: ";
        const char* what = e.what();
        while (what && *what) {
            msg += static_cast<wchar_t>(static_cast<unsigned char>(*what));
            ++what;
        }
        msg += L"\n";
        OutputDebugStringW(msg.c_str());
    } catch (...) {
        OutputDebugStringW(L"[wlx-core] CoreConfig: unknown parse failure\n");
    }
    return cfg;
}

}  // namespace wlx::core::registry
