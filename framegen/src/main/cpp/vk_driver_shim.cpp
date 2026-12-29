// Minimal Vulkan loader shim for Granite/PyroWave, whose Context::init_loader(nullptr)
// dlopens the path in GRANITE_VULKAN_LIBRARY and resolves vkGetInstanceProcAddr from it.
// vk_driver.cpp points that variable at this library so PyroWave's default-device
// paths (preflight availability and the SDR CPU fallback) use the same selected
// driver as the framegen pipeline. Loaded RTLD_LOCAL by Granite; not linked into
// any library that exports Vulkan symbols.

#include <dlfcn.h>
#include <stddef.h>

#include "vk_driver.h"

namespace {
using VkVoidFunction = void (*)(void);
using GetInstanceProcAddrFn = VkVoidFunction (*)(void *instance, const char *name);
}  // namespace

extern "C" __attribute__((visibility("default")))
VkVoidFunction vkGetInstanceProcAddr(void *instance, const char *name) {
    if (name == nullptr) return nullptr;
    void *lib = mlvk_driver_open_loader();
    if (lib == nullptr) return nullptr;
    auto real = reinterpret_cast<GetInstanceProcAddrFn>(dlsym(lib, "vkGetInstanceProcAddr"));
    return real != nullptr ? real(instance, name) : nullptr;
}
