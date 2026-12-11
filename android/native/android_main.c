/*
 * android_main.c - SDL3 entry on Android for RE Engine (2019) (RE Engine, DX11).
 * SDLActivity calls SDL_main on its SDLThread with <game dir> <user dir>.
 */
#define _GNU_SOURCE
#include "w64.h"
#include <SDL3/SDL.h>
#include <android/log.h>
#include <android/native_window.h>
#include <dirent.h>
#include <dlfcn.h>
#include <jni.h>
#include <malloc.h>
#include <pthread.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/system_properties.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

void *hp_wsi_set_window(ANativeWindow *window);
int hp_wsi_has_window(void);
void hp_wsi_set_screen(uint32_t w, uint32_t h);
void hp_wsi_set_hz(uint32_t hz);
void hp_wsi_pause(int paused, int wait_ms);
void hp_dxvk_save_pipeline_cache(void) __attribute__((weak));
void re2LoadCustomVulkanDriver(const char *tempDir);
void *re2GetVulkanInstanceProcAddr(void);
const char *re2GetVulkanDriverSummary(void);
const char *re2GetDetectedGpu(void);
int re2GetVulkanTextureBC(void);
const char *re2GetVulkanTextureCaps(void);
int hp_dxvk_load_backend(const char *ver, const char *userdir, void *vk_gipa);
int hp_dxvk_backend_ver(void);
const char *hp_dxvk_backend_name(void);
void w64_user32_set_screen(int w, int h);
void w64_user32_set_hz(int hz);
volatile int g_w64_paused = 0;
void w64_user32_post_input(uint32_t msg, uint64_t wp, uint64_t lp);
void w64_user32_key_state(int vk, int down);
void w64_user32_mouse_pos(int x, int y);
void w64_user32_mouse_delta(int dx, int dy);
void w64_user32_mouse_btn(int btn, int down);
void w64_user32_mouse_wheel(int wheel);
int w64_user32_cursor_shown(void);
void w64_user32_raw_mouse(int dx, int dy, uint16_t buttons, int16_t wheel);
void w64_user32_key(int vk, int down);
void w64_user32_click(int x, int y);
void w64_user32_hold_frames(int n);
unsigned long hp_present_count(void);
void w64_xinput_set(int idx, int connected, uint16_t buttons, uint8_t lt, uint8_t rt,
                    int16_t lx, int16_t ly, int16_t rx, int16_t ry);

extern __thread uint8_t *w64_teb;
CPU *w64_cpu(void);
const char *w64_current_hostfn(void);
int w64_user32_mode(int i, int *w, int *h);

static void on_fault(int sig, siginfo_t *si, void *uc)
{
    void *hpc = NULL;
    unsigned long long lr = 0, sp = 0;
#if defined(__aarch64__)
    if (uc) {
        const mcontext_t *mc = &((ucontext_t *)uc)->uc_mcontext;
        hpc = (void *)(uintptr_t)mc->pc;
        lr = (unsigned long long)mc->regs[30];
        sp = (unsigned long long)mc->sp;
    }
#elif defined(__x86_64__)
    if (uc) hpc = (void *)((ucontext_t *)uc)->uc_mcontext.gregs[REG_RIP];
#endif
    Dl_info dli;
    memset(&dli, 0, sizeof dli);
    const char *hsym = (hpc && dladdr(hpc, &dli) && dli.dli_sname) ? dli.dli_sname : "?";
    const char *hobj = (hpc && dli.dli_fname) ? dli.dli_fname : "?";
    uint64_t gva = 0;
    size_t goff = 0;
#ifdef W64_LAZY_JIT
    extern uint64_t w64_jit_lookup_host_pc(size_t host_pc, size_t *off_out);
    if (hpc) gva = w64_jit_lookup_host_pc((size_t)(uintptr_t)hpc, &goff);
#endif
    w64_log("[CRASH] signal %d addr=%p host_pc=%p (%s in %s) lr=%#llx sp=%#llx guest_fn=%#llx+%#zx last_hostfn=%s",
            sig, si ? si->si_addr : NULL, hpc, hsym, hobj, lr, sp,
            (unsigned long long)gva, goff, w64_current_hostfn());
#ifdef W64_LAZY_JIT
    { void w64_jit_sync_fault(CPU *c); if (w64_teb) w64_jit_sync_fault(w64_cpu()); }
#endif
    if (w64_teb) w64_backtrace(w64_cpu());
    fflush(stderr);
    _exit(128 + sig);
}

void w64_shutdown(int code)
{
    w64_log("[android] exit %d", code);
    _exit(code);
}

static void env_from_property(void)
{
    char v[PROP_VALUE_MAX] = "";
    __system_property_get("debug.re7recomp.env", v);
    if (!v[0]) return;
    char *save = NULL;
    for (char *t = strtok_r(v, ";", &save); t; t = strtok_r(NULL, ";", &save)) {
        char *eq = strchr(t, '=');
        if (!eq) continue;
        *eq = 0;
        setenv(t, eq + 1, 1);
        __android_log_print(ANDROID_LOG_INFO, "RE2Recomp", "env %s=%s", t, eq + 1);
    }
}

static int g_rc = -1;
static void *game_thread(void *arg)
{
    (void)arg;
    if (w64_load(w64_gamedir)) { w64_log("[android] cannot load the game from %s", w64_gamedir); g_rc = 2; return NULL; }
    g_rc = w64_run_entry();
    if (hp_dxvk_save_pipeline_cache) hp_dxvk_save_pipeline_cache();
    w64_log("[android] game returned %d", g_rc);
    w64_shutdown(g_rc);
    return NULL;
}

static SDL_Window *g_win;
static SDL_AudioStream *g_astream;
static int g_ach = 2;
static pthread_mutex_t g_audio_mu = PTHREAD_MUTEX_INITIALIZER;

static void attach_surface(void)
{
    ANativeWindow *nw = SDL_GetPointerProperty(SDL_GetWindowProperties(g_win), SDL_PROP_WINDOW_ANDROID_WINDOW_POINTER, NULL);
    hp_wsi_set_window(nw);
    w64_log("[android] surface %p", (void *)nw);
}

#define WM_ACTIVATEAPP 0x001C

static void heap_trim(void)
{
#ifdef M_PURGE
    mallopt(M_PURGE, 0);
#endif
}

