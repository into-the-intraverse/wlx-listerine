#include "runtime/host/async_loader.h"

#define WLX_TRACE_TAG L"wlx-host"
#include "runtime/diagnostics/wlx_trace.h"

#include <mutex>

namespace wlx::runtime::host {

// Anchor symbol so GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS resolves to the module
// this code is linked into (the .wlx64), not the EXE.
static void pin_anchor() {}

bool pin_plugin_module_once() {
    static std::once_flag once;
    static bool pinned = false;
    std::call_once(once, [] {
        HMODULE h = nullptr;
        // PIN makes the reference permanent (refcount maxed; never unloads);
        // FROM_ADDRESS resolves the module from the anchor's address.
        // Do not add UNCHANGED_REFCOUNT: Windows rejects it together with PIN
        // (ERROR_INVALID_PARAMETER) and nothing gets pinned.
        pinned = GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_PIN |
                                        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
                                    reinterpret_cast<LPCWSTR>(&pin_anchor), &h) != FALSE;
        if (!pinned)
            WLX_TRACE(L"pin_plugin_module_once: GetModuleHandleExW failed (%lu)",
                      GetLastError());
    });
    return pinned;
}

}  // namespace wlx::runtime::host
