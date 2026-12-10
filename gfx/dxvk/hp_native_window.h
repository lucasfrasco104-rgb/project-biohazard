// hp_native_window.h - reach the perform() hook of ANativeWindow.
//
// Why this header exists (runs 14/15/18/19/20):
//   - There is NO ANativeWindow_setScalingMode function anywhere: AOSP's
//     libs/nativewindow/ANativeWindow.cpp never defines it, and neither the
//     NDK's libandroid nor libnativewindow stub exports it, so runs 18/19
//     failed at link with 'undefined symbol: ANativeWindow_setScalingMode'.
//   - The mode is set internally by native_window_set_scaling_mode()
//     (AOSP system/window.h, static inline), which is just
//         window->perform(window, NATIVE_WINDOW_SET_SCALING_MODE, mode)
//     -- opcode 10 of the perform() hook of struct ANativeWindow.
//   - Run 19's fix called window->perform directly, but run 20 failed at
//     compile: the NDK's <android/native_window.h> declares ANativeWindow
//     as an OPAQUE type ("struct ANativeWindow;" only), so member access
//     does not compile ("member access into incomplete type").
//   - The full struct is defined only in the AOSP platform header
//     frameworks/native include/ui/egl/android_natives.h, which the NDK
//     does not ship. This header mirrors that definition member-for-member
//     (verified against AOSP master, blob 0a6e4fbd): the struct has no
//     virtual members, so its layout is plain data and ABI-frozen since
//     2009 -- the perform() hook exists precisely to keep binary
//     compatibility. Offsets are asserted below for aarch64 (LP64).
//   - Safety: the helper checks common.magic == ANDROID_NATIVE_WINDOW_MAGIC
//     before touching the hook, so a pointer that is not a real native
//     window can never call the wrong function pointer (worst case the
//     scaling call is skipped and the window pillarboxes, as before 0.3.8).
//   - Zero link symbols: everything here is static inline / macros.

#ifndef HP_NATIVE_WINDOW_H
#define HP_NATIVE_WINDOW_H

#ifdef __ANDROID__

#include <android/native_window.h>
#include <cstddef>
#include <cstdint>
#include <atomic>
#include <cstdio>

#ifndef NATIVE_WINDOW_SCALING_MODE_SCALE_TO_WINDOW
#define NATIVE_WINDOW_SCALING_MODE_SCALE_TO_WINDOW 1
#endif
#ifndef NATIVE_WINDOW_SET_SCALING_MODE
#define NATIVE_WINDOW_SET_SCALING_MODE 10
#endif

// ANDROID_NATIVE_WINDOW_MAGIC = ('_'<<24)|('w'<<16)|('n'<<8)|('d')
#ifndef HP_NATIVE_WINDOW_MAGIC
#define HP_NATIVE_WINDOW_MAGIC 0x5f776e64u
#endif

// Mirror of android_native_base_t (AOSP android_natives.h).
struct hp_native_window_base {
    int magic;
    int version;
    void* reserved[4];
    void (*incRef)(struct hp_native_window_base* base);
    void (*decRef)(struct hp_native_window_base* base);
};

// Mirror of struct ANativeWindow (AOSP android_natives.h), member for
// member, in order. Buffer parameters are void* here: only perform() is
// ever called through this mirror, and the pointers are all 8 bytes.
struct hp_native_window {
    struct hp_native_window_base common;
    const uint32_t flags;
    const int minSwapInterval;
    const int maxSwapInterval;
    const float xdpi;
    const float ydpi;
    intptr_t oem[4];
    int (*setSwapInterval)(ANativeWindow* window, int interval);
    int (*dequeueBuffer)(ANativeWindow* window, void** buffer);
    int (*lockBuffer)(ANativeWindow* window, void* buffer);
    int (*queueBuffer)(ANativeWindow* window, void* buffer);
    int (*query)(ANativeWindow* window, int what, int* value);
    int (*perform)(ANativeWindow* window, int operation, ...);
    int (*cancelBuffer)(ANativeWindow* window, void* buffer);
    void* reserved_proc[2];
};

#ifdef __aarch64__
// Layout proof for LP64: common is 56 bytes, flags..ydpi are 20 bytes,
// oem[4] is 8-aligned at 80..112, then one pointer per hook:
// setSwapInterval@112, dequeueBuffer@120, lockBuffer@128,
// queueBuffer@136, query@144, perform@152, cancelBuffer@160.
static_assert(offsetof(hp_native_window, perform) == 152,
              "hp_native_window layout drifted from AOSP android_natives.h");
static_assert(sizeof(hp_native_window) == 184,
              "hp_native_window layout drifted from AOSP android_natives.h");
#endif

