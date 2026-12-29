// Custom GPU drivers, modelled after peanuts-native/engine/gfx/vk_android/vka_driver.c.
//
// DM_VK_DRIVER=<folder>   the folder holds the driver and its meta.json ("libraryName": the .so to load)
// DM_VK_DRIVER=<path>.so  that library (its folder must hold whatever else it loads)
// unset, empty, "system"  the system libvulkan.so
// DM_VK_HOOKDIR overrides where the hook libraries are; by default the folder
// libvkdriver.so was loaded from (beside libnxadreno.so, libhook_impl.so and
// libmain_hook.so inside the APK). A driver that fails to load falls back to the
// system one, with a log line saying why.

#include "vk_driver.h"

#include <android/log.h>
#include <ctype.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <mutex>
#include <string>
#include <vector>

#define LOG_TAG "VulkanDriver"
#define LOGI(...) ((void)__android_log_print(ANDROID_LOG_INFO,  LOG_TAG, __VA_ARGS__))
#define LOGW(...) ((void)__android_log_print(ANDROID_LOG_WARN,  LOG_TAG, __VA_ARGS__))
#define LOGE(...) ((void)__android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__))

namespace {

constexpr int kAdrenotoolsDriverCustom = 1;  // third-party/libadrenotools/include/adrenotools/priv.h
constexpr size_t kMaxMetaBytes = 64 * 1024;  // keep in sync with VulkanDriverStore.MAX_META
using OpenLibvulkanFn = void *(*)(int dlopen_mode, int feature_flags, const char *tmp_lib_dir,
                                  const char *hook_lib_dir, const char *custom_driver_dir,
                                  const char *custom_driver_name, const char *file_redirect_dir,
                                  void **user_mapping_handle);

std::mutex g_mutex;
bool g_tried = false;
bool g_shim_env_set = false;
void *g_loader = nullptr;
char g_tag[96] = {};
std::string g_requested_dir;  // selected driver directory; empty means system
std::string g_fallback_marker;  // written by hook_impl when the custom driver fails to load
int g_state = 0;              // 0 unopened, 1 custom, 2 system, 3 fallback

struct DriverIdentity {
    long long dir_dev{0};
    long long dir_ino{0};
    long long lib_dev{0};
    long long lib_ino{0};
    long long lib_size{0};
    long long lib_mtime{0};

