/* platform_sdl.c — desktop implementation of runtime/platform.h on SDL2.
 * Keyboard: arrows = D-pad, WASD = left stick, TFGH = right stick, K cross, L circle, J square,
 * I triangle, Q L, E R1 (dodge), Enter start, Backspace select. Mouse: left button = front touch,
 * right button held + move = gyro. Gamepads: SDL GameController mapping (+ gyro/accel sensors); pad R1 = dodge,
 * a swipe in the left-stick direction (see dodge_sample). */
#define SDL_MAIN_HANDLED
#include <SDL.h>
#include <SDL_vulkan.h>
#ifdef __APPLE__
#include <SDL_metal.h>
#include <vulkan/vulkan_core.h>
#include <vulkan/vulkan_metal.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "../runtime/platform.h"
#include "desktop.h"

static SDL_Window *g_win;
static int g_has_vulkan;
static volatile int g_quit;
static SDL_mutex *g_in_lock;
static PlatInput g_in;
static SDL_GameController *g_pad;
static char g_app_root[1024], g_data_root[1024], g_meta_dir[1024];
static int g_mouse_gyro_dx, g_mouse_gyro_dy;

#ifdef __APPLE__
static SDL_MetalView g_metal_view;
static const char *const g_vk_exts[] = { VK_KHR_SURFACE_EXTENSION_NAME, VK_EXT_METAL_SURFACE_EXTENSION_NAME };
static CAMetalLayer *g_metal_layer;
static int g_drawable_width, g_drawable_height;

static void cache_drawable_size(void) {
    int w, h;
    SDL_Metal_GetDrawableSize(g_win, &w, &h);
    SDL_LockMutex(g_in_lock);
    g_drawable_width = w;
    g_drawable_height = h;
    SDL_UnlockMutex(g_in_lock);
}
#else
static const char *g_vk_exts[16];
static unsigned g_vk_count;
#endif

const char *plat_app_root(void) { return g_app_root; }
const char *plat_data_root(void) { return g_data_root; }
const char *plat_meta_dir(void) { return g_meta_dir; }

void plat_log(int level, const char *line) {
    if (level >= 1 || getenv("GR_VERBOSE")) { fputs(line, stderr); fputc('\n', stderr); }
}
void plat_fatal(const char *msg) {
    fprintf(stderr, "FATAL: %s\n", msg);
#ifndef __APPLE__
    if (!getenv("GR_NO_MSGBOX")) SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Gravity Rush runtime", msg, g_win);
#endif
}

int desktop_init(const DesktopConfig *cfg) {
    snprintf(g_app_root, sizeof g_app_root, "%s", cfg->app_root);
    snprintf(g_data_root, sizeof g_data_root, "%s", cfg->data_root);
    snprintf(g_meta_dir, sizeof g_meta_dir, "%s", cfg->meta_dir);
    SDL_SetMainReady();
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_GAMECONTROLLER | SDL_INIT_SENSOR) != 0) {
        fprintf(stderr, "SDL_Init failed: %s\n", SDL_GetError());
#ifdef __APPLE__
        SDL_Quit();
#endif
        return -1;
    }
    g_in_lock = SDL_CreateMutex();
#ifdef __APPLE__
    if (!g_in_lock) {
        fprintf(stderr, "SDL_CreateMutex failed: %s\n", SDL_GetError());
        goto fail;
    }
#endif
    int w = 960 * cfg->scale, h = 544 * cfg->scale;
    { const char *gw = getenv("GR_WINDOW"); int ww, hh; if (gw && sscanf(gw, "%dx%d", &ww, &hh) == 2 && ww > 64 && hh > 64) { w = ww; h = hh; } }   /* e.g. GR_WINDOW=2340x1080 to test widescreen */
