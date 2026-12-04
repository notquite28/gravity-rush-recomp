/* boot.c — runtime bring-up shared by every host (desktop main, Android NativeActivity). */
#include "rt.h"
#include "rt_boot.h"
#include "../platform.h"
#include <stdlib.h>

extern int g_trace_imports;

int rt_boot(const RtBootConfig *cfg) {
    char path[1200];
    rt_set_meta_dir(cfg->meta_dir ? cfg->meta_dir : plat_meta_dir());
    io_init(cfg->app_root ? cfg->app_root : plat_app_root(), plat_data_root());   /* creates data dirs */
    snprintf(path, sizeof path, "%s/runtime.log", cfg->log_dir ? cfg->log_dir : plat_data_root());
    log_open(path);
    if (getenv("GR_TRACE_IMPORTS")) g_trace_imports = atoi(getenv("GR_TRACE_IMPORTS"));
    RT_LOGI("Gravity Rush native runtime — boot (log %s)", path);
    if (!mem_init()) return 1;

    const char *eboot = cfg->eboot_path;
    if (!eboot) { snprintf(path, sizeof path, "%s/eboot.bin.elf", plat_app_root()); eboot = path; }
    if (!loader_load_eboot(eboot)) {
        rt_log(RT_LOG_ERROR, "cannot load eboot ELF '%s' (needs the decrypted eboot.bin.elf; set GR_EBOOT)", eboot);
        return 2;
    }
    const RtGuestModule *guest = &cfg->guest;
    for (uint32_t i = 0; i < guest->data_patch_count; i++) {  /* apply before any guest code */
        uint32_t a = guest->data_patches[i].addr, v = guest->data_patches[i].value;
        if (!a) continue;
        RT_LOGI("data patch %08x: %08x -> %08x", a, *(uint32_t *)(g_mem + a), v);
        memcpy(g_mem + a, &v, 4);
    }
    char sym[1200]; snprintf(sym, sizeof sym, "%s/functions.json", rt_meta_dir());
    loader_load_symbols(sym);
    imports_init(guest->functions, guest->function_count);
    libc_heap_init();
    libc_init();
    crash_install(guest->functions, guest->function_count);
    RT_LOGI("function table: %u recompiled functions", guest->function_count);
    if (!guest->function_count) {
        RT_LOGW("no recompiled code linked (stub gen) — stopping after initialization");
        return 0;
    }
    if (!rt_lookup(g_eboot.module_start)) {
        rt_note_missing(g_eboot.module_start);
        RT_LOGE("module_start %08x is not in the function table", g_eboot.module_start);
        return 3;
    }
    watchdog_start();
    kthread_run_main();
    return kthread_wait_all();
}
