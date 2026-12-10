// hp_wsi_241.cpp - Android ANativeWindow WsiDriver for DXVK 2.4.1 (Ph42oN/dxvk-gplasync).
// Copy of hp_wsi_269.cpp: the WSI driver is version-independent, it only talks to
// DXVK's wsi layer. NOTE: the WsiDriver virtuals below must match DXVK 2.4.1's
// wsi_window.h; if the first 2.4.1 build complains about an override, adjust here.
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
// Scaling mode: see hp_native_window.h. There is NO ANativeWindow_setScalingMode
// function in the NDK; the mode is set through the perform() hook of struct
// ANativeWindow (AOSP system/window.h: native_window_set_scaling_mode), and the
// NDK declares ANativeWindow opaque, so the hook is reached through a layout
// mirror defined in that header (run 20 fix).
#include "hp_native_window.h"
#define VK_USE_PLATFORM_ANDROID_KHR
#endif

#include "src/wsi/wsi_platform.h"
#include "src/wsi/wsi_window.h"
#include "src/wsi/wsi_monitor.h"

extern "C" int w64_user32_mode(int i, int* w, int* h);

namespace {
std::mutex g_mu;
uint32_t g_screen_w = 1280, g_screen_h = 720, g_screen_hz = 60;
uint32_t g_buf_w = 0, g_buf_h = 0;
HWND g_handle = nullptr;
uintptr_t g_generation = 0x2000;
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
    // Buffer geometry follows the VIEW (window) size, not the render size:
    // the compositor scales the smaller render buffer up to the layer
    // (SCALE_TO_WINDOW). Giving the buffers the render size pinned the
    // Vulkan layer to the render size and made the scaling a no-op
    // (0.3.10 diag: currentExtent == render).
    if (g_window) ANativeWindow_setBuffersGeometry(g_window, ANativeWindow_getWidth(g_window), ANativeWindow_getHeight(g_window), 0);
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
            // The layer must be the VIEW (window) size and the buffers must
            // match it: the compositor scales the smaller render buffer up
            // to the layer (SCALE_TO_WINDOW, set above), while the game
            // keeps rendering at g_screen_w/h via the ResizeBuffers lock.
            // Giving the window/buffers the render size pinned the Vulkan
            // layer to the render size and made the scaling a no-op
            // (0.3.10 diag: currentExtent == render, image small in a
            // corner at every resolution). The view is already aspect-sized
            // by the launcher, so scaling to the window is correct in every
            // aspect mode (16:9/4:3 views are letterboxed to the right
            // aspect; only aspect=full stretches, by ~25%).
            // DIAG 0.3.10: capture + log the scaling call (logging only).
            int diag_magic = hp_diag_res_magic(window);
            int diag_w0 = ANativeWindow_getWidth(window);
            int diag_h0 = ANativeWindow_getHeight(window);
            int diag_rc = hp_native_window_set_scaling_mode(window, NATIVE_WINDOW_SCALING_MODE_SCALE_TO_WINDOW);
            int diag_geom_rc = ANativeWindow_setBuffersGeometry(window, diag_w0, diag_h0, 0);
            if (!g_screen_fixed) { g_screen_w = (uint32_t)diag_w0; g_screen_h = (uint32_t)diag_h0; }
            int diag_w1 = ANativeWindow_getWidth(window);
            int diag_h1 = ANativeWindow_getHeight(window);
            hp_diag_res_log_set_window(window, diag_magic, diag_rc, diag_geom_rc, diag_w0, diag_h0, diag_w1, diag_h1, g_screen_w, g_screen_h);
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
    hp_diag_res_log_first_present();  // DIAG 0.3.10: re-print attach state at first present.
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
        if (g_window && window) {
            int diag_rc = ANativeWindow_setBuffersGeometry(g_window, (int32_t)w, (int32_t)h, 0);
            hp_diag_res_log_resize(w, h, diag_rc);  // DIAG 0.3.10
            if (diag_rc == 0) { g_buf_w = w; g_buf_h = h; }
        }
#else
        (void)window; (void)w; (void)h;
#endif
    }

    bool setWindowMode(HMONITOR h, HWND w, const WsiMode&) override { return h == monitor() && isWindow(w); }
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
        VkResult vr = fn(inst, &info, nullptr, surface);
        // DIAG 0.3.10: log the surface capabilities the compositor reports (read-only query).
        if (vr == VK_SUCCESS) {
            auto enumDev = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(gipa(inst, "vkEnumeratePhysicalDevices"));
            auto getCaps = reinterpret_cast<PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR>(gipa(inst, "vkGetPhysicalDeviceSurfaceCapabilitiesKHR"));
            if (enumDev && getCaps) {
                uint32_t ndev = 0;
                if (enumDev(inst, &ndev, nullptr) == VK_SUCCESS && ndev > 0) {
                    std::vector<VkPhysicalDevice> devs(ndev);
                    if (enumDev(inst, &ndev, devs.data()) == VK_SUCCESS && ndev > 0) {
                        VkSurfaceCapabilitiesKHR caps{};
                        if (getCaps(devs[0], *surface, &caps) == VK_SUCCESS) {
                            std::fprintf(stderr, "[diag-res] surface caps: currentExtent=%ux%u minImageExtent=%ux%u maxImageExtent=%ux%u (currentExtent==render => layer is fixed size; ==view => layer is the view)\n",
                                caps.currentExtent.width, caps.currentExtent.height,
                                caps.minImageExtent.width, caps.minImageExtent.height,
                                caps.maxImageExtent.width, caps.maxImageExtent.height);
                        } else {
                            std::fprintf(stderr, "[diag-res] surface caps: vkGetPhysicalDeviceSurfaceCapabilitiesKHR failed\n");
                        }
                    }
                }
            } else {
                std::fprintf(stderr, "[diag-res] surface caps: could not load enumerate/caps functions\n");
            }
        } else {
            std::fprintf(stderr, "[diag-res] createSurface failed vr=%d\n", (int)vr);
        }
        return vr;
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