#ifdef __APPLE__
    /* SDL checks the backend's Metal callback when creating a Metal window. */
    g_win = SDL_CreateWindow("Gravity Rush (native)", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, w, h,
                             SDL_WINDOW_METAL | SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI);
    if (!g_win) {
        fprintf(stderr, "Metal window failed (requires SDL2 with Metal support): %s\n", SDL_GetError());
        goto fail;
    }
    if (SDL_Vulkan_LoadLibrary(NULL) != 0) {
        fprintf(stderr, "SDL_Vulkan_LoadLibrary failed: %s\n", SDL_GetError());
        goto fail;
    }
    g_has_vulkan = 1;
    g_metal_view = SDL_Metal_CreateView(g_win);
    if (!g_metal_view || !(g_metal_layer = SDL_Metal_GetLayer(g_metal_view))) {
        fprintf(stderr, "Cannot obtain the SDL Metal view/layer: %s\n", SDL_GetError());
        goto fail;
    }
    cache_drawable_size();
#else
    g_win = SDL_CreateWindow("Gravity Rush (native)", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, w, h,
                             SDL_WINDOW_VULKAN | SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI);
    if (g_win) g_has_vulkan = 1;
    else {
        fprintf(stderr, "Vulkan window failed (%s); continuing without Vulkan\n", SDL_GetError());
        g_win = SDL_CreateWindow("Gravity Rush (native, no Vulkan)", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, w, h, SDL_WINDOW_RESIZABLE);
        if (!g_win) { fprintf(stderr, "SDL_CreateWindow failed: %s\n", SDL_GetError()); return -1; }
    }
    if (g_has_vulkan) {
        g_vk_count = 16;
        if (!SDL_Vulkan_GetInstanceExtensions(g_win, &g_vk_count, g_vk_exts)) g_vk_count = 0;
    }
#endif
    memset(&g_in, 0, sizeof g_in);
    g_in.lx = g_in.ly = g_in.rx = g_in.ry = 128;
    g_in.accel[1] = -1.0f;   /* device lying flat facing the user: gravity on -y */
    return 0;
#ifdef __APPLE__
fail:
    desktop_shutdown();
    return -1;
#endif
}

void desktop_shutdown(void) {
    if (g_pad) SDL_GameControllerClose(g_pad);
#ifdef __APPLE__
    if (g_metal_view) SDL_Metal_DestroyView(g_metal_view);
#endif
    if (g_win) SDL_DestroyWindow(g_win);
#ifdef __APPLE__
    if (g_has_vulkan) SDL_Vulkan_UnloadLibrary();
    if (g_in_lock) SDL_DestroyMutex(g_in_lock);
#endif
    SDL_Quit();
}

/* ---- Vulkan ---- */
const char *const *plat_vk_instance_extensions(uint32_t *count) {
#ifdef __APPLE__
    *count = SDL_arraysize(g_vk_exts);   /* required by our vkCreateMetalSurfaceEXT path */
#else
    *count = g_vk_count;
#endif
    return g_vk_exts;
}
int plat_vk_create_surface(void *instance, uint64_t *out_surface) {
    if (!g_has_vulkan) return -1;
    VkSurfaceKHR s;
#ifdef __APPLE__
    /* Only create the Vulkan surface here; Cocoa view creation stays on the main thread. */
    VkInstance inst = (VkInstance)instance;
    PFN_vkGetInstanceProcAddr get_proc = (PFN_vkGetInstanceProcAddr)SDL_Vulkan_GetVkGetInstanceProcAddr();
    PFN_vkCreateMetalSurfaceEXT create_surface = get_proc ?
        (PFN_vkCreateMetalSurfaceEXT)get_proc(inst, "vkCreateMetalSurfaceEXT") : NULL;
    if (!create_surface) {
        fprintf(stderr, "Vulkan loader did not expose vkCreateMetalSurfaceEXT\n");
        return -1;
    }
    VkMetalSurfaceCreateInfoEXT ci = {
        .sType = VK_STRUCTURE_TYPE_METAL_SURFACE_CREATE_INFO_EXT,
        .pLayer = g_metal_layer,
    };
    VkResult result = create_surface(inst, &ci, NULL, &s);
    if (result != VK_SUCCESS) {
        fprintf(stderr, "vkCreateMetalSurfaceEXT failed: %d\n", result);
        return -1;
    }
#else
    if (!SDL_Vulkan_CreateSurface(g_win, (VkInstance)instance, &s)) { fprintf(stderr, "SDL_Vulkan_CreateSurface: %s\n", SDL_GetError()); return -1; }
#endif
    *out_surface = (uint64_t)s;
    return 0;
}
void *plat_vk_get_instance_proc_addr(void) { return g_has_vulkan ? SDL_Vulkan_GetVkGetInstanceProcAddr() : NULL; }
#ifdef __APPLE__
void plat_get_drawable_size(int *w, int *h) {
    SDL_LockMutex(g_in_lock);
    *w = g_drawable_width;
    *h = g_drawable_height;
    SDL_UnlockMutex(g_in_lock);
}
#else
void plat_get_drawable_size(int *w, int *h) { if (g_has_vulkan) SDL_Vulkan_GetDrawableSize(g_win, w, h); else SDL_GetWindowSize(g_win, w, h); }
#endif
int plat_surface_generation(void) { return 0; }

