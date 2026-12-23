#include "platform.h"
#include "gr_log.h"
#include "gr_pacing_window.h"
#include "gr_joystick_rearm.h"
#include "gr_picker_input_gate.h"

#ifdef GR_HAVE_ADRENOTOOLS
#include <adrenotools/driver.h>
#endif
#if defined(GR_HAVE_ADRENOTOOLS) || defined(GR_ANDROID_BOOTSTRAP)
#include <string>
#endif

#include <android/input.h>
#include <android/keycodes.h>
#include <android/looper.h>
#include <android/log.h>
#include <android/native_window.h>
#include <aaudio/AAudio.h>
#include <dlfcn.h>
#include <unistd.h>
#include <fcntl.h>
#include <thread>
#define VK_USE_PLATFORM_ANDROID_KHR 1
#include <vulkan/vulkan.h>
#include <vulkan/vulkan_android.h>
#include "../../../../../runtime/input/input.h"
#include <android/native_activity.h>
#include <android/sensor.h>
#include <android_native_app_glue.h>
#include <jni.h>

#include <algorithm>
#include <atomic>
#include <mutex>
#include <vector>
#include <dirent.h>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <pthread.h>
#include <sys/stat.h>
#include <time.h>

namespace {

constexpr int kDefaultSensorRateHz = 200;
constexpr int kMinSensorRateHz = 30;
constexpr int kMaxSensorRateHz = 500;
constexpr float kGravityMs2 = 9.80665f;
constexpr double kInvSqrt2 = 0.70710678118654752440;
constexpr uint64_t kFlickPeakHoldUs = 35000ULL; /* 35 ms (>1 frame @ 30 Hz) so 5 ms upward flick peaks aren't missed */
constexpr float kFlickArmVitaZG = 0.15f;       /* Gravity Rush FUN_814377c0 arms jump at acc_vita.z > +0.1 g */

enum class RecenterMode { Button, LongPress, Off };

struct QuatD {
    double w, x, y, z;
};

QuatD qmul(QuatD a, QuatD b) {
    return {
        a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z,
        a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
        a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
        a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w
    };
}

QuatD qnorm(QuatD q) {
    double n = std::sqrt(q.w * q.w + q.x * q.x + q.y * q.y + q.z * q.z);
    if (n < 1e-9) return {1.0, 0.0, 0.0, 0.0};
    return {q.w / n, q.x / n, q.y / n, q.z / n};
}

QuatD qexp(double x, double y, double z) {
    double a = std::sqrt(x * x + y * y + z * z);
    if (a < 1e-9) return {1.0, x * 0.5, y * 0.5, z * 0.5};
    double s = std::sin(a * 0.5) / a;
    return {std::cos(a * 0.5), x * s, y * s, z * s};
}

void qrot_inv(QuatD q, const double v[3], double o[3]) {
    QuatD c = {q.w, -q.x, -q.y, -q.z};
    QuatD p = {0.0, v[0], v[1], v[2]};
    QuatD r = qmul(qmul(c, p), q);
    o[0] = r.x;
    o[1] = r.y;
    o[2] = r.z;
}

/* Android TYPE_GAME_ROTATION_VECTOR q_0 = {x,y,z,w} (device natural -> world) to
 * Vita landscape screen frame q_scr = q_0 * q_z(-alpha) (screen -> world).
 * Matches meta/gyro.md §6.2.C for all 4 Surface.ROTATION_* values. */
void android_quat_to_screen(const float raw[4], int rot, float out[4]) {
    double x = raw[0], y = raw[1], z = raw[2], w = raw[3];
    if (std::fabs(w) < 1e-7) {
        double s2 = x * x + y * y + z * z;
        w = (s2 < 1.0) ? std::sqrt(1.0 - s2) : 0.0;
    }
    double n = std::sqrt(x * x + y * y + z * z + w * w);
    if (n < 1e-9) {
        out[0] = out[1] = out[2] = 0.0f;
        out[3] = 1.0f;
        return;
    }
    x /= n; y /= n; z /= n; w /= n;

    double ox, oy, oz, ow;
    switch (rot & 3) {
    case 1: /* ROTATION_90 (landscape left, alpha = +90 deg) */
        ox = (x - y) * kInvSqrt2;
        oy = (x + y) * kInvSqrt2;
        oz = (z - w) * kInvSqrt2;
        ow = (w + z) * kInvSqrt2;
        break;
    case 2: /* ROTATION_180 */
        ox = -y;
        oy =  x;
        oz = -w;
        ow =  z;
        break;
    case 3: /* ROTATION_270 (reverse landscape right, alpha = -90 deg) */
        ox = (x + y) * kInvSqrt2;
        oy = (y - x) * kInvSqrt2;
        oz = (z + w) * kInvSqrt2;
        ow = (w - z) * kInvSqrt2;
        break;
    default: /* ROTATION_0 */
        ox = x; oy = y; oz = z; ow = w;
        break;
    }
    double on = std::sqrt(ox * ox + oy * oy + oz * oz + ow * ow);
    if (on < 1e-9) {
        out[0] = out[1] = out[2] = 0.0f;
        out[3] = 1.0f;
        return;
    }
    out[0] = static_cast<float>(ox / on);
    out[1] = static_cast<float>(oy / on);
    out[2] = static_cast<float>(oz / on);
    out[3] = static_cast<float>(ow / on);
}

/* Compute world-Z yaw-zeroing left-multiplier q_yaw_offset = q_z(-psi) using
 * gimbal-lock-free horizontal +X projection (safe at both 0 deg flat and 90 deg upright). */
QuatD compute_yaw_zero_offset(const float q_scr[4]) {
    double qx = q_scr[0], qy = q_scr[1], qz = q_scr[2], qw = q_scr[3];
    double xw_x = 1.0 - 2.0 * (qy * qy + qz * qz);
    double xw_y = 2.0 * (qx * qy + qw * qz);
    double psi;
    if (xw_x * xw_x + xw_y * xw_y > 1e-4) {
        psi = std::atan2(xw_y, xw_x);
    } else {
        double yw_x = 2.0 * (qx * qy - qw * qz);
        double yw_y = 1.0 - 2.0 * (qx * qx + qz * qz);
        psi = std::atan2(-yw_x, yw_y);
    }
    return {std::cos(-psi * 0.5), 0.0, 0.0, std::sin(-psi * 0.5)};
}

QuatD gravity_align_quat(const float acc_spec[3]) {
    double ax = acc_spec[0], ay = acc_spec[1], az = acc_spec[2];
    double n = std::sqrt(ax * ax + ay * ay + az * az);
    if (n < 0.3) return {1.0, 0.0, 0.0, 0.0};
    ax /= n; ay /= n; az /= n;
    if (az < -0.9999) return {0.0, 1.0, 0.0, 0.0};
    return qnorm({1.0 + az, ay, -ax, 0.0});
}

char *trim_ws(char *s) {
    while (*s && std::isspace(static_cast<unsigned char>(*s))) s++;
    size_t len = std::strlen(s);
    while (len > 0 && std::isspace(static_cast<unsigned char>(s[len - 1]))) s[--len] = '\0';
    return s;
}

int env_int(const char *name, int def) {
    const char *v = getenv(name);
    if (!v || !*v) return def;
    return std::atoi(v);
}

float env_float(const char *name, float def) {
    const char *v = getenv(name);
    if (!v || !*v) return def;
    return static_cast<float>(std::atof(v));
}

pthread_mutex_t g_input_lock = PTHREAD_MUTEX_INITIALIZER;
GrSensorSnapshot g_snap{};

// Guarded by g_input_lock. Events queued before the picker closed are still stale.
GrPickerInputGate g_picker_input;
int64_t g_touch_down_ns = 0;

struct android_app *g_app = nullptr;
volatile int g_should_quit = 0;

char g_ext_files_dir[1024] = {0};
char g_app_root[1024] = {0};
char g_data_root[1024] = {0};
char g_meta_dir[1024] = {0};
char g_save_dir[1024] = {0};
char g_ux0_dir[1024] = {0};
int  g_has_game_data = 0;

#ifdef GR_ANDROID_BOOTSTRAP
std::string g_prepared_guest_path, g_prepared_shader_dir;
int g_prepared_fps;
#endif

ASensorManager *g_sensor_mgr = nullptr;
const ASensor *g_gyro_sensor = nullptr;
const ASensor *g_accel_sensor = nullptr;
const ASensor *g_game_rot_sensor = nullptr;
ASensorEventQueue *g_sensor_queue = nullptr;
bool g_sensors_enabled = false;

/* Motion configuration (populated from gr_env.txt / env) */
int g_target_sensor_rate_hz = kDefaultSensorRateHz;
int g_target_sensor_period_us = 1000000 / kDefaultSensorRateHz;
bool g_use_rot_vec = true;
RecenterMode g_recenter_mode = RecenterMode::Button;
int g_recenter_hold_ms = 600;
bool g_recenter_on_resume = true;
int g_motion_log_ms = 0;
float g_cfg_gyro_sens = 1.0f;
int g_cfg_gyro_invert = 0;

ANativeWindow *g_window = nullptr;
int g_surf_gen = 0;
int g_win_w = 1920, g_win_h = 1080;
pthread_mutex_t g_win_lock = PTHREAD_MUTEX_INITIALIZER;
pthread_cond_t g_win_cv = PTHREAD_COND_INITIALIZER;
volatile int g_display_rotation = 1; /* Surface.ROTATION_90 (landscape) until DisplayListener/JNI updates */
volatile int g_rot_pushed_from_java = 0;
char g_eboot_path[1100] = {0};
JavaVM *g_vm = nullptr;
jobject g_activity = nullptr;
uint64_t g_last_rot_query_us = 0;

/* Sensor state protected by g_input_lock */
float g_raw_accel[3] = {0.0f, 0.0f, kGravityMs2};
float g_fusion_accel[3] = {0.0f, 0.0f, kGravityMs2};
float g_raw_gyro[3] = {0.0f, 0.0f, 0.0f};
float g_raw_quat[4] = {0.0f, 0.0f, 0.0f, 1.0f};
bool  g_has_raw_quat = false;
int   g_motion_epoch = 1;
uint64_t g_last_sensor_ts_us = 0;
int64_t g_prev_gyro_ts_ns = 0;

/* Android-side orientation tracking (for GrSensorSnapshot, diagnostic logging, and zero-drop fallback) */
QuatD g_yaw_offset = {1.0, 0.0, 0.0, 0.0};
bool  g_quat_need_recenter = true;
float g_screen_quat[4] = {0.0f, 0.0f, 0.0f, 1.0f};
float g_vita_quat[4] = {0.0f, 0.0f, 0.0f, 1.0f};

QuatD g_fb_q = {1.0, 0.0, 0.0, 0.0};
bool  g_fb_need_reset = true;

/* Gravity Slide upward flick peak-hold (preserves sharp Z-accel spikes between 30 Hz game polls) */
uint64_t g_flick_hold_until_us = 0;
float g_flick_peak_az_ms2 = kGravityMs2;

/* Recenter gesture tracking (3-finger hold & L3+R3 chord) */
uint64_t g_recenter_hold_start_us = 0;
bool g_recenter_hold_fired = false;
bool g_l3r3_held = false;

/* One-shot & periodic motion diagnostics */
bool g_logged_first_gyro = false;
bool g_logged_first_accel = false;
bool g_logged_first_quat = false;
uint64_t g_last_motion_log_us = 0;

struct Ghost { int id; float x, y; uint64_t until_us; };
Ghost g_ghost[4] = {};
int g_ghost_next = 0;
constexpr uint64_t kTapHoldUs = 120000;

uint32_t g_key_buttons = 0;
uint32_t g_axis_buttons = 0;
GrJoystickRearm g_joystick_rearm;

/* ---- control mapping settings (gr_settings.txt / gr_env.txt) ---- */
float g_stick_mult = 1.4f;          /* GR_STICK_MULT: left stick multiplier (clamped per axis) so omni-running reaches full speed */
bool  g_ps4_controls = true;        /* GR_PS4_CONTROLS: L2/R2 -> synthesized touch gestures like Gravity Rush Remastered on PS4 */
extern "C" int gxm_present_rect(float *x0, float *y0, float *x1, float *y1) __attribute__((weak));   /* runtime/gxm: where the presented image sits in the window (normalised) */
float g_slide_touch[4] = {0.22f, 0.90f, 0.78f, 0.90f};   /* GR_SLIDE_TOUCH=x1,y1,x2,y2: the two fingers of a Gravity Slide (normalised panel coords) */
/* Gravity Slide steering: while the slide touches are held, both synthesised fingers shift horizontally with the left stick X
 * (like moving two fingers on the Vita). GR_SLIDE_STEER = max finger travel as a fraction of the panel width at full stick
 * (default 0 = fingers stay static; the Vita steers by TILT, see GR_SLIDE_TILT_DEG in runtime/input). The offset is slew-limited so the game sees a finger *moving*, not teleporting. */
float g_slide_steer = 0.0f;
float g_slide_off = 0.0f;                  /* current common x offset of both fingers (panel fraction) */
uint64_t g_slide_last_us = 0;
constexpr float kSlideSlewPerSec = 1.6f;   /* max finger speed, panel widths per second */
/* On-screen touch controls (MainActivity overlay -> JNI): virtual buttons / sticks, merged with the gamepad state. */
uint32_t g_vk_buttons = 0;                 /* PLAT_BTN_* from virtual face buttons / Start / Select / L1 / R1 / R3 */
bool     g_vk_l2 = false, g_vk_r2 = false; /* virtual L2 / R2 (PS4-remaster triggers) */
float    g_vstick[4] = {0, 0, 0, 0};       /* virtual left x,y / right x,y in -1..1 */
bool     g_vstick_on[2] = {false, false};
std::atomic<uint64_t> g_present_count{0};   /* accepted vkQueuePresentKHR calls (FPS overlay + perf log) */
std::mutex g_capture_transition_lock; // Only begin/end; never taken by present or sampling.
std::mutex g_pacing_lock;
std::atomic<uint64_t> g_pacing_generation{0};
uint64_t g_pacing_next_generation = 0, g_pacing_gpu_generation = 0; // g_pacing_lock
GrPacingWindow g_pacing;
bool g_mali_diag = false;

/* Physical trigger state (key events and/or analog axes). Vita L / R shoulders = Android L1 / R1. */
bool g_key_l2 = false, g_key_r2 = false, g_axis_l2 = false, g_axis_r2 = false;
/* PS4-style trigger gestures, advanced by synth_update_locked() */
bool     g_prev_r2 = false, g_swipe_pending = false, g_swipe_active = false;
uint64_t g_r2_down_us = 0, g_swipe_start_us = 0;
float    g_swipe_dir[2] = {0.0f, -1.0f};
constexpr uint64_t kSwipeDelayUs = 70000;      /* wait for a possible second trigger before treating R2 as dodge */
constexpr uint64_t kSwipeDurUs = 160000;

int64_t now_ns(clockid_t clock = CLOCK_MONOTONIC) {
    struct timespec ts{};
    clock_gettime(clock, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000000000LL + ts.tv_nsec;
}

uint64_t now_us() {
    return static_cast<uint64_t>(now_ns() / 1000);
}

bool ensure_dir(const char *path) {
    struct stat st{};
    if (stat(path, &st) == 0) {
        return S_ISDIR(st.st_mode);
    }
    if (mkdir(path, 0770) == 0) {
        chmod(path, 0770);   /* group-writable so `adb shell` (ext_data_rw) can add files */
        return true;
    }
    return errno == EEXIST;
}

bool path_exists(const char *path) {
    struct stat st{};
    return stat(path, &st) == 0;
}

#if defined(GR_HAVE_ADRENOTOOLS) || defined(GR_ANDROID_BOOTSTRAP)
bool copy_string_field(JNIEnv *env, jobjectArray spec, jsize index, std::string &field) {
    auto str = static_cast<jstring>(env->GetObjectArrayElement(spec, index));
    if (!str) return false;
    const char *utf = env->GetStringUTFChars(str, nullptr);
    if (utf) {
        field = utf;
        env->ReleaseStringUTFChars(str, utf);
    }
    env->DeleteLocalRef(str);
    return utf != nullptr;
}
#endif

#ifdef GR_ANDROID_BOOTSTRAP
void resolve_prepared_game_spec(JNIEnv *env, jobject activity, jclass main_class) {
    g_prepared_fps = 0;
    jmethodID get_spec = env->GetMethodID(main_class, "preparedGameSpec", "()[Ljava/lang/String;");
    if (!get_spec) return;
    auto spec = static_cast<jobjectArray>(env->CallObjectMethod(activity, get_spec));
    if (!spec) return;
    std::string fps;
    bool valid = env->GetArrayLength(spec) == 3
        && copy_string_field(env, spec, 0, g_prepared_guest_path)
        && copy_string_field(env, spec, 1, g_prepared_shader_dir)
        && copy_string_field(env, spec, 2, fps);
    env->DeleteLocalRef(spec);
    if (!valid || g_prepared_guest_path[0] != '/' || g_prepared_shader_dir[0] != '/') return;
    if (fps == "30") g_prepared_fps = 30;
    if (fps == "60") g_prepared_fps = 60;
}
#endif

#ifdef GR_HAVE_ADRENOTOOLS
struct DriverLoadSpec {
    std::string id, hook_dir, driver_dir, library;
};
DriverLoadSpec g_driver_spec;

void resolve_driver_spec(JNIEnv *env, jobject activity, jclass main_class) {
    jmethodID get_spec = env->GetMethodID(main_class, "gpuDriverLoadSpec", "()[Ljava/lang/String;");
    if (!get_spec) return;
    auto spec = static_cast<jobjectArray>(env->CallObjectMethod(activity, get_spec));
    if (!spec) return;
    const jsize count = env->GetArrayLength(spec);
    std::string *const fields[] = {&g_driver_spec.id, &g_driver_spec.hook_dir,
                                   &g_driver_spec.driver_dir, &g_driver_spec.library};
    if (count == 1 || count == 4) {
        for (jsize i = 0; i < count && !env->ExceptionCheck(); ++i) {
            if (!copy_string_field(env, spec, i, *fields[i])) break;
        }
    }
    env->DeleteLocalRef(spec);
}
#endif

void resolve_activity_paths(ANativeActivity *activity) {
    if (!activity || !activity->vm || !activity->clazz) return;

    JNIEnv *env = nullptr;
    bool attached = false;
    jint get_res = activity->vm->GetEnv(reinterpret_cast<void **>(&env), JNI_VERSION_1_6);
    if (get_res == JNI_EDETACHED) {
        if (activity->vm->AttachCurrentThread(&env, nullptr) == JNI_OK) {
            attached = true;
        }
    }
    if (!env) return;

    jclass act_cls = env->GetObjectClass(activity->clazz);
    jmethodID get_ext = env->GetMethodID(act_cls, "getExternalFilesDir", "(Ljava/lang/String;)Ljava/io/File;");
    if (get_ext) {
        jobject file_obj = env->CallObjectMethod(activity->clazz, get_ext, nullptr);
        if (file_obj) {
            jclass file_cls = env->GetObjectClass(file_obj);
            jmethodID get_abs = env->GetMethodID(file_cls, "getAbsolutePath", "()Ljava/lang/String;");
            if (get_abs) {
                auto path_jstr = static_cast<jstring>(env->CallObjectMethod(file_obj, get_abs));
                if (path_jstr) {
                    const char *utf = env->GetStringUTFChars(path_jstr, nullptr);
                    if (utf) {
                        snprintf(g_ext_files_dir, sizeof(g_ext_files_dir), "%s", utf);
                        env->ReleaseStringUTFChars(path_jstr, utf);
                    }
                    env->DeleteLocalRef(path_jstr);
                }
            }
            env->DeleteLocalRef(file_cls);
            env->DeleteLocalRef(file_obj);
        }
    }
#if defined(GR_HAVE_ADRENOTOOLS) || defined(GR_ANDROID_BOOTSTRAP)
    if (env->ExceptionCheck()) env->ExceptionClear();
    jclass main_class = env->GetSuperclass(act_cls);  // MainActivity declares the private methods.
    if (main_class) {
#ifdef GR_HAVE_ADRENOTOOLS
        resolve_driver_spec(env, activity->clazz, main_class);
        if (env->ExceptionCheck()) env->ExceptionClear();
#endif
#ifdef GR_ANDROID_BOOTSTRAP
        resolve_prepared_game_spec(env, activity->clazz, main_class);
#endif
        env->DeleteLocalRef(main_class);
    }
#endif
    env->DeleteLocalRef(act_cls);

    if (env->ExceptionCheck()) {
        env->ExceptionClear();
    }
    if (attached) {
        activity->vm->DetachCurrentThread();
    }

    if (g_ext_files_dir[0] == '\0' && activity->externalDataPath) {
        snprintf(g_ext_files_dir, sizeof(g_ext_files_dir), "%s", activity->externalDataPath);
    }
}

uint8_t norm_axis_to_u8(float v, float mult = 1.0f) {
    if (std::fabs(v) < 0.08f) v = 0.0f; /* small deadzone */
    v *= mult;
    float clamped = std::clamp(v, -1.0f, 1.0f);
    int val = static_cast<int>(std::lround((clamped * 0.5f + 0.5f) * 255.0f));
    return static_cast<uint8_t>(std::clamp(val, 0, 255));
}

uint32_t map_android_keycode(int32_t keycode) {
    switch (keycode) {
    case AKEYCODE_BUTTON_A:      return PLAT_BTN_CROSS;
    case AKEYCODE_BUTTON_B:      return PLAT_BTN_CIRCLE;
    case AKEYCODE_BUTTON_X:      return PLAT_BTN_SQUARE;
    case AKEYCODE_BUTTON_Y:      return PLAT_BTN_TRIANGLE;
    /* The Vita's physical L / R shoulders report SCE_CTRL_LTRIGGER / RTRIGGER (= PLAT_BTN_L2 / R2, 0x100 / 0x200):
     * the game's float (R) and stasis (L) read those bits. Android L1 / R1 are the shoulders. Android L2 / R2 are
     * handled separately (trigger_state) as the PS4-remaster extras. */
    case AKEYCODE_BUTTON_L1:     return PLAT_BTN_L2;
    case AKEYCODE_BUTTON_R1:     return PLAT_BTN_R2;
    case AKEYCODE_BUTTON_START:  return PLAT_BTN_START;
    case AKEYCODE_BUTTON_SELECT: return PLAT_BTN_SELECT;
    case AKEYCODE_BUTTON_THUMBL: return PLAT_BTN_L3;
    case AKEYCODE_BUTTON_THUMBR: return PLAT_BTN_R3;
    case AKEYCODE_BUTTON_MODE:   return PLAT_BTN_PS;
    case AKEYCODE_DPAD_UP:       return PLAT_BTN_UP;
    case AKEYCODE_DPAD_DOWN:     return PLAT_BTN_DOWN;
    case AKEYCODE_DPAD_LEFT:     return PLAT_BTN_LEFT;
    case AKEYCODE_DPAD_RIGHT:    return PLAT_BTN_RIGHT;
    default:                     return 0;
    }
}

/* Re-derive PlatInput.buttons and advance the PS4-trigger gesture state machine. Caller holds g_input_lock. */
void synth_update_locked(uint64_t now) {
    bool l2 = g_key_l2 || g_axis_l2 || g_vk_l2, r2 = g_key_r2 || g_axis_r2 || g_vk_r2;
    uint32_t b = g_key_buttons | g_axis_buttons | g_vk_buttons;
    /* (R3 -> D-pad down camera reset is done in runtime/input/input.c) */
    if (!g_ps4_controls) {              /* plain mode: triggers act as the Vita shoulders as well */
        if (l2) b |= PLAT_BTN_L2;
        if (r2) b |= PLAT_BTN_R2;
        g_swipe_pending = g_swipe_active = false;
    } else {
        if (r2 && !g_prev_r2) { g_r2_down_us = now; g_swipe_pending = !l2; }
        if (l2) g_swipe_pending = false;
        if (g_swipe_pending && (!r2 || now - g_r2_down_us >= kSwipeDelayUs)) {
            /* dodge = swipe on the front panel in the left-stick direction (forward when the stick rests) */
            float dx = (static_cast<int>(g_snap.input.lx) - 128) / 128.0f, dy = (static_cast<int>(g_snap.input.ly) - 128) / 128.0f;
            float m = std::sqrt(dx * dx + dy * dy);
            if (m > 0.35f) { g_swipe_dir[0] = dx / m; g_swipe_dir[1] = dy / m; } else { g_swipe_dir[0] = 0.0f; g_swipe_dir[1] = -1.0f; }
            g_swipe_active = true; g_swipe_start_us = now; g_swipe_pending = false;
        }
        if (g_swipe_active && now - g_swipe_start_us > kSwipeDurUs) g_swipe_active = false;
    }
    g_prev_r2 = r2;
    {   /* log gesture changes (tester logs show whether the trigger mapping fired) */
        static bool prev_slide = false;
        bool slide = g_ps4_controls && l2 && r2;
        if (slide != prev_slide) { prev_slide = slide; gr_log(GR_LOG_INFO, "PS4 triggers: gravity slide touches %s", slide ? "DOWN" : "UP"); }
        static bool prev_swipe = false;
        if (g_swipe_active && !prev_swipe) gr_log(GR_LOG_INFO, "PS4 triggers: dodge swipe dir (%.2f, %.2f)", g_swipe_dir[0], g_swipe_dir[1]);
        prev_swipe = g_swipe_active;
    }
    g_snap.input.buttons = b;
}

/* Append the synthesized touches (Gravity Slide corners, dodge swipe) to `out`. Caller holds g_input_lock. */
void synth_touches_locked(PlatInput *out, uint64_t now) {
    if (!g_ps4_controls) return;
    bool both = (g_key_l2 || g_axis_l2 || g_vk_l2) && (g_key_r2 || g_axis_r2 || g_vk_r2);
    if (both && out->front_count + 2 <= 8) {
        float dt = g_slide_last_us ? std::min(0.1f, static_cast<float>(now - g_slide_last_us) * 1e-6f) : 0.0f;
        g_slide_last_us = now;
        float sx = std::clamp((static_cast<int>(out->lx) - 128) / 127.0f, -1.0f, 1.0f);
        float target = g_slide_steer * sx;
        float step = kSlideSlewPerSec * dt;
        g_slide_off += std::clamp(target - g_slide_off, -step, step);
        /* keep both fingers on the panel: shift them together, never squash their spacing */
        float lo = 0.02f - std::min(g_slide_touch[0], g_slide_touch[2]), hi = 0.98f - std::max(g_slide_touch[0], g_slide_touch[2]);
        float off = std::clamp(g_slide_off, std::min(lo, 0.0f), std::max(hi, 0.0f));
        out->slide_active = 1; out->slide_stick = sx;   /* runtime/input injects the tilt roll (GR_SLIDE_TILT_DEG) */
        out->front[out->front_count++] = { 9001, g_slide_touch[0] + off, g_slide_touch[1] };
        out->front[out->front_count++] = { 9002, g_slide_touch[2] + off, g_slide_touch[3] };
        static uint64_t last_log = 0;   /* touch event log: shows the steering offsets in the tester log (1 Hz max while steering) */
        if (std::fabs(off) > 0.02f && now - last_log > 1000000) {
            last_log = now;
            gr_log(GR_LOG_INFO, "slide steer: stick %.2f -> fingers x=%.3f,%.3f (offset %+.3f)", sx, g_slide_touch[0] + off, g_slide_touch[2] + off, off);
        }
    } else {
        g_slide_off = 0.0f; g_slide_last_us = 0;
    }
    if (g_swipe_active && out->front_count < 8) {
        float u = std::min(1.0f, static_cast<float>(now - g_swipe_start_us) / static_cast<float>(kSwipeDurUs));
        float ex = g_swipe_dir[0] * 0.24f, ey = g_swipe_dir[1] * 0.36f;
        out->front[out->front_count++] = { 9003, std::clamp(0.5f + ex * (u - 0.5f), 0.02f, 0.98f), std::clamp(0.5f + ey * (u - 0.5f), 0.02f, 0.98f) };
    }
}

void update_vita_quat_locked(int rot) {
    if (g_use_rot_vec && g_has_raw_quat) {
        android_quat_to_screen(g_raw_quat, rot, g_screen_quat);
        if (g_quat_need_recenter) {
            g_yaw_offset = compute_yaw_zero_offset(g_screen_quat);
            g_quat_need_recenter = false;
        }
        QuatD qin = {g_screen_quat[3], g_screen_quat[0], g_screen_quat[1], g_screen_quat[2]};
        QuatD qv = qnorm(qmul(g_yaw_offset, qin));
        g_vita_quat[0] = static_cast<float>(qv.x);
        g_vita_quat[1] = static_cast<float>(qv.y);
        g_vita_quat[2] = static_cast<float>(qv.z);
        g_vita_quat[3] = static_cast<float>(qv.w);
    } else {
        g_screen_quat[0] = static_cast<float>(g_fb_q.x);
        g_screen_quat[1] = static_cast<float>(g_fb_q.y);
        g_screen_quat[2] = static_cast<float>(g_fb_q.z);
        g_screen_quat[3] = static_cast<float>(g_fb_q.w);
        memcpy(g_vita_quat, g_screen_quat, sizeof(g_vita_quat));
    }
    memcpy(g_snap.screen_quat, g_screen_quat, sizeof(g_screen_quat));
    memcpy(g_snap.vita_quat, g_vita_quat, sizeof(g_vita_quat));
}

void load_motion_config() {
    g_target_sensor_rate_hz = std::clamp(env_int("GR_GYRO_RATE_HZ", kDefaultSensorRateHz),
                                         kMinSensorRateHz, kMaxSensorRateHz);
    g_target_sensor_period_us = 1000000 / g_target_sensor_rate_hz;
    g_use_rot_vec = (env_int("GR_GYRO_USE_ROTATION_VECTOR", 1) != 0);
    g_recenter_hold_ms = std::clamp(env_int("GR_GYRO_RECENTER_HOLD_MS", 600), 200, 3000);
    g_recenter_on_resume = (env_int("GR_GYRO_RECENTER_ON_RESUME", 1) != 0);
    g_cfg_gyro_sens = env_float("GR_GYRO_SENS", 1.0f);
    g_cfg_gyro_invert = env_int("GR_GYRO_INVERT", 0);

    int mlog = env_int("GR_MOTION_LOG", 0);
    if (mlog == 1) g_motion_log_ms = 500;
    else if (mlog >= 50) g_motion_log_ms = mlog;
    else g_motion_log_ms = 0;

    const char *rm = getenv("GR_GYRO_RECENTER");
    if (rm && *rm) {
        if (strcasecmp(rm, "off") == 0 || strcmp(rm, "0") == 0) {
            g_recenter_mode = RecenterMode::Off;
        } else if (strcasecmp(rm, "longpress") == 0 || strcasecmp(rm, "hold") == 0) {
            g_recenter_mode = RecenterMode::LongPress;
        } else {
            g_recenter_mode = RecenterMode::Button;
        }
    } else {
        g_recenter_mode = RecenterMode::Button;
    }

    const char *rm_str = (g_recenter_mode == RecenterMode::Button) ? "button"
                       : (g_recenter_mode == RecenterMode::LongPress) ? "longpress" : "off";
    gr_log(GR_LOG_INFO,
           "Motion config: rate=%dHz rot_vec=%d sens=%.2f invert=0x%x quat_mode=%s recenter=%s(hold=%dms,resume=%d) log_ms=%d",
           g_target_sensor_rate_hz, g_use_rot_vec ? 1 : 0, g_cfg_gyro_sens, g_cfg_gyro_invert,
           getenv("GR_MOTION_QUAT_MODE") ? getenv("GR_MOTION_QUAT_MODE") : "(unset)",
           rm_str, g_recenter_hold_ms, g_recenter_on_resume ? 1 : 0, g_motion_log_ms);
}

void maybe_log_motion_diagnostics(uint64_t now) {
    if (g_motion_log_ms <= 0) return;
    if (now - g_last_motion_log_us < static_cast<uint64_t>(g_motion_log_ms) * 1000ULL) return;
    g_last_motion_log_us = now;

    GrSensorSnapshot snap{};
    gr_platform_get_snapshot(&snap);
    if (!snap.input.has_motion) return;

    /* Vita acceleration convention = -PlatInput.accel (flat face-up = 0,0,-1 g) */
    float acc_vita[3] = { -snap.input.accel[0], -snap.input.accel[1], -snap.input.accel[2] };
    gr_log(GR_LOG_INFO,
           "Motion[rot=%d ep=%d ts=%llu]: raw_a=(%.2f,%.2f,%.2f) raw_g=(%.3f,%.3f,%.3f) raw_q=(%.3f,%.3f,%.3f,%.3f) | "
           "vita_a=(%.2f,%.2f,%.2f)g scr_g=(%.3f,%.3f,%.3f)r/s vita_q=(%.3f,%.3f,%.3f,%.3f) [cnt a=%llu g=%llu q=%llu]",
           snap.display_rotation, snap.motion_epoch,
           static_cast<unsigned long long>(snap.sensor_ts_us),
           snap.raw_accel_ms2[0], snap.raw_accel_ms2[1], snap.raw_accel_ms2[2],
           snap.raw_gyro_rads[0], snap.raw_gyro_rads[1], snap.raw_gyro_rads[2],
           snap.raw_quat[0], snap.raw_quat[1], snap.raw_quat[2], snap.raw_quat[3],
           acc_vita[0], acc_vita[1], acc_vita[2],
           snap.input.gyro[0], snap.input.gyro[1], snap.input.gyro[2],
           snap.vita_quat[0], snap.vita_quat[1], snap.vita_quat[2], snap.vita_quat[3],
           static_cast<unsigned long long>(snap.accel_sample_count),
           static_cast<unsigned long long>(snap.gyro_sample_count),
           static_cast<unsigned long long>(snap.quat_sample_count));
}

} // namespace

void gr_platform_recenter_motion(const char *reason) {
    int ep = 0;
    int rot = g_display_rotation;
    pthread_mutex_lock(&g_input_lock);
    g_motion_epoch++;
    g_quat_need_recenter = true;
    g_fb_need_reset = true;
    ep = g_motion_epoch;
    g_snap.motion_epoch = ep;
    if (g_snap.input.has_motion) {
        update_vita_quat_locked(rot);
    }
    pthread_mutex_unlock(&g_input_lock);
#ifdef GR_INPUT_HAS_MOTION_EXT
    inp_recenter_motion();
#endif
    gr_log(GR_LOG_INFO, "Motion: recentered (%s) epoch=%d rot=%d",
           reason ? reason : "manual", ep, rot);
}

namespace {

class ScopedJniEnv {
public:
    explicit ScopedJniEnv(JavaVM *vm) : vm_(vm) {
        if (!vm_) return;
        jint state = vm_->GetEnv(reinterpret_cast<void **>(&env), JNI_VERSION_1_6);
        if (state == JNI_EDETACHED) {
            attached_ = vm_->AttachCurrentThread(&env, nullptr) == JNI_OK;
            if (!attached_) env = nullptr;
        } else if (state != JNI_OK) {
            env = nullptr;
        }
    }

