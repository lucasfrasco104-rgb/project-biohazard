// hp_wsi.cpp - DXVK window-system integration for the House Party port (from trackmania-port-android).
//
//   Android: presents to the activity's ANativeWindow.
//   Host:    presents to an X window (real, or virtual under Xvfb) so the full
//            pipeline including the swap chain can be tested headless.
//
// The game's Win32 HWND (from user32 CreateWindowExW) is only a token; the real
// presentation target is set by the platform layer (hp_wsi_set_window on
// Android, hp_wsi_host_open on the host).
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <vector>
#include <condition_variable>
#include <chrono>

#ifdef __ANDROID__
#include <android/native_window.h>
// Scaling mode: see hp_native_window.h. There is NO ANativeWindow_setScalingMode
// function in the NDK; the mode is set through the perform() hook of struct
// ANativeWindow (AOSP system/window.h: native_window_set_scaling_mode), and the
// NDK declares ANativeWindow opaque, so the hook is reached through a layout
// mirror defined in that header (run 20 fix).
#include "hp_native_window.h"
#define VK_USE_PLATFORM_ANDROID_KHR
#else
#define VK_USE_PLATFORM_XLIB_KHR
#include <X11/Xlib.h>
#undef None
#undef Always
#undef Status
#undef Bool
#endif

#include "src/wsi/wsi_presenter.h"
#include "src/wsi/wsi_window.h"
#include "src/wsi/wsi_monitor.h"
#include "src/dxvk/dxvk_platform_exts.h"

namespace {
std::mutex g_mu;
uint32_t g_screen_w = 1280, g_screen_h = 720, g_screen_hz = 60;
uint32_t g_buf_w = 0, g_buf_h = 0;
HWND g_handle = nullptr;
uintptr_t g_generation = 0x1000;
#ifdef __ANDROID__
ANativeWindow* g_window = nullptr;
#else
Display* g_display = nullptr;
Window g_xwindow = 0;
#endif
// the same HMONITOR as runtime/src/user32.c (HMONITOR_1): Unity pairs the DXGI output with
// MonitorFromWindow by this value, and lists Screen.resolutions from that output
HMONITOR monitor() { return reinterpret_cast<HMONITOR>(uintptr_t{0x10001}); }
bool have_target() {
#ifdef __ANDROID__
    return g_window != nullptr;
#else
    return g_display != nullptr && g_xwindow != 0;
#endif
}
}

extern "C" {
void hp_wsi_get_screen(uint32_t* w, uint32_t* h) { std::lock_guard<std::mutex> l(g_mu); if (w) *w = g_screen_w; if (h) *h = g_screen_h; }
void* hp_wsi_window_handle(void) { std::lock_guard<std::mutex> l(g_mu); return g_handle; }

#ifdef __ANDROID__
// The game's screen (render size): DXGI's output modes and the window size come from it.
// The surface buffers are NOT given this size: they follow the VIEW (window) size, and
// the compositor scales the render buffer up to the layer. Giving the buffers the render
// size pinned the Vulkan layer to the render size and made SCALE_TO_WINDOW a no-op
// (0.3.10 diag: currentExtent == render). The game never renders "into part of a bigger
// back buffer": the DXGI backbuffer is locked to the render size and DXVK blits it to
// the view-sized swapchain image.
static bool g_screen_fixed = false;
static std::atomic<uint64_t> g_surface_gen{0};
static void hp_wsi_notify_gate(void);
uint64_t hp_wsi_surface_gen(void) { return g_surface_gen.load(std::memory_order_acquire); }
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
        // The HWND token stays the same for the life of the process: the swap chain keeps
        // it, and a new surface after a pause must still be "its" window.
        if (window && !g_handle) g_handle = reinterpret_cast<HWND>(++g_generation);
    }
    if (window) hp_wsi_notify_gate();
    return g_handle;
}
#else
// Open a real X window (virtual under Xvfb). Returns the HWND token.
void* hp_wsi_host_open(uint32_t w, uint32_t h) {
    std::lock_guard<std::mutex> l(g_mu);
    if (!g_display) {
        XInitThreads();
        g_display = XOpenDisplay(nullptr);
        if (!g_display) return nullptr;
    }
    if (!g_xwindow) {
        int s = DefaultScreen(g_display);
        g_xwindow = XCreateSimpleWindow(g_display, RootWindow(g_display, s), 0, 0, w, h, 0,
                                        BlackPixel(g_display, s), BlackPixel(g_display, s));
        XMapWindow(g_display, g_xwindow);
        XSync(g_display, 0);
    }
    g_screen_w = w; g_screen_h = h;
    g_handle = reinterpret_cast<HWND>(++g_generation);
    return g_handle;
}
void hp_wsi_host_display(void** dpy, unsigned long* win) {
    std::lock_guard<std::mutex> l(g_mu);
    if (dpy) *dpy = g_display;
    if (win) *win = (unsigned long)g_xwindow;
}
#endif
}  // extern "C"

