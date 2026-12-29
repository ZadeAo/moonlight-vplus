// Process-wide Vulkan loader selection for custom GPU drivers (DM_VK_DRIVER).
//
// A driver installed by the user (a Mesa Turnip build or another driver package
// with meta.json + .so, laid out as Eden/peanuts-native driver zips are) is
// loaded through libadrenotools. When no driver is selected the system
// libvulkan.so is used unchanged.
#pragma once

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

// Returns a dlopen handle to the Vulkan loader that should be used in this
// process: the custom driver loaded via libadrenotools when DM_VK_DRIVER names
// one, otherwise the system libvulkan.so. The result is cached for the lifetime
// of the process and the returned handle must not be closed by the caller.
// Returns NULL only if even the system loader could not be opened.
void *mlvk_driver_open_loader(void);

// File-name-safe tag of the custom driver in use, or NULL when the system
// driver is in use.
const char *mlvk_driver_tag(void);

// State of the selected Vulkan loader:
//   0 not opened yet, 1 custom driver opened, 2 system driver opened,
//   3 custom driver failed to load and fell back to the system driver.
int mlvk_driver_state(void);

// Updates the selected driver directory (NULL/empty means the system driver).
// Returns 1 when the selection is already active or was applied, or 0 when a
// Vulkan loader has already been opened in this process with a different
// selection (the new selection needs an app restart).
int mlvk_driver_apply_dir(const char *driver_dir);

// Writes the driver directory in effect for this process ("" for the system
// driver) into out. Used by the UI to detect a pending restart.
void mlvk_driver_active_dir(char *out, size_t cap);

// Returns 1 when the requested driver directory is not the one already loaded
// in this process, or when its files were replaced after being loaded (a restart
// is needed to apply it).
int mlvk_driver_is_restart_required(const char *driver_dir);

#ifdef __cplusplus
}
#endif