// Equivalent of AOSP's native_window_set_scaling_mode(window, mode).
// Returns 0 on success, negative on failure (callers ignore the result:
// a failed call only means the window keeps its previous scaling mode).
static inline int hp_native_window_set_scaling_mode(ANativeWindow* window, int mode) {
    if (window == nullptr) return -1;
    const struct hp_native_window* w =
        reinterpret_cast<const struct hp_native_window*>(window);
    if (w->common.magic != static_cast<int>(HP_NATIVE_WINDOW_MAGIC)) return -2;
    if (w->perform == nullptr) return -3;
    return w->perform(window, NATIVE_WINDOW_SET_SCALING_MODE, mode);
}

// ---- 0.3.10-diag: diagnostic logging state (logging only, no behavior change) ----
// The scaling mode cannot be read back: AOSP system/window.h defines only
// NATIVE_WINDOW_SET_SCALING_MODE (perform opcode 10); there is no GET opcode
// and no query() attribute for the mode. So the diagnosis can only log what
// was requested (the helper return IS the perform() return) and the window
// geometry, plus the surface capabilities (currentExtent) at surface creation.
struct hp_diag_res_state {
    std::atomic<int> set_window_calls{0};
    std::atomic<int> scaling_rc{-99};
    std::atomic<int> magic{0};
    std::atomic<int> win_w_before{0};
    std::atomic<int> win_h_before{0};
    std::atomic<int> win_w_after{0};
    std::atomic<int> win_h_after{0};
    std::atomic<int> geom_rc{0};
    std::atomic<int> resize_calls{0};
    std::atomic<int> first_present_logged{0};
};

static inline hp_diag_res_state& hp_diag_res() {
    static hp_diag_res_state s;
    return s;
}

// Read common.magic through the mirror (same read the helper does).
static inline int hp_diag_res_magic(ANativeWindow* window) {
    if (window == nullptr) return 0;
    const struct hp_native_window* w =
        reinterpret_cast<const struct hp_native_window*>(window);
    return w->common.magic;
}

// Called from hp_wsi_set_window after the (unchanged) scaling + geometry calls.
static inline void hp_diag_res_log_set_window(ANativeWindow* window, int magic, int rc, int geom_rc,
                                              int w0, int h0, int w1, int h1,
                                              uint32_t screen_w, uint32_t screen_h) {
    hp_diag_res_state& d = hp_diag_res();
    int n = d.set_window_calls.fetch_add(1, std::memory_order_relaxed) + 1;
    d.scaling_rc.store(rc, std::memory_order_relaxed);
    d.magic.store(magic, std::memory_order_relaxed);
    d.win_w_before.store(w0, std::memory_order_relaxed);
    d.win_h_before.store(h0, std::memory_order_relaxed);
    d.win_w_after.store(w1, std::memory_order_relaxed);
    d.win_h_after.store(h1, std::memory_order_relaxed);
    d.geom_rc.store(geom_rc, std::memory_order_relaxed);
    std::fprintf(stderr,
        "[diag-res] set_window #%d win=%p magic=0x%08x (expect 0x5f776e64) scaling_rc=%d "
        "(0=perform ok, -1 null, -2 magic, -3 perform null, else perform rc) geom_rc=%d "
        "win %dx%d -> %dx%d screen %ux%u\n",
        n, (void*)window, (unsigned)magic, rc, geom_rc, w0, h0, w1, h1, screen_w, screen_h);
}

// Called from hp_wsi_present_begin: re-prints the attach-time state at first present.
static inline void hp_diag_res_log_first_present() {
    hp_diag_res_state& d = hp_diag_res();
    if (d.first_present_logged.exchange(1, std::memory_order_relaxed) != 0) return;
    std::fprintf(stderr,
        "[diag-res] first present: set_window_calls=%d scaling_rc=%d magic=0x%08x "
        "win %dx%d -> %dx%d geom_rc=%d resize_calls=%d\n",
        d.set_window_calls.load(std::memory_order_relaxed),
        d.scaling_rc.load(std::memory_order_relaxed),
        (unsigned)d.magic.load(std::memory_order_relaxed),
        d.win_w_before.load(std::memory_order_relaxed),
        d.win_h_before.load(std::memory_order_relaxed),
        d.win_w_after.load(std::memory_order_relaxed),
        d.win_h_after.load(std::memory_order_relaxed),
        d.geom_rc.load(std::memory_order_relaxed),
        d.resize_calls.load(std::memory_order_relaxed));
}

static inline void hp_diag_res_log_resize(uint32_t w, uint32_t h, int rc) {
    hp_diag_res_state& d = hp_diag_res();
    int n = d.resize_calls.fetch_add(1, std::memory_order_relaxed) + 1;
    std::fprintf(stderr, "[diag-res] resizeWindow #%d -> %ux%u geom_rc=%d\n", n, w, h, rc);
}

#endif  // __ANDROID__

#endif  // HP_NATIVE_WINDOW_H
