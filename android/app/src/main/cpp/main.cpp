/* Android entry: NativeActivity (android_native_app_glue) -> runtime boot.
 * android_main runs on the glue's own thread; it becomes the runtime's "host main thread":
 * rt_boot() pumps plat_pump_events() (ALooper: lifecycle, input, sensors) until the guest exits. */
#include "gr_crash.h"
#include "gr_log.h"
#include "platform.h"
#include "../../../../../runtime/core/rt_boot.h"

#include <android/looper.h>
#include <android/native_window.h>
#include <android_native_app_glue.h>
#include <unistd.h>
#ifdef GR_ANDROID_BOOTSTRAP
#include <cerrno>
#include <cstring>
#include <dlfcn.h>
#include <sys/stat.h>
#endif

#ifdef GR_ANDROID_BOOTSTRAP
template <typename T>
static const T *guest_symbol(void *module, const char *name) {
    const auto *symbol = static_cast<const T *>(dlsym(module, name));
    if (!symbol) gr_log(GR_LOG_ERROR, "Prepared guest library is missing %s", name);
    return symbol;
}

static bool load_guest_module(const char *path, int fps, RtGuestModule &guest) {
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode) || (st.st_mode & (S_IWUSR | S_IWGRP | S_IWOTH))) {
        gr_log(GR_LOG_ERROR, "Prepared guest library must be a read-only regular file: %s", path);
        return false;
    }
    void *module = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!module) {
        gr_log(GR_LOG_ERROR, "Could not load prepared guest library %s: %s", path, dlerror());
        return false;
    }
    const auto *abi = guest_symbol<uint32_t>(module, "gr_guest_abi_version");
    if (abi && *abi == GR_GUEST_ABI_VERSION) {
        const auto *functions = guest_symbol<GuestFnEntry>(module, "g_func_table");
        const auto *function_count = guest_symbol<uint32_t>(module, "g_func_count");
        const auto *patches = guest_symbol<GuestDataPatch>(module, "g_data_patches");
        const auto *patch_count = guest_symbol<uint32_t>(module, "g_data_patch_count");
        auto select_fps = reinterpret_cast<void (*)(int)>(dlsym(module, "gr_guest_select_fps"));
        if (!select_fps) gr_log(GR_LOG_ERROR, "Prepared guest library is missing gr_guest_select_fps");
        if (functions && function_count && patches && patch_count && select_fps) {
            if (*function_count) {
                select_fps(fps);
                guest = { functions, *function_count, patches, fps == 60 ? *patch_count : 0u };
                return true;   // The guest tables and function pointers remain valid until _exit.
            }
            gr_log(GR_LOG_ERROR, "Prepared guest library has an empty function table");
        }
    } else if (abi) {
        gr_log(GR_LOG_ERROR, "Prepared guest ABI %u, expected %u", *abi, GR_GUEST_ABI_VERSION);
    }
    dlclose(module);
    return false;
}
#endif

[[noreturn]] static void finish_game(int result, const char *error_toast) {
    gr_log_flush();
    if (error_toast) gr_platform_toast(error_toast);
    /* Guest threads may still be inside Vulkan/audio code: do not unwind, just end the process. */
    usleep(300000);
    gr_log_shutdown();
    _exit(result);
}

static int32_t on_input(struct android_app *, AInputEvent *event) { return gr_platform_handle_input_event(event); }

void android_main(struct android_app *app) {
    app->onAppCmd = gr_platform_on_cmd;
    app->onInputEvent = on_input;

    gr_platform_init(app, /*sensor looper id*/ 4);
    gr_crash_install();   /* covers startup; the runtime installs its own guest-aware handler in rt_boot */
    RtBootConfig bc = { plat_app_root(), gr_platform_eboot_path(), plat_meta_dir(), plat_data_root(), {} };
#ifdef GR_ANDROID_BOOTSTRAP
    int fps;
    const char *guest_path = gr_platform_prepared_guest_path(&fps);
    if (!guest_path) {
        gr_log(GR_LOG_ERROR, "No usable prepared game spec from the launcher");
        finish_game(1, "Prepared game files are missing. Return to the launcher and press Play.");
    }
    if (!load_guest_module(guest_path, fps, bc.guest)) {
        if (unlink(guest_path) == 0 || errno == ENOENT) {
            finish_game(1, "Could not load the prepared game. Press Play again to rebuild it.");
        }
        gr_log(GR_LOG_ERROR, "Could not remove rejected guest library: %s", strerror(errno));
        finish_game(1, "Could not remove the incompatible game build. Use Share log in the launcher.");
    }
#else
    const int fps = GR_GAME_BUILD_FPS;
    bc.guest = { g_func_table, g_func_count, g_data_patches, g_data_patch_count };
#endif
    gr_log(GR_LOG_INFO, "Gravity Rush native port, Android (ABI=%s, fps=%d)",
#if defined(__aarch64__)
           "arm64-v8a",
#elif defined(__x86_64__)
           "x86_64",
#else
           "unknown",
#endif
           fps);

    if (!gr_platform_has_game_data()) {
        gr_platform_toast("Gravity Rush: import game data from the launcher first");
        gr_log(GR_LOG_ERROR, "no game data; waiting (copy the files, then relaunch)");
        while (!plat_should_quit()) { plat_pump_events(); usleep(50000); }
        gr_platform_shutdown();
        return;
    }

    /* The renderer needs an ANativeWindow before it can create its surface */
    while (!gr_platform_has_window() && !plat_should_quit()) { plat_pump_events(); usleep(10000); }
    gr_log(GR_LOG_INFO, "window ready, booting runtime");
    gr_platform_start_perf_thread();

    int r = rt_boot(&bc);
    gr_log(GR_LOG_INFO, "runtime exited with %d", r);
    finish_game(r, r == 0 ? nullptr : "Gravity Rush runtime exited with an error - use Share log");
}
