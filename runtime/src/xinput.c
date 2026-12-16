/*
 * xinput.c - XInput for the recompiled game: up to four pads whose state the platform layer
 * sets (SDL gamepads and the on-screen pad on Android, android_main.c; nothing on the host).
 * Unity's input system uses XInput when Windows.Gaming.Input is not there.
 */
#include "w64.h"
#include "hp_wave7.h"
#include <pthread.h>

typedef struct {
    int connected;
    uint32_t packet;
    uint16_t buttons;
    uint8_t lt, rt;
    int16_t lx, ly, rx, ry;
    uint16_t latched, reported;          /* see hold() */
    unsigned long down_frame[16];
} pad_t;
static pad_t g_pads[4];
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
/* Wave7 item 4: per-pad poll snapshot (hp_wave7.h). g_gen bumps on any
 * real state change in w64_xinput_set, invalidating the snapshot, so a
 * hit is only served when nothing changed since the fill in the same
 * presented frame: zero added latency, identical packet/buttons.
 * g_connected mirrors pad.connected atomically for the capability/
 * vibration/keystroke/battery queries, which previously read it
 * unsynchronised. HP_INPUT_POLL_CACHE=0 restores the previous path. */
static hp_w7_input_cache_t g_cache[4];
static volatile uint32_t g_gen[4];
static volatile int g_connected[4];
static int g_poll_cache = -1;
static uint64_t g_poll_hits, g_poll_misses;

/* A touch on a pad button can be shorter than a frame at the game's frame rate; Unity polls XInput
 * once per frame and would miss it. A pressed button is reported for at least two presented frames
 * (the D3D side's frame counter; without one, presses are not held). */
__attribute__((weak)) unsigned long hp_present_count(void) { return 0; }
static uint16_t hold(pad_t *p)
{
    unsigned long now = hp_present_count();
    for (int b = 0; b < 16; b++)
        if ((p->latched >> b & 1) && now >= p->down_frame[b] + 2) p->latched &= (uint16_t)~(1u << b);
    uint16_t r = p->buttons | p->latched;
    if (r != p->reported) { p->reported = r; p->packet++; }
    return r;
}

/* XINPUT_GAMEPAD_* button bits: DPAD_UP 0x1, DOWN 0x2, LEFT 0x4, RIGHT 0x8, START 0x10, BACK 0x20,
 * LEFT_THUMB 0x40, RIGHT_THUMB 0x80, LEFT_SHOULDER 0x100, RIGHT_SHOULDER 0x200, A 0x1000,
 * B 0x2000, X 0x4000, Y 0x8000. Sticks -32768..32767 (up = positive Y), triggers 0..255. */
void w64_xinput_set(int idx, int connected, uint16_t buttons, uint8_t lt, uint8_t rt,
                    int16_t lx, int16_t ly, int16_t rx, int16_t ry)
{
    if (idx < 0 || idx > 3) return;
    pthread_mutex_lock(&g_mu);
    pad_t *p = &g_pads[idx];
    if (p->connected != connected || p->buttons != buttons || p->lt != lt || p->rt != rt ||
        p->lx != lx || p->ly != ly || p->rx != rx || p->ry != ry) p->packet++;
    uint16_t pressed = (uint16_t)(buttons & ~p->buttons);
    if (pressed && hp_present_count()) {
        unsigned long now = hp_present_count();
        for (int b = 0; b < 16; b++) if (pressed >> b & 1) p->down_frame[b] = now;
        p->latched |= pressed;
    }
    int newly_connected = (!p->connected && connected);
    int changed = (p->connected != connected || p->buttons != buttons || p->lt != lt || p->rt != rt ||
                   p->lx != lx || p->ly != ly || p->rx != rx || p->ry != ry);
    p->connected = connected; p->buttons = buttons; p->lt = lt; p->rt = rt;
    p->lx = lx; p->ly = ly; p->rx = rx; p->ry = ry;
    if (changed) __atomic_add_fetch(&g_gen[idx], 1, __ATOMIC_RELEASE);
    __atomic_store_n(&g_connected[idx], connected, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&g_mu);
    if (newly_connected) {
        extern void w64_user32_post_input(uint32_t msg, uint64_t wp, uint64_t lp);
        w64_user32_post_input(0x0219 /* WM_DEVICECHANGE */, 0x0007 /* DBT_DEVNODES_CHANGED */, 0);
    }
}

#define ERROR_DEVICE_NOT_CONNECTED 1167u
#define ERROR_EMPTY_ 4306u