// ---- present gate ------------------------------------------------------------
// While the app is paused or has no surface, the game's Present call waits here
// (with the machine lock released by the caller) instead of presenting to a window
// that is going away. hp_wsi_pause(1, ms) returns once no Present is in flight, or
// after ms milliseconds.
namespace {
std::mutex g_gate_mu;
std::condition_variable g_gate_cv;
bool g_paused = false, g_presenting = false;
bool target_now() { std::lock_guard<std::mutex> l(g_mu); return have_target(); }
}
extern "C" {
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
    if (paused && wait_ms > 0) g_gate_cv.wait_for(l, std::chrono::milliseconds(wait_ms), [] { return !g_presenting; });
}
}
#ifdef __ANDROID__
static void hp_wsi_notify_gate(void) {
    std::lock_guard<std::mutex> l(g_gate_mu);
    g_gate_cv.notify_all();
}
#endif

namespace dxvk {
DxvkPlatformExts DxvkPlatformExts::s_instance;
std::string_view DxvkPlatformExts::getName() { return "HP WSI"; }
DxvkNameSet DxvkPlatformExts::getInstanceExtensions() {
    DxvkNameSet names;
    names.add(VK_KHR_SURFACE_EXTENSION_NAME);
#ifdef __ANDROID__
    names.add(VK_KHR_ANDROID_SURFACE_EXTENSION_NAME);
#else
    names.add(VK_KHR_XLIB_SURFACE_EXTENSION_NAME);
#endif
    return names;
}
DxvkNameSet DxvkPlatformExts::getDeviceExtensions(uint32_t) { return {}; }
void DxvkPlatformExts::initInstanceExtensions() {}
void DxvkPlatformExts::initDeviceExtensions(const DxvkInstance*) {}
}

