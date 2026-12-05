/* rt_boot.h — entry point for host applications. */
#ifndef RT_BOOT_H
#define RT_BOOT_H
#include "../guest.h"
#ifdef __cplusplus
extern "C" {
#endif
#define GR_GUEST_ABI_VERSION 2u

/* Tables stay loaded for the lifetime of the guest process. */
typedef struct RtGuestModule {
    const struct GuestFnEntry *functions;
    uint32_t function_count;
    const struct GuestDataPatch *data_patches;
    uint32_t data_patch_count;
} RtGuestModule;

typedef struct RtBootConfig {
    const char *app_root;     /* NULL = plat_app_root() */
    const char *eboot_path;   /* decrypted eboot ELF; NULL = <app_root>/eboot.bin.elf */
    const char *meta_dir;     /* functions.json / missing_functions.txt; NULL = plat_meta_dir() */
    const char *log_dir;      /* runtime.log location; NULL = plat_data_root() */
    RtGuestModule guest;
} RtBootConfig;
/* Loads everything, starts the guest main thread and pumps platform events on the calling
 * (host main) thread until the guest process exits. Returns the exit code. */
int rt_boot(const RtBootConfig *cfg);
#ifdef __cplusplus
}
#endif
#endif
