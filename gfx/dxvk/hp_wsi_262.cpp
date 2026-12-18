// hp_wsi_262.cpp - Android ANativeWindow WsiDriver for DXVK 2.6.2
// (doitsujin/dxvk v2.6.2). Generation base 0xB000 is unique to this
// backend (192=0x1000, 269/271/311/321=0x2000, 1103=0x3000,
// 173=0x4000, 172=0x5000, 155=0x6000, pan=0x7000, 320=0x8000,
// 310=0x9000, 270=0xA000) so a stale surface is never confused across backends.
// WSI interface verified identical to 2.7.1 in the pinned v2.6.2
// wsi_platform.h (no saveWindowState/restoreWindowState,
// leaveFullscreenMode extra bool), so this mirrors hp_wsi_271.cpp
// except the generation base.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <vector>

#ifdef __ANDROID__
#include <android/native_window.h>
#define VK_USE_PLATFORM_ANDROID_KHR
#endif

#include "src/wsi/wsi_platform.h"
#include "src/wsi/wsi_window.h"
#include "src/wsi/wsi_monitor.h"

extern "C" int w64_user32_mode(int i, int* w, int* h);
extern "C" void w64_log(const char* fmt, ...);

namespace {
std::mutex g_mu;
uint32_t g_screen_w = 1280, g_screen_h = 720, g_screen_hz = 60;
uint32_t g_buf_w = 0, g_buf_h = 0;
HWND g_handle = nullptr;
uintptr_t g_generation = 0xB000;
#ifdef __ANDROID__
ANativeWindow* g_window = nullptr;
bool g_screen_fixed = false;
#endif
std::atomic<uint64_t> g_surface_gen{0};

std::mutex g_gate_mu;
std::condition_variable g_gate_cv;
bool g_paused = false, g_presenting = false;

HMONITOR monitor() { return reinterpret_cast<HMONITOR>(uintptr_t{0x10001}); }
bool have_target() {
#ifdef __ANDROID__
    return g_window != nullptr;
#else
    return false;
#endif
}
bool target_now() { std::lock_guard<std::mutex> l(g_mu); return have_target(); }
void notify_gate() { std::lock_guard<std::mutex> l(g_gate_mu); g_gate_cv.notify_all(); }
}  // namespace

extern "C" {
uint64_t hp_wsi_surface_gen(void) { return g_surface_gen.load(std::memory_order_acquire); }
void* hp_wsi_window_handle(void) { std::lock_guard<std::mutex> l(g_mu); return g_handle; }
void hp_wsi_get_screen(uint32_t* w, uint32_t* h) {
    std::lock_guard<std::mutex> l(g_mu);
    if (w) *w = g_screen_w;
    if (h) *h = g_screen_h;
}
#ifdef __ANDROID__
int hp_wsi_has_window(void) { std::lock_guard<std::mutex> l(g_mu); return g_window != nullptr; }
void hp_wsi_set_screen(uint32_t w, uint32_t h) {
    std::lock_guard<std::mutex> l(g_mu);
    g_screen_w = w; g_screen_h = h; g_screen_fixed = true;
    if (g_window) ANativeWindow_setBuffersGeometry(g_window, (int32_t)w, (int32_t)h, 0);
}
void hp_wsi_set_hz(uint32_t hz) {
    std::lock_guard<std::mutex> l(g_mu);
    if (hz >= 24 && hz <= 240) g_screen_hz = hz;
}
void* hp_wsi_set_window(ANativeWindow* window) {
    {
        std::lock_guard<std::mutex> l(g_mu);
        if (window == g_window) return g_handle;
        if (window) {
            ANativeWindow_acquire(window);
            if (g_screen_fixed) ANativeWindow_setBuffersGeometry(window, (int32_t)g_screen_w, (int32_t)g_screen_h, 0);
            else { g_screen_w = (uint32_t)ANativeWindow_getWidth(window); g_screen_h = (uint32_t)ANativeWindow_getHeight(window); }
        }
        if (g_window) ANativeWindow_release(g_window);
        g_window = window;
        g_buf_w = g_buf_h = 0;
        g_surface_gen.fetch_add(1, std::memory_order_release);
        if (window && !g_handle) g_handle = reinterpret_cast<HWND>(++g_generation);
    }
    if (window) notify_gate();
    return g_handle;
}
#else
void* hp_wsi_host_open(uint32_t, uint32_t) { return nullptr; }
int hp_wsi_has_window(void) { return 0; }
void hp_wsi_set_screen(uint32_t w, uint32_t h) { g_screen_w = w; g_screen_h = h; }
void hp_wsi_set_hz(uint32_t hz) { g_screen_hz = hz; }
void* hp_wsi_set_window(void*) { return nullptr; }
#endif

void hp_wsi_present_begin(void) {
    std::unique_lock<std::mutex> l(g_gate_mu);
    while (g_paused || !target_now()) g_gate_cv.wait_for(l, std::chrono::milliseconds(100));
    g_presenting = true;
}
void hp_wsi_present_end(void) {
    std::lock_guard<std::mutex> l(g_gate_mu);
    g_presenting = false;
    g_gate_cv.notify_all();
}
void hp_wsi_pause(int paused, int wait_ms) {
    std::unique_lock<std::mutex> l(g_gate_mu);
    g_paused = paused != 0;
    g_gate_cv.notify_all();
    if (paused && wait_ms > 0)
        g_gate_cv.wait_for(l, std::chrono::milliseconds(wait_ms), [] { return !g_presenting; });
}
}  // extern "C"

