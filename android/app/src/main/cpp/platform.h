/* platform.h - Android platform services. The runtime contract is <repo>/runtime/platform.h
 * (included here); this header only adds Android-specific helpers used by main.cpp. */
#ifndef GR_ANDROID_PLATFORM_H
#define GR_ANDROID_PLATFORM_H
#include "../../../../../runtime/platform.h"
#include <android/input.h>
#include <android_native_app_glue.h>

#ifdef __cplusplus
extern "C" {
#endif
typedef struct GrSensorSnapshot {
    uint64_t gyro_sample_count, accel_sample_count, quat_sample_count;
    float    raw_gyro_rads[3];         /* raw ASensorEvent gyro, device natural frame */
    float    raw_accel_ms2[3];         /* raw ASensorEvent accel (m/s^2), device natural frame */
    float    raw_quat[4];              /* raw TYPE_GAME_ROTATION_VECTOR {x,y,z,w}, natural frame */
    float    screen_quat[4];           /* screen->world {x,y,z,w} after display_rotation remap */
    float    vita_quat[4];             /* yaw-recentered Vita deviceQuat {x,y,z,w} (flat = 0,0,0,1) */
    int      gyro_available, accel_available, quat_available;
    int      gyro_rate_hz, accel_rate_hz, quat_rate_hz;
    int      display_rotation;         /* Surface.ROTATION_* (0..3) */
    int      motion_epoch;             /* incremented on rotation change or user recenter */
    uint64_t sensor_ts_us;             /* latest hardware sensor timestamp (us) */
    PlatInput input;                   /* converted (PlatInput contract) snapshot */
} GrSensorSnapshot;
void gr_platform_get_snapshot(GrSensorSnapshot *out);
void gr_platform_recenter_motion(const char *reason);
const char *gr_platform_eboot_path(void);   /* <files>/eboot.bin.elf (decrypted ELF) */
#ifdef GR_ANDROID_BOOTSTRAP
const char *gr_platform_prepared_guest_path(int *fps);  /* NULL when preparation is unavailable */
#endif
int  gr_platform_has_game_data(void);
int  gr_platform_has_window(void);
void gr_platform_toast(const char *msg);
void gr_platform_init(struct android_app *app, int sensor_looper_id);
void gr_platform_on_cmd(struct android_app *app, int32_t cmd);
int32_t gr_platform_handle_input_event(const AInputEvent *event);
void gr_platform_set_sensors_active(int active);
void gr_platform_process_sensor_events(void);
void gr_platform_set_sensor_ident(int id);
void gr_platform_shutdown(void);
void gr_platform_show_menu(void);          /* back long-press: Java game menu (resume / FPS overlay / settings / quit) */
void gr_hint_start(void);   /* ADPF hint session + thread placement log (gr_perfhint.cpp) */
void gr_hint_frame(void);   /* once per presented frame */
long gr_gpu_clock_mhz(void);
long gr_gpu_busy_pct(void);
int  gr_hint_reports(void);
void gr_platform_start_perf_thread(void);  /* periodic FPS / CPU / frequency summary in the log (GR_PERF=<seconds>, 0 = off) */
#ifdef __cplusplus
}
#endif
#endif