static bool SDLCALL app_lifecycle_watch(void *userdata, SDL_Event *e)
{
    (void)userdata;
    if (e->type == SDL_EVENT_WILL_ENTER_BACKGROUND) {
        g_w64_paused = 1;
        if (g_astream) {
            SDL_PauseAudioStreamDevice(g_astream);
            SDL_ClearAudioStream(g_astream);
        }
        w64_user32_post_input(WM_ACTIVATEAPP, 0, 0);
        hp_wsi_pause(1, 2000);
        hp_wsi_set_window(NULL);
        if (hp_dxvk_save_pipeline_cache) hp_dxvk_save_pipeline_cache();
        void w64_rumble_set(uint16_t left, uint16_t right);
        w64_rumble_set(0, 0);
        heap_trim();
        w64_log("[android] paused (surface detached, heap purged)");
    } else if (e->type == SDL_EVENT_DID_ENTER_FOREGROUND) {
        g_w64_paused = 0;
        attach_surface();
        hp_wsi_pause(0, 0);
        if (g_astream) SDL_ResumeAudioStreamDevice(g_astream);
        w64_user32_post_input(WM_ACTIVATEAPP, 1, 0);
    }
    return true;
}

/* ---- audio: WASAPI -> single smooth SDL3 stereo float stream ---- */
static int g_dev_frames = 1024;
int w64_audio_sink_open(int rate, int channels)
{
    pthread_mutex_lock(&g_audio_mu);
    if (g_astream) {
        pthread_mutex_unlock(&g_audio_mu);
        return 0;
    }
    const char *ll_env = getenv("W64_AUDIO_LL");
    int low_latency = (ll_env && *ll_env) ? atoi(ll_env) : 1;
    SDL_SetHint(SDL_HINT_ANDROID_LOW_LATENCY_AUDIO, low_latency ? "1" : "0");
    SDL_SetHint(SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES, low_latency ? "512" : "1024");
    SDL_AudioSpec spec = { SDL_AUDIO_F32, channels, rate };
    g_astream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, NULL, NULL);
    if (!g_astream && low_latency) {
        low_latency = 0;
        SDL_SetHint(SDL_HINT_ANDROID_LOW_LATENCY_AUDIO, "0");
        SDL_SetHint(SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES, "1024");
        g_astream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, NULL, NULL);
    }
    if (!g_astream) {
        w64_log("[android] audio: %s", SDL_GetError());
        pthread_mutex_unlock(&g_audio_mu);
        return -1;
    }
    g_ach = channels;
    SDL_AudioSpec dev_spec = { 0 };
    int dev_frames = 0;
    SDL_AudioDeviceID dev_id = SDL_GetAudioStreamDevice(g_astream);
    if (dev_id && SDL_GetAudioDeviceFormat(dev_id, &dev_spec, &dev_frames) && dev_frames > 0)
        g_dev_frames = dev_frames;
    w64_log("[android] audio opened: driver=%s dev=%dHz %dch frames=%d (req=%dHz %dch) ll=%d",
            SDL_GetCurrentAudioDriver() ? SDL_GetCurrentAudioDriver() : "?",
            dev_spec.freq, dev_spec.channels, g_dev_frames, rate, channels, low_latency);
    SDL_ResumeAudioStreamDevice(g_astream);
    pthread_mutex_unlock(&g_audio_mu);
    return 0;
}
void w64_audio_sink_write(const float *frames, int n) { if (g_astream) SDL_PutAudioStreamData(g_astream, frames, n * g_ach * (int)sizeof(float)); }
int w64_audio_sink_queued(void) { return g_astream ? SDL_GetAudioStreamQueued(g_astream) / (g_ach * (int)sizeof(float)) : 0; }
int w64_audio_sink_dev_frames(void) { return g_dev_frames; }

/* ---- gamepads -> XInput pad 0 (SDL hardware gamepad + on-screen PadView) ---- */
static SDL_Gamepad *g_pad;
static struct { uint16_t buttons; uint8_t lt, rt; int16_t lx, ly, rx, ry; } g_hw, g_vpad;
static pthread_mutex_t g_pad_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_sw, g_sh;

/* ---- Rumble (hardware gamepad + Android phone Vibrator) & live sensitivity/FPS ---- */
static volatile int g_rumble_mode = 3; /* 0=off, 1=gamepad, 2=phone, 3=both */
static volatile float g_mouse_sens = 1.0f;
static JavaVM *g_jvm = NULL;
static jclass g_act_cls = NULL;
static jmethodID g_rumble_mid = NULL;
static pthread_mutex_t g_rumble_mu = PTHREAD_MUTEX_INITIALIZER;
static uint16_t g_last_rl = 0, g_last_rr = 0;
static uint64_t g_last_rumble_ms = 0, g_last_phone_ms = 0;

static uint64_t mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)ts.tv_nsec / 1000000ull;
}

static void phone_rumble_jni(uint16_t left, uint16_t right)
{
    JavaVM *jvm = __atomic_load_n(&g_jvm, __ATOMIC_ACQUIRE);
    jclass cls = __atomic_load_n(&g_act_cls, __ATOMIC_ACQUIRE);
    jmethodID mid = __atomic_load_n(&g_rumble_mid, __ATOMIC_ACQUIRE);
    if (!jvm || !cls || !mid) return;
    JNIEnv *env = NULL;
    int attached = 0;
    jint st = (*jvm)->GetEnv(jvm, (void **)&env, JNI_VERSION_1_6);
    if (st == JNI_EDETACHED) {
        if ((*jvm)->AttachCurrentThread(jvm, &env, NULL) != JNI_OK || !env) return;
        attached = 1;
    } else if (st != JNI_OK || !env) {
        return;
    }
    (*env)->CallStaticVoidMethod(env, cls, mid, (jint)left, (jint)right);
    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
    if (attached) (*jvm)->DetachCurrentThread(jvm);
}

void w64_rumble_set(uint16_t left, uint16_t right)
{
    int mode = __atomic_load_n(&g_rumble_mode, __ATOMIC_RELAXED);
    if (mode == 0) { left = 0; right = 0; }
    uint64_t now = mono_ms();
    pthread_mutex_lock(&g_rumble_mu);
    int changed = (left != g_last_rl || right != g_last_rr);
    int keepalive = ((left || right) && (now - g_last_rumble_ms >= 220));
    if (!changed && !keepalive) {
        pthread_mutex_unlock(&g_rumble_mu);
        return;
    }
    g_last_rl = left;
    g_last_rr = right;
    g_last_rumble_ms = now;
    int do_phone = (mode & 2) && (left == 0 && right == 0 ? 1 : (now - g_last_phone_ms >= 40));
    if (do_phone) g_last_phone_ms = now;
    pthread_mutex_unlock(&g_rumble_mu);

    if (mode & 1) {
        pthread_mutex_lock(&g_pad_mu);
        SDL_Gamepad *pad = g_pad;
        if (pad) SDL_RumbleGamepad(pad, left, right, (left || right) ? 600 : 0);
        pthread_mutex_unlock(&g_pad_mu);
    }
    if (do_phone) {
        phone_rumble_jni(left, right);
    }
}