/* ---- input ---- */
static uint8_t axis8(int v) { int r = 128 + v / 256; return (uint8_t)(r < 0 ? 0 : r > 255 ? 255 : r); }

/* GR_AUTOPRESS="40:start,45:cross,50-200/3:cross" : press a button for 150ms at t seconds after start;
 * "a-b/p:btn" repeats every p seconds between a and b. Buttons: start select cross circle square triangle
 * up down left right l r. */
typedef struct { double t0, t1, per; uint32_t btn; } AutoPress;
static AutoPress g_ap[64]; static int g_nap = -1; static Uint64 g_t_start;
static uint32_t btn_by_name(const char *n) {
    static const struct { const char *n; uint32_t b; } m[] = { {"start",PLAT_BTN_START},{"select",PLAT_BTN_SELECT},{"cross",PLAT_BTN_CROSS},
        {"circle",PLAT_BTN_CIRCLE},{"square",PLAT_BTN_SQUARE},{"triangle",PLAT_BTN_TRIANGLE},{"up",PLAT_BTN_UP},{"down",PLAT_BTN_DOWN},
        {"left",PLAT_BTN_LEFT},{"right",PLAT_BTN_RIGHT},{"l",PLAT_BTN_L1},{"r",PLAT_BTN_R1} };
    for (unsigned i = 0; i < sizeof m / sizeof m[0]; i++) if (!strncmp(n, m[i].n, strlen(m[i].n))) return m[i].b;
    return 0;
}
/* GR_AUTOTOUCH="95-300/2:0.5,0.45;0.3,0.6" : front touch for 150ms (cycling through the listed points) */
static struct { double t0, t1, per; float x[8], y[8]; int n; } g_at; static int g_at_init;
static int autotouch(float *x, float *y) {
    if (!g_at_init) {
        g_at_init = 1;
        const char *e = getenv("GR_AUTOTOUCH");
        if (e) {
            g_at.t0 = atof(e); g_at.t1 = g_at.t0;
            const char *dash = strchr(e, '-'), *colon = strchr(e, ':'), *slash = strchr(e, '/');
            if (colon && dash && dash < colon) { g_at.t1 = atof(dash + 1); if (slash && slash < colon) g_at.per = atof(slash + 1); }
            for (const char *p = colon ? colon + 1 : NULL; p && *p && g_at.n < 8;) {
                g_at.x[g_at.n] = (float)atof(p); const char *cm = strchr(p, ','); if (!cm) break;
                g_at.y[g_at.n] = (float)atof(cm + 1); g_at.n++;
                const char *sc = strchr(cm, ';'); if (!sc) break; p = sc + 1;
            }
        }
    }
    if (!g_at.n || g_nap < 0) return 0;
    double t = (double)(SDL_GetPerformanceCounter() - g_t_start) / (double)SDL_GetPerformanceFrequency();
    if (t < g_at.t0 || t > g_at.t1 + 0.15) return 0;
    double ph = g_at.per > 0 ? fmod(t - g_at.t0, g_at.per) : t - g_at.t0;
    if (ph >= 0.15) return 0;
    int k = g_at.per > 0 ? (int)((t - g_at.t0) / g_at.per) % g_at.n : 0;
    *x = g_at.x[k]; *y = g_at.y[k];
    return 1;
}
static uint32_t autopress_buttons(void) {
    if (g_nap < 0) {
        g_nap = 0; g_t_start = SDL_GetPerformanceCounter();
        const char *e = getenv("GR_AUTOPRESS");
        for (const char *p = e; p && *p && g_nap < 64;) {
            AutoPress a = { 0, 0, 0, 0 };
            a.t0 = atof(p); a.t1 = a.t0;
            const char *dash = strchr(p, '-'), *colon = strchr(p, ':'), *slash = strchr(p, '/');
            if (!colon) break;
            if (dash && dash < colon) { a.t1 = atof(dash + 1); if (slash && slash < colon) a.per = atof(slash + 1); }
            a.btn = btn_by_name(colon + 1);
            g_ap[g_nap++] = a;
            const char *comma = strchr(colon, ','); if (!comma) break; p = comma + 1;
        }
    }
    double t = (double)(SDL_GetPerformanceCounter() - g_t_start) / (double)SDL_GetPerformanceFrequency();
    uint32_t b = 0;
    for (int i = 0; i < g_nap; i++) {
        AutoPress *a = &g_ap[i];
        if (t < a->t0 || t > a->t1 + 0.15) continue;
        double ph = a->per > 0 ? fmod(t - a->t0, a->per) : t - a->t0;
        if (ph < 0.15) b |= a->btn;
    }
    return b;
}

