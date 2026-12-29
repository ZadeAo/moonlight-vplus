// Routes every volkInitialize() call (framegen_pipeline, PyroWave decoder and
// lsfg-vk's Core::Instance) through the driver selection in vk_driver.cpp.
//
// volk.c is compiled with volkInitialize renamed to volkInitializeFromSystem
// (see CMakeLists.txt), so the linker binds all callers to the definition below.

#include <volk.h>
#include <dlfcn.h>

#include "vk_driver.h"

extern "C" VkResult volkInitializeFromSystem(void);

extern "C" VkResult volkInitialize(void) {
    void *lib = mlvk_driver_open_loader();
    if (lib == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    auto gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(lib, "vkGetInstanceProcAddr"));
    if (gipa == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    volkInitializeCustom(gipa);
    return VK_SUCCESS;
}