JNIEXPORT void JNICALL Java_ch_plum_re7recomp_Re7Activity_nativeBindHost(JNIEnv *env, jclass cls)
{
    JavaVM *jvm = NULL;
    if ((*env)->GetJavaVM(env, &jvm) == JNI_OK && jvm) {
        jclass gcls = (jclass)(*env)->NewGlobalRef(env, cls);
        jmethodID mid = gcls ? (*env)->GetStaticMethodID(env, gcls, "onNativeRumble", "(II)V") : NULL;
        if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); mid = NULL; }
        __atomic_store_n(&g_act_cls, gcls, __ATOMIC_RELEASE);
        __atomic_store_n(&g_rumble_mid, mid, __ATOMIC_RELEASE);
        __atomic_store_n(&g_jvm, jvm, __ATOMIC_RELEASE);
    }
}

JNIEXPORT void JNICALL Java_ch_plum_re7recomp_Re7Activity_nativeSetRumbleMode(JNIEnv *env, jclass cls, jint mode)
{
    (void)env; (void)cls;
    int m = (int)mode;
    if (m < 0 || m > 3) m = 3;
    __atomic_store_n(&g_rumble_mode, m, __ATOMIC_RELAXED);
    if (!(m & 1)) {
        pthread_mutex_lock(&g_pad_mu);
        if (g_pad) SDL_RumbleGamepad(g_pad, 0, 0, 0);
        pthread_mutex_unlock(&g_pad_mu);
    }
    if (!(m & 2)) phone_rumble_jni(0, 0);
}

JNIEXPORT void JNICALL Java_ch_plum_re7recomp_Re7Activity_nativeSetMouseSens(JNIEnv *env, jclass cls, jfloat sens)
{
    (void)env; (void)cls;
    if (sens < 0.2f) sens = 0.2f;
    if (sens > 4.0f) sens = 4.0f;
    g_mouse_sens = sens;
}

JNIEXPORT jint JNICALL Java_ch_plum_re7recomp_Re7Activity_nativeGetFpsTenths(JNIEnv *env, jclass cls)
{
    (void)env; (void)cls;
    static unsigned long s_prev_n = 0;
    static uint64_t s_prev_ms = 0;
    static int s_fps10 = 0;
    unsigned long n = hp_present_count();
    uint64_t now = mono_ms();
    if (s_prev_ms == 0) { s_prev_n = n; s_prev_ms = now; return 0; }
    uint64_t dt = now - s_prev_ms;
    if (dt >= 400) {
        unsigned long dn = (n >= s_prev_n) ? (n - s_prev_n) : 0;
        s_fps10 = (int)((dn * 10000ull + dt / 2) / dt);
        s_prev_n = n;
        s_prev_ms = now;
    }
    return (jint)s_fps10;
}

JNIEXPORT jstring JNICALL Java_ch_plum_re7recomp_Re7Activity_nativeGetDxvkName(JNIEnv *env, jclass cls)
{
    (void)cls;
    return (*env)->NewStringUTF(env, hp_dxvk_backend_name());
}

static void pad_publish(void)
{
    pthread_mutex_lock(&g_pad_mu);
    #define PICK(f) (g_vpad.f ? g_vpad.f : g_hw.f)
    w64_xinput_set(0, 1, g_hw.buttons | g_vpad.buttons,
                   g_hw.lt > g_vpad.lt ? g_hw.lt : g_vpad.lt,
                   g_hw.rt > g_vpad.rt ? g_hw.rt : g_vpad.rt,
                   PICK(lx), PICK(ly), PICK(rx), PICK(ry));
    #undef PICK
    pthread_mutex_unlock(&g_pad_mu);
}

static uint16_t xbutton(int b)
{
    switch (b) {
    case SDL_GAMEPAD_BUTTON_SOUTH: return 0x1000; case SDL_GAMEPAD_BUTTON_EAST: return 0x2000;
    case SDL_GAMEPAD_BUTTON_WEST: return 0x4000; case SDL_GAMEPAD_BUTTON_NORTH: return 0x8000;
    case SDL_GAMEPAD_BUTTON_BACK: return 0x20; case SDL_GAMEPAD_BUTTON_START: return 0x10;
    case SDL_GAMEPAD_BUTTON_LEFT_STICK: return 0x40; case SDL_GAMEPAD_BUTTON_RIGHT_STICK: return 0x80;
    case SDL_GAMEPAD_BUTTON_LEFT_SHOULDER: return 0x100; case SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER: return 0x200;
    case SDL_GAMEPAD_BUTTON_DPAD_UP: return 0x1; case SDL_GAMEPAD_BUTTON_DPAD_DOWN: return 0x2;
    case SDL_GAMEPAD_BUTTON_DPAD_LEFT: return 0x4; case SDL_GAMEPAD_BUTTON_DPAD_RIGHT: return 0x8;
    }
    return 0;
}

static int16_t inv(int16_t v) { return v == -32768 ? 32767 : (int16_t)-v; }

static int gamepad_event_update(const SDL_Event *e)
{
    switch (e->type) {
    case SDL_EVENT_GAMEPAD_ADDED:
        if (!g_pad) { g_pad = SDL_OpenGamepad(e->gdevice.which); w64_log("[android] gamepad %s", g_pad ? SDL_GetGamepadName(g_pad) : "?"); }
        return 1;
    case SDL_EVENT_GAMEPAD_REMOVED:
        if (g_pad && SDL_GetGamepadID(g_pad) == e->gdevice.which) { SDL_CloseGamepad(g_pad); g_pad = NULL; memset(&g_hw, 0, sizeof g_hw); }
        return 1;
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN: case SDL_EVENT_GAMEPAD_BUTTON_UP: {
        uint16_t m = xbutton(e->gbutton.button);
        if (e->gbutton.down) g_hw.buttons |= m; else g_hw.buttons &= (uint16_t)~m;
        return 1;
    }
    case SDL_EVENT_GAMEPAD_AXIS_MOTION: {
        int16_t v = e->gaxis.value;
        switch (e->gaxis.axis) {
        case SDL_GAMEPAD_AXIS_LEFTX: g_hw.lx = v; break;
        case SDL_GAMEPAD_AXIS_LEFTY: g_hw.ly = inv(v); break;
        case SDL_GAMEPAD_AXIS_RIGHTX: g_hw.rx = v; break;
        case SDL_GAMEPAD_AXIS_RIGHTY: g_hw.ry = inv(v); break;
        case SDL_GAMEPAD_AXIS_LEFT_TRIGGER: g_hw.lt = (uint8_t)(v > 0 ? v >> 7 : 0); break;
        case SDL_GAMEPAD_AXIS_RIGHT_TRIGGER: g_hw.rt = (uint8_t)(v > 0 ? v >> 7 : 0); break;
        }
        return 1;
    }
    default: return 0;
    }
}