/* R1 = dodge: a 160 ms front-panel swipe from the screen centre in the left-stick direction, read at the press
 * (forward when the stick rests). Same gesture as the Android R2 dodge in platform_android.cpp. */
#define DODGE_SECONDS 0.16
static int g_dodge_active, g_prev_r1;
static uint64_t g_dodge_start;
static float g_dodge_dir[2] = { 0.0f, -1.0f };
static void dodge_sample(uint32_t buttons, int lx, int ly) {
    uint64_t now = SDL_GetPerformanceCounter();
    int r1 = (buttons & PLAT_BTN_R1) != 0;
    if (r1 && !g_prev_r1) {
        float dx = lx / 32767.0f, dy = ly / 32767.0f;     /* SDL stick y grows downward, like the screen */
        float m = sqrtf(dx * dx + dy * dy);
        if (m > 0.35f) { g_dodge_dir[0] = dx / m; g_dodge_dir[1] = dy / m; }
        else { g_dodge_dir[0] = 0.0f; g_dodge_dir[1] = -1.0f; }
        g_dodge_active = 1; g_dodge_start = now;
    }
    g_prev_r1 = r1;
    if (!g_dodge_active) return;
    double u = (double)(now - g_dodge_start) / (double)SDL_GetPerformanceFrequency() / DODGE_SECONDS;
    if (u >= 1.0) { g_dodge_active = 0; return; }
    if (g_in.front_count >= 8) return;
    float ex = g_dodge_dir[0] * 0.24f, ey = g_dodge_dir[1] * 0.36f;
    g_in.front[g_in.front_count].id = 9003;
    g_in.front[g_in.front_count].x = fminf(0.98f, fmaxf(0.02f, (float)(0.5 + ex * (u - 0.5))));
    g_in.front[g_in.front_count].y = fminf(0.98f, fmaxf(0.02f, (float)(0.5 + ey * (u - 0.5))));
    g_in.front_count++;
}

