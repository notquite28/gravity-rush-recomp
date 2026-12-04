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


static int32_t on_input(struct android_app *, AInputEvent *event) { return gr_platform_handle_input_event(event); }

void android_main(struct android_app *app) {
    app->onAppCmd = gr_platform_on_cmd;
    app->onInputEvent = on_input;

    gr_platform_init(app, /*sensor looper id*/ 4);
    gr_crash_install();   /* covers startup; the runtime installs its own guest-aware handler in rt_boot */
    gr_log(GR_LOG_INFO, "Gravity Rush native port, Android (ABI=%s, fps=%d)",
#if defined(__aarch64__)
           "arm64-v8a",
#elif defined(__x86_64__)
           "x86_64",
#else
           "unknown",
#endif
           GR_GAME_BUILD_FPS);

    if (!gr_platform_has_game_data()) {
        gr_platform_toast("Gravity Rush: game not imported yet - open the launcher and import the .pkg");
        gr_log(GR_LOG_ERROR, "no game data; waiting (copy the files, then relaunch)");
        while (!plat_should_quit()) { plat_pump_events(); usleep(50000); }
        gr_platform_shutdown();
        return;
    }

    /* The renderer needs an ANativeWindow before it can create its surface */
    while (!gr_platform_has_window() && !plat_should_quit()) { plat_pump_events(); usleep(10000); }
    gr_log(GR_LOG_INFO, "window ready, booting runtime");
    gr_platform_start_perf_thread();

    RtBootConfig bc = { plat_app_root(), gr_platform_eboot_path(), plat_meta_dir(), plat_data_root() };
    int r = rt_boot(&bc);
    gr_log(GR_LOG_INFO, "runtime exited with %d", r);
    gr_log_flush();
    if (r != 0) gr_platform_toast("Gravity Rush runtime exited with an error - use Share log");
    /* guest threads may still be inside Vulkan/audio code: do not unwind, just end the process */
    usleep(300000);
    gr_log_shutdown();
    _exit(r);
}