JNIEXPORT void JNICALL Java_ch_plum_re7recomp_Re7Activity_nativeSetPad(JNIEnv *env, jclass cls, jint buttons, jint lt, jint rt,
                                                                       jint lx, jint ly, jint rx, jint ry)
{
    (void)env; (void)cls;
    pthread_mutex_lock(&g_pad_mu);
    g_vpad.buttons = (uint16_t)buttons; g_vpad.lt = (uint8_t)lt; g_vpad.rt = (uint8_t)rt;
    g_vpad.lx = (int16_t)lx; g_vpad.ly = (int16_t)ly; g_vpad.rx = (int16_t)rx; g_vpad.ry = (int16_t)ry;
    pthread_mutex_unlock(&g_pad_mu);
    pad_publish();
}

static void *tap_thread(void *arg)
{
    uint64_t packed = (uint64_t)(uintptr_t)arg;
    int px = (int)(uint32_t)(packed & 0xFFFFFFFFu);
    int py = (int)(uint32_t)(packed >> 32);
    w64_user32_click(px, py);
    return NULL;
}

JNIEXPORT void JNICALL Java_ch_plum_re7recomp_Re7Activity_nativeTap(JNIEnv *env, jclass cls, jfloat x, jfloat y)
{
    (void)env; (void)cls;
    int px = (int)(x * (float)(g_sw > 0 ? g_sw : 1280));
    int py = (int)(y * (float)(g_sh > 0 ? g_sh : 720));
    uint64_t packed = (uint64_t)(uint32_t)px | ((uint64_t)(uint32_t)py << 32);
    pthread_t th;
    if (pthread_create(&th, NULL, tap_thread, (void *)(uintptr_t)packed) == 0) pthread_detach(th);
}

JNIEXPORT void JNICALL Java_ch_plum_re7recomp_Re7Activity_nativeLook(JNIEnv *env, jclass cls, jfloat dx, jfloat dy)
{
    (void)env; (void)cls;
    float s = g_mouse_sens;
    int mx = (int)(dx * (float)(g_sw > 0 ? g_sw : 1280) * 1.2f * s);
    int my = (int)(dy * (float)(g_sh > 0 ? g_sh : 720) * 1.2f * s);
    if (mx || my) w64_user32_raw_mouse(mx, my, 0, 0);
}

JNIEXPORT void JNICALL Java_ch_plum_re7recomp_Re7Activity_nativeKey(JNIEnv *env, jclass cls, jint vk, jboolean down)
{
    (void)env; (void)cls;
    if (vk) w64_user32_key((int)vk, down ? 1 : 0);
}

JNIEXPORT void JNICALL Java_ch_plum_re7recomp_Re7Activity_nativeMouseMove(JNIEnv *env, jclass cls, jfloat x, jfloat y, jboolean relative)
{
    (void)env; (void)cls;
    if (relative) {
        float s = g_mouse_sens;
        float sx = x * s, sy = y * s;
        int dx = (int)(sx + (sx >= 0 ? 0.5f : -0.5f));
        int dy = (int)(sy + (sy >= 0 ? 0.5f : -0.5f));
        if (dx || dy) w64_user32_mouse_delta(dx, dy);
    } else {
        int px = (int)(x * (float)(g_sw > 0 ? g_sw : 1280));
        int py = (int)(y * (float)(g_sh > 0 ? g_sh : 720));
        w64_user32_mouse_pos(px, py);
        uint64_t lp = ((uint64_t)(uint16_t)px) | ((uint64_t)(uint16_t)py << 16);
        w64_user32_post_input(0x0200 /* WM_MOUSEMOVE */, 0, lp);
    }
}

JNIEXPORT void JNICALL Java_ch_plum_re7recomp_Re7Activity_nativeMouseButton(JNIEnv *env, jclass cls, jint btn, jboolean down)
{
    (void)env; (void)cls;
    w64_user32_mouse_btn((int)btn, down ? 1 : 0);
}

JNIEXPORT void JNICALL Java_ch_plum_re7recomp_Re7Activity_nativeMouseWheel(JNIEnv *env, jclass cls, jint wheel)
{
    (void)env; (void)cls;
    w64_user32_mouse_wheel((int)wheel);
}

JNIEXPORT jboolean JNICALL Java_ch_plum_re7recomp_Re7Activity_nativeCursorShown(JNIEnv *env, jclass cls)
{
    (void)env; (void)cls;
    return w64_user32_cursor_shown() ? JNI_TRUE : JNI_FALSE;
}

static int vk_from_scancode(int sc)
{
    if (sc >= 4 && sc <= 29) return 'A' + (sc - 4);
    if (sc >= 30 && sc <= 38) return '1' + (sc - 30);
    if (sc == 39) return '0';
    if (sc >= 58 && sc <= 69) return 0x70 + (sc - 58);
    switch (sc) {
    case 40: return 0x0D; case 41: return 0x1B; case 42: return 0x08; case 43: return 0x09; case 44: return 0x20;
    case 45: return 0xBD; case 46: return 0xBB; case 47: return 0xDB; case 48: return 0xDD; case 49: return 0xDC;
    case 51: return 0xBA; case 52: return 0xDE; case 53: return 0xC0; case 54: return 0xBC; case 55: return 0xBE;
    case 56: return 0xBF; case 57: return 0x14;
    case 73: return 0x2D; case 74: return 0x24; case 75: return 0x21; case 76: return 0x2E; case 77: return 0x23;
    case 78: return 0x22; case 79: return 0x27; case 80: return 0x25; case 81: return 0x28; case 82: return 0x26;
    case 224: case 228: return 0x11;
    case 225: case 229: return 0x10;
    case 226: case 230: return 0x12;
    }
    return 0;
}

static void key(const SDL_KeyboardEvent *k)
{
    int vk = vk_from_scancode(k->scancode);
    if (vk) w64_user32_key(vk, k->type == SDL_EVENT_KEY_DOWN);
}

static void mkdirs(const char *path)
{
    char buf[1400];
    snprintf(buf, sizeof buf, "%s", path);
    for (char *p = buf + 1; *p; p++) {
        if (*p == '/') { *p = '\0'; mkdir(buf, 0777); *p = '/'; }
    }
    mkdir(buf, 0777);
}