    bool operator==(const DriverIdentity &other) const {
        return dir_dev == other.dir_dev && dir_ino == other.dir_ino &&
               lib_dev == other.lib_dev && lib_ino == other.lib_ino &&
               lib_size == other.lib_size && lib_mtime == other.lib_mtime;
    }
};
DriverIdentity g_active_identity;

std::string with_trailing_slash(const std::string &path) {
    if (path.empty() || path.back() == '/') return path;
    return path + '/';
}

// Directory and library identity lets mlvk_driver_apply_dir() notice that a
// driver was replaced in place with the same folder name after the loader had
// already opened the old files.
DriverIdentity capture_identity(const std::string &dir, const std::string &library) {
    DriverIdentity identity;
    struct stat st {};
    if (stat(dir.c_str(), &st) == 0) {
        identity.dir_dev = static_cast<long long>(st.st_dev);
        identity.dir_ino = static_cast<long long>(st.st_ino);
    }
    const std::string library_path = dir + library;
    if (stat(library_path.c_str(), &st) == 0) {
        identity.lib_dev = static_cast<long long>(st.st_dev);
        identity.lib_ino = static_cast<long long>(st.st_ino);
        identity.lib_size = static_cast<long long>(st.st_size);
        identity.lib_mtime = static_cast<long long>(st.st_mtime);
    }
    return identity;
}

// Must be called with g_mutex held.
void refresh_fallback_state_locked() {
    if (g_state == 1 && !g_fallback_marker.empty() &&
        access(g_fallback_marker.c_str(), F_OK) == 0) {
        g_state = 3;
        LOGW("custom GPU driver failed inside libadrenotools hooks; the system driver is used");
    }
}

// libvkdriver_shim.so beside libvkdriver.so exposes vkGetInstanceProcAddr backed
// by mlvk_driver_open_loader() for Granite's GRANITE_VULKAN_LIBRARY lookup. It is
// set for both system and custom drivers so Granite's loader initialization also
// goes through mlvk_driver_open_loader() and is tracked by g_tried.
void point_granite_at_shim() {
    if (g_shim_env_set) return;
    Dl_info di;
    if (!dladdr(reinterpret_cast<void *>(&mlvk_driver_open_loader), &di) || !di.dli_fname) return;
    std::string path(di.dli_fname);
    const size_t slash = path.rfind('/');
    if (slash == std::string::npos) return;
    path.resize(slash + 1);
    path += "libvkdriver_shim.so";
    if (setenv("GRANITE_VULKAN_LIBRARY", path.c_str(), 1) == 0) {
        g_shim_env_set = true;
    }
}

// "libraryName" from a driver folder's meta.json: the one string value the
// loader needs (a small JSON file; no parser needed for one key).
bool meta_library(const char *dir, std::string &out) {
    char path[1024];
    snprintf(path, sizeof path, "%s/meta.json", dir);
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    std::vector<char> buf(kMaxMetaBytes + 1);
    size_t n = fread(buf.data(), 1, kMaxMetaBytes, f);
    fclose(f);
    buf[n] = 0;
    char *k = strstr(buf.data(), "\"libraryName\"");
    if (!k) return false;
    char *c = strchr(k + 13, ':');
    if (!c) return false;
    char *q = strchr(c, '"');
    if (!q) return false;
    char *e = strchr(q + 1, '"');
    if (!e || e == q + 1 || (size_t)(e - q - 1) >= 256) return false;
    out.assign(q + 1, static_cast<size_t>(e - q - 1));
    // Match VulkanDriverStore.readDriver(), which trims the value.
    size_t begin = 0;
    size_t end = out.size();
    while (begin < end && isspace(static_cast<unsigned char>(out[begin]))) ++begin;
    while (end > begin && isspace(static_cast<unsigned char>(out[end - 1]))) --end;
    out = out.substr(begin, end - begin);
    return !out.empty() && out.find('/') == std::string::npos && out.find('\\') == std::string::npos;
}

// Identity of the driver named by requested, which is either a driver folder
// (with meta.json) or a .so path. Used to detect same-path replacements.
DriverIdentity current_driver_identity(const std::string &requested) {
    if (requested.empty()) return DriverIdentity{};
    if (requested.size() > 3 && requested.compare(requested.size() - 3, 3, ".so") == 0) {
        const size_t slash = requested.rfind('/');
        if (slash == std::string::npos || slash == 0) return DriverIdentity{};
        return capture_identity(requested.substr(0, slash + 1), requested.substr(slash + 1));
    }
    const std::string dir = with_trailing_slash(requested);
    std::string library;
    if (!meta_library(requested.c_str(), library)) library.clear();
    return capture_identity(dir, library);
}

void set_tag(const char *s) {
    size_t n = 0;
    for (; *s && n + 1 < sizeof g_tag; s++) {
        g_tag[n++] = isalnum(static_cast<unsigned char>(*s)) || *s == '-' || *s == '_' || *s == '.' ? *s : '_';
    }
    g_tag[n] = 0;
}

// Adreno: the texture unit's UBWC flag hint has to match the system driver's.
// Qualcomm v6xx drivers leave it off, v7xx ones set it; Mesa's default is off,
// so Turnip next to a v7xx system driver flips it under SurfaceFlinger and
// compressed buffers come out garbled. Derive the hint from the system driver's
// version ("V@0863" of libGLESv2_adreno.so), falling back to the GPU model when
// the version is unavailable. An existing FD_DEV_FEATURES always wins;
// DM_VK_TU_UBWC_HINT=0 leaves it alone.
int adreno_system_version() {
    int fd = open("/vendor/lib64/libGLESv2_adreno.so", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    static char buf[1 << 20];
    size_t keep = 0;
    int v = 0;
    ssize_t n;
    while (!v && (n = read(fd, buf + keep, sizeof buf - keep)) > 0) {
        size_t len = keep + static_cast<size_t>(n);
        for (size_t i = 0; i + 7 <= len && !v; i++) {
            if (buf[i] == 'V' && buf[i + 1] == '@' &&
                isdigit(static_cast<unsigned char>(buf[i + 2])) &&
                isdigit(static_cast<unsigned char>(buf[i + 5]))) {
                v = atoi(buf + i + 2);
            }
        }
        keep = len < 8 ? len : 8;
        memmove(buf, buf + len - keep, keep);
    }
    close(fd);
    return v;
}

std::string lower_ascii(std::string s) {
    for (char &c : s) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    return s;
}

// Turnip packages use several library/folder names: vulkan.ad07xx.so,
// vulkan.adreno.so, Mesa/Turnip folders, etc.
bool looks_like_turnip(const std::string &libraryName, const std::string &driverDir) {
    const std::string name = lower_ascii(libraryName);
    const std::string dir = lower_ascii(driverDir);
    return name.find("vulkan.ad") != std::string::npos ||
           name.find("turnip") != std::string::npos ||
           name.find("freedreno") != std::string::npos ||
           dir.find("turnip") != std::string::npos ||
           dir.find("mesa") != std::string::npos ||
           dir.find("freedreno") != std::string::npos;
}

int adreno_model_number(const char *model) {
    if (model == nullptr) return 0;
    const char *p = model;
    while (*p && !isdigit(static_cast<unsigned char>(*p))) ++p;
    int value = 0;
    while (*p && isdigit(static_cast<unsigned char>(*p))) {
        value = value * 10 + (*p - '0');
        ++p;
    }
    return value;
}

void ubwc_hint(const char *libraryName, const std::string &driverDir) {
    const char *flag = getenv("DM_VK_TU_UBWC_HINT");
    if (getenv("FD_DEV_FEATURES") || (flag && *flag && strcmp(flag, "0") == 0)) {
        LOGI("Turnip: FD_DEV_FEATURES %s", getenv("FD_DEV_FEATURES")
                 ? "set by the environment, kept"
                 : "left alone (DM_VK_TU_UBWC_HINT=0)");
        return;
    }
    char model[64] = "";
    int fd = open("/sys/class/kgsl/kgsl-3d0/gpu_model", O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        ssize_t n = read(fd, model, sizeof model - 1);
        close(fd);
        if (n > 0) model[n] = 0;
        for (ssize_t i = strlen(model) - 1; i >= 0 && isspace(static_cast<unsigned char>(model[i])); --i) {
            model[i] = 0;
        }
    }
    const int version = adreno_system_version();
    const int modelNumber = adreno_model_number(model);
    int hint = -1;
    const char *source = "none";
    if (version > 0) {
        hint = version >= 700 ? 1 : 0;
        source = "system driver version";
    } else if (modelNumber >= 600) {
        hint = modelNumber >= 700 ? 1 : 0;
        source = "gpu_model";
    }
    if (hint < 0) {
        LOGI("Turnip: cannot determine UBWC flag hint (gpu_model \"%s\", lib %s, dir %s): FD_DEV_FEATURES left alone",
             model, libraryName, driverDir.c_str());
        return;
    }
    setenv("FD_DEV_FEATURES", hint != 0 ? "enable_tp_ubwc_flag_hint=1" : "enable_tp_ubwc_flag_hint=0", 0);
    LOGI("Turnip (lib %s, dir %s), gpu_model \"%s\", system driver V@%04d, hint from %s: FD_DEV_FEATURES=%s",
         libraryName, driverDir.c_str(), model, version, source, getenv("FD_DEV_FEATURES"));
}

// Called with g_mutex held. Returns the custom libvulkan handle, or NULL to use
// the system loader.
void *driver_open() {
    const char *drv = getenv("DM_VK_DRIVER");
    if (!drv || !*drv || !strcmp(drv, "system")) return nullptr;

    std::string dir;
    std::string name;
    const std::string spec(drv);
    if (spec.size() > 3 && spec.compare(spec.size() - 3, 3, ".so") == 0) {
        const size_t slash = spec.rfind('/');
        if (slash == std::string::npos || slash == 0 || spec.size() - slash - 1 >= 256) {
            LOGE("DM_VK_DRIVER=%s: not a full path: the system driver is used", drv);
            return nullptr;
        }
        dir = spec.substr(0, slash + 1);
        name = spec.substr(slash + 1);
    } else {
        dir = spec;
        if (dir.back() != '/') dir.push_back('/');
        if (!meta_library(drv, name)) {
            g_active_identity = capture_identity(dir, "");
            LOGE("DM_VK_DRIVER=%s: no meta.json with a libraryName there: the system driver is used", drv);
            return nullptr;
        }
    }
    g_active_identity = capture_identity(dir, name);
    if (dir.rfind("/sdcard/", 0) == 0 || dir.rfind("/storage/", 0) == 0) {
        LOGE("DM_VK_DRIVER=%s is on shared storage, where libraries cannot be loaded: install the driver from the app (it goes into the app's private files)", drv);
    }

    std::string hook;
    const char *hd = getenv("DM_VK_HOOKDIR");
    if (hd && *hd) {
        hook = hd;
        if (hook.back() != '/') hook.push_back('/');
    } else {
        Dl_info di;
        const char *sl;
        if (!dladdr(reinterpret_cast<void *>(&mlvk_driver_open_loader), &di) || !di.dli_fname ||
            !(sl = strrchr(di.dli_fname, '/'))) {
            LOGE("DM_VK_DRIVER: cannot tell where libvkdriver.so is: the system driver is used");
            return nullptr;
        }
        hook.assign(di.dli_fname, static_cast<size_t>(sl - di.dli_fname) + 1);
    }

    if (looks_like_turnip(name, dir)) ubwc_hint(name.c_str(), dir);

    void *at = dlopen("libnxadreno.so", RTLD_NOW | RTLD_LOCAL);
    OpenLibvulkanFn open_vk =
        at ? reinterpret_cast<OpenLibvulkanFn>(dlsym(at, "adrenotools_open_libvulkan")) : nullptr;
    if (!open_vk) {
        LOGE("DM_VK_DRIVER: libnxadreno.so not loaded (%s): the system driver is used", dlerror());
        return nullptr;
    }

    // Let hook_impl leave a marker if the custom .so fails to open inside
    // libadrenotools and the loader falls back to the system vendor driver.
    const std::string marker = dir + ".vk_driver_fallback";
    unlink(marker.c_str());
    setenv("MLVK_DRIVER_MARKER", marker.c_str(), 1);
    g_fallback_marker = marker;

    void *lib = open_vk(RTLD_NOW, kAdrenotoolsDriverCustom, nullptr, hook.c_str(), dir.c_str(),
                        name.c_str(), nullptr, nullptr);
    if (!lib) {
        LOGE("DM_VK_DRIVER: adrenotools could not load %s%s (hooks in %s; logcat tags adrenotools / hook_impl say why): the system driver is used",
             dir.c_str(), name.c_str(), hook.c_str());
        return nullptr;
    }

    // Tag by the folder name (its basename without the trailing slash), else by the library name.
    std::string folder = dir.substr(0, dir.size() - 1);
    const size_t slash = folder.rfind('/');
    const std::string base = slash == std::string::npos ? folder : folder.substr(slash + 1);
    set_tag(base.empty() ? name.c_str() : base.c_str());
    point_granite_at_shim();
    LOGI("custom GPU driver: %s%s (hooks in %s)", dir.c_str(), name.c_str(), hook.c_str());
    return lib;
}

}  // namespace

extern "C" void *mlvk_driver_open_loader(void) {
    std::lock_guard<std::mutex> lock(g_mutex);
    point_granite_at_shim();
    if (!g_tried) {
        g_tried = true;
        const char *drv = getenv("DM_VK_DRIVER");
        g_requested_dir = (drv && *drv && strcmp(drv, "system") != 0) ? drv : "";
        const bool custom_requested = !g_requested_dir.empty();
        g_loader = driver_open();
        if (g_loader == nullptr) {
            g_loader = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
            if (g_loader == nullptr) {
                g_loader = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
            }
            if (g_loader == nullptr) {
                LOGE("system libvulkan.so could not be loaded: %s", dlerror());
                g_state = custom_requested ? 3 : 2;
            } else {
                LOGI("Vulkan driver: system");
                g_state = custom_requested ? 3 : 2;
            }
        } else {
            g_state = 1;
        }
    }
    return g_loader;
}

extern "C" const char *mlvk_driver_tag(void) {
    return g_tag[0] ? g_tag : nullptr;
}

extern "C" int mlvk_driver_state(void) {
    std::lock_guard<std::mutex> lock(g_mutex);
    refresh_fallback_state_locked();
    return g_state;
}

extern "C" void mlvk_driver_active_dir(char *out, size_t cap) {
    if (out == nullptr || cap == 0) return;
    std::lock_guard<std::mutex> lock(g_mutex);
    snprintf(out, cap, "%s", g_requested_dir.c_str());
}

extern "C" int mlvk_driver_is_restart_required(const char *driver_dir) {
    std::lock_guard<std::mutex> lock(g_mutex);
    refresh_fallback_state_locked();
    const std::string requested = driver_dir ? driver_dir : "";
    if (!g_tried) {
        return requested != g_requested_dir ? 1 : 0;
    }
    if (requested != g_requested_dir) return 1;
    if (!requested.empty()) {
        const DriverIdentity current = current_driver_identity(requested);
        if (!(current == g_active_identity)) return 1;
    }
    return 0;
}

extern "C" int mlvk_driver_apply_dir(const char *driver_dir) {
    std::lock_guard<std::mutex> lock(g_mutex);
    const std::string requested = driver_dir ? driver_dir : "";
    point_granite_at_shim();
    if (g_tried) {
        if (requested != g_requested_dir) {
            LOGW("DM_VK_DRIVER selection changed after the Vulkan loader was opened; restart the app to apply");
            return 0;
        }
        if (!requested.empty()) {
            const DriverIdentity current = current_driver_identity(requested);
            if (!(current == g_active_identity)) {
                LOGW("DM_VK_DRIVER contents changed after the Vulkan loader was opened; restart the app to apply");
                return 0;
            }
        }
        return 1;
    }
    if (!requested.empty()) {
        setenv("DM_VK_DRIVER", requested.c_str(), 1);
        LOGI("DM_VK_DRIVER -> %s", requested.c_str());
    } else {
        unsetenv("DM_VK_DRIVER");
        LOGI("DM_VK_DRIVER cleared: system driver");
    }
    g_requested_dir = requested;
    return 1;
}