static void sample_input(void) {
    const Uint8 *k = SDL_GetKeyboardState(NULL);
    uint32_t b = 0;
    if (k[SDL_SCANCODE_UP]) b |= PLAT_BTN_UP;
    if (k[SDL_SCANCODE_DOWN]) b |= PLAT_BTN_DOWN;
    if (k[SDL_SCANCODE_LEFT]) b |= PLAT_BTN_LEFT;
    if (k[SDL_SCANCODE_RIGHT]) b |= PLAT_BTN_RIGHT;
    if (k[SDL_SCANCODE_K]) b |= PLAT_BTN_CROSS;
    if (k[SDL_SCANCODE_L]) b |= PLAT_BTN_CIRCLE;
    if (k[SDL_SCANCODE_J]) b |= PLAT_BTN_SQUARE;
    if (k[SDL_SCANCODE_I]) b |= PLAT_BTN_TRIANGLE;
    if (k[SDL_SCANCODE_Q]) b |= PLAT_BTN_L1;
    if (k[SDL_SCANCODE_E]) b |= PLAT_BTN_R1;
    if (k[SDL_SCANCODE_RETURN]) b |= PLAT_BTN_START;
    if (k[SDL_SCANCODE_BACKSPACE]) b |= PLAT_BTN_SELECT;
    b |= autopress_buttons();
    int lx = 0, ly = 0, rx = 0, ry = 0;
    if (k[SDL_SCANCODE_A]) lx -= 32767; if (k[SDL_SCANCODE_D]) lx += 32767;
    if (k[SDL_SCANCODE_W]) ly -= 32767; if (k[SDL_SCANCODE_S]) ly += 32767;
    if (k[SDL_SCANCODE_F]) rx -= 32767; if (k[SDL_SCANCODE_H]) rx += 32767;
    if (k[SDL_SCANCODE_T]) ry -= 32767; if (k[SDL_SCANCODE_G]) ry += 32767;
    float gyro[3] = { 0, 0, 0 }, accel[3] = { 0, -1.0f, 0 };
    int has_motion = 0;
    if (g_pad) {
        SDL_GameController *p = g_pad;
        static const struct { SDL_GameControllerButton sb; uint32_t vb; } map[] = {
            { SDL_CONTROLLER_BUTTON_A, PLAT_BTN_CROSS }, { SDL_CONTROLLER_BUTTON_B, PLAT_BTN_CIRCLE },
            { SDL_CONTROLLER_BUTTON_X, PLAT_BTN_SQUARE }, { SDL_CONTROLLER_BUTTON_Y, PLAT_BTN_TRIANGLE },
            { SDL_CONTROLLER_BUTTON_LEFTSHOULDER, PLAT_BTN_L1 }, { SDL_CONTROLLER_BUTTON_RIGHTSHOULDER, PLAT_BTN_R1 },
            { SDL_CONTROLLER_BUTTON_START, PLAT_BTN_START }, { SDL_CONTROLLER_BUTTON_BACK, PLAT_BTN_SELECT },
            { SDL_CONTROLLER_BUTTON_DPAD_UP, PLAT_BTN_UP }, { SDL_CONTROLLER_BUTTON_DPAD_DOWN, PLAT_BTN_DOWN },
            { SDL_CONTROLLER_BUTTON_DPAD_LEFT, PLAT_BTN_LEFT }, { SDL_CONTROLLER_BUTTON_DPAD_RIGHT, PLAT_BTN_RIGHT },
            { SDL_CONTROLLER_BUTTON_LEFTSTICK, PLAT_BTN_L3 }, { SDL_CONTROLLER_BUTTON_RIGHTSTICK, PLAT_BTN_R3 },
            { SDL_CONTROLLER_BUTTON_GUIDE, PLAT_BTN_PS },
        };
        for (unsigned i = 0; i < sizeof map / sizeof map[0]; i++) if (SDL_GameControllerGetButton(p, map[i].sb)) b |= map[i].vb;
        if (SDL_GameControllerGetAxis(p, SDL_CONTROLLER_AXIS_TRIGGERLEFT) > 16000) b |= PLAT_BTN_L2;
        if (SDL_GameControllerGetAxis(p, SDL_CONTROLLER_AXIS_TRIGGERRIGHT) > 16000) b |= PLAT_BTN_R2;
        int ax = SDL_GameControllerGetAxis(p, SDL_CONTROLLER_AXIS_LEFTX), ay = SDL_GameControllerGetAxis(p, SDL_CONTROLLER_AXIS_LEFTY);
        int bx = SDL_GameControllerGetAxis(p, SDL_CONTROLLER_AXIS_RIGHTX), by = SDL_GameControllerGetAxis(p, SDL_CONTROLLER_AXIS_RIGHTY);
        if (abs(ax) > 4000 || abs(ay) > 4000) { lx = ax; ly = ay; }
        if (abs(bx) > 4000 || abs(by) > 4000) { rx = bx; ry = by; }
        float data[3];
        if (SDL_GameControllerHasSensor(p, SDL_SENSOR_GYRO) && SDL_GameControllerGetSensorData(p, SDL_SENSOR_GYRO, data, 3) == 0) {
            /* SDL: x pitch, y yaw, z roll (rad/s) in controller space -> Vita device axes */
            gyro[0] = data[0]; gyro[1] = data[1]; gyro[2] = data[2]; has_motion = 1;
        }
        if (SDL_GameControllerHasSensor(p, SDL_SENSOR_ACCEL) && SDL_GameControllerGetSensorData(p, SDL_SENSOR_ACCEL, data, 3) == 0) {
            accel[0] = data[0] / 9.80665f; accel[1] = data[1] / 9.80665f; accel[2] = data[2] / 9.80665f;
        }
    }
    int mx, my;
    Uint32 mb = SDL_GetMouseState(&mx, &my);
    if (mb & SDL_BUTTON(SDL_BUTTON_RIGHT)) {
        gyro[0] += -(float)g_mouse_gyro_dy * 0.02f;   /* pitch */
        gyro[1] += -(float)g_mouse_gyro_dx * 0.02f;   /* yaw */
        has_motion = 1;
    }
    g_mouse_gyro_dx = g_mouse_gyro_dy = 0;
    int ww, wh; SDL_GetWindowSize(g_win, &ww, &wh);
    SDL_LockMutex(g_in_lock);
    g_in.timestamp_us = (uint64_t)SDL_GetPerformanceCounter() * 1000000ull / SDL_GetPerformanceFrequency();
    g_in.buttons = b;
    g_in.lx = axis8(lx); g_in.ly = axis8(ly); g_in.rx = axis8(rx); g_in.ry = axis8(ry);
    g_in.front_count = 0; g_in.back_count = 0;
    if ((mb & SDL_BUTTON(SDL_BUTTON_LEFT)) && ww > 0 && wh > 0) {
        g_in.front_count = 1; g_in.front[0].id = 0;
        g_in.front[0].x = (float)mx / (float)ww; g_in.front[0].y = (float)my / (float)wh;
    }
    { float ax, ay; if (autotouch(&ax, &ay)) { g_in.front_count = 1; g_in.front[0].id = 0; g_in.front[0].x = ax; g_in.front[0].y = ay; } }
    dodge_sample(b, lx, ly);
    /* Gravity Slide (L2+R2): two bottom-corner fingers (as the Android layer does) + slide_active so runtime/input injects the tilt roll from left stick X */
    g_in.slide_active = 0; g_in.slide_stick = 0.0f;
    if ((b & PLAT_BTN_L2) && (b & PLAT_BTN_R2) && g_in.front_count + 2 <= 8) {
        g_in.slide_active = 1; g_in.slide_stick = (float)(g_in.lx - 128) / 127.0f;
        if (g_in.slide_stick < -1.0f) g_in.slide_stick = -1.0f;
        g_in.front[g_in.front_count].id = 9001; g_in.front[g_in.front_count].x = 0.22f; g_in.front[g_in.front_count++].y = 0.90f;
        g_in.front[g_in.front_count].id = 9002; g_in.front[g_in.front_count].x = 0.78f; g_in.front[g_in.front_count++].y = 0.90f;
    }
    memcpy(g_in.gyro, gyro, sizeof gyro); memcpy(g_in.accel, accel, sizeof accel);
    g_in.has_motion = has_motion;
    SDL_UnlockMutex(g_in_lock);
}

