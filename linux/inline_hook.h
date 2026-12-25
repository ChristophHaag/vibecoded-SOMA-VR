#pragma once

#include <cstddef>
#include <cstdint>

namespace hook {

struct InlineHook {
    void*  target = nullptr;
    void*  detour = nullptr;
    void*  trampoline = nullptr;
    size_t stolenBytes = 0;
    uint8_t origBytes[32]{};
    bool   installed = false;
};

// Installs a 14-byte absolute jump hook at `target` redirecting to `detour`.
// On success, `*outTrampoline` receives a callable trampoline for the original function.
bool Install(void* target, void* detour, void** outTrampoline, InlineHook* outHook = nullptr);

} // namespace hook