/* Seed re7_config.ini into <userdir>/game_overlay/ on first run or whenever the user
 * switches Resolution, Graphics Preset, Interlaced, or FPS cap in the launcher (original PC folder stays RO).
 * Uses exact RE Engine (2017) DX11 INI keys verified from re7_config.ini. */
static void seed_re7_config(const char *userdir, int sw, int sh, int fps_cap, const char *preset)
{
    char dir[1400], p[1500], mp[1500];
    snprintf(dir, sizeof dir, "%s/game_overlay", userdir);
    mkdirs(dir);
    snprintf(p, sizeof p, "%s/re7_config.ini", dir);
    snprintf(mp, sizeof mp, "%s/.cfg_re7_v2", userdir);
    long pages = sysconf(_SC_PHYS_PAGES), ps = sysconf(_SC_PAGESIZE);
    uint64_t ram = (pages > 0 && ps > 0) ? (uint64_t)pages * (uint64_t)ps : (8ull << 30);
    int low_ram = (ram <= (9ull << 30));
    int is_low = (preset && strcmp(preset, "low") == 0);
    int is_high = (preset && strcmp(preset, "high") == 0);
    const char *il_env = getenv("HP_RE2_INTERLACED");
    /* Never auto-enable Interlaced on Low (checkerboard rendering corrupts textures without TAA);
     * only enable Interlaced when explicitly requested or on low-RAM >= 900p. */
    int auto_il = (low_ram && sw >= 1600);
    int rmethod = (il_env && *il_env) ? (atoi(il_env) != 0 ? 1 : 0) : (auto_il ? 1 : 0);
    char want_sig[128], have_sig[128] = "";
    /* modes2: reseed once so FullScreenDisplayMode is recomputed against the credible
     * standard-mode list (with the render size inserted), not a stale one-mode index. */
    snprintf(want_sig, sizeof want_sig, "%s:%d:%dx%d:r%d:m%d:modes2\n",
             preset ? preset : "balanced", fps_cap, sw, sh, low_ram, rmethod);
    FILE *mf = fopen(mp, "rb");
    if (mf) {
        size_t n = fread(have_sig, 1, sizeof have_sig - 1, mf);
        have_sig[n] = 0;
        fclose(mf);
    }
    if (access(p, F_OK) == 0 && strcmp(have_sig, want_sig) == 0) return;

    int res_idx = 0;
    for (int i = 0, mw = 0, mh = 0; w64_user32_mode(i, &mw, &mh); i++) {
        if (mw == sw && mh == sh) res_idx = i;
    }

    const char *tex = low_ram ? "STANDARD" : "HIGH";
    const char *samp = "Anisotropic8";
    const char *mesh = "STANDARD";
    const char *aa = "TAA";
    const char *shd = "MIDDLE";
    const char *ao = "SSAO";
    const char *ssr = "OFF";
    const char *ssss = "OFF";
    const char *bloom = "true";
    const char *flare = "false";
    const char *dof = "false";
    if (is_low) {
        tex = "LOW"; samp = "Anisotropic2"; mesh = "LOW"; aa = "FXAA";
        shd = "LOW"; ao = "NONE"; ssr = "OFF"; ssss = "OFF"; bloom = "false"; flare = "false"; dof = "false";
    } else if (is_high) {
        tex = low_ram ? "STANDARD" : "HIGH"; samp = "Anisotropic16"; mesh = "HIGH"; aa = "FXAA+TAA";
        shd = "HIGH"; ao = "HBAO+"; ssr = "ON"; ssss = "ON"; bloom = "true"; flare = "true"; dof = "true";
    }
    /* RE Engine's Interlaced checkerboard renderer requires TAA to reconstruct cleanly. */
    if (rmethod && strcmp(aa, "TAA") != 0 && strcmp(aa, "FXAA+TAA") != 0)
        aa = "FXAA+TAA";
    FILE *f = fopen(p, "wb");
    if (!f) return;
    fprintf(f,
        "[Render]\r\n"
        "TargetPlatform=DirectX11\r\n"
        "[RenderConfig]\r\n"
        "FovHackEnable=false\r\n"
        "RenderingMethod=%s\r\n"
        "ImageQualityRate=1\r\n"
        "Fov=40\r\n"
        "FullScreenDisplayMode=%d\r\n"
        "FullScreenMode=false\r\n"
        "WindowMode=Borderless\r\n"
        "VSync=false\r\n"
        "FramerateSetting=VARIABLE\r\n"
        "AntiAliasing=%s\r\n"
        "MotionBlurEnable=false\r\n"
        "DepthOfFiledEnable=%s\r\n"
        "ShadowQuality=%s\r\n"
        "DynamicShadowEnable=false\r\n"
        "ShadowCacheEnable=true\r\n"
        "TransparentBufferQuality=NONE\r\n"
        "MeshQuality=%s\r\n"
        "TextureQuality=%s\r\n"
        "StreamingTextureLoadLevelBias=0\r\n"
        "SamplerQuality=%s\r\n"
        "AOSetting=%s\r\n"
        "SSRSetting=%s\r\n"
        "SSSSSetting=%s\r\n"
        "BloomEnable=%s\r\n"
        "LensFlareEnable=%s\r\n"
        "ChromaticAberration=false\r\n"
        "EffectVolume=0.300000012\r\n"
        "ColorSpace=SRGB\r\n"
        "PlayerFOV=4\r\n"
        "[Display]\r\n"
        "HDRMode=0\r\n",
        rmethod ? "Interlaced" : "Normal",
        res_idx, aa, dof, shd, mesh, tex, samp, ao, ssr, ssss, bloom, flare);
    fclose(f);
    mf = fopen(mp, "wb");
    if (mf) { fputs(want_sig, mf); fclose(mf); }
    w64_log("[android] wrote re7_config.ini (DX11 Borderless %dx%d, mode_idx=%d, preset=%s, %d fps, rmethod=%s, tex=%s, low_ram=%d)",
            sw, sh, res_idx, preset ? preset : "balanced", fps_cap, rmethod ? "Interlaced" : "Normal", tex, low_ram);
}