    ~ScopedJniEnv() {
        if (attached_) vm_->DetachCurrentThread();
    }

    ScopedJniEnv(const ScopedJniEnv &) = delete;
    ScopedJniEnv &operator=(const ScopedJniEnv &) = delete;

    JNIEnv *env = nullptr;

private:
    JavaVM *vm_;
    bool attached_ = false;
};

} // namespace

static void log_diagnostic_run() {
    ScopedJniEnv jni(g_vm);
    JNIEnv *env = jni.env;
    if (!env || !g_activity) {
        gr_log(GR_LOG_WARN, "Could not read Java diagnostic run ID");
        return;
    }

    jclass activity = env->GetObjectClass(g_activity);
    jmethodID getter = activity ? env->GetMethodID(activity, "diagnosticRunId", "()Ljava/lang/String;") : nullptr;
    auto id = getter ? static_cast<jstring>(env->CallObjectMethod(g_activity, getter)) : nullptr;
    const char *text = id && !env->ExceptionCheck() ? env->GetStringUTFChars(id, nullptr) : nullptr;
    if (env->ExceptionCheck()) env->ExceptionClear();
    if (text) {
        gr_log(GR_LOG_INFO, "Diagnostic run: %s", text);
        env->ReleaseStringUTFChars(id, text);
        gr_log_flush();
    } else {
        gr_log(GR_LOG_WARN, "Could not read Java diagnostic run ID");
    }
    if (id) env->DeleteLocalRef(id);
    if (activity) env->DeleteLocalRef(activity);
}

void gr_platform_init(struct android_app *app, int sensor_looper_id) {
    g_app = app;
    g_vm = app->activity->vm;
    g_activity = app->activity->clazz;
    gr_platform_set_sensor_ident(sensor_looper_id);

    pthread_mutex_lock(&g_input_lock);
    memset(&g_snap, 0, sizeof(g_snap));
    g_snap.input.lx = g_snap.input.ly = 128;
    g_snap.input.rx = g_snap.input.ry = 128;
    g_snap.input.accel[2] = 1.0f; /* PlatInput contract: specific force flat face-up = (0,0,+1) g */
    g_snap.raw_quat[3] = 1.0f;
    g_snap.screen_quat[3] = 1.0f;
    g_snap.vita_quat[3] = 1.0f;
    g_snap.motion_epoch = g_motion_epoch;
    pthread_mutex_unlock(&g_input_lock);

    resolve_activity_paths(app->activity);
    if (g_ext_files_dir[0] == '\0') {
        snprintf(g_ext_files_dir, sizeof(g_ext_files_dir),
                 "/sdcard/Android/data/com.gravityport.app/files");
    }
    ensure_dir(g_ext_files_dir);

    char log_path[1024];
    snprintf(log_path, sizeof(log_path), "%s/gravityport.log", g_ext_files_dir);
    char prev[1100];
    snprintf(prev, sizeof(prev), "%s/gravityport.prev.log", g_ext_files_dir);
    char fallback[1100];
    snprintf(fallback, sizeof(fallback), "%s/gravityport.prev-fallback.log", g_ext_files_dir);
    gr_log_init(log_path, prev, fallback);
    if (gr_log_get_fd() >= 0) dup2(gr_log_get_fd(), 2);   /* runtime crash dumps go to stderr */
    log_diagnostic_run();

    /* Layout (same as the Vita's: ux0:app/PCSA00011 is the game):
     *   <files>/ux0/app/PCSA00011/   game data (Gravite.psarc, sce_sys, ...)  = app0:
     *   <files>/eboot.bin.elf        decrypted eboot ELF
     *   <files>/shaders/             shadertool output (*.spv / *.json)
     *   <files>/meta/functions.json  optional, names for crash reports
     *   <files>/save, <files>/ux0    savedata0: / ux0: (writable)             */
    snprintf(g_data_root, sizeof(g_data_root), "%s", g_ext_files_dir);
#ifdef GR_ANDROID_BOOTSTRAP
    snprintf(g_app_root, sizeof(g_app_root), "%s/decrypted-game", g_ext_files_dir);
#else
    snprintf(g_app_root, sizeof(g_app_root), "%s/ux0/app/PCSA00011", g_ext_files_dir);
#endif
    snprintf(g_save_dir, sizeof(g_save_dir), "%s/save", g_ext_files_dir);
    snprintf(g_ux0_dir, sizeof(g_ux0_dir), "%s/ux0", g_ext_files_dir);
    snprintf(g_meta_dir, sizeof(g_meta_dir), "%s/meta", g_ext_files_dir);
#ifdef GR_ANDROID_BOOTSTRAP
    snprintf(g_eboot_path, sizeof(g_eboot_path), "%s/eboot.bin.elf", g_app_root);
#else
    snprintf(g_eboot_path, sizeof(g_eboot_path), "%s/eboot.bin.elf", g_ext_files_dir);
    if (!path_exists(g_eboot_path)) snprintf(g_eboot_path, sizeof(g_eboot_path), "%s/eboot.bin.elf", g_app_root);
#endif
    /* <files>/gr_settings.txt (written by the launcher's settings screen) and then the optional <files>/gr_env.txt
     * (hand-edited, wins): KEY=VALUE lines become environment variables (GR_*, GXM_*) */
    for (const char *fname : {"gr_settings.txt", "gr_env.txt"}) {
        char ep[1100]; snprintf(ep, sizeof(ep), "%s/%s", g_ext_files_dir, fname);
        if (FILE *ef = fopen(ep, "r")) {
            char ln[512];
            while (fgets(ln, sizeof(ln), ef)) {
                char *nl = strpbrk(ln, "\r\n"); if (nl) *nl = 0;
                char *s = trim_ws(ln);
                if (!*s || s[0] == '#') continue;
                char *eq = strchr(s, '=');
                if (!eq) continue;
                *eq = 0;
                char *k = trim_ws(s);
                char *v = trim_ws(eq + 1);
                if (!*k) continue;
                setenv(k, v, 1);
                gr_log(GR_LOG_INFO, "%s: %s=%s", fname, k, v);
            }
            fclose(ef);
        }
    }
#ifdef GR_ANDROID_BOOTSTRAP
    if (g_prepared_fps) {
        const char *shader_dir = g_prepared_shader_dir.c_str();
        struct stat st;
        if (stat(shader_dir, &st) != 0 || !S_ISDIR(st.st_mode)) {
            gr_log(GR_LOG_ERROR, "Prepared shader directory is missing: %s", shader_dir);
            g_prepared_fps = 0;
        } else if (setenv("GR_SHADER_DIR", shader_dir, 1) != 0) {
            gr_log(GR_LOG_ERROR, "Could not set prepared shader directory: %s", strerror(errno));
            g_prepared_fps = 0;
        }
    }
#endif
#ifdef GR_HAVE_ADRENOTOOLS
    if (!g_driver_spec.id.empty()) unsetenv("GXM_OWN_LOADER");
#endif
    /* tester-trial defaults (gr_settings.txt / gr_env.txt above win) */
    const char *mali_diag = getenv("GXM_MALI_DIAG");
    g_mali_diag = mali_diag && strcmp(mali_diag, "1") == 0;
    setenv("GXM_RENDER_AREA", "1", 0);
    g_stick_mult = std::clamp(env_float("GR_STICK_MULT", 1.4f), 0.5f, 3.0f);
    g_ps4_controls = env_int("GR_PS4_CONTROLS", 1) != 0;
    g_slide_steer = std::clamp(env_float("GR_SLIDE_STEER", 0.0f), 0.0f, 0.8f);
    if (const char *st = getenv("GR_SLIDE_TOUCH")) {
        float a[4]; if (sscanf(st, "%f,%f,%f,%f", &a[0], &a[1], &a[2], &a[3]) == 4) memcpy(g_slide_touch, a, sizeof(a));
    }
    gr_log(GR_LOG_INFO, "Controls: stick x%.2f, PS4 trigger controls %s (L2+R2 = gravity slide, R2 = dodge swipe), shoulders L1/R1 = Vita L/R",
           g_stick_mult, g_ps4_controls ? "on" : "off");
    /* Default to Vita identity flat deviceQuat (0,0,0,+1) per meta/gyro.md §3.2 & §5.1
     * unless the user explicitly overrides GR_MOTION_QUAT_MODE in gr_env.txt. */
    if (!getenv("GR_MOTION_QUAT_MODE")) {
        setenv("GR_MOTION_QUAT_MODE", "1", 0);
    }
    load_motion_config();

    ensure_dir(g_save_dir);
    ensure_dir(g_ux0_dir);
    ensure_dir(g_meta_dir);

    char eboot_path[1088];
    char psarc_path[1088];
    snprintf(eboot_path, sizeof(eboot_path), "%s", g_eboot_path);
    snprintf(psarc_path, sizeof(psarc_path), "%s/Gravite.psarc", g_app_root);

    bool dir_ok = path_exists(g_app_root);
    bool eboot_ok = path_exists(eboot_path);
    bool psarc_ok = path_exists(psarc_path);
    g_has_game_data = (dir_ok && eboot_ok && psarc_ok) ? 1 : 0;

    gr_log(GR_LOG_INFO, "Storage externalFilesDir : %s", g_ext_files_dir);
    gr_log(GR_LOG_INFO, "Storage save dir         : %s", g_save_dir);
    gr_log(GR_LOG_INFO, "Storage ux0 dir          : %s", g_ux0_dir);
    gr_log(GR_LOG_INFO, "Game data PCSA00011 path : %s (dir=%s, eboot.bin.elf=%s, Gravite.psarc=%s)",
           g_app_root,
           dir_ok ? "EXISTS" : "MISSING",
           eboot_ok ? "EXISTS" : "MISSING",
           psarc_ok ? "EXISTS" : "MISSING");
    if (!g_has_game_data) {
        gr_log(GR_LOG_WARN,
               "Game data not found. Need %s/Gravite.psarc and %s (see meta/android_build.md)",
               g_app_root, g_eboot_path);
    }

    /* Initialize ASensorManager for gyroscope + accelerometer + game_rotation_vector */
    g_sensor_mgr = ASensorManager_getInstanceForPackage("com.gravityport.app");
    if (!g_sensor_mgr) {
        gr_log(GR_LOG_WARN, "ASensorManager_getInstanceForPackage returned null");
        return;
    }

    g_gyro_sensor = ASensorManager_getDefaultSensor(g_sensor_mgr, ASENSOR_TYPE_GYROSCOPE);
    g_accel_sensor = ASensorManager_getDefaultSensor(g_sensor_mgr, ASENSOR_TYPE_ACCELEROMETER);
    g_game_rot_sensor = ASensorManager_getDefaultSensor(g_sensor_mgr, ASENSOR_TYPE_GAME_ROTATION_VECTOR);

    pthread_mutex_lock(&g_input_lock);
    g_snap.gyro_available = g_gyro_sensor ? 1 : 0;
    g_snap.accel_available = g_accel_sensor ? 1 : 0;
    g_snap.quat_available = (g_game_rot_sensor && g_use_rot_vec) ? 1 : 0;
    pthread_mutex_unlock(&g_input_lock);

    auto log_sensor = [](const char *label, const ASensor *s, int *rate_field) {
        if (s) {
            int min_us = ASensor_getMinDelay(s);
            int req_us = std::max(g_target_sensor_period_us, min_us > 0 ? min_us : g_target_sensor_period_us);
            int hz = req_us > 0 ? (1000000 / req_us) : g_target_sensor_rate_hz;
            pthread_mutex_lock(&g_input_lock);
            *rate_field = hz;
            pthread_mutex_unlock(&g_input_lock);
            gr_log(GR_LOG_INFO, "Sensor %-6s: %s (%s) minDelay=%dus target=%dus (~%dHz)",
                   label, ASensor_getName(s), ASensor_getVendor(s), min_us, req_us, hz);
        } else {
            gr_log(GR_LOG_WARN, "Sensor %-6s: unavailable on this device", label);
        }
    };
    log_sensor("GYRO", g_gyro_sensor, &g_snap.gyro_rate_hz);
    log_sensor("ACCEL", g_accel_sensor, &g_snap.accel_rate_hz);
    log_sensor("GAMERV", g_game_rot_sensor, &g_snap.quat_rate_hz);

    g_sensor_queue = ASensorManager_createEventQueue(
        g_sensor_mgr, app->looper, sensor_looper_id, nullptr, nullptr);
    if (!g_sensor_queue) {
        gr_log(GR_LOG_ERROR, "ASensorManager_createEventQueue failed");
    }
}

void gr_platform_set_sensors_active(int active) {
    if (!g_sensor_queue) return;
    bool want = (active != 0);
    if (want == g_sensors_enabled) return;

    auto enable_one = [](const char *name, const ASensor *s) {
        if (!s) return;
        int min_us = ASensor_getMinDelay(s);
        int period_us = std::max(g_target_sensor_period_us, min_us > 0 ? min_us : g_target_sensor_period_us);
        if (ASensorEventQueue_enableSensor(g_sensor_queue, s) == 0) {
            ASensorEventQueue_setEventRate(g_sensor_queue, s, period_us);
        } else {
            gr_log(GR_LOG_WARN, "Failed to enable %s sensor", name);
        }
    };

    if (want) {
        pthread_mutex_lock(&g_input_lock);
        g_prev_gyro_ts_ns = 0;
        pthread_mutex_unlock(&g_input_lock);

        enable_one("gyroscope", g_gyro_sensor);
        enable_one("accelerometer", g_accel_sensor);
        if (g_use_rot_vec) {
            enable_one("game_rotation_vector", g_game_rot_sensor);
        }
        g_sensors_enabled = true;
        gr_log(GR_LOG_INFO, "Sensors enabled (target ~%dHz, rot_vec=%s)",
               g_target_sensor_rate_hz, (g_use_rot_vec && g_game_rot_sensor) ? "on" : "off");
    } else {
        if (g_gyro_sensor) ASensorEventQueue_disableSensor(g_sensor_queue, g_gyro_sensor);
        if (g_accel_sensor) ASensorEventQueue_disableSensor(g_sensor_queue, g_accel_sensor);
        if (g_game_rot_sensor) ASensorEventQueue_disableSensor(g_sensor_queue, g_game_rot_sensor);
        g_sensors_enabled = false;
        gr_log(GR_LOG_INFO, "Sensors disabled (paused)");
    }
}

void gr_platform_process_sensor_events(void) {
    if (!g_sensor_queue) return;

    ASensorEvent events[64];
    ssize_t n;
    int rot = g_display_rotation;
    bool log_first_gyro = false, log_first_accel = false, log_first_quat = false;
    float f_gyro[3] = {}, f_accel[3] = {}, f_quat[4] = {}, f_vquat[4] = {};
    uint64_t f_ts_g = 0, f_ts_a = 0, f_ts_q = 0;

    while ((n = ASensorEventQueue_getEvents(g_sensor_queue, events, 64)) > 0) {
        uint64_t mono_us = now_us();
        pthread_mutex_lock(&g_input_lock);
        for (ssize_t i = 0; i < n; i++) {
            const ASensorEvent &e = events[i];
            uint64_t ev_ts_us = (e.timestamp > 0) ? static_cast<uint64_t>(e.timestamp / 1000LL) : 0ULL;
            if (ev_ts_us > g_last_sensor_ts_us) {
                g_last_sensor_ts_us = ev_ts_us;
                g_snap.sensor_ts_us = ev_ts_us;
            }

            if (e.type == ASENSOR_TYPE_GAME_ROTATION_VECTOR) {
                float rq[4] = {e.data[0], e.data[1], e.data[2], e.data[3]};
                if (std::fabs(rq[3]) < 1e-7f) {
                    float s2 = rq[0] * rq[0] + rq[1] * rq[1] + rq[2] * rq[2];
                    rq[3] = (s2 < 1.0f) ? std::sqrt(1.0f - s2) : 0.0f;
                }
                float qn = std::sqrt(rq[0] * rq[0] + rq[1] * rq[1] + rq[2] * rq[2] + rq[3] * rq[3]);
                if (qn > 1e-6f) {
                    for (int k = 0; k < 4; k++) rq[k] /= qn;
                    memcpy(g_raw_quat, rq, sizeof(g_raw_quat));
                    memcpy(g_snap.raw_quat, rq, sizeof(g_raw_quat));
                    g_has_raw_quat = true;
                    g_snap.quat_sample_count++;
                    g_snap.input.has_motion = 1;
                    update_vita_quat_locked(rot);
                    if (!g_logged_first_quat) {
                        g_logged_first_quat = true;
                        log_first_quat = true;
                        memcpy(f_quat, g_raw_quat, sizeof(f_quat));
                        memcpy(f_vquat, g_vita_quat, sizeof(f_vquat));
                        f_ts_q = ev_ts_us;
                    }
                }
            } else if (e.type == ASENSOR_TYPE_GYROSCOPE) {
                double dt = 0.0;
                if (g_prev_gyro_ts_ns > 0 && e.timestamp > g_prev_gyro_ts_ns) {
                    dt = static_cast<double>(e.timestamp - g_prev_gyro_ts_ns) * 1e-9;
                    if (dt > 0.05) dt = 0.05;
                }
                g_prev_gyro_ts_ns = e.timestamp;
                g_raw_gyro[0] = e.vector.x;
                g_raw_gyro[1] = e.vector.y;
                g_raw_gyro[2] = e.vector.z;
                memcpy(g_snap.raw_gyro_rads, g_raw_gyro, sizeof(g_raw_gyro));
                g_snap.gyro_sample_count++;
                g_snap.input.has_motion = 1;

                /* Per-event fallback integration (zero dropped gyro samples when TYPE_GAME_ROTATION_VECTOR is absent) */
                float sa[3], sg[3];
                inp_android_to_screen(g_fusion_accel, g_raw_gyro, rot, sa, sg);
                if (g_fb_need_reset) {
                    g_fb_q = gravity_align_quat(sa);
                    g_fb_need_reset = false;
                }
                if (dt > 0.0) {
                    g_fb_q = qnorm(qmul(g_fb_q, qexp(sg[0] * dt, sg[1] * dt, sg[2] * dt)));
                    double an = std::sqrt(static_cast<double>(sa[0]) * sa[0] +
                                          static_cast<double>(sa[1]) * sa[1] +
                                          static_cast<double>(sa[2]) * sa[2]);
                    if (an > 0.85 && an < 1.15) {
                        double up[3] = {0.0, 0.0, 1.0};
                        double est[3];
                        double a[3] = {sa[0] / an, sa[1] / an, sa[2] / an};
                        qrot_inv(g_fb_q, up, est);
                        double err[3] = {
                            a[1] * est[2] - a[2] * est[1],
                            a[2] * est[0] - a[0] * est[2],
                            a[0] * est[1] - a[1] * est[0]
                        };
                        constexpr double kKp = 0.5;
                        g_fb_q = qnorm(qmul(g_fb_q, qexp(err[0] * kKp * dt, err[1] * kKp * dt, err[2] * kKp * dt)));
                    }
                }
                if (!(g_use_rot_vec && g_has_raw_quat)) {
                    update_vita_quat_locked(rot);
                }

                if (!g_logged_first_gyro) {
                    g_logged_first_gyro = true;
                    log_first_gyro = true;
                    memcpy(f_gyro, g_raw_gyro, sizeof(f_gyro));
                    f_ts_g = ev_ts_us;
                }
            } else if (e.type == ASENSOR_TYPE_ACCELEROMETER) {
                g_fusion_accel[0] = e.acceleration.x;
                g_fusion_accel[1] = e.acceleration.y;
                g_fusion_accel[2] = e.acceleration.z;
                // Keep correcting tilt, but do not expose picker samples as
                // gameplay acceleration or use them to arm a flick.
                if (!g_picker_input.accepts_sensor(e.timestamp)) continue;
                memcpy(g_raw_accel, g_fusion_accel, sizeof(g_raw_accel));
                memcpy(g_snap.raw_accel_ms2, g_raw_accel, sizeof(g_raw_accel));
                g_snap.accel_sample_count++;
                g_snap.input.has_motion = 1;

                /* Upward flick peak-hold for Gravity Slide jump (FUN_814377c0: acc_vita.z > +0.1 g) */
                float vita_z_g = -e.acceleration.z / kGravityMs2;
                if (vita_z_g > kFlickArmVitaZG) {
                    if (mono_us >= g_flick_hold_until_us || e.acceleration.z < g_flick_peak_az_ms2) {
                        g_flick_peak_az_ms2 = e.acceleration.z;
                    }
                    g_flick_hold_until_us = mono_us + kFlickPeakHoldUs;
                }

                if (!g_logged_first_accel) {
                    g_logged_first_accel = true;
                    log_first_accel = true;
                    memcpy(f_accel, g_raw_accel, sizeof(f_accel));
                    f_ts_a = ev_ts_us;
                }
            }
        }
        pthread_mutex_unlock(&g_input_lock);
    }

    if (log_first_accel) {
        float sa[3], sg[3], z[3] = {0, 0, 0};
        inp_android_to_screen(f_accel, z, rot, sa, sg);
        gr_log(GR_LOG_INFO, "Motion first ACCEL [rot=%d ts=%llu]: raw=(%.2f,%.2f,%.2f)m/s2 -> vita=(%.2f,%.2f,%.2f)g",
               rot, static_cast<unsigned long long>(f_ts_a),
               f_accel[0], f_accel[1], f_accel[2], -sa[0], -sa[1], -sa[2]);
    }
    if (log_first_gyro) {
        float sa[3], sg[3], a0[3] = {0, 0, kGravityMs2};
        inp_android_to_screen(a0, f_gyro, rot, sa, sg);
        gr_log(GR_LOG_INFO, "Motion first GYRO  [rot=%d ts=%llu]: raw=(%.3f,%.3f,%.3f) -> scr=(%.3f,%.3f,%.3f)rad/s",
               rot, static_cast<unsigned long long>(f_ts_g),
               f_gyro[0], f_gyro[1], f_gyro[2], sg[0], sg[1], sg[2]);
    }
    if (log_first_quat) {
        gr_log(GR_LOG_INFO, "Motion first GAMERV[rot=%d ts=%llu]: raw=(%.3f,%.3f,%.3f,%.3f) -> vita_q=(%.3f,%.3f,%.3f,%.3f)",
               rot, static_cast<unsigned long long>(f_ts_q),
               f_quat[0], f_quat[1], f_quat[2], f_quat[3],
               f_vquat[0], f_vquat[1], f_vquat[2], f_vquat[3]);
    }
}

int32_t gr_platform_handle_input_event(const AInputEvent *event) {
    if (!event) return 0;

    int32_t type = AInputEvent_getType(event);
    int32_t source = AInputEvent_getSource(event);

    if (type == AINPUT_EVENT_TYPE_KEY) {
        int32_t keycode = AKeyEvent_getKeyCode(event);
        int32_t action = AKeyEvent_getAction(event);
        bool is_back = keycode == AKEYCODE_BACK;
        bool picker_key = keycode == AKEYCODE_ENTER || keycode == AKEYCODE_NUMPAD_ENTER ||
                          keycode == AKEYCODE_DPAD_CENTER || keycode == AKEYCODE_ESCAPE;
        bool is_l2 = (keycode == AKEYCODE_BUTTON_L2), is_r2 = (keycode == AKEYCODE_BUTTON_R2);
        uint32_t bit = map_android_keycode(keycode);
        if (bit == 0 && !is_l2 && !is_r2 && !is_back && !picker_key) {
            return 0; /* Let system handle Volume / etc. */
        }
        int32_t repeat = AKeyEvent_getRepeatCount(event);
        bool trigger_recenter = false;
        pthread_mutex_lock(&g_input_lock);
        if (!g_picker_input.accepts_input(AKeyEvent_getEventTime(event))) {
            pthread_mutex_unlock(&g_input_lock);
            return 1;
        }
        if (is_back || picker_key) {
            pthread_mutex_unlock(&g_input_lock);
            if (is_back && action == AKEY_EVENT_ACTION_DOWN && repeat == 0) gr_platform_show_menu();
            return is_back;
        }
        // A held key may repeat after its initial down was discarded by the picker.
        bool was_down = is_l2 ? g_key_l2 : is_r2 ? g_key_r2 : (g_key_buttons & bit) != 0;
        if (action == AKEY_EVENT_ACTION_DOWN && repeat != 0 && !was_down) {
            pthread_mutex_unlock(&g_input_lock);
            return 1;
        }
        if (is_l2) g_key_l2 = (action == AKEY_EVENT_ACTION_DOWN) ? true : (action == AKEY_EVENT_ACTION_UP ? false : g_key_l2);
        if (is_r2) g_key_r2 = (action == AKEY_EVENT_ACTION_DOWN) ? true : (action == AKEY_EVENT_ACTION_UP ? false : g_key_r2);
        if (action == AKEY_EVENT_ACTION_DOWN) {
            g_key_buttons |= bit;
        } else if (action == AKEY_EVENT_ACTION_UP) {
            g_key_buttons &= ~bit;
        }
        synth_update_locked(now_us());
        bool both_l3r3 = ((g_snap.input.buttons & (PLAT_BTN_L3 | PLAT_BTN_R3)) == (PLAT_BTN_L3 | PLAT_BTN_R3));
        if (both_l3r3 && !g_l3r3_held) {
            trigger_recenter = true;
        }
        g_l3r3_held = both_l3r3;
        g_snap.input.timestamp_us = now_us();
        pthread_mutex_unlock(&g_input_lock);
        if (trigger_recenter) {
            gr_platform_recenter_motion("L3+R3");
            gr_platform_toast("Gyro recentered");
        }
        return 1;
    }

    if (type == AINPUT_EVENT_TYPE_MOTION) {
        if (source & AINPUT_SOURCE_CLASS_JOYSTICK) {
            pthread_mutex_lock(&g_input_lock);
            if (!g_picker_input.accepts_input(AMotionEvent_getEventTime(event))) {
                pthread_mutex_unlock(&g_input_lock);
                return 1;
            }
            GrJoystickRearm::Axes axes{
                AMotionEvent_getAxisValue(event, AMOTION_EVENT_AXIS_X, 0),
                AMotionEvent_getAxisValue(event, AMOTION_EVENT_AXIS_Y, 0),
                AMotionEvent_getAxisValue(event, AMOTION_EVENT_AXIS_Z, 0),
                AMotionEvent_getAxisValue(event, AMOTION_EVENT_AXIS_RZ, 0),
                std::max(AMotionEvent_getAxisValue(event, AMOTION_EVENT_AXIS_LTRIGGER, 0),
                         AMotionEvent_getAxisValue(event, AMOTION_EVENT_AXIS_BRAKE, 0)),
                std::max(AMotionEvent_getAxisValue(event, AMOTION_EVENT_AXIS_RTRIGGER, 0),
                         AMotionEvent_getAxisValue(event, AMOTION_EVENT_AXIS_GAS, 0)),
                AMotionEvent_getAxisValue(event, AMOTION_EVENT_AXIS_HAT_X, 0),
                AMotionEvent_getAxisValue(event, AMOTION_EVENT_AXIS_HAT_Y, 0),
            };
            g_joystick_rearm.filter(AInputEvent_getDeviceId(event), axes);
            const auto &[lx, ly, rx, ry, lt, rt, hx, hy] = axes;

            uint32_t ax_btns = 0;
            if (hx < -0.5f) ax_btns |= PLAT_BTN_LEFT;
            if (hx >  0.5f) ax_btns |= PLAT_BTN_RIGHT;
            if (hy < -0.5f) ax_btns |= PLAT_BTN_UP;
            if (hy > 0.5f) ax_btns |= PLAT_BTN_DOWN;

            g_axis_buttons = ax_btns;
            g_axis_l2 = lt > 0.5f;
            g_axis_r2 = rt > 0.5f;
            g_snap.input.lx = norm_axis_to_u8(lx, g_stick_mult);
            g_snap.input.ly = norm_axis_to_u8(ly, g_stick_mult);
            g_snap.input.rx = norm_axis_to_u8(rx);
            g_snap.input.ry = norm_axis_to_u8(ry);
            synth_update_locked(now_us());
            g_snap.input.timestamp_us = now_us();
            pthread_mutex_unlock(&g_input_lock);
            return 1;
        }

        if (source & AINPUT_SOURCE_CLASS_POINTER) {
            int32_t action = AMotionEvent_getAction(event);
            int32_t action_masked = action & AMOTION_EVENT_ACTION_MASK;
            if (action_masked != AMOTION_EVENT_ACTION_DOWN &&
                action_masked != AMOTION_EVENT_ACTION_POINTER_DOWN &&
                action_masked != AMOTION_EVENT_ACTION_MOVE &&
                action_masked != AMOTION_EVENT_ACTION_UP &&
                action_masked != AMOTION_EVENT_ACTION_POINTER_UP &&
                action_masked != AMOTION_EVENT_ACTION_CANCEL) {
                return 0;
            }
            int32_t up_index = (action & AMOTION_EVENT_ACTION_POINTER_INDEX_MASK)
                               >> AMOTION_EVENT_ACTION_POINTER_INDEX_SHIFT;

            int w = g_win_w, h = g_win_h;
            if (w <= 0) w = 1;
            if (h <= 0) h = 1;

            uint64_t ts = now_us();
            pthread_mutex_lock(&g_input_lock);
            int64_t down_ns = AMotionEvent_getDownTime(event);
            if (!g_picker_input.accepts_input(down_ns) ||
                (action_masked != AMOTION_EVENT_ACTION_DOWN &&
                 (g_touch_down_ns == 0 || g_touch_down_ns != down_ns))) {
                pthread_mutex_unlock(&g_input_lock);
                return 1;
            }
            if (action_masked == AMOTION_EVENT_ACTION_DOWN) g_touch_down_ns = down_ns;
            if (action_masked == AMOTION_EVENT_ACTION_UP ||
                action_masked == AMOTION_EVENT_ACTION_CANCEL) g_touch_down_ns = 0;
            if (action_masked == AMOTION_EVENT_ACTION_CANCEL) {
                g_snap.input.front_count = 0;
                g_recenter_hold_start_us = 0;
                g_recenter_hold_fired = false;
            } else {
                size_t pcount = AMotionEvent_getPointerCount(event);
                int out_count = 0;
                for (size_t i = 0; i < pcount && out_count < 8; i++) {
                    int32_t pid = AMotionEvent_getPointerId(event, i);
                    /* the renderer letterboxes the 960x544 picture into the window: map the touch into that rect */
                    float sc = std::min(static_cast<float>(w) / 960.0f, static_cast<float>(h) / 544.0f);
                    float rw = 960.0f * sc, rh = 544.0f * sc, ox = (static_cast<float>(w) - rw) * 0.5f, oy = (static_cast<float>(h) - rh) * 0.5f;
                    {   /* widescreen: the renderer reports where the (wider) image really sits in the window */
                        float a0, b0, a1, b1;
                        if (gxm_present_rect && gxm_present_rect(&a0, &b0, &a1, &b1) && a1 > a0 && b1 > b0) { ox = a0 * w; oy = b0 * h; rw = (a1 - a0) * w; rh = (b1 - b0) * h; }
                    }
                    float px = std::clamp((AMotionEvent_getX(event, i) - ox) / rw, 0.0f, 1.0f);
                    float py = std::clamp((AMotionEvent_getY(event, i) - oy) / rh, 0.0f, 1.0f);
                    if ((action_masked == AMOTION_EVENT_ACTION_UP ||
                         action_masked == AMOTION_EVENT_ACTION_POINTER_UP) &&
                        static_cast<int32_t>(i) == up_index) {
                        /* a tap can be shorter than a game frame: keep the released finger visible for a few ms */
                        g_ghost[g_ghost_next] = { pid, px, py, ts + kTapHoldUs };
                        g_ghost_next = (g_ghost_next + 1) % 4;
                        continue;
                    }
                    g_snap.input.front[out_count].id = pid;
                    g_snap.input.front[out_count].x = px;
                    g_snap.input.front[out_count].y = py;
                    out_count++;
                }
                g_snap.input.front_count = out_count;

                /* 3-finger long-press recenter (avoids 2-finger Gravity Slide hold) */
                if (g_recenter_mode != RecenterMode::Off && out_count >= 3) {
                    if (g_recenter_hold_start_us == 0) {
                        g_recenter_hold_start_us = ts;
                        g_recenter_hold_fired = false;
                    }
                } else {
                    g_recenter_hold_start_us = 0;
                    g_recenter_hold_fired = false;
                }
            }
            g_snap.input.timestamp_us = ts;
            pthread_mutex_unlock(&g_input_lock);
            return 1;
        }
    }

    return 0;
}

void gr_platform_shutdown(void) {
    gr_platform_set_sensors_active(0);
    if (g_sensor_mgr && g_sensor_queue) {
        ASensorManager_destroyEventQueue(g_sensor_mgr, g_sensor_queue);
        g_sensor_queue = nullptr;
    }
    gr_log_shutdown();
}

/* ================= window lifecycle, JNI helpers ================= */
static int g_sensor_ident = 4;

namespace {

enum class SavePickerPhase { Closed, Pending, Answered, Consumed };

struct SavePickerRequest {
    uint64_t id = 0;
    jobject activity = nullptr;  // Borrowed from ANativeActivity for the native game's lifetime.
    SavePickerPhase phase = SavePickerPhase::Closed;
    int slot = PLAT_SAVE_CANCEL;
    bool overwrite_confirmed = false;
};

std::mutex g_save_picker_lock;
SavePickerRequest g_save_picker;
constexpr uint32_t kSaveSlotCount = 20;

bool save_picker_pending_locked(uint64_t request) {
    return g_save_picker.id == request && g_save_picker.phase == SavePickerPhase::Pending;
}

// Transitions take the picker lock before the input lock. Input handlers only take the latter.
void set_save_picker_input_gate_locked(bool blocked, const jint *devices = nullptr, jsize count = 0) {
    pthread_mutex_lock(&g_input_lock);
    if (blocked) {
        g_picker_input.block();
        g_joystick_rearm.clear();
    } else {
        const int64_t input_ns = now_ns();
        g_picker_input.unblock(input_ns, now_ns(CLOCK_BOOTTIME));
        for (jsize i = 0; i < count; ++i) g_joystick_rearm.include(devices[i]);
    }
    g_key_buttons = g_axis_buttons = g_vk_buttons = 0;
    g_key_l2 = g_key_r2 = g_axis_l2 = g_axis_r2 = g_vk_l2 = g_vk_r2 = false;
    std::fill_n(g_vstick, 4, 0.0f);
    g_vstick_on[0] = g_vstick_on[1] = false;
    g_touch_down_ns = 0;
    std::fill_n(g_ghost, 4, Ghost{});
    g_ghost_next = 0;
    g_recenter_hold_start_us = 0;
    g_recenter_hold_fired = g_l3r3_held = false;
    g_prev_r2 = g_swipe_pending = g_swipe_active = false;
    g_r2_down_us = g_swipe_start_us = g_slide_last_us = g_flick_hold_until_us = 0;
    g_slide_off = 0.0f;
    auto &input = g_snap.input;
    input.buttons = 0;
    input.lx = input.ly = input.rx = input.ry = 128;
    input.front_count = input.back_count = 0;
    std::fill_n(input.front, 8, PlatTouch{});
    std::fill_n(input.back, 4, PlatTouch{});
    input.slide_active = 0;
    input.slide_stick = 0.0f;
    pthread_mutex_unlock(&g_input_lock);
}

void clear_save_picker_exception(JNIEnv *env, const char *operation) {
    if (!env->ExceptionCheck()) return;
    env->ExceptionClear();
    gr_log(GR_LOG_WARN, "Savedata picker JNI failed while %s", operation);
}

void unblock_save_picker_input(JNIEnv *env) {
    if (!env) {
        set_save_picker_input_gate_locked(false);
        return;
    }
    jclass cls = env->FindClass("android/view/InputDevice");
    jmethodID get_ids = cls ? env->GetStaticMethodID(cls, "getDeviceIds", "()[I") : nullptr;
    auto ids = get_ids ? static_cast<jintArray>(env->CallStaticObjectMethod(cls, get_ids)) : nullptr;
    jsize count = ids ? env->GetArrayLength(ids) : 0;
    jint *devices = count ? env->GetIntArrayElements(ids, nullptr) : nullptr;
    set_save_picker_input_gate_locked(false, devices, devices ? count : 0);
    if (devices) env->ReleaseIntArrayElements(ids, devices, JNI_ABORT);
    if (ids) env->DeleteLocalRef(ids);
    if (cls) env->DeleteLocalRef(cls);
    clear_save_picker_exception(env, "sampling connected input devices");
}

bool post_save_picker(JNIEnv *env, jobject activity, uint64_t request, int32_t mode,
                      const PlatSaveSlot *slots, uint32_t count, int32_t focus_id) {
    jclass cls = env->GetObjectClass(activity);
    if (!cls) return false;
    jmethodID show = env->GetMethodID(cls, "showSavePicker", "(JII[I[I[[B)V");
    if (!show) return false;
    jclass byte_array_cls = env->FindClass("[B");
    if (!byte_array_cls) return false;
    jintArray ids = env->NewIntArray(count);
    if (!ids) return false;
    jintArray occupied = env->NewIntArray(count);
    if (!occupied) return false;
    jobjectArray metadata = env->NewObjectArray(count, byte_array_cls, nullptr);
    if (!metadata) return false;

    if (count != 0) {
        jint values[kSaveSlotCount];
        for (uint32_t i = 0; i < count; ++i) values[i] = slots[i].id;
        env->SetIntArrayRegion(ids, 0, count, values);
        if (env->ExceptionCheck()) return false;
        for (uint32_t i = 0; i < count; ++i) values[i] = slots[i].occupied;
        env->SetIntArrayRegion(occupied, 0, count, values);
        if (env->ExceptionCheck()) return false;
    }
    for (uint32_t i = 0; i < count; ++i) {
        constexpr jsize metadata_size = sizeof(slots[i].metadata);
        jbyteArray slot_metadata = env->NewByteArray(metadata_size);
        if (!slot_metadata) return false;
        env->SetByteArrayRegion(slot_metadata, 0, metadata_size,
                                reinterpret_cast<const jbyte *>(slots[i].metadata));
        if (env->ExceptionCheck()) return false;
        env->SetObjectArrayElement(metadata, i, slot_metadata);
        if (env->ExceptionCheck()) return false;
        env->DeleteLocalRef(slot_metadata);
    }
    env->CallVoidMethod(activity, show, static_cast<jlong>(request), static_cast<jint>(mode),
                        static_cast<jint>(focus_id), ids, occupied, metadata);
    return !env->ExceptionCheck();
}

bool save_picker_callback_matches(JNIEnv *env, jobject activity, uint64_t request) {
    jobject expected;
    {
        std::lock_guard<std::mutex> lock(g_save_picker_lock);
        if (!save_picker_pending_locked(request)) return false;
        expected = g_save_picker.activity;
    }
    return env->IsSameObject(activity, expected) == JNI_TRUE;
}

} // namespace

int plat_savedata_has_picker(void) { return 1; }

int plat_savedata_begin(uint64_t request, int32_t mode, const PlatSaveSlot *slots,
                        uint32_t count, int32_t focus_id) {
    ScopedJniEnv jni(g_vm);
    JNIEnv *env = jni.env;
    jobject activity = g_activity;
    if (!env || !activity || count > kSaveSlotCount) return PLAT_SAVE_CANCEL;

    {
        std::lock_guard<std::mutex> lock(g_save_picker_lock);
        if (g_save_picker.phase != SavePickerPhase::Closed) return PLAT_SAVE_CANCEL;
        g_save_picker = {request, activity, SavePickerPhase::Pending};
        set_save_picker_input_gate_locked(true);
    }

    if (env->PushLocalFrame(8) == JNI_OK) {
        bool posted = post_save_picker(env, activity, request, mode, slots, count, focus_id);
        env->PopLocalFrame(nullptr);
        if (posted) return PLAT_SAVE_PENDING;
    }
    clear_save_picker_exception(env, "showing");
    plat_savedata_close(request);
    return PLAT_SAVE_CANCEL;
}

int plat_savedata_poll(uint64_t request, int *overwrite_confirmed) {
    if (overwrite_confirmed) *overwrite_confirmed = 0;
    std::lock_guard<std::mutex> lock(g_save_picker_lock);
    if (g_save_picker.id != request) return PLAT_SAVE_CANCEL;
    if (g_save_picker.phase == SavePickerPhase::Pending) return PLAT_SAVE_PENDING;
    if (g_save_picker.phase != SavePickerPhase::Answered) return PLAT_SAVE_CANCEL;

    g_save_picker.phase = SavePickerPhase::Consumed;
    if (overwrite_confirmed) *overwrite_confirmed = g_save_picker.overwrite_confirmed;
    return g_save_picker.slot;
}

void plat_savedata_close(uint64_t request) {
    ScopedJniEnv jni(g_vm);
    JNIEnv *env = jni.env;
    jobject activity;
    {
        std::lock_guard<std::mutex> lock(g_save_picker_lock);
        if (g_save_picker.id != request || g_save_picker.phase == SavePickerPhase::Closed) return;
        activity = g_save_picker.activity;
        g_save_picker = {};
        unblock_save_picker_input(env);
    }

    if (!env) return;
    jclass cls = env->GetObjectClass(activity);
    if (cls) {
        jmethodID dismiss = env->GetMethodID(cls, "dismissSavePicker", "(J)V");
        if (dismiss) env->CallVoidMethod(activity, dismiss, static_cast<jlong>(request));
        env->DeleteLocalRef(cls);
    }
    clear_save_picker_exception(env, "dismissing");
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_gravityport_app_MainActivity_nativeIsSavePickerPending(JNIEnv *env, jobject activity, jlong request) {
    uint64_t id = static_cast<uint64_t>(request);
    if (!save_picker_callback_matches(env, activity, id)) return JNI_FALSE;
    std::lock_guard<std::mutex> lock(g_save_picker_lock);
    return save_picker_pending_locked(id) ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT void JNICALL
Java_com_gravityport_app_MainActivity_nativeObserveSavePickerController(JNIEnv *env, jobject activity,
                                                                       jlong request, jint device) {
    uint64_t id = static_cast<uint64_t>(request);
    if (!save_picker_callback_matches(env, activity, id)) return;
    std::lock_guard<std::mutex> lock(g_save_picker_lock);
    if (!save_picker_pending_locked(id)) return;
    pthread_mutex_lock(&g_input_lock);
    g_joystick_rearm.include(device);
    pthread_mutex_unlock(&g_input_lock);
}

extern "C" JNIEXPORT void JNICALL
Java_com_gravityport_app_MainActivity_nativeSavePickerResult(JNIEnv *env, jobject activity, jlong request,
                                                             jint slot, jboolean overwrite_confirmed) {
    uint64_t id = static_cast<uint64_t>(request);
    if (!save_picker_callback_matches(env, activity, id)) return;
    std::lock_guard<std::mutex> lock(g_save_picker_lock);
    if (!save_picker_pending_locked(id)) return;
    g_save_picker.slot = slot < 0 ? PLAT_SAVE_CANCEL : slot;
    g_save_picker.overwrite_confirmed = slot >= 0 && overwrite_confirmed == JNI_TRUE;
    g_save_picker.phase = SavePickerPhase::Answered;
}

int32_t gr_platform_startup_save_slot(void) {
    ScopedJniEnv jni(g_vm);
    JNIEnv *env = jni.env;
    if (!env || !g_activity) return -1;
    jclass activity = env->GetObjectClass(g_activity);
    jmethodID getter = activity ? env->GetMethodID(activity, "startupSaveSlot", "()I") : nullptr;
    jint slot = getter ? env->CallIntMethod(g_activity, getter) : -1;
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        slot = -1;
    }
    if (activity) env->DeleteLocalRef(activity);
    return slot >= 0 && slot < 20 ? slot : -1;
}

static int query_display_rotation() {
    ScopedJniEnv jni(g_vm);
    JNIEnv *env = jni.env;
    if (!env || !g_activity) return -1;
    int rot = -1;
    jclass ctx = env->GetObjectClass(g_activity);
    jmethodID gsm = env->GetMethodID(ctx, "getSystemService", "(Ljava/lang/String;)Ljava/lang/Object;");
    jstring s = env->NewStringUTF("window");
    jobject wm = gsm ? env->CallObjectMethod(g_activity, gsm, s) : nullptr;
    if (wm && !env->ExceptionCheck()) {
        jclass wmc = env->GetObjectClass(wm);
        jmethodID gd = env->GetMethodID(wmc, "getDefaultDisplay", "()Landroid/view/Display;");
        jobject d = gd ? env->CallObjectMethod(wm, gd) : nullptr;
        if (d && !env->ExceptionCheck()) {
            jclass dc = env->GetObjectClass(d);
            jmethodID gr = env->GetMethodID(dc, "getRotation", "()I");
            if (gr) rot = env->CallIntMethod(d, gr);
            env->DeleteLocalRef(dc);
            env->DeleteLocalRef(d);
        }
        env->DeleteLocalRef(wmc);
        env->DeleteLocalRef(wm);
    }
    if (env->ExceptionCheck()) env->ExceptionClear();
    env->DeleteLocalRef(s);
    env->DeleteLocalRef(ctx);
    return rot;
}

static void apply_display_rotation(int r, const char *source) {
    r &= 3;
    int prev = g_display_rotation;
    if (r == prev) return;
    int ep = 0;
    pthread_mutex_lock(&g_input_lock);
    g_display_rotation = r;
    g_motion_epoch++;
    g_quat_need_recenter = true;
    g_fb_need_reset = true;
    ep = g_motion_epoch;
    g_snap.motion_epoch = ep;
    if (g_snap.input.has_motion) {
        update_vita_quat_locked(r);
    }
    pthread_mutex_unlock(&g_input_lock);
#ifdef GR_INPUT_HAS_MOTION_EXT
    inp_recenter_motion();
#endif
    gr_log(GR_LOG_INFO, "Motion: display rotation %d -> %d (%s, epoch=%d)", prev, r, source, ep);
}

void gr_platform_toast(const char *msg) {
    ScopedJniEnv jni(g_vm);
    JNIEnv *env = jni.env;
    if (!env || !g_activity || !msg) return;
    jclass cls = env->GetObjectClass(g_activity);
    jmethodID m = env->GetMethodID(cls, "showToast", "(Ljava/lang/String;)V");
    if (m) {
        jstring js = env->NewStringUTF(msg);
        env->CallVoidMethod(g_activity, m, js);
        env->DeleteLocalRef(js);
    }
    if (env->ExceptionCheck()) env->ExceptionClear();
    env->DeleteLocalRef(cls);
}

/* GR_FRAMERATE >= 90 (the 120 fps build): tell SurfaceFlinger the content rate so the panel runs its 120 Hz mode (API 30/31 symbols, resolved at runtime; minSdk is 29) */
static void request_window_frame_rate(ANativeWindow *w) {
    const char *fr = getenv("GR_FRAMERATE"); int fps = fr ? atoi(fr) : 0;
    if (fps < 90) return;
    void *h = dlopen("libandroid.so", RTLD_NOW);
    if (!h) return;
    typedef int32_t (*PFN_strat)(ANativeWindow *, float, int8_t, int8_t);
    typedef int32_t (*PFN_plain)(ANativeWindow *, float, int8_t);
    PFN_strat fs = (PFN_strat)dlsym(h, "ANativeWindow_setFrameRateWithChangeStrategy");   /* API 31 */
    PFN_plain fp = (PFN_plain)dlsym(h, "ANativeWindow_setFrameRate");                      /* API 30 */
    int32_t r = -1000;
    /* compatibility 1 = ANATIVEWINDOW_FRAME_RATE_COMPATIBILITY_FIXED_SOURCE; change strategy 0 = ONLY_IF_SEAMLESS */
    if (fs) r = fs(w, (float)fps, 1, 0); else if (fp) r = fp(w, (float)fps, 1);
    gr_log(GR_LOG_INFO, "setFrameRate(%d, FIXED_SOURCE) -> %d (%s)", fps, r, fs ? "WithChangeStrategy" : fp ? "plain" : "unavailable");
}

static void set_window(ANativeWindow *w) {
    if (w) request_window_frame_rate(w);
    pthread_mutex_lock(&g_win_lock);
    if (w) {
        if (g_window && g_window != w) g_surf_gen++;
        g_window = w;
        g_win_w = ANativeWindow_getWidth(w);
        g_win_h = ANativeWindow_getHeight(w);
        if (g_win_w <= 0) g_win_w = 1;
        if (g_win_h <= 0) g_win_h = 1;
    } else {
        g_window = nullptr;
        g_surf_gen++;   /* the renderer rebuilds its VkSurfaceKHR/swapchain; create_surface blocks until a window exists */
    }
    pthread_cond_broadcast(&g_win_cv);
    pthread_mutex_unlock(&g_win_lock);
}

void gr_platform_on_cmd(struct android_app *app, int32_t cmd) {
    switch (cmd) {
    case APP_CMD_INIT_WINDOW:
        gr_log(GR_LOG_INFO, "Lifecycle: INIT_WINDOW %p", static_cast<void *>(app->window));
        if (app->window) set_window(app->window);
        break;
    case APP_CMD_TERM_WINDOW:
        gr_log(GR_LOG_INFO, "Lifecycle: TERM_WINDOW");
        set_window(nullptr);
        usleep(150 * 1000);   /* let the presenting thread notice before the window dies */
        break;
    case APP_CMD_WINDOW_RESIZED:
    case APP_CMD_CONFIG_CHANGED:
        if (app->window) {
            pthread_mutex_lock(&g_win_lock);
            g_win_w = std::max(1, ANativeWindow_getWidth(app->window));
            g_win_h = std::max(1, ANativeWindow_getHeight(app->window));
            pthread_mutex_unlock(&g_win_lock);
        }
        g_last_rot_query_us = 0;
        break;
    case APP_CMD_RESUME:
        gr_log(GR_LOG_INFO, "Lifecycle: RESUME");
        gr_platform_set_sensors_active(1);
        if (g_recenter_on_resume) {
            gr_platform_recenter_motion("resume");
        }
        break;
    case APP_CMD_PAUSE:
        gr_log(GR_LOG_INFO, "Lifecycle: PAUSE");
        gr_platform_set_sensors_active(0);
        gr_log_flush();
        break;
    case APP_CMD_START: gr_log(GR_LOG_INFO, "Lifecycle: START"); break;
    case APP_CMD_STOP: gr_log(GR_LOG_INFO, "Lifecycle: STOP"); gr_log_flush(); break;
    case APP_CMD_GAINED_FOCUS: gr_log(GR_LOG_INFO, "Lifecycle: GAINED_FOCUS"); break;
    case APP_CMD_LOST_FOCUS: gr_log(GR_LOG_INFO, "Lifecycle: LOST_FOCUS"); break;
    case APP_CMD_DESTROY: gr_log(GR_LOG_INFO, "Lifecycle: DESTROY"); gr_log_flush(); break;
    default: break;
    }
}

void gr_platform_set_sensor_ident(int id) { g_sensor_ident = id; }
int gr_platform_has_window(void) { return g_window != nullptr; }
const char *gr_platform_eboot_path(void) { return g_eboot_path; }
#ifdef GR_ANDROID_BOOTSTRAP
const char *gr_platform_prepared_guest_path(int *fps) {
    if (!g_prepared_fps) return nullptr;
    *fps = g_prepared_fps;
    return g_prepared_guest_path.c_str();
}
#endif

/* ================= platform.h implementation ================= */
const char *plat_app_root(void)  { return g_app_root; }
const char *plat_data_root(void) { return g_data_root; }
const char *plat_meta_dir(void)  { return g_meta_dir; }
int gr_platform_has_game_data(void) { return g_has_game_data; }

void plat_log(int level, const char *line) { gr_log_line(level, line); }

void plat_fatal(const char *msg) {
    gr_log(GR_LOG_ERROR, "FATAL: %s", msg ? msg : "(null)");
    gr_log_flush();
    gr_platform_toast(msg);
    g_should_quit = 1;
}

/* ---- Vulkan / ANativeWindow ---- */
const char *const *plat_vk_instance_extensions(uint32_t *count) {
    static const char *const exts[] = { "VK_KHR_surface", "VK_KHR_android_surface" };
    *count = 2;
    return exts;
}

/* The runtime (gxm) always renders an unrotated image. On a natural-portrait panel with a landscape activity
 * the Android loader reports currentTransform = ROTATE_90/270 and a rotated extent; we interpose
 * vkGetPhysicalDeviceSurfaceCapabilitiesKHR so the renderer sees IDENTITY + the landscape extent
 * (the compositor then rotates; on Adreno that is done by the display controller). */
static PFN_vkGetInstanceProcAddr real_gipa();
static PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR g_real_caps = nullptr;

static VKAPI_ATTR VkResult VKAPI_CALL wrap_surface_caps(VkPhysicalDevice pd, VkSurfaceKHR s, VkSurfaceCapabilitiesKHR *c) {
    VkResult r = g_real_caps(pd, s, c);
    static int logged = 0;
    if (r == VK_SUCCESS && !logged++)
        gr_log(GR_LOG_INFO, "surface caps: currentExtent %ux%u transform 0x%x supported 0x%x", c->currentExtent.width, c->currentExtent.height,
               (unsigned)c->currentTransform, (unsigned)c->supportedTransforms);
    if (r == VK_SUCCESS &&
        (c->currentTransform == VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR || c->currentTransform == VK_SURFACE_TRANSFORM_ROTATE_270_BIT_KHR) &&
        (c->supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR)) {
        /* real drivers report the rotated (portrait) buffer size, the emulator reports the window size:
         * take the size from the ANativeWindow (window orientation) so both behave the same */
        if (c->currentExtent.width < c->currentExtent.height) {
            std::swap(c->minImageExtent.width, c->minImageExtent.height);
            std::swap(c->maxImageExtent.width, c->maxImageExtent.height);
        }
        c->currentExtent.width = static_cast<uint32_t>(g_win_w);
        c->currentExtent.height = static_cast<uint32_t>(g_win_h);
        c->currentTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    }
    return r;
}

/* With preTransform = IDENTITY on a rotated display the Android WSI answers every present with VK_SUBOPTIMAL_KHR
 * ("transform no longer matches"); the renderer would rebuild its swapchain each frame. The compositor rotates
 * for us, so report SUBOPTIMAL as success (OUT_OF_DATE / SURFACE_LOST still pass through). */
static PFN_vkQueuePresentKHR g_real_present = nullptr;
static PFN_vkGetDeviceProcAddr g_real_gdpa = nullptr;
static volatile int g_subopt_count = 0;
extern "C" void gxm_mali_note_suppressed_suboptimal();
static VKAPI_ATTR VkResult VKAPI_CALL wrap_queue_present(VkQueue q, const VkPresentInfoKHR *pi) {
    VkResult r = g_real_present(q, pi);
    if (r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR) {
        g_present_count.fetch_add(1, std::memory_order_relaxed);
        const uint64_t capture = g_pacing_generation.load(std::memory_order_relaxed);
        if (capture) {
            std::lock_guard<std::mutex> lock(g_pacing_lock);
            if (g_pacing_generation.load(std::memory_order_relaxed) == capture) g_pacing.note(now_us());
        }
    }
    gr_hint_frame();
    if (r == VK_SUBOPTIMAL_KHR) {
        if (g_mali_diag) gxm_mali_note_suppressed_suboptimal();
        if (g_subopt_count++ == 0) gr_log(GR_LOG_INFO, "vkQueuePresentKHR: SUBOPTIMAL (display rotation handled by the compositor), suppressed");
        return VK_SUCCESS;
    }
    return r;
}
static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL wrap_gdpa(VkDevice dev, const char *name) {
    PFN_vkVoidFunction f = g_real_gdpa(dev, name);
    if (f && !strcmp(name, "vkQueuePresentKHR")) {
        g_real_present = reinterpret_cast<PFN_vkQueuePresentKHR>(f);
        return reinterpret_cast<PFN_vkVoidFunction>(wrap_queue_present);
    }
    return f;
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL wrap_gipa(VkInstance inst, const char *name) {
    PFN_vkVoidFunction f = real_gipa()(inst, name);
    if (f && !strcmp(name, "vkGetPhysicalDeviceSurfaceCapabilitiesKHR")) {
        g_real_caps = reinterpret_cast<PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR>(f);
        return reinterpret_cast<PFN_vkVoidFunction>(wrap_surface_caps);
    }
    if (f && !strcmp(name, "vkGetDeviceProcAddr")) {
        g_real_gdpa = reinterpret_cast<PFN_vkGetDeviceProcAddr>(f);
        return reinterpret_cast<PFN_vkVoidFunction>(wrap_gdpa);
    }
    return f;
}

static PFN_vkGetInstanceProcAddr real_gipa() {
    static const auto gipa = []() -> PFN_vkGetInstanceProcAddr {
        constexpr int mode = RTLD_NOW | RTLD_LOCAL;
#ifdef GR_HAVE_ADRENOTOOLS
        const auto &spec = g_driver_spec;
        if (!spec.id.empty()) {
            const char *failure = "installed package or required hooks unavailable";
            if (!spec.hook_dir.empty() && !spec.driver_dir.empty() && !spec.library.empty()) {
                void *custom = adrenotools_open_libvulkan(mode, ADRENOTOOLS_DRIVER_CUSTOM, nullptr,
                    spec.hook_dir.c_str(), spec.driver_dir.c_str(), spec.library.c_str(), nullptr, nullptr);
                if (custom) {
                    auto proc = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(custom, "vkGetInstanceProcAddr"));
                    if (proc) {
                        gr_log(GR_LOG_INFO, "Opened requested custom Vulkan loader (GPU driver ID %s)", spec.id.c_str());
                        return proc;
                    }
                    dlclose(custom);
                    failure = "custom loader did not export vkGetInstanceProcAddr";
                } else {
                    failure = "adrenotools_open_libvulkan failed";
                }
            }
            gr_log(GR_LOG_ERROR, "Could not open custom Vulkan loader (GPU driver ID %s): %s", spec.id.c_str(), failure);
            gr_platform_toast("Could not load selected GPU driver; using System driver");
        }
#endif
        void *lib = dlopen("libvulkan.so", mode);
        auto proc = lib ? reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(lib, "vkGetInstanceProcAddr")) : nullptr;
        if (proc) {
            gr_log(GR_LOG_INFO, "Opened System Vulkan loader");
        } else {
            gr_log(GR_LOG_ERROR, "libvulkan.so / vkGetInstanceProcAddr not available");
        }
        return proc;
    }();
    return gipa;
}

void *plat_vk_get_instance_proc_addr(void) {
    return real_gipa() ? reinterpret_cast<void *>(wrap_gipa) : nullptr;
}

int plat_vk_create_surface(void *instance, uint64_t *out_surface) {
    auto gipa = real_gipa();
    if (!gipa) return -1;
    auto create = reinterpret_cast<PFN_vkCreateAndroidSurfaceKHR>(
        gipa(reinterpret_cast<VkInstance>(instance), "vkCreateAndroidSurfaceKHR"));
    if (!create) return -1;
    pthread_mutex_lock(&g_win_lock);
    while (!g_window && !plat_should_quit()) {
        struct timespec ts{};
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 200 * 1000000L;
        if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
        pthread_cond_timedwait(&g_win_cv, &g_win_lock, &ts);
    }
    ANativeWindow *w = g_window;
    int rc = -1;
    if (w) {
        VkAndroidSurfaceCreateInfoKHR ci{};
        ci.sType = VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR;
        ci.window = w;
        VkSurfaceKHR s = VK_NULL_HANDLE;
        VkResult r = create(reinterpret_cast<VkInstance>(instance), &ci, nullptr, &s);
        if (r == VK_SUCCESS) { *out_surface = reinterpret_cast<uint64_t>(s); rc = 0; }
        else gr_log(GR_LOG_ERROR, "vkCreateAndroidSurfaceKHR failed: %d", static_cast<int>(r));
    }
    pthread_mutex_unlock(&g_win_lock);
    return rc;
}

void plat_get_drawable_size(int *w, int *h) {
    pthread_mutex_lock(&g_win_lock);
    *w = g_win_w; *h = g_win_h;
    pthread_mutex_unlock(&g_win_lock);
}

int plat_surface_generation(void) { return g_surf_gen; }

/* ---- input ---- */
void plat_get_input(PlatInput *out) {
    if (!out) return;
    float ra[3], rg[3], rq[4];
    bool has_rq = false;
    int rot = g_display_rotation;
    int epoch = 0;
    uint64_t sensor_ts_us = 0;
    uint64_t flick_until = 0;
    float flick_az = 0.0f;

    uint64_t mono_us = now_us();
    pthread_mutex_lock(&g_input_lock);
    if (!g_picker_input.blocked()) synth_update_locked(mono_us);
    *out = g_snap.input;
    if (!g_picker_input.blocked()) {
        if (g_vstick_on[0]) { out->lx = norm_axis_to_u8(g_vstick[0], g_stick_mult); out->ly = norm_axis_to_u8(g_vstick[1], g_stick_mult); }
        if (g_vstick_on[1]) { out->rx = norm_axis_to_u8(g_vstick[2]); out->ry = norm_axis_to_u8(g_vstick[3]); }
        synth_touches_locked(out, mono_us);
        for (auto &g : g_ghost) {   /* just-released touches (see handle_input_event) */
            if (g.until_us <= mono_us || out->front_count >= 8) continue;
            bool dup = false;
            for (int i = 0; i < out->front_count; i++) if (out->front[i].id == g.id) dup = true;
            if (!dup) out->front[out->front_count++] = { g.id, g.x, g.y };
        }
    }
    memcpy(ra, g_raw_accel, sizeof(ra));
    memcpy(rg, g_raw_gyro, sizeof(rg));
    memcpy(rq, g_raw_quat, sizeof(rq));
    has_rq = g_has_raw_quat;
    epoch = g_motion_epoch;
    sensor_ts_us = g_last_sensor_ts_us;
    flick_until = g_flick_hold_until_us;
    flick_az = g_flick_peak_az_ms2;
    pthread_mutex_unlock(&g_input_lock);

    out->timestamp_us = mono_us;
    if (out->has_motion) {
        if (mono_us < flick_until) {
            ra[2] = flick_az;
        }
        inp_android_to_screen(ra, rg, rot, out->accel, out->gyro);
#ifdef PLAT_INPUT_HAS_QUAT
        if (g_use_rot_vec && has_rq) {
#ifdef GR_INPUT_HAS_MOTION_EXT
            inp_android_quat_to_screen(rq, rot, out->quat);
#else
            android_quat_to_screen(rq, rot, out->quat);
#endif
            out->has_quat = 1;
        } else {
            out->quat[0] = out->quat[1] = out->quat[2] = 0.0f;
            out->quat[3] = 1.0f;
            out->has_quat = 0;
        }
        out->motion_epoch = epoch;
        out->motion_ts_us = sensor_ts_us;
#else
        (void)rq; (void)has_rq; (void)epoch; (void)sensor_ts_us;
#endif
    }
}

void gr_platform_get_snapshot(GrSensorSnapshot *out) {
    if (!out) return;
    int rot = g_display_rotation;
    pthread_mutex_lock(&g_input_lock);
    if (g_snap.input.has_motion) {
        update_vita_quat_locked(rot);
    }
    *out = g_snap;
    pthread_mutex_unlock(&g_input_lock);
    out->display_rotation = rot;
    plat_get_input(&out->input);
}

/* ---- audio (AAudio, 16-bit stereo, low-latency shared stream) ---- */
static AAudioStream *g_astream = nullptr;
static PlatAudioStartCb g_aon_start = nullptr;
static PlatAudioCb g_acb = nullptr;
static void *g_auser = nullptr;
static int g_arate = 48000, g_ach = 2;
static volatile int g_audio_open = 0;

static aaudio_data_callback_result_t audio_data_cb(AAudioStream *, void *, void *audio, int32_t frames) {
    if (g_acb) g_acb(g_auser, static_cast<int16_t *>(audio), frames);
    else memset(audio, 0, static_cast<size_t>(frames) * g_ach * sizeof(int16_t));
    return AAUDIO_CALLBACK_RESULT_CONTINUE;
}

static int audio_start_stream();
static void audio_error_cb(AAudioStream *, void *, aaudio_result_t err) {
    gr_log(GR_LOG_WARN, "AAudio error %d (%s) - restarting stream", err, AAudio_convertResultToText(err));
    if (err == AAUDIO_ERROR_DISCONNECTED && g_audio_open) {
        std::thread([] {
            if (g_astream) { AAudioStream_close(g_astream); g_astream = nullptr; }
            audio_start_stream();
        }).detach();
    }
}

static int audio_start_stream() {
    AAudioStreamBuilder *b = nullptr;
    if (AAudio_createStreamBuilder(&b) != AAUDIO_OK) return -1;
    AAudioStreamBuilder_setDirection(b, AAUDIO_DIRECTION_OUTPUT);
    AAudioStreamBuilder_setPerformanceMode(b, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
    AAudioStreamBuilder_setSharingMode(b, AAUDIO_SHARING_MODE_SHARED);
    AAudioStreamBuilder_setSampleRate(b, g_arate);
    AAudioStreamBuilder_setChannelCount(b, g_ach);
    AAudioStreamBuilder_setFormat(b, AAUDIO_FORMAT_PCM_I16);
    AAudioStreamBuilder_setUsage(b, AAUDIO_USAGE_GAME);
    AAudioStreamBuilder_setDataCallback(b, audio_data_cb, nullptr);
    AAudioStreamBuilder_setErrorCallback(b, audio_error_cb, nullptr);
    AAudioStream *s = nullptr;
    aaudio_result_t r = AAudioStreamBuilder_openStream(b, &s);
    AAudioStreamBuilder_delete(b);
    if (r != AAUDIO_OK) {
        gr_log(GR_LOG_ERROR, "AAudio openStream failed: %s", AAudio_convertResultToText(r));
        return -1;
    }
    int32_t burst = AAudioStream_getFramesPerBurst(s);
    AAudioStream_setBufferSizeInFrames(s, burst * 2);
    g_aon_start(g_auser);
    r = AAudioStream_requestStart(s);
    if (r != AAUDIO_OK) {
        gr_log(GR_LOG_ERROR, "AAudio requestStart failed: %s", AAudio_convertResultToText(r));
        AAudioStream_close(s);
        return -1;
    }
    g_astream = s;
    gr_log(GR_LOG_INFO, "AAudio stream: %d Hz, %d ch, burst %d frames, perf mode %d", AAudioStream_getSampleRate(s),
           AAudioStream_getChannelCount(s), burst, AAudioStream_getPerformanceMode(s));
    return 0;
}

int plat_audio_open(int rate, int channels, PlatAudioStartCb on_start, PlatAudioCb cb, void *user) {
    g_aon_start = on_start; g_acb = cb; g_auser = user; g_arate = rate; g_ach = channels;
    g_audio_open = 1;
    if (audio_start_stream() != 0) { g_audio_open = 0; return -1; }
    return 0;
}

void plat_audio_close(void) {
    g_audio_open = 0;
    if (g_astream) { AAudioStream_requestStop(g_astream); AAudioStream_close(g_astream); g_astream = nullptr; }
}

/* ---- lifecycle ---- */
int plat_should_quit(void) { return g_should_quit || (g_app && g_app->destroyRequested); }

void plat_pump_events(void) {
    if (!g_app) return;
    int events = 0;
    struct android_poll_source *source = nullptr;
    int ident;
    while ((ident = ALooper_pollOnce(0, nullptr, &events, reinterpret_cast<void **>(&source))) >= 0) {
        if (source) source->process(g_app, source);
        if (ident == g_sensor_ident) gr_platform_process_sensor_events();
        source = nullptr;
    }
    gr_platform_process_sensor_events();

    uint64_t t = now_us();

    /* Check 3-finger long-press recenter hold */
    bool fire_hold_recenter = false;
    pthread_mutex_lock(&g_input_lock);
    if (g_recenter_hold_start_us != 0 && !g_recenter_hold_fired &&
        (t - g_recenter_hold_start_us) >= static_cast<uint64_t>(g_recenter_hold_ms) * 1000ULL) {
        g_recenter_hold_fired = true;
        fire_hold_recenter = true;
    }
    pthread_mutex_unlock(&g_input_lock);
    if (fire_hold_recenter) {
        gr_platform_recenter_motion("3finger-hold");
        gr_platform_toast("Gyro recentered");
    }

    /* Fallback display-rotation query only if DisplayListener in MainActivity hasn't pushed yet */
    if (!g_rot_pushed_from_java && (t - g_last_rot_query_us > 500000ULL)) {
        g_last_rot_query_us = t;
        int r = query_display_rotation();
        if (r >= 0) {
            apply_display_rotation(r, "jni-fallback");
        }
    }

    maybe_log_motion_diagnostics(t);
}

void plat_request_quit(void) {
    g_should_quit = 1;
    if (g_app && g_app->activity) ANativeActivity_finish(g_app->activity);
}

/* ---- JNI methods expected by MainActivity.java ---- */
extern "C" JNIEXPORT void JNICALL
Java_com_gravityport_app_MainActivity_nativeFlushLog(JNIEnv *env, jobject thiz) {
    (void)env; (void)thiz;
    gr_log_flush();
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_gravityport_app_MainActivity_nativeGetLogPath(JNIEnv *env, jobject thiz) {
    (void)thiz;
    const char *p = gr_log_get_path();
    return env->NewStringUTF(p ? p : "");
}

extern "C" JNIEXPORT void JNICALL
Java_com_gravityport_app_MainActivity_nativeSetDisplayRotation(JNIEnv *env, jobject thiz, jint rot) {
    (void)env; (void)thiz;
    g_rot_pushed_from_java = 1;
    apply_display_rotation(static_cast<int>(rot), "DisplayListener");
}

extern "C" JNIEXPORT void JNICALL
Java_com_gravityport_app_MainActivity_nativeRecenterMotion(JNIEnv *env, jobject thiz) {
    (void)env; (void)thiz;
    gr_platform_recenter_motion("ui");
}

/* ---- on-screen touch controls (MainActivity.TouchControls) ----
 * id: 0 CROSS 1 CIRCLE 2 SQUARE 3 TRIANGLE 4 L1 (Vita L) 5 R1 (Vita R, float) 6 L2 7 R2 8 START 9 SELECT 10 R3 (camera reset) 11 L3 */
extern "C" JNIEXPORT void JNICALL
Java_com_gravityport_app_MainActivity_nativeTouchButton(JNIEnv *env, jobject thiz, jint id, jboolean down) {
    (void)env; (void)thiz;
    static const uint32_t kBits[12] = { PLAT_BTN_CROSS, PLAT_BTN_CIRCLE, PLAT_BTN_SQUARE, PLAT_BTN_TRIANGLE, PLAT_BTN_L2, PLAT_BTN_R2,
                                        0, 0, PLAT_BTN_START, PLAT_BTN_SELECT, PLAT_BTN_R3, PLAT_BTN_L3 };
    if (id < 0 || id >= 12) return;
    pthread_mutex_lock(&g_input_lock);
    if (g_picker_input.blocked()) {
        pthread_mutex_unlock(&g_input_lock);
        return;
    }
    gr_log(GR_LOG_INFO, "touch controls: button %d %s", static_cast<int>(id), down ? "down" : "up");
    if (id == 6) g_vk_l2 = down;
    else if (id == 7) g_vk_r2 = down;
    else if (down) g_vk_buttons |= kBits[id];
    else g_vk_buttons &= ~kBits[id];
    synth_update_locked(now_us());
    g_snap.input.timestamp_us = now_us();
    pthread_mutex_unlock(&g_input_lock);
}

/* which: 0 left stick, 1 right stick; x,y in -1..1 (y down = +1, like the Android axes); active=false releases the stick */
extern "C" JNIEXPORT void JNICALL
Java_com_gravityport_app_MainActivity_nativeTouchStick(JNIEnv *env, jobject thiz, jint which, jfloat x, jfloat y, jboolean active) {
    (void)env; (void)thiz;
    if (which < 0 || which > 1) return;
    pthread_mutex_lock(&g_input_lock);
    if (g_picker_input.blocked()) {
        pthread_mutex_unlock(&g_input_lock);
        return;
    }
    if (active != g_vstick_on[which]) gr_log(GR_LOG_INFO, "touch controls: %s stick %s", which ? "right" : "left", active ? "active" : "released");
    g_vstick_on[which] = active;
    g_vstick[which * 2] = active ? x : 0.0f;
    g_vstick[which * 2 + 1] = active ? y : 0.0f;
    g_snap.input.timestamp_us = now_us();
    pthread_mutex_unlock(&g_input_lock);
}

/* ================= menu (Back), FPS counter, perf summary ================= */
void gr_platform_show_menu(void) {
    ScopedJniEnv jni(g_vm);
    JNIEnv *env = jni.env;
    if (!env || !g_activity) return;
    jclass cls = env->GetObjectClass(g_activity);
    jmethodID m = env->GetMethodID(cls, "showGameMenu", "()V");
    if (m) env->CallVoidMethod(g_activity, m);
    if (env->ExceptionCheck()) env->ExceptionClear();
    env->DeleteLocalRef(cls);
}

extern "C" JNIEXPORT jlong JNICALL
Java_com_gravityport_app_MainActivity_nativeGetPresentCount(JNIEnv *env, jobject thiz) {
    (void)env; (void)thiz;
    return static_cast<jlong>(g_present_count.load(std::memory_order_relaxed));
}

extern "C" uint64_t gxm_gpu_timing_begin();
extern "C" void gxm_gpu_timing_end(uint64_t generation);
extern "C" bool gxm_gpu_timing_take_ns(uint64_t generation, int64_t *span_ns, int64_t *covered_ns);
extern "C" int gxm_gpu_timing_status();
extern "C" const char *gxm_gpu_driver_name();
extern "C" bool gxm_bloom_optimization();
extern "C" void gxm_set_bloom_optimization(bool enabled);

extern "C" JNIEXPORT jboolean JNICALL
Java_com_gravityport_app_MainActivity_nativeBloomOptimization(JNIEnv *, jobject) {
    return gxm_bloom_optimization() ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT void JNICALL
Java_com_gravityport_app_MainActivity_nativeSetBloomOptimization(JNIEnv *, jobject, jboolean enabled) {
    gxm_set_bloom_optimization(enabled == JNI_TRUE);
}

static jlong begin_performance_capture(bool timestamps) {
    std::lock_guard<std::mutex> transition(g_capture_transition_lock);
    uint64_t previous_gpu;
    {
        std::lock_guard<std::mutex> lock(g_pacing_lock);
        g_pacing_generation.store(0, std::memory_order_relaxed);
        previous_gpu = g_pacing_gpu_generation;
    }
    uint64_t gpu = 0;
    if (timestamps) gpu = gxm_gpu_timing_begin();
    else if (previous_gpu) gxm_gpu_timing_end(previous_gpu);
    {
        std::lock_guard<std::mutex> lock(g_pacing_lock);
        g_pacing_gpu_generation = gpu;
        g_pacing.reset();
        g_pacing_generation.store(++g_pacing_next_generation, std::memory_order_relaxed);
        return static_cast<jlong>(g_pacing_next_generation);
    }
}

static void end_performance_capture(uint64_t generation) {
    std::lock_guard<std::mutex> transition(g_capture_transition_lock);
    uint64_t gpu;
    {
        std::lock_guard<std::mutex> lock(g_pacing_lock);
        if (!generation || g_pacing_generation.load(std::memory_order_relaxed) != generation) return;
        g_pacing_generation.store(0, std::memory_order_relaxed);
        g_pacing.reset();
        gpu = g_pacing_gpu_generation;
        g_pacing_gpu_generation = 0;
    }
    if (gpu) gxm_gpu_timing_end(gpu);
}

static jint take_performance_capture(JNIEnv *env, uint64_t generation, jlongArray gpu,
                                     jlongArray intervals, bool reject_partial) {
    const auto capacity = static_cast<unsigned>(env->GetArrayLength(intervals));
    jlong copy[GrPacingWindow::CAPACITY];
    int count = reject_partial ? -1 : 0;
    uint64_t gpu_generation = 0;
    {
        std::lock_guard<std::mutex> lock(g_pacing_lock);
        if (generation && g_pacing_generation.load(std::memory_order_relaxed) == generation) {
            count = g_pacing.drain(copy, capacity, reject_partial);
            gpu_generation = g_pacing_gpu_generation;
        }
    }
    // Keep JNI array copies and GPU timing's mutex off the present-side lock.
    int64_t span = -1, covered = -1;
    int status = 0;
    if (gpu_generation) {
        gxm_gpu_timing_take_ns(gpu_generation, &span, &covered);
        status = gxm_gpu_timing_status();
    }
    jlong sample[] = {status, span, covered};
    env->SetLongArrayRegion(gpu, 0, 3, sample);
    if (count > 0) env->SetLongArrayRegion(intervals, 0, count, copy);
    return count;
}

extern "C" JNIEXPORT jlong JNICALL
Java_com_gravityport_app_MainActivity_nativeBeginGpuTiming(JNIEnv *, jobject) {
    return begin_performance_capture(true);
}

extern "C" JNIEXPORT void JNICALL
Java_com_gravityport_app_MainActivity_nativeEndGpuTiming(JNIEnv *, jobject, jlong generation) {
    end_performance_capture(generation);
}

extern "C" JNIEXPORT jint JNICALL
Java_com_gravityport_app_MainActivity_nativeTakeGraphicsSample(JNIEnv *env, jobject, jlong generation,
                                                               jlongArray gpu, jlongArray intervals) {
    return take_performance_capture(env, generation, gpu, intervals, false);
}

extern "C" JNIEXPORT jlong JNICALL
Java_com_gravityport_app_MainActivity_nativeBeginPerformanceCapture(JNIEnv *, jobject, jboolean timestamps) {
    return begin_performance_capture(timestamps);
}

extern "C" JNIEXPORT void JNICALL
Java_com_gravityport_app_MainActivity_nativeEndPerformanceCapture(JNIEnv *, jobject, jlong generation) {
    end_performance_capture(generation);
}

extern "C" JNIEXPORT jint JNICALL
Java_com_gravityport_app_MainActivity_nativeTakePerformanceCapture(JNIEnv *env, jobject, jlong generation,
                                                                   jlongArray gpu, jlongArray intervals) {
    return take_performance_capture(env, generation, gpu, intervals, true);
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_gravityport_app_MainActivity_nativeGraphicsDriver(JNIEnv *env, jobject) {
    const char *name = gxm_gpu_driver_name();
    return name && *name ? env->NewStringUTF(name) : nullptr;
}

namespace {

struct TaskCpu { int tid; char comm[20]; uint64_t ticks; };

/* parse /proc/self/task/<tid>/stat: "tid (comm) S ... utime stime ..." */
bool read_task_stat(int tid, TaskCpu *t) {
    char path[64]; snprintf(path, sizeof path, "/proc/self/task/%d/stat", tid);
    FILE *f = fopen(path, "r");
    if (!f) return false;
    char buf[512]; size_t n = fread(buf, 1, sizeof buf - 1, f); fclose(f);
    buf[n] = 0;
    char *lp = strchr(buf, '('), *rp = strrchr(buf, ')');
    if (!lp || !rp) return false;
    size_t cl = std::min<size_t>(static_cast<size_t>(rp - lp - 1), sizeof(t->comm) - 1);
    memcpy(t->comm, lp + 1, cl); t->comm[cl] = 0;
    unsigned long ut = 0, st = 0;
    // fields after ") ": state ppid pgrp session tty tpgid flags minflt cminflt majflt cmajflt utime stime
    if (sscanf(rp + 2, "%*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %lu %lu", &ut, &st) != 2) return false;
    t->tid = tid; t->ticks = ut + st;
    return true;
}

long read_long_file(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    long v = -1;
    if (fscanf(f, "%ld", &v) != 1) v = -1;
    fclose(f);
    return v;
}

void *perf_thread_main(void *) {
    int interval = std::max(2, env_int("GR_PERF", 10));
    long tck = sysconf(_SC_CLK_TCK); if (tck <= 0) tck = 100;
    std::vector<TaskCpu> prev;
    uint64_t last_count = g_present_count.load(), last_us = now_us();
    uint64_t sec_last = last_count;
    int min_fps = 9999, max_fps = 0;
    uint64_t next_sec = last_us + 1000000ULL, next_rep = last_us + interval * 1000000ULL;
    for (;;) {
        usleep(100000);
        uint64_t t = now_us();
        if (t >= next_sec) {   /* per-second fps for min/max */
            uint64_t c = g_present_count.load();
            int fps = static_cast<int>(c - sec_last); sec_last = c;
            min_fps = std::min(min_fps, fps); max_fps = std::max(max_fps, fps);
            next_sec += 1000000ULL;
        }
        if (t < next_rep) continue;
        next_rep = t + interval * 1000000ULL;
        uint64_t c = g_present_count.load();
        double secs = (t - last_us) / 1e6;
        gr_log(GR_LOG_INFO, "PERF fps: %.1f avg presented (per-second min %d max %d) over %.1fs", (c - last_count) / secs,
               min_fps == 9999 ? 0 : min_fps, max_fps, secs);
        last_count = c; last_us = t; min_fps = 9999; max_fps = 0;

        /* host threads (includes non-guest threads: renderer, audio, glue) */
        std::vector<TaskCpu> cur;
        if (DIR *d = opendir("/proc/self/task")) {
            while (dirent *e = readdir(d)) {
                int tid = atoi(e->d_name);
                TaskCpu tc{};
                if (tid > 0 && read_task_stat(tid, &tc)) cur.push_back(tc);
            }
            closedir(d);
        }
        struct Row { double pct; TaskCpu t; };
        std::vector<Row> rows;
        double total = 0;
        for (auto &tc : cur) {
            uint64_t p = 0;
            for (auto &pt : prev) if (pt.tid == tc.tid) { p = pt.ticks; break; }
            if (p == 0 && tc.ticks > 0) { bool known = false; for (auto &pt : prev) if (pt.tid == tc.tid) known = true; if (!known) p = 0; }
            double pct = (tc.ticks - p) * 100.0 / (tck * secs);
            total += pct;
            rows.push_back({pct, tc});
        }
        prev = cur;
        std::sort(rows.begin(), rows.end(), [](const Row &a, const Row &b) { return a.pct > b.pct; });
        char line[1100]; int o = snprintf(line, sizeof line, "PERF host CPU total %.0f%% (100%% = one core), %zu threads; top:", total, cur.size());
        for (size_t i = 0; i < rows.size() && i < 16 && rows[i].pct >= 0.5; i++)
            o += snprintf(line + o, sizeof line - o, " %s[%d]=%.0f%%", rows[i].t.comm, rows[i].t.tid, rows[i].pct);
        gr_log(GR_LOG_INFO, "%s", line);

        /* cpu frequencies / temperatures when the platform lets an app read them */
        char fl[400]; int fo = 0;
        for (int i = 0; i < 16; i++) {
            char pth[96]; snprintf(pth, sizeof pth, "/sys/devices/system/cpu/cpu%d/cpufreq/scaling_cur_freq", i);
            long f = read_long_file(pth);
            if (f < 0) { if (i == 0) break; else continue; }
            fo += snprintf(fl + fo, sizeof fl - fo, " cpu%d=%ldMHz", i, f / 1000);
        }
        if (fo) gr_log(GR_LOG_INFO, "PERF cpu freq:%s", fl);
        long bt = read_long_file("/sys/class/power_supply/battery/temp");
        long gb = gr_gpu_busy_pct();
        long gc = gr_gpu_clock_mhz();
        if (gb >= 0 || gc >= 0) gr_log(GR_LOG_INFO, "PERF gpu busy %ld%%, gpu clock %ld MHz, battery temp %.1fC, ADPF reports %d", gb, gc, bt / 10.0, gr_hint_reports());
        else if (bt >= 0) gr_log(GR_LOG_INFO, "PERF battery temp %.1fC (gpu counters unreadable), ADPF reports %d", bt / 10.0, gr_hint_reports());
        gr_log_flush();
    }
    return nullptr;
}

} // namespace

void gr_platform_start_perf_thread(void) {
    gr_hint_start();
    if (env_int("GR_PERF", 10) <= 0) return;
    pthread_t th;
    if (pthread_create(&th, nullptr, perf_thread_main, nullptr) == 0) pthread_detach(th);
}