void plat_get_input(PlatInput *out) {
    SDL_LockMutex(g_in_lock);
    *out = g_in;
    SDL_UnlockMutex(g_in_lock);
}

int plat_savedata_has_picker(void) { return 0; }

int plat_savedata_begin(uint64_t request, int32_t mode, const PlatSaveSlot *slots,
                        uint32_t count, int32_t focus_id) {
    (void)request; (void)mode; (void)slots; (void)count; (void)focus_id;
    return PLAT_SAVE_AUTO;
}

int plat_savedata_poll(uint64_t request, int *overwrite_confirmed) {
    (void)request; (void)overwrite_confirmed;
    return PLAT_SAVE_CANCEL;
}

void plat_savedata_close(uint64_t request) { (void)request; }

void plat_pump_events(void) {
    SDL_Event e;
    while (SDL_PollEvent(&e)) {
        switch (e.type) {
        case SDL_QUIT: g_quit = 1; break;
        case SDL_KEYDOWN: if (e.key.keysym.sym == SDLK_ESCAPE && (e.key.keysym.mod & KMOD_SHIFT)) g_quit = 1; break;
        case SDL_CONTROLLERDEVICEADDED:
            if (!g_pad) {
                g_pad = SDL_GameControllerOpen(e.cdevice.which);
                if (g_pad) {
                    SDL_GameControllerSetSensorEnabled(g_pad, SDL_SENSOR_GYRO, SDL_TRUE);
                    SDL_GameControllerSetSensorEnabled(g_pad, SDL_SENSOR_ACCEL, SDL_TRUE);
                    fprintf(stderr, "gamepad: %s\n", SDL_GameControllerName(g_pad));
                }
            }
            break;
        case SDL_CONTROLLERDEVICEREMOVED:
            if (g_pad && e.cdevice.which == SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(g_pad))) { SDL_GameControllerClose(g_pad); g_pad = NULL; }
            break;
        case SDL_MOUSEMOTION: g_mouse_gyro_dx += e.motion.xrel; g_mouse_gyro_dy += e.motion.yrel; break;
        default: break;
        }
    }