namespace dxvk::wsi {

class HpAndroidWsiDriver final : public WsiDriver {
public:
    std::vector<const char*> getInstanceExtensions() override {
        return {
            VK_KHR_SURFACE_EXTENSION_NAME,
#ifdef __ANDROID__
            VK_KHR_ANDROID_SURFACE_EXTENSION_NAME,
#endif
        };
    }

    HMONITOR getDefaultMonitor() override { return monitor(); }
    HMONITOR enumMonitors(uint32_t index) override { return index ? nullptr : monitor(); }
    HMONITOR enumMonitors(const LUID*[], uint32_t, uint32_t index) override { return index ? nullptr : monitor(); }

    bool getDisplayName(HMONITOR h, WCHAR (&name)[32]) override {
        if (h != monitor()) return false;
        const WCHAR d[] = { '\\','\\','.','\\','D','I','S','P','L','A','Y','1', 0 };
        std::memset(name, 0, sizeof(name));
        std::memcpy(name, d, sizeof(d));
        return true;
    }

    bool getDesktopCoordinates(HMONITOR h, RECT* r) override {
        if (h != monitor() || !r) return false;
        std::lock_guard<std::mutex> l(g_mu);
        *r = { 0, 0, (LONG)g_screen_w, (LONG)g_screen_h };
        return true;
    }

    bool getDisplayMode(HMONITOR h, uint32_t i, WsiMode* m) override {
        if (h != monitor() || !m) return false;
        int w = 0, hh = 0;
        if (!w64_user32_mode((int)i, &w, &hh)) return false;
        {
            static int resdiag_once = 0;
            if (!resdiag_once && i == 0) {
                resdiag_once = 1;
                char modes_str[512] = "";
                for (int k = 0, mw = 0, mh = 0; w64_user32_mode(k, &mw, &mh); k++) {
                    char one[24];
                    snprintf(one, sizeof one, "%s%dx%d", k ? "," : "", mw, mh);
                    strncat(modes_str, one, sizeof modes_str - strlen(modes_str) - 1);
                }
                w64_log("[resdiag] path=DXGI-WSI modes=[%s]", modes_str);
            }
        }
        std::lock_guard<std::mutex> l(g_mu);
        *m = { (uint32_t)w, (uint32_t)hh, { g_screen_hz, 1 }, 32, false };
        return true;
    }

    bool getCurrentDisplayMode(HMONITOR h, WsiMode* m) override {
        if (h != monitor() || !m) return false;
        std::lock_guard<std::mutex> l(g_mu);
        *m = { g_screen_w, g_screen_h, { g_screen_hz, 1 }, 32, false };
        return true;
    }

    bool getDesktopDisplayMode(HMONITOR h, WsiMode* m) override { return getCurrentDisplayMode(h, m); }
    WsiEdidData getMonitorEdid(HMONITOR) override { return {}; }

    void getWindowSize(HWND window, uint32_t* w, uint32_t* h) override {
        std::lock_guard<std::mutex> l(g_mu);
        bool ok = have_target() && window != nullptr;
        if (w) *w = ok ? (g_buf_w ? g_buf_w : g_screen_w) : 0;
        if (h) *h = ok ? (g_buf_h ? g_buf_h : g_screen_h) : 0;
    }

    void resizeWindow(HWND window, DxvkWindowState*, uint32_t w, uint32_t h) override {
        std::lock_guard<std::mutex> l(g_mu);
#ifdef __ANDROID__
        if (g_window && window && ANativeWindow_setBuffersGeometry(g_window, (int32_t)w, (int32_t)h, 0) == 0) {
            g_buf_w = w; g_buf_h = h;
        }
#else
        (void)window; (void)w; (void)h;
#endif
    }

    bool setWindowMode(HMONITOR h, HWND w, DxvkWindowState*, const WsiMode&) override { return h == monitor() && isWindow(w); }
    bool enterFullscreenMode(HMONITOR h, HWND w, DxvkWindowState*, bool) override { return h == monitor() && isWindow(w); }
    bool leaveFullscreenMode(HWND w, DxvkWindowState*, bool) override { return isWindow(w); }
    bool restoreDisplayMode() override { return true; }
    HMONITOR getWindowMonitor(HWND w) override { return isWindow(w) ? monitor() : nullptr; }
    bool isWindow(HWND w) override { std::lock_guard<std::mutex> l(g_mu); return have_target() && w != nullptr; }
    bool isMinimized(HWND) override { return false; }
    bool isOccluded(HWND) override { return false; }
    void updateFullscreenWindow(HMONITOR, HWND, bool) override {}

    VkResult createSurface(HWND, PFN_vkGetInstanceProcAddr gipa, VkInstance inst, VkSurfaceKHR* surface) override {
        std::lock_guard<std::mutex> l(g_mu);
        if (!have_target()) return VK_ERROR_SURFACE_LOST_KHR;
#ifdef __ANDROID__
        auto fn = reinterpret_cast<PFN_vkCreateAndroidSurfaceKHR>(gipa(inst, "vkCreateAndroidSurfaceKHR"));
        if (!fn) return VK_ERROR_EXTENSION_NOT_PRESENT;
        VkAndroidSurfaceCreateInfoKHR info{ VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR };
        info.window = g_window;
        return fn(inst, &info, nullptr, surface);
#else
        (void)gipa; (void)inst; (void)surface;
        return VK_ERROR_EXTENSION_NOT_PRESENT;
#endif
    }
};

static bool createHpDriver(WsiDriver** driver) {
    *driver = new HpAndroidWsiDriver();
    return true;
}

WsiBootstrap HpAndroidWSI = { "HP", createHpDriver };

}  // namespace dxvk::wsi