/* XInputGetState(idx, XINPUT_STATE*): packet 0, buttons 4, lt 6, rt 7, lx 8, ly 10, rx 12, ry 14 */
static void XInputGetState_(CPU *c)
{
    uint32_t i = AU(0);
    if (i > 3) RET(ERROR_DEVICE_NOT_CONNECTED);
    if (g_poll_cache < 0) g_poll_cache = hp_w7_env_on("HP_INPUT_POLL_CACHE");
    hp_w7_pad_snap_t snap;
    unsigned long present = hp_present_count();
    /* Re-read g_gen after a cache hit and compare: a w64_xinput_set that
     * landed during the lock-free read bumps the generation, and serving
     * the pre-set snapshot would add a poll of latency. On mismatch fall
     * through to the mutex path, which reads the new state. */
    uint32_t gen0 = __atomic_load_n(&g_gen[i], __ATOMIC_ACQUIRE);
    int hit = g_poll_cache &&
              hp_w7_input_read(&g_cache[i], gen0, present, hp_w7_now_ms(), &snap) &&
              __atomic_load_n(&g_gen[i], __ATOMIC_ACQUIRE) == gen0;
    if (hit) {
        __atomic_add_fetch(&g_poll_hits, 1, __ATOMIC_RELAXED);
        W64_LOG_EVERY(8192, "[wave7] xinput poll cache hits=%llu misses=%llu",
                      (unsigned long long)g_poll_hits, (unsigned long long)g_poll_misses);
    } else {
        pthread_mutex_lock(&g_mu);
        uint16_t buttons = hold(&g_pads[i]);
        pad_t p = g_pads[i];
        snap.packet = p.packet; snap.buttons = buttons; snap.lt = p.lt; snap.rt = p.rt;
        snap.lx = p.lx; snap.ly = p.ly; snap.rx = p.rx; snap.ry = p.ry;
        snap.connected = p.connected;
        if (g_poll_cache) {
            __atomic_add_fetch(&g_poll_misses, 1, __ATOMIC_RELAXED);
            hp_w7_input_fill(&g_cache[i], __atomic_load_n(&g_gen[i], __ATOMIC_ACQUIRE),
                             present, hp_w7_now_ms(), &snap);
        }
        pthread_mutex_unlock(&g_mu);
    }
    if (!snap.connected) RET(ERROR_DEVICE_NOT_CONNECTED);
    { static int logged; if (!logged && i == 0) { logged = 1; w64_log("[xinput] pad 0 polled (connected=1)"); } }
    uint64_t s = A(1);
    wr32(s, snap.packet); wr16(s + 4, snap.buttons); wr8(s + 6, snap.lt); wr8(s + 7, snap.rt);
    wr16(s + 8, (uint16_t)snap.lx); wr16(s + 10, (uint16_t)snap.ly); wr16(s + 12, (uint16_t)snap.rx); wr16(s + 14, (uint16_t)snap.ry);
    RET(0);
}
__attribute__((weak)) void w64_rumble_set(uint16_t left, uint16_t right) { (void)left; (void)right; }
static void XInputSetState_(CPU *c)
{
    uint32_t i = AU(0);
    if (i > 3 || !__atomic_load_n(&g_connected[i], __ATOMIC_ACQUIRE)) RET(ERROR_DEVICE_NOT_CONNECTED);
    uint64_t vib = A(1);
    if (i == 0 && vib) w64_rumble_set(rd16(vib), rd16(vib + 2));
    RET(0);
}
/* XINPUT_CAPABILITIES: Type 0, SubType 1, Flags 2, Gamepad 4 (12 bytes), Vibration 16 (4) */
static void XInputGetCapabilities_(CPU *c)
{
    uint32_t i = AU(0);
    if (i > 3 || !__atomic_load_n(&g_connected[i], __ATOMIC_ACQUIRE)) RET(ERROR_DEVICE_NOT_CONNECTED);
    uint64_t s = A(2);
    memset((void *)(uintptr_t)s, 0, 20);
    wr8(s, 1 /* XINPUT_DEVTYPE_GAMEPAD */); wr8(s + 1, 1 /* GAMEPAD */);
    wr16(s + 4, 0xF3FF); wr8(s + 6, 255); wr8(s + 7, 255);
    wr16(s + 8, 0xFFC0); wr16(s + 10, 0xFFC0); wr16(s + 12, 0xFFC0); wr16(s + 14, 0xFFC0);
    wr16(s + 16, 0xFFFF); wr16(s + 18, 0xFFFF);
    RET(0);
}
static void XInputEnable_(CPU *c) { RETV(); }
static void XInputGetKeystroke_(CPU *c) { uint32_t i = AU(0); RET(i <= 3 && __atomic_load_n(&g_connected[i], __ATOMIC_ACQUIRE) ? ERROR_EMPTY_ : ERROR_DEVICE_NOT_CONNECTED); }
/* XINPUT_BATTERY_INFORMATION: type 0 (WIRED 1), level 1 (FULL 3) */
static void XInputGetBatteryInformation_(CPU *c) { uint32_t i = AU(0); if (i > 3 || !__atomic_load_n(&g_connected[i], __ATOMIC_ACQUIRE)) RET(ERROR_DEVICE_NOT_CONNECTED); wr8(A(2), 1); wr8(A(2) + 1, 3); RET(0); }

#define XI(dll) \
    { dll, "XInputGetState", XInputGetState_ }, { dll, "XInputSetState", XInputSetState_ }, \
    { dll, "XInputGetCapabilities", XInputGetCapabilities_ }, { dll, "XInputEnable", XInputEnable_ }, \
    { dll, "XInputGetKeystroke", XInputGetKeystroke_ }, { dll, "XInputGetBatteryInformation", XInputGetBatteryInformation_ }, \
    { dll, "#2", XInputGetState_ }, { dll, "#3", XInputSetState_ }, { dll, "#4", XInputGetCapabilities_ }, \
    { dll, "#5", XInputEnable_ }, { dll, "#6", XInputGetKeystroke_ }, { dll, "#7", XInputGetBatteryInformation_ }, \
    { dll, "#100", XInputGetState_ }        /* XInputGetStateEx (guide button) */
static const w64_export_t xinput_exports[] = {
    XI("xinput1_4.dll"), XI("xinput1_3.dll"), XI("xinput9_1_0.dll"), XI("xinput1_2.dll"), XI("xinput1_1.dll"),
    { 0 }
};
__attribute__((constructor(102))) static void xinput_init(void) { w64_register(xinput_exports); }