static int cmp_str_asc(const void *a, const void *b)
{
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

static void archive_prev_log(const char *userdir, const char *logp)
{
    struct stat st;
    if (stat(logp, &st) != 0 || st.st_size <= 0) return;
    char ldir[1200];
    snprintf(ldir, sizeof ldir, "%s/logs", userdir);
    mkdir(ldir, 0777);
    struct tm tm;
    time_t mt = st.st_mtime ? st.st_mtime : time(NULL);
    localtime_r(&mt, &tm);
    char dst[1280];
    snprintf(dst, sizeof dst, "%s/runtime_%04d%02d%02d_%02d%02d%02d.log",
             ldir, tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
             tm.tm_hour, tm.tm_min, tm.tm_sec);
    if (rename(logp, dst) != 0) unlink(logp);

    /* Keep the 10 most recent archived session logs */
    DIR *d = opendir(ldir);
    if (!d) return;
    char *names[128];
    int n = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL && n < 128) {
        if (!strncmp(de->d_name, "runtime_", 8) && strstr(de->d_name, ".log"))
            names[n++] = strdup(de->d_name);
    }
    closedir(d);
    if (n > 10) {
        qsort(names, (size_t)n, sizeof names[0], cmp_str_asc);
        for (int i = 0; i < n - 10; i++) {
            char oldp[1344];
            snprintf(oldp, sizeof oldp, "%s/%s", ldir, names[i]);
            unlink(oldp);
        }
    }
    for (int i = 0; i < n; i++) free(names[i]);
}