namespace dxvk::wsi {

VkResult createSurface(HWND window, const Rc<vk::InstanceFn>& vki, VkSurfaceKHR* surface) {
    std::lock_guard<std::mutex> l(g_mu);
    if (!have_target()) return VK_ERROR_SURFACE_LOST_KHR;
#ifdef __ANDROID__
    (void)window;
    auto create = reinterpret_cast<PFN_vkCreateAndroidSurfaceKHR>(vkGetInstanceProcAddr(vki->instance(), "vkCreateAndroidSurfaceKHR"));
    if (!create) return VK_ERROR_EXTENSION_NOT_PRESENT;
    VkAndroidSurfaceCreateInfoKHR info{VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR};
    info.window = g_window;
    VkResult vr = create(vki->instance(), &info, nullptr, surface);
    // DIAG 0.3.10: log the surface capabilities the compositor reports (read-only query).
    if (vr == VK_SUCCESS) {
        auto enumDev = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(vkGetInstanceProcAddr(vki->instance(), "vkEnumeratePhysicalDevices"));
        auto getCaps = reinterpret_cast<PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR>(vkGetInstanceProcAddr(vki->instance(), "vkGetPhysicalDeviceSurfaceCapabilitiesKHR"));
        if (enumDev && getCaps) {
            uint32_t ndev = 0;
            if (enumDev(vki->instance(), &ndev, nullptr) == VK_SUCCESS && ndev > 0) {
                std::vector<VkPhysicalDevice> devs(ndev);
                if (enumDev(vki->instance(), &ndev, devs.data()) == VK_SUCCESS && ndev > 0) {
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
    (void)window;
    auto create = reinterpret_cast<PFN_vkCreateXlibSurfaceKHR>(vkGetInstanceProcAddr(vki->instance(), "vkCreateXlibSurfaceKHR"));
    if (!create) return VK_ERROR_EXTENSION_NOT_PRESENT;
    VkXlibSurfaceCreateInfoKHR info{VK_STRUCTURE_TYPE_XLIB_SURFACE_CREATE_INFO_KHR};
    info.dpy = g_display; info.window = g_xwindow;
    return create(vki->instance(), &info, nullptr, surface);
#endif
}

HMONITOR getDefaultMonitor() { return monitor(); }
HMONITOR enumMonitors(uint32_t index) { return index ? nullptr : monitor(); }
bool getDisplayName(HMONITOR h, WCHAR (&name)[32]) {
    if (h != monitor()) return false;
    const wchar_t d[] = L"\\\\.\\DISPLAY1"; std::fill(std::begin(name), std::end(name), 0); std::copy(std::begin(d), std::end(d), name);
    return true;
}
bool getDesktopCoordinates(HMONITOR h, RECT* r) {
    if (h != monitor() || !r) return false;
    std::lock_guard<std::mutex> l(g_mu); *r = {0, 0, (LONG)g_screen_w, (LONG)g_screen_h}; return true;
}
bool getCurrentDisplayMode(HMONITOR h, WsiMode* m) {
    if (h != monitor() || !m) return false;
    std::lock_guard<std::mutex> l(g_mu); *m = {g_screen_w, g_screen_h, {g_screen_hz, 1}, 32, false}; return true;
}
bool getDesktopDisplayMode(HMONITOR h, WsiMode* m) { return getCurrentDisplayMode(h, m); }
extern "C" int w64_user32_mode(int i, int* w, int* h);   // runtime/src/user32.c: the same list as EnumDisplaySettings
bool getDisplayMode(HMONITOR h, uint32_t i, WsiMode* m) {
    if (h != monitor() || !m) return false;
    int w = 0, hh = 0;
    if (!w64_user32_mode((int)i, &w, &hh)) return false;
    std::lock_guard<std::mutex> l(g_mu);
    *m = {(uint32_t)w, (uint32_t)hh, {g_screen_hz, 1}, 32, false};
    return true;
}
void getWindowSize(HWND window, uint32_t* w, uint32_t* h) {
    std::lock_guard<std::mutex> l(g_mu);
    bool ok = have_target() && window != nullptr;   // any game HWND: the runtime has one surface
    if (w) *w = ok ? (g_buf_w ? g_buf_w : g_screen_w) : 0;
    if (h) *h = ok ? (g_buf_h ? g_buf_h : g_screen_h) : 0;
}
void resizeWindow(HWND window, DxvkWindowState*, uint32_t w, uint32_t h) {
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
bool isWindow(HWND window) { std::lock_guard<std::mutex> l(g_mu); return have_target() && window != nullptr; }
HMONITOR getWindowMonitor(HWND window) { return isWindow(window) ? monitor() : nullptr; }
bool setWindowMode(HMONITOR h, HWND window, const WsiMode*, bool) { return h == monitor() && isWindow(window); }
bool enterFullscreenMode(HMONITOR h, HWND window, DxvkWindowState*, bool) { return h == monitor() && isWindow(window); }
bool leaveFullscreenMode(HWND window, DxvkWindowState*) { return isWindow(window); }
bool restoreDisplayMode(HMONITOR h) { return h == monitor(); }

}  // namespace dxvk::wsi