#ifdef __APPLE__
    cache_drawable_size();
#endif
    sample_input();
}

int plat_should_quit(void) { return g_quit; }
void plat_request_quit(void) { g_quit = 1; }

/* ---- audio ---- */
static SDL_AudioDeviceID g_audio;
static PlatAudioCb g_audio_cb; static void *g_audio_user; static int g_audio_ch;
static void SDLCALL audio_cb(void *u, Uint8 *stream, int len) {
    (void)u;
    int frames = len / (int)(sizeof(int16_t) * (size_t)g_audio_ch);
    if (g_audio_cb) g_audio_cb(g_audio_user, (int16_t *)stream, frames); else memset(stream, 0, (size_t)len);
}
int plat_audio_open(int rate, int channels, PlatAudioStartCb on_start, PlatAudioCb cb, void *user) {
    SDL_AudioSpec want, have;
    SDL_zero(want);
    want.freq = rate; want.format = AUDIO_S16SYS; want.channels = (Uint8)channels; want.samples = 512; want.callback = audio_cb;
    g_audio_cb = cb; g_audio_user = user; g_audio_ch = channels;
    g_audio = SDL_OpenAudioDevice(NULL, 0, &want, &have, 0);
    if (!g_audio) { fprintf(stderr, "SDL audio: %s\n", SDL_GetError()); return -1; }
    on_start(user);
    SDL_PauseAudioDevice(g_audio, 0);
    return 0;
}
void plat_audio_close(void) { if (g_audio) SDL_CloseAudioDevice(g_audio); g_audio = 0; }