__attribute__((visibility("default"))) int SDL_main(int argc, char *argv[])
{
    env_from_property();
    snprintf(w64_gamedir, sizeof w64_gamedir, "%s", argc > 1 ? argv[1] : "/sdcard/Android/data/ch.plum.re7recomp/files/game");
    snprintf(w64_userdir, sizeof w64_userdir, "%s", argc > 2 ? argv[2] : "/sdcard/Android/data/ch.plum.re7recomp/files/user");
    mkdir(w64_userdir, 0777);
    setenv("DXVK_STATE_CACHE_PATH", w64_userdir, 0);
    setenv("DXVK_LOG_PATH", w64_userdir, 0);
    {
        const char *mcache_env = getenv("RE2_MESA_CACHE_DIR");
        char mcache[1200];
        if (mcache_env && *mcache_env)
            snprintf(mcache, sizeof mcache, "%s", mcache_env);
        else
            snprintf(mcache, sizeof mcache, "%s/mesa_cache", w64_userdir);
        mkdirs(mcache);
        setenv("MESA_SHADER_CACHE_DIR", mcache, 0);
        setenv("XDG_CACHE_HOME", mcache, 0);
    }
    /* TBDR Safe Mode (default ON for RE Engine 2017): disables aggressive relaxed barriers and
     * TBDR LOAD_OP_DONT_CARE shortcuts that can cause texture/decal corruption on Adreno/Turnip. */
    const char *tbdr_safe_env = getenv("HP_TBDR_SAFE");
    int tbdr_safe = (tbdr_safe_env && *tbdr_safe_env) ? (atoi(tbdr_safe_env) != 0) : 1;
    if (tbdr_safe) {
        setenv("HP_DXVK_TBDR_OPT", "0", 1);
        setenv("HP_DXVK_RP_OPT", "0", 1);
        setenv("HP_DXVK_NO_ROBUST", "0", 1);
    } else {
        setenv("HP_DXVK_TBDR_OPT", "1", 0);
        setenv("HP_DXVK_RP_OPT", "2", 0);
    }
    const char *fq_env = getenv("HP_MAX_FRAME_LATENCY");
    int frame_q = (fq_env && *fq_env) ? atoi(fq_env) : 1;
    if (frame_q < 1) frame_q = 1;
    if (frame_q > 3) frame_q = 3;
    /* Avoid unnecessary mid-frame render-pass splits on tile-based mobile GPUs (Adreno/Mali). */
    setenv("HP_DXVK_IMPLICIT_FLUSH", "0", 0);
    {
        char errp[1200];
        snprintf(errp, sizeof errp, "%s/stderr.log", w64_userdir);
        if (freopen(errp, "w", stderr)) setvbuf(stderr, NULL, _IOLBF, 0);
    }
    {
        static uint8_t altstack[1 << 16];
        stack_t ss = { .ss_sp = altstack, .ss_size = sizeof altstack };
        sigaltstack(&ss, NULL);
        struct sigaction sa;
        memset(&sa, 0, sizeof sa);
        sa.sa_sigaction = on_fault;
        sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
        sigaction(SIGSEGV, &sa, NULL);
        sigaction(SIGBUS, &sa, NULL);
        sigaction(SIGILL, &sa, NULL);
        sigaction(SIGFPE, &sa, NULL);
        sigaction(SIGABRT, &sa, NULL);
    }
    char logp[1200];
    snprintf(logp, sizeof logp, "%s/runtime.log", w64_userdir);
    archive_prev_log(w64_userdir, logp);
    unlink(logp);
    setenv("W64_LOGFILE", logp, 0);
    if (getenv("W64_TRACE")) w64_trace = atoi(getenv("W64_TRACE"));
    { extern int g_eh_trace; if (getenv("W64_EH_TRACE")) g_eh_trace = 1; }
    if (chdir(w64_gamedir)) {}

    /* Load selected Vulkan driver (Auto Adreno-6xx Turnip / System / Custom user .zip/.so) BEFORE DXVK init. */
    const char *vk_tmp = getenv("RE2_VK_TEMP_DIR");
    re2LoadCustomVulkanDriver(vk_tmp ? vk_tmp : w64_userdir);

    /* BC texture check (see vk_driver.cpp): DXVK's D3D11 baseline REQUIRES
     * VkPhysicalDeviceFeatures.textureCompressionBC -- every RE7 texture is
     * BCn and upstream DXVK has no software decode / ASTC / ETC2 fallback.
     * Without it DXVK refuses the device and D3D11CreateDevice fails with
     * E_FAIL. Abort here, before loading any DXVK backend, instead of
     * letting the game hit that opaque failure: the reason is already in
     * <cache>/adrenotools/bc_missing.txt and the launcher shows it in red.
     * Only a definitive "no" aborts (-1 = never probed: carry on). */
    if (re2GetVulkanTextureBC() == 0) {
        w64_log("[android] FATAL: selected Vulkan driver has no textureCompressionBC (BC/DXT) support -- DXVK cannot create the D3D11 device, game cannot start (textures: %s)", re2GetVulkanTextureCaps());
        return 1;
    }

    /* Dynamically load selected DXVK backend (1.9.2 or 2.6.9-gplall) with automatic fallback. */
    const char *dxvk_req = getenv("RE2_DXVK_BACKEND");
    if (hp_dxvk_load_backend(dxvk_req, w64_userdir, re2GetVulkanInstanceProcAddr()) != 0) {
        w64_log("[android] FATAL: failed to load any DXVK backend");
        return 1;
    }
    int dxvk_ver_code = hp_dxvk_backend_ver();
    int is_dxvk_269 = (dxvk_ver_code == 269);
    int is_dxvk_241 = (dxvk_ver_code == 241);
    if (is_dxvk_269 || is_dxvk_241) {
        char c2x[1200];
        snprintf(c2x, sizeof c2x, "%s/dxvk%d_cache", w64_userdir, dxvk_ver_code);
        mkdirs(c2x);
        setenv("DXVK_STATE_CACHE_PATH", c2x, 1);
    }
    const char *async_mode = getenv("RE2_DXVK_ASYNC");
    if (!async_mode || !*async_mode) async_mode = "gpl_async";
    int async_on = (strcmp(async_mode, "off") != 0);
    /* GPL toggle (launcher pref dxvk_gpl): "0" forces Graphics Pipeline Library off;
     * anything else enables it on 2.x backends. The async mode (gpl_async/async/off)
     * only controls async shader compilation, NOT GPL — previously "async" silently
     * forced GPL off even with gpl=auto (0.3.6-mali1 phone log: async=async, gpl=auto,
     * GPL off). PanVK advertises VK_EXT_graphics_pipeline_library and DXVK decides
     * at runtime with "Auto". */
    const char *gpl_env = getenv("HP_DXVK_GPL");
    int gpl_lib = !(gpl_env && strcmp(gpl_env, "0") == 0);
    const char *gpl_str = (is_dxvk_269 || is_dxvk_241) ? (gpl_lib ? "on" : "off") : "n/a";
    setenv("DXVK_ASYNC", async_on ? "1" : "0", 1);
    setenv("DXVK_GPLASYNCCACHE", (async_on && gpl_lib) ? "1" : "0", 1);
    const char *sh_env = getenv("HP_DXVK_ASYNC_THREADS");
    int compiler_threads = (sh_env && *sh_env) ? atoi(sh_env) : 2;
    if (compiler_threads < 1) compiler_threads = 1;
    if (compiler_threads > 6) compiler_threads = 6;

    if (!getenv("DXVK_CONFIG_FILE")) {
        char confp[1200];
        snprintf(confp, sizeof confp, "%s/dxvk.conf", w64_userdir);
        FILE *cf = fopen(confp, "w");
        if (cf) {
            fprintf(cf,
                "d3d11.disableMsaa = True\n"
                "d3d11.relaxedBarriers = %s\n"
                "d3d11.floatControls = False\n"
                "dxgi.maxFrameLatency = %d\n",
                tbdr_safe ? "False" : "True",
                frame_q);
            if (is_dxvk_269 || is_dxvk_241) {
                /* Pin the gplall frame-pacing mode on 2.6.9: the build default
                 * is undocumented in the log, and the gplall docs warn that
                 * "low-latency"/"low-latency-vrr-x" crash randomly on GPUs
                 * without timestampValidBits = 64 (Mali included). Not set on
                 * 2.4.1: that backend has no framepacer (added in 2.5.x). */
                if (is_dxvk_269)
                    fprintf(cf, "dxvk.framePace = \"max-frame-latency\"\n");
                fprintf(cf,
                    "dxvk.enableGraphicsPipelineLibrary = %s\n"
                    "dxvk.enableAsync = %s\n"
                    "dxvk.gplAsyncCache = %s\n"
                    "dxvk.numCompilerThreads = %d\n"
                    "dxvk.minSwapchainLatency = True\n",
                    gpl_lib ? "Auto" : "False",
                    async_on ? "True" : "False",
                    (async_on && gpl_lib) ? "True" : "False",
                    compiler_threads);
            }
            fclose(cf);
            setenv("DXVK_CONFIG_FILE", confp, 0);
        }
    }

    SDL_SetHint(SDL_HINT_ORIENTATIONS, "LandscapeLeft LandscapeRight");
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS | SDL_INIT_AUDIO | SDL_INIT_GAMEPAD)) { w64_log("[android] SDL_Init: %s", SDL_GetError()); return 1; }
    g_win = SDL_CreateWindow("Resident Evil 7: Biohazard", 0, 0, SDL_WINDOW_FULLSCREEN);
    if (!g_win) { w64_log("[android] SDL_CreateWindow: %s", SDL_GetError()); return 1; }
    SDL_GetWindowSizeInPixels(g_win, &g_sw, &g_sh);
    const char *rs = getenv("W64_RENDER_SIZE");
    if (rs) sscanf(rs, "%dx%d", &g_sw, &g_sh);
    if (g_sw < g_sh) { int t = g_sw; g_sw = g_sh; g_sh = t; }
    const char *fps_env = getenv("W64_FPS_CAP");
    int parsed_fps = (fps_env && *fps_env) ? atoi(fps_env) : 60;
    int fps_cap = (parsed_fps == 30 || parsed_fps == 48 || parsed_fps == 60) ? parsed_fps : 60;
    const char *preset = getenv("W64_GFX_PRESET");
    if (!preset || !*preset) preset = "balanced";
    w64_user32_set_screen(g_sw, g_sh);
    hp_wsi_set_screen((uint32_t)g_sw, (uint32_t)g_sh);
    /* Report 48 Hz to DXGI/User32 when 48 FPS cap is selected so RE Engine's internal
     * QPC frame scheduler does not snap 20.83 ms frames down to 30.0 fps on a 60 Hz grid. */
    int disp_hz = (fps_cap == 48) ? 48 : 60;
    w64_user32_set_hz(disp_hz);
    hp_wsi_set_hz((uint32_t)disp_hz);
    char scr[32];
    snprintf(scr, sizeof scr, "%dx%d", g_sw, g_sh);
    setenv("W64_SCREEN", scr, 1);
    seed_re7_config(w64_userdir, g_sw, g_sh, fps_cap, preset);

    {
        const char *rm = getenv("RE2_RUMBLE_MODE");
        if (rm && *rm) {
            int m = atoi(rm);
            if (m >= 0 && m <= 3) __atomic_store_n(&g_rumble_mode, m, __ATOMIC_RELAXED);
        }
        const char *ms = getenv("RE2_MOUSE_SENS");
        if (ms && *ms) {
            float s = (float)atof(ms);
            if (s >= 0.2f && s <= 4.0f) g_mouse_sens = s;
        }
    }

    /* Self-describing startup diagnostic header (also persisted for 1-Tap Copy Log). */
    w64_log("[diag] GPU: %s | DXVK: %s | Async: %s | GPL: %s | VRAM: %s | Rumble: %d | Textures: %s",
            re2GetDetectedGpu(), hp_dxvk_backend_name(), async_mode, gpl_str,
            getenv("W64_VRAM_MB") && *getenv("W64_VRAM_MB") ? getenv("W64_VRAM_MB") : "auto",
            __atomic_load_n(&g_rumble_mode, __ATOMIC_RELAXED),
            re2GetVulkanTextureCaps());
    w64_log("[diag] %s", re2GetVulkanDriverSummary());
    w64_log("[diag] Render: %dx%d | Preset: %s | FPS cap: %d | FrameQ: %d | TbdrSafe: %s | CPU: %s | Shaders: %s | Interlaced: %s | Telemetry: %s | GpuProf: %s | HUD: %s | Turbo: %s | JIT: re2jit-v4",
            g_sw, g_sh, preset, fps_cap, frame_q, tbdr_safe ? "on" : "off",
            getenv("W64_NCPU") && *getenv("W64_NCPU") ? getenv("W64_NCPU") : "auto",
            getenv("HP_DXVK_ASYNC_THREADS") && *getenv("HP_DXVK_ASYNC_THREADS") ? getenv("HP_DXVK_ASYNC_THREADS") : "2",
            (getenv("HP_RE2_INTERLACED") && *getenv("HP_RE2_INTERLACED")) ? (atoi(getenv("HP_RE2_INTERLACED")) ? "on" : "off") : "auto",
            (getenv("W64_PROF") && atoi(getenv("W64_PROF")) != 0) ? "on" : "off",
            (getenv("HP_GPU_PROF") && atoi(getenv("HP_GPU_PROF")) != 0) ? "on" : "off",
            (getenv("DXVK_HUD") && *getenv("DXVK_HUD")) ? getenv("DXVK_HUD") : "off",
            (getenv("RE2_ADRENO_TURBO") && atoi(getenv("RE2_ADRENO_TURBO")) != 0) ? "on" : "off");
    w64_log("[diag] Game: %s | User: %s | Saves: %s", w64_gamedir, w64_userdir,
            getenv("W64_SAVEDIR") ? getenv("W64_SAVEDIR") : "(default)");
    {
        char diagp[1200];
        snprintf(diagp, sizeof diagp, "%s/last_diag.txt", w64_userdir);
        FILE *df = fopen(diagp, "w");
        if (df) {
            fprintf(df, "GPU: %s\n%s\nDXVK: %s | GPL: %s\nTextures: %s\nRender: %dx%d | Preset: %s | FPS: %d | JIT: re2jit-v4\n",
                    re2GetDetectedGpu(), re2GetVulkanDriverSummary(), hp_dxvk_backend_name(), gpl_str, re2GetVulkanTextureCaps(), g_sw, g_sh, preset, fps_cap);
            fclose(df);
        }
    }
    attach_surface();
    SDL_AddEventWatch(app_lifecycle_watch, NULL);
    pad_publish();

    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setstacksize(&at, 64u << 20);
    pthread_t th;
    if (pthread_create(&th, &at, game_thread, NULL)) { w64_log("[android] pthread_create failed"); return 1; }

    for (;;) {
        SDL_Event e;
        if (!SDL_WaitEvent(&e)) break;
        int pad_dirty = 0;
        do {
            switch (e.type) {
            case SDL_EVENT_KEY_DOWN: case SDL_EVENT_KEY_UP:
                key(&e.key);
                break;
            case SDL_EVENT_GAMEPAD_ADDED: case SDL_EVENT_GAMEPAD_REMOVED: case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
            case SDL_EVENT_GAMEPAD_BUTTON_UP: case SDL_EVENT_GAMEPAD_AXIS_MOTION:
                if (gamepad_event_update(&e)) pad_dirty = 1;
                break;
            case SDL_EVENT_MOUSE_MOTION:
                if (e.motion.which != SDL_TOUCH_MOUSEID) {
                    float s = g_mouse_sens;
                    float sx = e.motion.xrel * s, sy = e.motion.yrel * s;
                    int dx = (int)(sx + (sx >= 0 ? 0.5f : -0.5f));
                    int dy = (int)(sy + (sy >= 0 ? 0.5f : -0.5f));
                    if (dx || dy) w64_user32_mouse_delta(dx, dy);
                }
                break;
            case SDL_EVENT_MOUSE_BUTTON_DOWN: case SDL_EVENT_MOUSE_BUTTON_UP:
                if (e.button.which != SDL_TOUCH_MOUSEID) {
                    int b = (e.button.button == SDL_BUTTON_LEFT) ? 1 : (e.button.button == SDL_BUTTON_RIGHT) ? 2 :
                            (e.button.button == SDL_BUTTON_MIDDLE) ? 3 : (e.button.button == SDL_BUTTON_X1) ? 4 :
                            (e.button.button == SDL_BUTTON_X2) ? 5 : 0;
                    if (b) w64_user32_mouse_btn(b, e.type == SDL_EVENT_MOUSE_BUTTON_DOWN ? 1 : 0);
                }
                break;
            case SDL_EVENT_MOUSE_WHEEL:
                if (e.wheel.which != SDL_TOUCH_MOUSEID && e.wheel.y != 0.0f)
                    w64_user32_mouse_wheel((int)(e.wheel.y * 120.0f));
                break;
            case SDL_EVENT_WINDOW_RESTORED:
            case SDL_EVENT_WINDOW_SHOWN:
            case SDL_EVENT_WINDOW_EXPOSED:
                if (!hp_wsi_has_window()) {
                    attach_surface();
                    if (hp_wsi_has_window()) {
                        hp_wsi_pause(0, 0);
                        w64_user32_post_input(WM_ACTIVATEAPP, 1, 0);
                    }
                }
                break;
            case SDL_EVENT_TERMINATING:
            case SDL_EVENT_QUIT:
                if (hp_dxvk_save_pipeline_cache) hp_dxvk_save_pipeline_cache();
                w64_shutdown(0);
                break;
            default:
                break;
            }
        } while (SDL_PollEvent(&e));
        if (pad_dirty) pad_publish();
        {
            static uint64_t s_last_trim_ms = 0;
            uint64_t now = mono_ms();
            if (s_last_trim_ms == 0) s_last_trim_ms = now;
            else if (now - s_last_trim_ms >= 300000ull) {
                s_last_trim_ms = now;
                heap_trim();
                /* Persist compiled pipelines every 5 min (SDL thread, not the
                 * game thread): a crash / force-stop then loses at most 5 min
                 * of compiles instead of the whole session. vkGetPipelineCacheData
                 * is thread-safe and the backend serializes concurrent saves. */
                if (hp_dxvk_save_pipeline_cache) hp_dxvk_save_pipeline_cache();
            }
        }
    }
    return 0;
}
