#pragma once

#include "wlx_core/abi.h"
#include <string>

namespace wlx::core::registry {


struct WLX_CORE_API CoreConfig {
    std::string theme       = "default";  // dark theme name (used as fallback for both modes)
    std::string theme_light = "";    // light-mode override; empty = auto-detect "<theme>_light"

    static CoreConfig load(const std::wstring& core_dir);
};

}  // namespace wlx::core::registry
