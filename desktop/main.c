/* main.c — Windows desktop host: grport.exe [--app DIR] [--eboot ELF] [--data DIR] [--meta DIR] [--scale N]
 * Defaults come from CMake (GR_DEFAULT_*) and can be overridden by env GR_APP_ROOT / GR_EBOOT /
 * GR_DATA_ROOT / GR_META_DIR. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "desktop.h"
#include "../runtime/core/rt_boot.h"

#ifndef GR_DEFAULT_APP_ROOT
#define GR_DEFAULT_APP_ROOT "app"
#endif
#ifndef GR_DEFAULT_EBOOT
#define GR_DEFAULT_EBOOT "eboot.bin.elf"
#endif
#ifndef GR_DEFAULT_META
#define GR_DEFAULT_META "meta"
#endif
#ifndef GR_DEFAULT_DATA
#define GR_DEFAULT_DATA "data"
#endif

static const char *envor(const char *e, const char *d) { const char *v = getenv(e); return (v && *v) ? v : d; }

int main(int argc, char **argv) {
    DesktopConfig dc = { envor("GR_APP_ROOT", GR_DEFAULT_APP_ROOT), envor("GR_DATA_ROOT", GR_DEFAULT_DATA),
                         envor("GR_META_DIR", GR_DEFAULT_META), 2 };
    const char *eboot = envor("GR_EBOOT", GR_DEFAULT_EBOOT);
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--app") && i + 1 < argc) dc.app_root = argv[++i];
        else if (!strcmp(argv[i], "--eboot") && i + 1 < argc) eboot = argv[++i];
        else if (!strcmp(argv[i], "--data") && i + 1 < argc) dc.data_root = argv[++i];
        else if (!strcmp(argv[i], "--meta") && i + 1 < argc) dc.meta_dir = argv[++i];
        else if (!strcmp(argv[i], "--scale") && i + 1 < argc) dc.scale = atoi(argv[++i]);
        else { fprintf(stderr, "usage: %s [--app DIR] [--eboot ELF] [--data DIR] [--meta DIR] [--scale N]\n", argv[0]); return 1; }
    }
    if (dc.scale < 1) dc.scale = 1;
    if (desktop_init(&dc) != 0) return 1;
    RtBootConfig bc = { dc.app_root, eboot, dc.meta_dir, dc.data_root,
                        { g_func_table, g_func_count, g_data_patches, g_data_patch_count } };
    int r = rt_boot(&bc);
    fprintf(stderr, "runtime exited with %d\n", r);
    /* guest threads may still be inside GXM/Vulkan or audio code: never unload SDL/Vulkan under them */
    fflush(NULL);
    _exit(r);
}
