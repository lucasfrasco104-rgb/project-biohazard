/*
 * native_call.c - guest calls into native objects, and the d3d11/dxgi entry points.
 *
 * The guest is identity-mapped, so the COM objects DXVK creates are directly usable by the
 * recompiled game: same memory, and the COM layout (vtable pointer first, methods in declaration
 * order, `this` first) is the same in the Win64 and the native ABI. Only the call itself differs:
 * the guest's `call [rax+N]` lands in dispatch() with a host code address, which forwards it here.
 *
 * Arguments are moved from the Win64 registers/stack to native ones. Integer and pointer
 * arguments map positionally (the native callee ignores surplus ones), so every method is called
 * through one 14-argument prototype - except the few with float arguments or a float result, and
 * the DXGI descriptions whose WCHAR strings are 4 bytes wide in DXVK native. Those are found once
 * per method address (hp_native_classify in gfx/hp_d3d11.cpp) and remembered.
 */
#define _GNU_SOURCE
#include "w64.h"
#include "hp_spike_prof.h"
#include "hp_superlog.h" /* COM kind counters (opt-in) */
#include "hp_wave10.h" /* wave10 item 6: frame-pressure signal for worker batch sizing */
#include "hp_sched.h" /* HP_ADPF_MULTI opt-in multi-thread hint session */
#include "hp_boundary.h" /* 10104 COM redundant-setter dedup cache */
#include "hp_guest_sample.h" /* pacer tid note (log only, armed sampler) */
#include <dlfcn.h>
#include <link.h>
#include <pthread.h>
#ifdef __ANDROID__
#include <sys/syscall.h>
#include <unistd.h>
#include "../../gfx/hp_dxvk_api.h"
#endif

#ifdef __ANDROID__
static const hp_dxvk_backend_t *g_dxvk = NULL;
/* Spike-profiler state cached main-side: thermal/memory/prefetch events
 * can fire before the DXVK backend is dlopened (prefetch starts at
 * SDL_main entry); replayed into the plugin right after bind_host. */
static int g_spk_th_status = -1, g_spk_th_headroom = -1, g_spk_th_cap = -1;
static int g_spk_mem_trim = -1, g_spk_mem_low = 0, g_spk_prefetch = 0;
static void *g_dxvk_dl = NULL;
static uint64_t g_dxvk_code_lo, g_dxvk_code_hi, g_dxvk_img_lo, g_dxvk_img_hi;

int w64_user32_mode(int i, int *w, int *h);
uint64_t w64_qpc(void);
void *hp_dxvk_sem_create(uint32_t initial, uint32_t max);
void hp_dxvk_sem_release(void *h);
void hp_dxvk_handle_close(void *h);
void hp_dxvk_log(int level, const char *line);

static void host_log_line(const char *line)
{
    if (line) w64_log("%s", line);
}

/* ---- Android ADPF (APerformanceHintManager, API 31+) via libandroid.so ---- */
typedef void APerformanceHintManager;
typedef void APerformanceHintSession;
typedef APerformanceHintManager *(*pfn_adpf_get_mgr)(void);
typedef APerformanceHintSession *(*pfn_adpf_create)(APerformanceHintManager *, const int32_t *, size_t, int64_t);
typedef int (*pfn_adpf_update)(APerformanceHintSession *, int64_t);
typedef int (*pfn_adpf_report)(APerformanceHintSession *, int64_t);
typedef int (*pfn_adpf_set_threads)(APerformanceHintSession *, const int32_t *, size_t);

static int g_adpf_init = 0;
static APerformanceHintSession *g_adpf_sess = NULL;
static pfn_adpf_update g_adpf_update = NULL;
static pfn_adpf_report g_adpf_report = NULL;
static int64_t g_adpf_target_ns = 0;
static pfn_adpf_set_threads g_adpf_set_threads = NULL;
static int g_adpf_multi = 0;          /* HP_ADPF_MULTI=1, parsed at init */
static uint64_t g_adpf_multi_last_ns = 0;
static int g_adpf_multi_logged = 0;

static void host_adpf_report_frame(int64_t actual_ns, int64_t target_ns)
{
    if (actual_ns <= 0 || target_ns <= 0) return;
    /* Wave10 item 6: record frame slack/pressure for adaptive sizing of
     * our auxiliary worker batches (prefetch fadvise chunks). Taken
     * before the ADPF session logic so it also works with RE2_ADPF=0;
     * ADPF reporting below is byte-for-byte unchanged. */
    hp_w10_frame_note(actual_ns, target_ns);
    if (__builtin_expect(!g_adpf_init, 0)) {
        g_adpf_init = 1;
        const char *en = getenv("RE2_ADPF");
        if (en && *en && atoi(en) == 0) {
            w64_log("[adpf] disabled via RE2_ADPF=0");
            return;
        }
        void *lib = dlopen("libandroid.so", RTLD_NOW | RTLD_LOCAL);
        pfn_adpf_get_mgr get_mgr = lib ? (pfn_adpf_get_mgr)dlsym(lib, "APerformanceHint_getManager") : NULL;
        pfn_adpf_create create_s = lib ? (pfn_adpf_create)dlsym(lib, "APerformanceHint_createSession") : NULL;
        g_adpf_update = lib ? (pfn_adpf_update)dlsym(lib, "APerformanceHint_updateTargetWorkDuration") : NULL;
        g_adpf_report = lib ? (pfn_adpf_report)dlsym(lib, "APerformanceHint_reportActualWorkDuration") : NULL;
        /* API 33+; absent on older ROMs -> multi mode logs and keeps
         * the single-tid session exactly as before. */
        g_adpf_set_threads = lib ? (pfn_adpf_set_threads)dlsym(lib, "APerformanceHint_setThreads") : NULL;
        g_adpf_multi = hp_sched_env_on(getenv("HP_ADPF_MULTI"));
        APerformanceHintManager *mgr = get_mgr ? get_mgr() : NULL;
        if (mgr && create_s && g_adpf_report) {
            int32_t tid = (int32_t)syscall(SYS_gettid);
            g_adpf_sess = create_s(mgr, &tid, 1, target_ns);
            if (g_adpf_sess) {
                g_adpf_target_ns = target_ns;
                w64_log("[adpf] session active (tid=%d, target=%.2f ms, multi=%s setThreads=%s)",
                        tid, target_ns / 1e6,
                        g_adpf_multi ? "on(HP_ADPF_MULTI=1)" : "off",
                        g_adpf_set_threads ? "available" : "unavailable");
            } else {
                w64_log("[adpf] createSession returned NULL (device/ROM unsupported)");
            }
        } else {
            w64_log("[adpf] unavailable on this Android API/device");
        }
    }
    if (!g_adpf_sess) return;
    if (__builtin_expect(target_ns != g_adpf_target_ns && g_adpf_update, 0)) {
        g_adpf_update(g_adpf_sess, target_ns);
        g_adpf_target_ns = target_ns;
    }
    if (g_adpf_multi && g_adpf_set_threads) {
        uint64_t now_ns = w64_now_ns();
        if (hp_sched_refresh_due(now_ns, g_adpf_multi_last_ns,
                                 HP_SCHED_ADPF_REFRESH_NS)) {
            int32_t tids[HP_SCHED_ADPF_MAX_TIDS];
            int n = w64_adpf_tids_snapshot(tids, HP_SCHED_ADPF_MAX_TIDS);
            g_adpf_multi_last_ns = now_ns;
            if (n > 0) {
                int rc = g_adpf_set_threads(g_adpf_sess, tids, (size_t)n);
                if (!g_adpf_multi_logged || rc != 0) {
                    g_adpf_multi_logged = 1;
                    w64_log("[adpf] multi setThreads n=%d rc=%d (protected+workers, cap=%d, refresh=2s; DXVK compiler tids not exposed)",
                            n, rc, HP_SCHED_ADPF_MAX_TIDS);
                }
            }
        }
    } else if (g_adpf_multi && !g_adpf_multi_logged) {
        g_adpf_multi_logged = 1;
        w64_log("[adpf] multi requested (HP_ADPF_MULTI=1) but APerformanceHint_setThreads unavailable; single-tid session kept");
    }
    /* Clamp extreme spikes (e.g., pause/resume) to avoid misleading scheduler boosts. */
    if (actual_ns > 150000000LL) actual_ns = 150000000LL;
    g_adpf_report(g_adpf_sess, actual_ns);
}

static int phdr_dxvk_cb(struct dl_phdr_info *info, size_t size, void *data)
{
    (void)size;
    uint64_t me = (uint64_t)(uintptr_t)data;
    uint64_t lo = ~0ull, hi = 0, clo = ~0ull, chi = 0;
    for (int i = 0; i < info->dlpi_phnum; i++) {
        const ElfW(Phdr) *p = &info->dlpi_phdr[i];
        if (p->p_type != PT_LOAD) continue;
        uint64_t a = info->dlpi_addr + p->p_vaddr, b = a + p->p_memsz;
        if (a < lo) lo = a;
        if (b > hi) hi = b;
        if (p->p_flags & PF_X) { if (a < clo) clo = a; if (b > chi) chi = b; }
    }
    if (me >= clo && me < chi) {
        g_dxvk_img_lo = lo; g_dxvk_img_hi = hi;
        g_dxvk_code_lo = clo; g_dxvk_code_hi = chi;
        return 1;
    }
    return 0;
}

int hp_dxvk_load_backend(const char *ver, const char *userdir, void *vk_gipa)
{
    if (g_dxvk) return 0;
    /* Parse the request explicitly, most specific first: "3.2.0"
     * (exact, before generic "3.2"), "3.1.0" (exact, before
     * generic "3.1"), "3.1.1",
     * "3.2.1", "2.7.0" (exact, before generic "2.7"), "2.7.1",
     * "2.6.2" (exact, before generic '2' -> 2.6.9),
     * "1.10 Mali"/"pan", "1.10.3-async",
     * "1.7.3", "1.7.2" and "1.5.5" must never fall through to a
     * default just because
     * of their first digit -- in particular "3.1.1" must be
     * matched BEFORE the 3.2.1/default branch below or it would
     * silently load 3.2.1, "2.7.1" before the generic '2' branch
     * or it would load 2.6.9, "1.10 Mali"/"pan" before the
     * generic 1.10 branch or it would load 1.10.3-async (and
     * "1.10.3-async" contains neither "pan" nor "Mali", so the
     * two 1.10 backends cannot collide), and
     * "1.7.3"/"1.7.2"/"1.5.5" before the 1.10/1.9 branches or
     * they would fall through to the
     * 3.2.1 default. Those matches are the full "1.7.3"/"173",
     * "1.7.2"/"172" and "1.5.5"/"155" only, never "1.7"/"1.5",
     * so the old backends cannot collide with each other.
     * Unknown/empty requests get the 6.0.4 definitive default,
     * 3.2.1 (fallback chain below still lands on 2.6.9 then
     * 1.9.2 if it cannot load; the [dxvk-loader] loaded line
     * names the backend that really ran, so a fallback never
     * masquerades as the requested 3.2.0/3.1.0/3.1.1/2.7.0/2.7.1/2.6.2/1.10 Mali/1.7.3/1.7.2/1.5.5). */
    const char *requested = "libhp_dxvk_321.so";
    if (ver && (strstr(ver, "3.2.0") || strstr(ver, "320")))
        /* Exact "3.2.0"/"320" FIRST: "3.2.0" contains "3.2", so
         * matching the generic 3.2.1 branch below first would
         * silently load the 3.2.1 default instead of 3.2.0. */
        requested = "libhp_dxvk_320.so";
    else if (ver && (strstr(ver, "3.1.0") || strstr(ver, "310")))
        /* Exact "3.1.0"/"310" before generic "3.1"/"311": "3.1.0"
         * contains "3.1", so matching the 3.1.1 branch below first
         * would silently load 3.1.1 instead of 3.1.0. */
        requested = "libhp_dxvk_310.so";
    else if (ver && (strstr(ver, "3.1") || strstr(ver, "311")))
        requested = "libhp_dxvk_311.so";
    else if (ver && (strstr(ver, "3.2") || strstr(ver, "321")))
        requested = "libhp_dxvk_321.so";
    else if (ver && (strstr(ver, "2.7.0") || strstr(ver, "270")))
        /* Exact "2.7.0"/"270" before generic "2.7"/"271": "2.7.0"
         * contains "2.7", so matching the 2.7.1 branch below first
         * would silently load 2.7.1 instead of 2.7.0. */
        requested = "libhp_dxvk_270.so";
    else if (ver && (strstr(ver, "2.7") || strstr(ver, "271")))
        requested = "libhp_dxvk_271.so";
    else if (ver && (strstr(ver, "2.6.2") || strstr(ver, "262")))
        /* Exact "2.6.2"/"262" before generic '2' below: "2.6.2"
         * starts with '2', so matching the 2.6.9 branch first
         * would silently load 2.6.9 instead of 2.6.2. "262" does
         * not collide with "269". */
        requested = "libhp_dxvk_262.so";
    else if (ver && (strstr(ver, "1.7.3") || strstr(ver, "173")))
        requested = "libhp_dxvk_173.so";
    else if (ver && (strstr(ver, "1.7.2") || strstr(ver, "172")))
        requested = "libhp_dxvk_172.so";
    else if (ver && (strstr(ver, "1.5.5") || strstr(ver, "155")))
        requested = "libhp_dxvk_155.so";
    else if (ver && (strstr(ver, "pan") || strstr(ver, "Pan") || strstr(ver, "Mali")))
        requested = "libhp_dxvk_pan.so";
    else if (ver && (strstr(ver, "1.10") || strstr(ver, "1103") || strstr(ver, "async1103")))
        requested = "libhp_dxvk_1103.so";
    else if (ver && (ver[0] == '2' || strstr(ver, "gpl") || strstr(ver, "269")))
        requested = "libhp_dxvk_269.so";
    else if (ver && (strstr(ver, "1.9") || strstr(ver, "192")))
        /* Explicit 1.9.2 must stay selectable: before 6.0.4 it
         * only worked by falling through to the old default. */
        requested = "libhp_dxvk_192.so";
    /* Candidates in order: requested, then 2.6.9, then 1.9.2 (deduplicated).
     * A candidate is only accepted after dlopen + dlsym + get_fn() all
     * validate; bind_host is called once, on the accepted backend only. */
    const char *order[3] = { requested, "libhp_dxvk_269.so", "libhp_dxvk_192.so" };
    const char *candidates[3];
    int ncand = 0;
    for (int i = 0; i < 3; i++) {
        int seen = 0;
        for (int j = 0; j < ncand; j++)
            if (!strcmp(candidates[j], order[i])) seen = 1;
        if (!seen) candidates[ncand++] = order[i];
    }
    w64_log("[dxvk-loader] requested backend '%s' -> %s (%d candidate(s) with fallback)",
            ver ? ver : "(null)", requested, ncand);

    const char *loaded_file = NULL;
    for (int i = 0; i < ncand && !g_dxvk; i++) {
        const char *file = candidates[i];
        if (i > 0)
            w64_log("[dxvk-loader] falling back to %s", file);
        void *dl = dlopen(file, RTLD_NOW | RTLD_LOCAL);
        if (!dl) {
            const char *err = dlerror();
            w64_log("[dxvk-loader] candidate %s failed: dlopen: %s",
                    file, err ? err : "unknown error");
            continue;
        }
        hp_dxvk_get_backend_fn get_fn =
            (hp_dxvk_get_backend_fn)dlsym(dl, "hp_dxvk_get_backend");
        if (!get_fn) {
            const char *err = dlerror();
            w64_log("[dxvk-loader] candidate %s failed: hp_dxvk_get_backend missing: %s",
                    file, err ? err : "unknown error");
            dlclose(dl);
            continue;
        }
        const hp_dxvk_backend_t *backend = get_fn();
        if (!backend || !backend->bind_host) {
            w64_log("[dxvk-loader] candidate %s failed: get_fn returned %s",
                    file, backend ? "backend without bind_host" : "NULL");
            dlclose(dl);
            continue;
        }
        g_dxvk = backend;
        g_dxvk_dl = dl;
        loaded_file = file;
    }
    if (!g_dxvk) {
        w64_log("[dxvk-loader] FATAL: no DXVK backend available (requested '%s')",
                ver ? ver : "(null)");
        return -1;
    }
    hp_host_api_t host;
    memset(&host, 0, sizeof host);
    host.userdir = userdir;
    host.log_line = host_log_line;
    host.dxvk_log = hp_dxvk_log;
    host.sem_create = hp_dxvk_sem_create;
    host.sem_release = hp_dxvk_sem_release;
    host.handle_close = hp_dxvk_handle_close;
    host.user32_mode = w64_user32_mode;
    host.qpc = w64_qpc;
    host.adpf_report_frame = host_adpf_report_frame;
    host.vk_gipa = vk_gipa;
    g_dxvk->bind_host(&host);
    if (g_dxvk->spike_set_thermal && g_spk_th_status >= 0)
        g_dxvk->spike_set_thermal(g_spk_th_status, g_spk_th_headroom, g_spk_th_cap);
    if (g_dxvk->spike_set_memory && g_spk_mem_trim >= 0)
        g_dxvk->spike_set_memory(g_spk_mem_trim, g_spk_mem_low);
    if (g_dxvk->spike_set_prefetch && g_spk_prefetch)
        g_dxvk->spike_set_prefetch(1);
    if (g_dxvk->code_anchor) dl_iterate_phdr(phdr_dxvk_cb, g_dxvk->code_anchor);
    w64_log("[dxvk-loader] loaded DXVK backend: %s from %s (requested '%s', code=%#llx..%#llx)",
            g_dxvk->name ? g_dxvk->name : "?", loaded_file ? loaded_file : "?",
            ver ? ver : "(null)",
            (unsigned long long)g_dxvk_code_lo, (unsigned long long)g_dxvk_code_hi);
    return 0;
}

const char *hp_dxvk_backend_name(void) { return (g_dxvk && g_dxvk->name) ? g_dxvk->name : "unloaded"; }
void *hp_wsi_set_window(void *anw) { return g_dxvk ? g_dxvk->wsi_set_window(anw) : NULL; }
int hp_wsi_has_window(void) { return g_dxvk ? g_dxvk->wsi_has_window() : 0; }
void hp_wsi_set_screen(uint32_t w, uint32_t h) { if (g_dxvk) g_dxvk->wsi_set_screen(w, h); }
void hp_wsi_set_hz(uint32_t hz) { if (g_dxvk) g_dxvk->wsi_set_hz(hz); }
void hp_wsi_pause(int paused, int wait_ms) { if (g_dxvk) g_dxvk->wsi_pause(paused, wait_ms); }
void hp_dxvk_save_pipeline_cache(void) { if (g_dxvk && g_dxvk->save_pipeline_cache) g_dxvk->save_pipeline_cache(); }
unsigned long hp_present_count(void) { return g_dxvk ? g_dxvk->present_count() : 0; }
int hp_frame_median_ms10(void)
{ return (g_dxvk && g_dxvk->frame_median_ms10) ? g_dxvk->frame_median_ms10() : 0; }
/* Superlog: tracked D3D resource live/peak bytes from the plugin
 * (hp_reslog_report's counters; weak symbol would bind NULL). */
int hp_superlog_reslog_totals(int64_t *live_bytes, int64_t *peak_bytes)
{
    if (!g_dxvk || !g_dxvk->reslog_totals) return 0;
    g_dxvk->reslog_totals(live_bytes, peak_bytes);
    return 1;
}
void hp_spike_add(int cat, uint64_t us, uint64_t bytes)
{ if (g_dxvk && g_dxvk->spike_add) g_dxvk->spike_add(cat, us, bytes); }
void hp_spike_set_thermal(int status, int headroom_milli, int effective_cap)
{
    g_spk_th_status = status; g_spk_th_headroom = headroom_milli; g_spk_th_cap = effective_cap;
    if (g_dxvk && g_dxvk->spike_set_thermal) g_dxvk->spike_set_thermal(status, headroom_milli, effective_cap);
}
void hp_spike_set_memory(int trim_level, int low_memory)
{
    g_spk_mem_trim = trim_level; g_spk_mem_low = low_memory;
    if (g_dxvk && g_dxvk->spike_set_memory) g_dxvk->spike_set_memory(trim_level, low_memory);
}
void hp_spike_set_prefetch(int active)
{
    g_spk_prefetch = active;
    if (g_dxvk && g_dxvk->spike_set_prefetch) g_dxvk->spike_set_prefetch(active);
}
/* Strong main-library definition: satisfies core.c's weak reference
 * and forwards into the plugin (see hp_dxvk_api.h). */
void hp_stutter_add_susp(uint64_t us)
{ if (g_dxvk && g_dxvk->stutter_add_susp) g_dxvk->stutter_add_susp(us); }

static int hp_native_classify(void *self, uint64_t fn) { return g_dxvk ? g_dxvk->native_classify(self, fn) : 1; }
static int32_t hp_native_desc_call(int kind, void *self, uint64_t fn, void *out) { return g_dxvk ? g_dxvk->native_desc_call(kind, self, fn, out) : -1; }
static uint64_t hp_native_trace(int kind, uint64_t fn, const uint64_t *a) { return g_dxvk ? g_dxvk->native_trace(kind, fn, a) : 0; }
static int32_t hp_native_present(int kind, void *self, uint64_t fn, uint32_t sync, uint32_t flags, const void *params) { return g_dxvk ? g_dxvk->native_present(kind, self, fn, sync, flags, params) : -1; }
static int32_t hp_d3d11_create_device(void *adapter, uint32_t driver, uint32_t flags, const void *levels, uint32_t nlevels,
                                      uint32_t sdk, void **device, void *level, void **context) {
    return g_dxvk ? g_dxvk->d3d11_create_device(adapter, driver, flags, levels, nlevels, sdk, device, level, context) : -1;
}
static int32_t hp_dxgi_create_factory(uint32_t flags, const void *riid, void **out) {
    return g_dxvk ? g_dxvk->dxgi_create_factory(flags, riid, out) : -1;
}
#else
int hp_native_classify(void *self, uint64_t fn);                       /* gfx/hp_d3d11.cpp */
int32_t hp_native_desc_call(int kind, void *self, uint64_t fn, void *out);
uint64_t hp_native_trace(int kind, uint64_t fn, const uint64_t *a);
int32_t hp_native_present(int kind, void *self, uint64_t fn, uint32_t sync, uint32_t flags, const void *params);
int32_t hp_d3d11_create_device(void *adapter, uint32_t driver, uint32_t flags, const void *levels, uint32_t nlevels,
                               uint32_t sdk, void **device, void *level, void **context);
int32_t hp_dxgi_create_factory(uint32_t flags, const void *riid, void **out);
/* Host build: hp_spike_* are defined in gfx/hp_d3d11.cpp, same binary. */
void hp_reslog_totals(int64_t *live_bytes, int64_t *peak_bytes);
int hp_superlog_reslog_totals(int64_t *live_bytes, int64_t *peak_bytes)
{
    hp_reslog_totals(live_bytes, peak_bytes);
    return 1;
}
void hp_spike_add(int cat, uint64_t us, uint64_t bytes);
void hp_spike_set_thermal(int status, int headroom_milli, int effective_cap);
void hp_spike_set_memory(int trim_level, int low_memory);
void hp_spike_set_prefetch(int active);
#endif

/* NK_* base kinds; mirror in gfx/hp_d3d11.cpp (classify) and the
 * bucket map in hp_superlog.h. Kind encoding (16 bits, packed
 * into the kfast cache): low byte = base kind; high byte =
 * superlog subclass for NK_REG4/REG8/GENERIC, or the vtable slot
 * index for dedup kinds 22..26/29..33/35/36 (10107, audit H1 --
 * classify encodes it, com_dedup_key folds it into the dedup
 * cache key; hp_sl_com_bucket ignores the high byte for dedup
 * bases). 10104 dedup kinds 22..28 are
 * reg4-shaped calls (this + <=3 args) whose forwarding may be
 * skipped when the exact argument tuple repeats (see
 * hp_boundary.h for the safety argument and exclusions). */
enum { NK_UNKNOWN = 0, NK_GENERIC, NK_CLEAR_DSV, NK_SET_MINLOD, NK_GET_MINLOD, NK_PRESENT, NK_PRESENT1, NK_CREATE_SC, NK_CREATE_SC_HWND, NK_RESIZE_BUFFERS, NK_REG4, NK_REG8, NK_RESIZE_TARGET, NK_SET_FULLSCREEN, NK_DESC_FIRST = 16,
       NK_DEDUP_1 = 22,    /* (this, ptr/enum): IASetInputLayout, IASetPrimitiveTopology, RSSetState */
       NK_DEDUP_2 = 23,    /* (this, ptr, value): OMSetDepthStencilState, SetPredication */
       NK_DEDUP_3 = 24,    /* (this, ptr, fmt, offset): IASetIndexBuffer */
       NK_DEDUP_SHADER = 25, /* (this, shader, instances, count): *SetShader, skip only count==0 */
       NK_DEDUP_BLEND = 26,  /* (this, state, factor[4]*, mask): OMSetBlendState, factor compared by content */
       NK_STATE_RESET = 27,  /* ClearState / ExecuteCommandList / FinishCommandList / SwapDeviceContextState / SOSetTargets: forward + invalidate ctx (scalar + array) */
       NK_RELEASE = 28,      /* IUnknown::Release: forward; result 0 invalidates entries naming the object */
       /* 10105 array-setter dedup (hp_boundary.h section 4) */
       NK_DEDUP_ARR = 29,    /* (this, start, count, ptr-array): *SetSamplers (gen 0) */
       NK_DEDUP_RT = 30,     /* (this, count, views-array, dsv): OMSetRenderTargets (gen_rt) */
       NK_DEDUP_VP = 31,     /* (this, count, viewports[24B]): RSSetViewports, count <= 4 (gen 0) */
       NK_DEDUP_SCISSOR = 32,/* (this, count, rects[16B]): RSSetScissorRects, count <= 4 (gen 0) */
       NK_DEDUP_VB = 33,     /* (this, start, count, buffers, strides, offsets): IASetVertexBuffers, reg8 shape (gen 0) */
       NK_HAZARD = 34,       /* CSSetUnorderedAccessViews / OMSetRenderTargetsAndUnorderedAccessViews: forward + bump gen_srv and gen_rt, reg8 shape */
       NK_DEDUP_SRV = 35,    /* *SetShaderResources: NK_DEDUP_ARR shape (gen_srv) */
       NK_DEDUP_CB = 36,     /* *SetConstantBuffers: NK_DEDUP_ARR shape (gen 0, CB class) */
       NK_CB1 = 37 };        /* *SetConstantBuffers1: forward + drop ctx CB-class entries, reg8 shape */

/* ---- the native image: code range (call targets) and whole range (vtables) ---- */
static uint64_t g_code_lo, g_code_hi, g_img_lo, g_img_hi;
static int phdr_cb(struct dl_phdr_info *info, size_t size, void *data)
{
    (void)size;
    uint64_t me = (uint64_t)(uintptr_t)data;
    uint64_t lo = ~0ull, hi = 0, clo = ~0ull, chi = 0;
    for (int i = 0; i < info->dlpi_phnum; i++) {
        const ElfW(Phdr) *p = &info->dlpi_phdr[i];
        if (p->p_type != PT_LOAD) continue;
        uint64_t a = info->dlpi_addr + p->p_vaddr, b = a + p->p_memsz;
        if (a < lo) lo = a;
        if (b > hi) hi = b;
        if (p->p_flags & PF_X) { if (a < clo) clo = a; if (b > chi) chi = b; }
    }
    if (me >= clo && me < chi) { g_img_lo = lo; g_img_hi = hi; g_code_lo = clo; g_code_hi = chi; return 1; }
    return 0;
}
static void range_init(void)
{
    dl_iterate_phdr(phdr_cb, (void *)(uintptr_t)&range_init);
    if (!g_code_hi) w64_fatal(NULL, "native_call: own image not found");
}
int w64_native_code(uint64_t va)
{
    if (!g_code_hi) range_init();
    /* lifted guest code never shares addresses with the host image or loaded DXVK plugin */
    if (va >= g_code_lo && va < g_code_hi) return 1;
#ifdef __ANDROID__
    if (g_dxvk_code_hi && va >= g_dxvk_code_lo && va < g_dxvk_code_hi) return 1;
#endif
    return 0;
}
int w64_native_image(uint64_t va)
{
    if (!g_code_hi) range_init();
    if (va >= g_img_lo && va < g_img_hi) return 1;
#ifdef __ANDROID__
    if (g_dxvk_img_hi && va >= g_dxvk_img_lo && va < g_dxvk_img_hi) return 1;
#endif
    return 0;
}

/* ---- method address -> kind, filled on first call ---- */
#define KBITS 14
static struct { uint64_t key; int kind; } g_kinds[1 << KBITS];
static pthread_mutex_t g_kmu = PTHREAD_MUTEX_INITIALIZER;
/* Non-TLS tear-free 512-entry L1 direct-mapped cache: packs 48-bit code VA + 16-bit kind into
 * a single atomic uint64_t (zero TLSDESC overhead, zero lock, zero torn reads across threads). */
#define KFAST_N 512
#define KFAST_VA_MASK 0x0000FFFFFFFFFFFFull
static uint64_t g_kfast[KFAST_N];
extern volatile int g_w64_prof_enabled;
extern uint64_t g_w64_com_calls;

static inline int kind_of(CPU *c, uint64_t fn)
{
    uint32_t ci = (uint32_t)((fn >> 4) ^ (fn >> 11)) & (KFAST_N - 1);
    uint64_t ent = __atomic_load_n(&g_kfast[ci], __ATOMIC_RELAXED);
    if (__builtin_expect((ent & KFAST_VA_MASK) == fn && ent != 0, 1))
        return (int)(ent >> 48);
    uint32_t h = (uint32_t)((fn * 0x9E3779B97F4A7C15ull) >> (64 - KBITS));
    for (uint32_t k = 0; k < (1u << KBITS); k++, h = (h + 1) & ((1u << KBITS) - 1)) {
        uint64_t key = __atomic_load_n(&g_kinds[h].key, __ATOMIC_ACQUIRE);
        if (key == fn) {
            int kd = g_kinds[h].kind;
            if ((fn >> 48) == 0)
                __atomic_store_n(&g_kfast[ci], fn | ((uint64_t)(uint32_t)kd << 48), __ATOMIC_RELAXED);
            return kd;
        }
        if (!key) break;
    }
    /* first call of this method: `this` is the object it is called on */
    int kind = NK_GENERIC;
    void *self = (void *)(uintptr_t)c->rcx;
    if (self && c->rcx > 0x10000 && w64_native_image(rd64(c->rcx))) kind = hp_native_classify(self, fn);
    if (kind <= 0) kind = NK_GENERIC;
    pthread_mutex_lock(&g_kmu);
    h = (uint32_t)((fn * 0x9E3779B97F4A7C15ull) >> (64 - KBITS));
    for (uint32_t k = 0; k < (1u << KBITS); k++, h = (h + 1) & ((1u << KBITS) - 1)) {
        if (g_kinds[h].key == fn) break;
        if (!g_kinds[h].key) {
            g_kinds[h].kind = kind;
            __atomic_store_n(&g_kinds[h].key, fn, __ATOMIC_RELEASE);
            break;
        }
    }
    pthread_mutex_unlock(&g_kmu);
    if ((fn >> 48) == 0)
        __atomic_store_n(&g_kfast[ci], fn | ((uint64_t)(uint32_t)kind << 48), __ATOMIC_RELAXED);
    if (kind != NK_GENERIC && w64_trace) w64_log("[native] %#llx kind %d", (unsigned long long)fn, kind);
    return kind;
}

typedef uint64_t (*ncall4_t)(uint64_t, uint64_t, uint64_t, uint64_t);
typedef uint64_t (*ncall8_t)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
typedef uint64_t (*ncall_t)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
                            uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);

/* ---- 10104 COM redundant-setter dedup (HP_COM_DEDUP=0 off) ----
 * Only the scalar/pointer setters classified NK_DEDUP_* in
 * gfx/hp_d3d11.cpp can skip; every other COM call forwards
 * exactly as before. Array setters (SRV/CB/samplers/VB/RT/
 * viewports/scissors) have their own content-keyed cache
 * below (10105). Invalidation: NK_STATE_RESET (incl.
 * SwapDeviceContextState, SOSetTargets) drops the context's
 * scalar and array entries,
 * NK_RELEASE to zero drops entries naming the destroyed object
 * as context or bound argument (ABA guard). A bound object
 * cannot be destroyed while it is still the last-set value
 * without one of those events (DXVK holds a reference while
 * bound; unbinding goes through another set / ClearState /
 * context destruction), so a hit means DXVK already holds
 * exactly this state. */
static hp_bnd_com_cache_t g_com_dedup;
static pthread_mutex_t g_com_dedup_mu = PTHREAD_MUTEX_INITIALIZER;
static _Atomic int g_com_dedup_on = -1;
static _Atomic uint64_t g_com_dedup_skipped, g_com_dedup_forwarded;
static _Atomic uint64_t g_com_arr_skipped, g_com_arr_forwarded;
/* 10107 (audit M1): record epoch + opt-in trylock record path.
 * Default OFF (blocking record, exactly the 10104 behaviour);
 * HP_COM_DEDUP_TRYLOCK=1 exactly opts in. When opted in, a
 * NORMAL record that cannot take the writer mutex immediately
 * is dropped AND the epoch bumps, so the stale entry it would
 * have replaced can never hit afterwards (state has moved on;
 * dropping the record alone would leave that stale hit live).
 * A POISON record (shader class instances) always blocks: it
 * exists precisely so a later count==0 call cannot hit the
 * pre-instances state. No ms gain is claimed; the dropped-record
 * counter in the log is the measurement, per the ms criterion. */
static _Atomic uint64_t g_com_dedup_epoch;
static _Atomic int g_com_dedup_trylock_on = -1;
static _Atomic uint64_t g_com_dedup_dropped;
static int com_dedup_trylock_enabled(void)
{
    int v = atomic_load_explicit(&g_com_dedup_trylock_on,
                                 memory_order_relaxed);
    if (__builtin_expect(v < 0, 0)) {
        v = hp_sched_env_on(getenv("HP_COM_DEDUP_TRYLOCK"));
        int expected = -1;
        if (atomic_compare_exchange_strong_explicit(
                &g_com_dedup_trylock_on, &expected, v,
                memory_order_relaxed, memory_order_relaxed))
            w64_log("[com-dedup] trylock record %s (default off/blocking; HP_COM_DEDUP_TRYLOCK=1 opts in, poison always blocks)",
                    v ? "on" : "off");
        else
            v = expected;
    }
    return v;
}
/* Batched telemetry for the COM dedup hot path: the skipped/forwarded
 * counters used to be a global atomic RMW on a shared cache line on every
 * hit (millions per frame on the 10105 log). Each thread now accumulates
 * in TLS and flushes to the global counter once per COM_TELEM_BATCH
 * events; the 0xFFFFF log cadence and the reported totals are kept. */
#define COM_TELEM_BATCH 1024u
/* One TLS block for the four counters: on Android (-fPIC) each separate
 * __thread variable costs its own TLSDESC resolver call per access. */
static __thread struct {
    uint32_t dedup_skip, dedup_fwd;
    uint32_t arr_skip, arr_fwd;
} com_tls;
static inline void com_dedup_flush_fwd(void)
{
    if (com_tls.dedup_fwd) {
        atomic_fetch_add_explicit(&g_com_dedup_forwarded, com_tls.dedup_fwd,
                                  memory_order_relaxed);
        com_tls.dedup_fwd = 0;
    }
}
static inline void com_arr_flush_fwd(void)
{
    if (com_tls.arr_fwd) {
        atomic_fetch_add_explicit(&g_com_arr_forwarded, com_tls.arr_fwd,
                                  memory_order_relaxed);
        com_tls.arr_fwd = 0;
    }
}
/* Dedup cache key: method address plus vtable slot (kind high
 * byte) in the top byte, which no host code address uses. Two
 * distinct methods therefore never share an entry, even if the
 * linker folded them to one address (audit H1); classify also
 * downgrades a folded dedup method to plain forwarding. */
static uint64_t com_dedup_key(int kind, uint64_t fn)
{
    return fn | ((uint64_t)(uint32_t)(kind >> 8) << 56);
}

static int com_dedup_enabled(void)
{
    int v = atomic_load_explicit(&g_com_dedup_on, memory_order_relaxed);
    if (__builtin_expect(v < 0, 0)) {
        const char *e = getenv("HP_COM_DEDUP");
        int want = !(e && *e && atoi(e) == 0);
        int expected = -1;
        if (atomic_compare_exchange_strong_explicit(
                &g_com_dedup_on, &expected, want,
                memory_order_relaxed, memory_order_relaxed)) {
            w64_log("[com-dedup] redundant state setters %s (HP_COM_DEDUP=0 forwards every call)",
                    want ? "on" : "off");
            v = want;
        } else {
            v = expected;
        }
    }
    return v;
}
/* Normalise (x, y, z) = args 1..3 into the stored tuple. Returns
 * 0 when this call shape must never skip (shader class instances
 * present: contents behind the pointer can change). */
static int com_dedup_tuple(int base, uint64_t x, uint64_t y, uint64_t z,
                           uint64_t *a, uint64_t *b, uint64_t *c,
                           uint32_t factor[4], const uint32_t **factor_out)
{
    *factor_out = NULL;
    switch (base) {
    case NK_DEDUP_1: *a = x; *b = 0; *c = 0; return 1;
    case NK_DEDUP_2: *a = x; *b = y; *c = 0; return 1;
    case NK_DEDUP_3: *a = x; *b = y; *c = z; return 1;
    case NK_DEDUP_SHADER:
        if (z != 0) return 0;   /* class instances: never skip */
        *a = x; *b = 0; *c = 0; /* instances ptr ignored at count 0 */
        return 1;
    case NK_DEDUP_BLEND: {
        *a = x; *b = z; *c = 0;
        if (y) memcpy(factor, (const void *)(uintptr_t)y, 16);
        else { uint32_t one = 0x3F800000u; /* NULL factor = {1,1,1,1} */
               factor[0] = factor[1] = factor[2] = factor[3] = one; }
        *factor_out = factor;
        return 1;
    }
    default: return 0;
    }
}
/* Single-parse scalar dedup call: parses the tuple once (no second
 * guest memcpy for NK_DEDUP_BLEND), keeps stack locals out of
 * w64_native_call_fast_r, and collapses skip+record into one call. */
static __attribute__((noinline)) uint64_t com_dedup_call4(
    int kind, uint64_t fn, uint64_t self,
    uint64_t x, uint64_t y, uint64_t z)
{
    uint64_t a, b, c;
    uint32_t factor[4];
    const uint32_t *fp;
    uint64_t key = com_dedup_key(kind, fn);
    int ok = com_dedup_tuple(HP_SL_KIND_BASE(kind), x, y, z,
                             &a, &b, &c, factor, &fp);
    if (ok && hp_bnd_com_hit(&g_com_dedup, self, key,
                             atomic_load_explicit(&g_com_dedup_epoch,
                                                  memory_order_relaxed),
                             a, b, c, fp)) {
        if (__builtin_expect(++com_tls.dedup_skip >= COM_TELEM_BATCH, 0)) {
            uint64_t add = com_tls.dedup_skip;
            uint64_t n = atomic_fetch_add_explicit(&g_com_dedup_skipped, add,
                                                   memory_order_relaxed) + add;
            com_tls.dedup_skip = 0;
            if (((n - add) >> 20) != (n >> 20)) {
                com_dedup_flush_fwd();
                w64_log("[com-dedup] skipped %llu redundant setters, forwarded %llu (HP_COM_DEDUP=0 off)",
                        (unsigned long long)n,
                        (unsigned long long)atomic_load_explicit(
                            &g_com_dedup_forwarded, memory_order_relaxed));
            }
        }
        return 0; /* void setter: rax is undefined for the guest */
    }
    uint64_t res = ((ncall4_t)(uintptr_t)fn)(self, x, y, z);
    if (__builtin_expect(++com_tls.dedup_fwd >= COM_TELEM_BATCH, 0))
        com_dedup_flush_fwd();
    int poison = !ok;
    if (poison) {
        /* Unskippable shape (shader instances): poison the slot so
         * a later count==0 call cannot hit the pre-instances state
         * without forwarding once. Never dropped (audit M1). */
        a = x; b = ~0ull; c = z; fp = NULL;
    }
    int locked = 0;
    if (!poison && com_dedup_trylock_enabled()) {
        if (pthread_mutex_trylock(&g_com_dedup_mu) != 0) {
            /* Dropped normal record: bump the epoch so the stale
             * entry this record would have replaced cannot hit. */
            atomic_fetch_add_explicit(&g_com_dedup_epoch, 1,
                                      memory_order_relaxed);
            uint64_t n = atomic_fetch_add_explicit(
                             &g_com_dedup_dropped, 1,
                             memory_order_relaxed) + 1;
            if ((n & 0xFFFFFu) == 0)
                w64_log("[com-dedup] trylock dropped %llu records (epoch bumped each time; HP_COM_DEDUP_TRYLOCK=1 opt-in)",
                        (unsigned long long)n);
            return res;
        }
        locked = 1;
    }
    if (!locked)
        pthread_mutex_lock(&g_com_dedup_mu);
    hp_bnd_com_store(&g_com_dedup, self, key,
                     atomic_load_explicit(&g_com_dedup_epoch,
                                          memory_order_relaxed),
                     a, b, c, fp);
    pthread_mutex_unlock(&g_com_dedup_mu);
    return res;
}
static hp_bnd_com_arr_cache_t g_com_dedup_arr;
static void com_dedup_invalidate_ctx(uint64_t self)
{
    pthread_mutex_lock(&g_com_dedup_mu);
    hp_bnd_com_invalidate_ctx(&g_com_dedup, self);
    hp_bnd_com_arr_invalidate_ctx(&g_com_dedup_arr, self);
    pthread_mutex_unlock(&g_com_dedup_mu);
}
static void com_dedup_invalidate_obj(uint64_t obj)
{
    pthread_mutex_lock(&g_com_dedup_mu);
    hp_bnd_com_invalidate_obj(&g_com_dedup, obj);
    hp_bnd_com_arr_invalidate_obj(&g_com_dedup_arr, obj);
    pthread_mutex_unlock(&g_com_dedup_mu);
}

/* ---- 10105 array-setter dedup (10106: opt-in HP_COM_DEDUP_ARR=1;
 * unset/0 forwards every array set, the 10104 behaviour. The
 * 10105 log skipped 1,048,576 setters yet heavy p50 rose with
 * no isolated proof of lower ms, so it does not stay default) ----
 * Tuple = array contents copied from guest memory (count
 * capped, zero-padded); see hp_boundary.h section 4 for the
 * directional hazard-generation rule: SRV entries carry
 * gen_srv, RT entries gen_rt, CB/sampler/VB/viewport/scissor
 * gen 0. A forwarded SRV set bumps gen_rt only, a forwarded
 * RT set gen_srv only, a UAV set (NK_HAZARD) both -- so
 * repeated VS+PS SRV sets hit instead of evicting each other.
 * A forwarded *SetConstantBuffers1 (NK_CB1) drops the
 * context's CB-class entries. */
static _Atomic int g_com_dedup_arr_on = -1;
#define COM_GEN_N 64u
static struct { _Atomic uint64_t ctx, gen_srv, gen_rt; } g_com_gen[COM_GEN_N];

static int com_dedup_arr_enabled(void)
{
    if (!com_dedup_enabled()) return 0;
    int v = atomic_load_explicit(&g_com_dedup_arr_on, memory_order_relaxed);
    if (__builtin_expect(v < 0, 0)) {
        int want = hp_sched_env_on(getenv("HP_COM_DEDUP_ARR"));
        int expected = -1;
        if (atomic_compare_exchange_strong_explicit(
                &g_com_dedup_arr_on, &expected, want,
                memory_order_relaxed, memory_order_relaxed)) {
            w64_log("[com-dedup] array setters %s (default off; HP_COM_DEDUP_ARR=1 opts in)",
                    want ? "on" : "off");
            v = want;
        } else {
            v = expected;
        }
    }
    return v;
}
static uint32_t com_gen_idx(uint64_t ctx)
{
    return (uint32_t)(((ctx >> 4) * 0x9E3779B97F4A7C15ull) >> 58) & (COM_GEN_N - 1);
}
static uint32_t com_cls_of(int base)
{
    switch (base) {
    case NK_DEDUP_CB:  return HP_BND_CLS_CB;
    case NK_DEDUP_SRV: return HP_BND_CLS_SRV;
    case NK_DEDUP_RT:  return HP_BND_CLS_RT;
    default:           return HP_BND_CLS_NONE; /* sampler/VB/VP/scissor */
    }
}
/* Generation to check an entry of this class against. Gen-0
 * classes never touch the table. Unknown/collided context
 * returns ~0: entries recorded under a real gen never match,
 * and the record path claims the slot. */
static uint64_t com_gen_for(uint64_t ctx, uint32_t cls)
{
    if (cls != HP_BND_CLS_SRV && cls != HP_BND_CLS_RT) return 0;
    uint32_t i = com_gen_idx(ctx);
    if (atomic_load_explicit(&g_com_gen[i].ctx, memory_order_relaxed) != ctx)
        return ~0ull;
    return atomic_load_explicit(cls == HP_BND_CLS_SRV
                                    ? &g_com_gen[i].gen_srv
                                    : &g_com_gen[i].gen_rt,
                                memory_order_relaxed);
}
/* A set of this class was forwarded (hp_bnd_gen_forwarded in
 * atomics): claim the slot, bump the opposite side's gen,
 * return the gen to record this entry under. */
static uint64_t com_gen_forwarded(uint64_t ctx, uint32_t cls)
{
    if (cls != HP_BND_CLS_SRV && cls != HP_BND_CLS_RT) return 0;
    uint32_t i = com_gen_idx(ctx);
    atomic_store_explicit(&g_com_gen[i].ctx, ctx, memory_order_relaxed);
    atomic_fetch_add_explicit(cls == HP_BND_CLS_SRV
                                  ? &g_com_gen[i].gen_rt
                                  : &g_com_gen[i].gen_srv,
                              1, memory_order_relaxed);
    return atomic_load_explicit(cls == HP_BND_CLS_SRV
                                    ? &g_com_gen[i].gen_srv
                                    : &g_com_gen[i].gen_rt,
                                memory_order_relaxed);
}
/* Forwarded UAV set (NK_HAZARD): may have hazard-unbound both
 * SRV and RT binds, so both generations move. */
static void com_gen_bump_uav(uint64_t ctx)
{
    uint32_t i = com_gen_idx(ctx);
    atomic_store_explicit(&g_com_gen[i].ctx, ctx, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_com_gen[i].gen_srv, 1,
                              memory_order_relaxed);
    atomic_fetch_add_explicit(&g_com_gen[i].gen_rt, 1,
                              memory_order_relaxed);
}
/* Forwarded *SetConstantBuffers1: plain-CB tuples cannot see
 * the CB1 window state, so CB-class entries of this context
 * drop; every other class keeps hitting. */
static void com_dedup_invalidate_cb(uint64_t self)
{
    pthread_mutex_lock(&g_com_dedup_mu);
    hp_bnd_com_arr_invalidate_class(&g_com_dedup_arr, self,
                                    HP_BND_CLS_CB);
    pthread_mutex_unlock(&g_com_dedup_mu);
}
/* Normalise one array-setter call into (start, count, elems,
 * aux). args = guest args 1..5 (x, y, z, w, v). Returns 0 for
 * shapes that must never skip (count over cap, required array
 * pointer NULL): caller forwards and poisons the slot. */
static int com_arr_tuple(int base, const uint64_t args[5],
                         uint64_t *start, uint32_t *count,
                         uint64_t elems[HP_BND_COM_ARR_ELEMS],
                         uint64_t aux[HP_BND_COM_ARR_ELEMS])
{
    memset(elems, 0, sizeof(uint64_t) * HP_BND_COM_ARR_ELEMS);
    memset(aux, 0, sizeof(uint64_t) * HP_BND_COM_ARR_ELEMS);
    uint32_t n;
    switch (base) {
    case NK_DEDUP_ARR: /* (start, count, ptrs): samplers */
    case NK_DEDUP_CB:
    case NK_DEDUP_SRV:
        *start = (uint32_t)args[0];
        n = (uint32_t)args[1];
        if (n > HP_BND_COM_ARR_ELEMS) return 0;
        *count = n;
        if (args[2]) /* NULL array = unbind all (D3D11) */
            memcpy(elems, (const void *)(uintptr_t)args[2],
                   sizeof(uint64_t) * n);
        return 1;
    case NK_DEDUP_RT: /* (count, views, dsv) */
        *start = args[2];
        n = (uint32_t)args[0];
        if (n > HP_BND_COM_ARR_ELEMS) return 0;
        *count = n;
        if (args[1])
            memcpy(elems, (const void *)(uintptr_t)args[1],
                   sizeof(uint64_t) * n);
        return 1;
    case NK_DEDUP_VP: { /* (count, viewports 24B each), count <= 4 */
        *start = 0;
        n = (uint32_t)args[0];
        if (n > 4) return 0;
        if (n && !args[1]) return 0;
        *count = n;
        uint64_t buf[12] = { 0 };
        if (n) memcpy(buf, (const void *)(uintptr_t)args[1], 24u * n);
        memcpy(elems, buf, sizeof(uint64_t) * 8);
        memcpy(aux, buf + 8, sizeof(uint64_t) * 4);
        return 1;
    }
    case NK_DEDUP_SCISSOR: /* (count, rects 16B each), count <= 4 */
        *start = 0;
        n = (uint32_t)args[0];
        if (n > 4) return 0;
        if (n && !args[1]) return 0;
        *count = n;
        if (n) memcpy(elems, (const void *)(uintptr_t)args[1], 16u * n);
        return 1;
    case NK_DEDUP_VB: { /* (start, count, buffers, strides, offsets) */
        *start = (uint32_t)args[0];
        n = (uint32_t)args[1];
        if (n > HP_BND_COM_ARR_ELEMS) return 0;
        if (n && (!args[3] || !args[4])) return 0;
        *count = n;
        if (args[2])
            memcpy(elems, (const void *)(uintptr_t)args[2],
                   sizeof(uint64_t) * n);
        if (n) {
            const uint32_t *st = (const uint32_t *)(uintptr_t)args[3];
            const uint32_t *of = (const uint32_t *)(uintptr_t)args[4];
            for (uint32_t i = 0; i < n; i++)
                aux[i] = (uint64_t)st[i] | ((uint64_t)of[i] << 32);
        }
        return 1;
    }
    default:
        return 0;
    }
}
static inline int com_arr_skip_hit(uint64_t key, uint64_t self, int base,
                                   uint64_t start, uint32_t count,
                                   const uint64_t elems[HP_BND_COM_ARR_ELEMS],
                                   const uint64_t aux[HP_BND_COM_ARR_ELEMS])
{
    if (!hp_bnd_com_arr_hit(&g_com_dedup_arr, self, key, start,
                            com_gen_for(self, com_cls_of(base)),
                            count, elems, aux))
        return 0;
    if (__builtin_expect(++com_tls.arr_skip >= COM_TELEM_BATCH, 0)) {
        uint64_t add = com_tls.arr_skip;
        uint64_t n = atomic_fetch_add_explicit(&g_com_arr_skipped, add,
                                               memory_order_relaxed) + add;
        com_tls.arr_skip = 0;
        if (((n - add) >> 20) != (n >> 20)) {
            com_arr_flush_fwd();
            w64_log("[com-dedup] array skipped %llu redundant setters, forwarded %llu (HP_COM_DEDUP_ARR=1 opt-in)",
                    (unsigned long long)n,
                    (unsigned long long)atomic_load_explicit(
                        &g_com_arr_forwarded, memory_order_relaxed));
        }
    }
    return 1;
}
static inline void com_arr_record_parsed(uint64_t key, uint64_t self, int base,
                                         int ok, uint64_t start, uint32_t count,
                                         const uint64_t elems[HP_BND_COM_ARR_ELEMS],
                                         const uint64_t aux[HP_BND_COM_ARR_ELEMS])
{
    if (__builtin_expect(++com_tls.arr_fwd >= COM_TELEM_BATCH, 0))
        com_arr_flush_fwd();
    /* Forwarded SRV/RT bind may have hazard-unbound the other
     * side inside DXVK: bump that side's gen, record own tuple
     * under own gen (0 for CB/sampler/VB/VP/scissor). A poison
     * shape still bumps: the call was forwarded either way. */
    uint32_t cls = com_cls_of(base);
    uint64_t gen = com_gen_forwarded(self, cls);
    if (!ok) { count = ~0u; elems = NULL; aux = NULL; }
    pthread_mutex_lock(&g_com_dedup_mu);
    hp_bnd_com_arr_store(&g_com_dedup_arr, self, key, start, gen,
                         cls, count, elems, aux);
    pthread_mutex_unlock(&g_com_dedup_mu);
}
/* Single-parse array dedup helpers (opt-in HP_COM_DEDUP_ARR=1): keep
 * the 128 B tuple buffers and aargs[5] off w64_native_call_fast_r's
 * stack frame and avoid zeroing/copying guest arrays twice per call. */
static __attribute__((noinline)) uint64_t com_arr_call4(
    int kind, uint64_t fn, uint64_t self,
    uint64_t x, uint64_t y, uint64_t z)
{
    uint64_t args[5] = { x, y, z, 0, 0 };
    uint64_t start = 0, elems[HP_BND_COM_ARR_ELEMS], aux[HP_BND_COM_ARR_ELEMS];
    uint32_t count = ~0u;
    int base = HP_SL_KIND_BASE(kind);
    uint64_t key = com_dedup_key(kind, fn);
    int ok = com_arr_tuple(base, args, &start, &count, elems, aux);
    if (ok && com_arr_skip_hit(key, self, base, start, count, elems, aux))
        return 0;
    uint64_t res = ((ncall4_t)(uintptr_t)fn)(self, x, y, z);
    com_arr_record_parsed(key, self, base, ok, start, count, elems, aux);
    return res;
}
static __attribute__((noinline)) uint64_t com_arr_call8(
    int kind, uint64_t fn, uint64_t self,
    uint64_t x, uint64_t y, uint64_t z, uint64_t sp)
{
    uint64_t s4 = rd64(sp + 0x28), s5 = rd64(sp + 0x30);
    uint64_t args[5] = { x, y, z, s4, s5 };
    uint64_t start = 0, elems[HP_BND_COM_ARR_ELEMS], aux[HP_BND_COM_ARR_ELEMS];
    uint32_t count = ~0u;
    int base = HP_SL_KIND_BASE(kind);
    uint64_t key = com_dedup_key(kind, fn);
    int ok = com_arr_tuple(base, args, &start, &count, elems, aux);
    if (ok && com_arr_skip_hit(key, self, base, start, count, elems, aux))
        return 0;
    uint64_t res = ((ncall8_t)(uintptr_t)fn)(self, x, y, z, s4, s5,
                                             rd64(sp + 0x38), rd64(sp + 0x40));
    com_arr_record_parsed(key, self, base, ok, start, count, elems, aux);
    return res;
}
static int com_dedup_base(int base)
{
    return base >= NK_DEDUP_1 && base <= NK_DEDUP_BLEND;
}
static int com_arr_base(int base) /* reg4-shaped array setters */
{
    return base == NK_DEDUP_ARR || base == NK_DEDUP_RT ||
           base == NK_DEDUP_VP || base == NK_DEDUP_SCISSOR ||
           base == NK_DEDUP_SRV || base == NK_DEDUP_CB;
}

/* Zero-copy fast path for hot DXVK COM calls directly on SeCpu.r[16]/xmm[16]
 * (NK_REG4, NK_REG8, NK_CLEAR_DSV, NK_SET_MINLOD, NK_GET_MINLOD),
 * avoiding 768-byte SeCpu<->CPU + XMM copy on thousands of per-frame D3D11 calls. */
int w64_native_call_fast_r(uint64_t *r, uint8_t (*xmm)[16], uint64_t fn)
{
    int in_host = (g_code_hi && fn >= g_code_lo && fn < g_code_hi);
#ifdef __ANDROID__
    if (!in_host && g_dxvk_code_hi && fn >= g_dxvk_code_lo && fn < g_dxvk_code_hi)
        in_host = 1;
#endif
    if (__builtin_expect(!in_host, 0))
        return 0;
    uint32_t ci = (uint32_t)((fn >> 4) ^ (fn >> 11)) & (KFAST_N - 1);
    uint64_t ent = __atomic_load_n(&g_kfast[ci], __ATOMIC_RELAXED);
    int kind = 0;
    if (__builtin_expect((ent & KFAST_VA_MASK) == fn && ent != 0, 1)) {
        kind = (int)(ent >> 48);
    } else {
        uint32_t h = (uint32_t)((fn * 0x9E3779B97F4A7C15ull) >> (64 - KBITS));
        for (uint32_t k = 0; k < (1u << KBITS); k++, h = (h + 1) & ((1u << KBITS) - 1)) {
            uint64_t key = __atomic_load_n(&g_kinds[h].key, __ATOMIC_ACQUIRE);
            if (key == fn) {
                kind = g_kinds[h].kind;
                if ((fn >> 48) == 0)
                    __atomic_store_n(&g_kfast[ci], fn | ((uint64_t)(uint32_t)kind << 48), __ATOMIC_RELAXED);
                break;
            }
            if (!key) return 0; /* first call of this method: classify on full path */
        }
    }
    /* Superlog subclass rides the kind high byte (classify, only
     * when on); the low byte is the historic NK_* kind. */
    int base = HP_SL_KIND_BASE(kind);
    if (__builtin_expect(g_hp_superlog_enabled, 0) &&
        (base == NK_REG4 || base == NK_REG8 || base == NK_CLEAR_DSV ||
         base == NK_SET_MINLOD || base == NK_GET_MINLOD ||
         (base >= NK_DEDUP_1 && base <= NK_CB1)))
        hp_sl_com_note(kind);
    if (__builtin_expect(base == NK_REG4 ||
                         (base >= NK_DEDUP_1 && base <= NK_RELEASE) ||
                         com_arr_base(base), 1)) {
        if (__builtin_expect(g_w64_prof_enabled, 0))
            __atomic_fetch_add(&g_w64_com_calls, 1, __ATOMIC_RELAXED);
        if (com_dedup_base(base) && com_dedup_enabled()) {
            r[0] = com_dedup_call4(kind, fn, r[1], r[2], r[8], r[9]);
        } else if (com_arr_base(base) && com_dedup_arr_enabled()) {
            r[0] = com_arr_call4(kind, fn, r[1], r[2], r[8], r[9]);
        } else {
            r[0] = ((ncall4_t)(uintptr_t)fn)(r[1], r[2], r[8], r[9]);
            if (base == NK_STATE_RESET && com_dedup_enabled())
                com_dedup_invalidate_ctx(r[1]);
            else if (base == NK_RELEASE && (uint32_t)r[0] == 0 &&
                     com_dedup_enabled())
                com_dedup_invalidate_obj(r[1]);
        }
        r[4] += 8;
        return 1;
    }
    if (__builtin_expect(base == NK_REG8 || base == NK_DEDUP_VB ||
                         base == NK_HAZARD || base == NK_CB1, 0)) {
        if (__builtin_expect(g_w64_prof_enabled, 0))
            __atomic_fetch_add(&g_w64_com_calls, 1, __ATOMIC_RELAXED);
        uint64_t sp = r[4];
        if (base == NK_DEDUP_VB && com_dedup_arr_enabled()) {
            r[0] = com_arr_call8(kind, fn, r[1], r[2], r[8], r[9], sp);
        } else {
            r[0] = ((ncall8_t)(uintptr_t)fn)(r[1], r[2], r[8], r[9],
                                             rd64(sp + 0x28), rd64(sp + 0x30),
                                             rd64(sp + 0x38), rd64(sp + 0x40));
            if (base == NK_HAZARD && com_dedup_arr_enabled())
                com_gen_bump_uav(r[1]);
            else if (base == NK_CB1 && com_dedup_arr_enabled())
                com_dedup_invalidate_cb(r[1]);
        }
        r[4] += 8;
        return 1;
    }
    if (__builtin_expect(base == NK_CLEAR_DSV, 0)) {
        if (__builtin_expect(g_w64_prof_enabled, 0))
            __atomic_fetch_add(&g_w64_com_calls, 1, __ATOMIC_RELAXED);
        float depth;
        memcpy(&depth, xmm[3], 4);
        ((void (*)(void *, void *, uint32_t, float, uint8_t))(uintptr_t)fn)(
            (void *)(uintptr_t)r[1], (void *)(uintptr_t)r[2], (uint32_t)r[8],
            depth, (uint8_t)rd64(r[4] + 0x28));
        r[4] += 8;
        return 1;
    }
    if (__builtin_expect(base == NK_SET_MINLOD, 0)) {
        if (__builtin_expect(g_w64_prof_enabled, 0))
            __atomic_fetch_add(&g_w64_com_calls, 1, __ATOMIC_RELAXED);
        float lod;
        memcpy(&lod, xmm[2], 4);
        ((void (*)(void *, void *, float))(uintptr_t)fn)(
            (void *)(uintptr_t)r[1], (void *)(uintptr_t)r[2], lod);
        r[4] += 8;
        return 1;
    }
    if (__builtin_expect(base == NK_GET_MINLOD, 0)) {
        if (__builtin_expect(g_w64_prof_enabled, 0))
            __atomic_fetch_add(&g_w64_com_calls, 1, __ATOMIC_RELAXED);
        float res = ((float (*)(void *, void *))(uintptr_t)fn)(
            (void *)(uintptr_t)r[1], (void *)(uintptr_t)r[2]);
        memset(xmm[0], 0, 16);
        memcpy(xmm[0], &res, 4);
        r[4] += 8;
        return 1;
    }
    return 0;
}

void w64_native_call(CPU *c, uint64_t fn)
{
    if (__builtin_expect(g_w64_prof_enabled, 0))
        __atomic_fetch_add(&g_w64_com_calls, 1, __ATOMIC_RELAXED);
    int kind = kind_of(c, fn);
    if (__builtin_expect(g_hp_superlog_enabled, 0))
        hp_sl_com_note(kind);
    int base = HP_SL_KIND_BASE(kind);
    if (__builtin_expect(base == NK_REG4 ||
                         (base >= NK_DEDUP_1 && base <= NK_RELEASE) ||
                         com_arr_base(base), 1)) {
        if (com_dedup_base(base) && com_dedup_enabled()) {
            c->rax = com_dedup_call4(kind, fn, c->rcx, c->rdx, c->r8, c->r9);
        } else if (com_arr_base(base) && com_dedup_arr_enabled()) {
            c->rax = com_arr_call4(kind, fn, c->rcx, c->rdx, c->r8, c->r9);
        } else {
            c->rax = ((ncall4_t)(uintptr_t)fn)(c->rcx, c->rdx, c->r8, c->r9);
            if (base == NK_STATE_RESET && com_dedup_enabled())
                com_dedup_invalidate_ctx(c->rcx);
            else if (base == NK_RELEASE && (uint32_t)c->rax == 0 &&
                     com_dedup_enabled())
                com_dedup_invalidate_obj(c->rcx);
        }
        c->rsp += 8;
        return;
    }
    if (__builtin_expect(base == NK_REG8 || base == NK_DEDUP_VB ||
                         base == NK_HAZARD || base == NK_CB1, 0)) {
        uint64_t sp = c->rsp;
        if (base == NK_DEDUP_VB && com_dedup_arr_enabled()) {
            c->rax = com_arr_call8(kind, fn, c->rcx, c->rdx, c->r8, c->r9, sp);
        } else {
            c->rax = ((ncall8_t)(uintptr_t)fn)(c->rcx, c->rdx, c->r8, c->r9,
                                               rd64(sp + 0x28), rd64(sp + 0x30),
                                               rd64(sp + 0x38), rd64(sp + 0x40));
            if (base == NK_HAZARD && com_dedup_arr_enabled())
                com_gen_bump_uav(c->rcx);
            else if (base == NK_CB1 && com_dedup_arr_enabled())
                com_dedup_invalidate_cb(c->rcx);
        }
        c->rsp += 8;
        return;
    }
    switch (base) {
    case NK_CLEAR_DSV:          /* (this, dsv, UINT flags, FLOAT depth, UINT8 stencil) */
        ((void (*)(void *, void *, uint32_t, float, uint8_t))(uintptr_t)fn)(AP(0), AP(1), AU(2), c->xmm[3].f32[0], (uint8_t)A(4));
        break;
    case NK_SET_MINLOD:         /* (this, resource, FLOAT) */
        ((void (*)(void *, void *, float))(uintptr_t)fn)(AP(0), AP(1), c->xmm[2].f32[0]);
        break;
    case NK_GET_MINLOD: {       /* FLOAT (this, resource) */
        float r = ((float (*)(void *, void *))(uintptr_t)fn)(AP(0), AP(1));
        c->xmm[0].u64[0] = 0; c->xmm[0].u64[1] = 0; c->xmm[0].f32[0] = r;
        break;
    }
    case NK_PRESENT:
    case NK_PRESENT1: {
        /* The thread that presents is the render/submit thread (the same
         * tid the ADPF hint session is keyed to): prefer the big cores
         * for it, once per thread. DXVK's internal compiler/submit
         * threads live inside the plugin and are not placed from here. */
        static __thread int aff_done;
        if (!aff_done) {
            aff_done = 1;
            /* HP_TOPO_ADAPT: same -12 ladder as game-main before
             * placement/protect (no-op with the toggle off); the
             * worker cap follows the worse achieved value. */
            w64_topo_adapt_boost_self("present-submit");
            w64_thread_affinity_pref(1, "present-submit");
            w64_dynprio_protect_self("present-submit");
            /* HP_CPUSET_FOLLOW_DXVK (opt-in, default OFF): once, put the
             * DXVK plugin threads (dxvk-submit/queue/cs) on the worker
             * class mask. No-op unless HP_CPUSET_FOLLOW=1 and
             * HP_CPUSET_FOLLOW_DXVK=1. */
            w64_follow_place_dxvk_once();
            /* Pacer tracking: the presenting tid(s) get a per-window
             * cpu/runq/offcpu line in the guest-sample dump (log
             * only; no-op unless the sampler is armed). */
#ifdef __ANDROID__
            hp_gs_note_present_tid((long)syscall(SYS_gettid));
#endif
        }
        c->rax = (uint64_t)(uint32_t)hp_native_present(base, AP(0), fn, AU(1), AU(2), AP(3));
        break;
    }
    case NK_CREATE_SC:          /* (this, device, DXGI_SWAP_CHAIN_DESC*, out) */
        w64_log("[dxgi] CreateSwapChain %ux%u fmt %u, %u buffers, effect %u, flags %#x, windowed %u, hwnd %#llx",
                rd32(A(2)), rd32(A(2) + 4), rd32(A(2) + 16), rd32(A(2) + 40), rd32(A(2) + 64), rd32(A(2) + 68), rd32(A(2) + 56),
                (unsigned long long)rd64(A(2) + 48));
        goto generic;
    case NK_CREATE_SC_HWND:     /* (this, device, hwnd, DXGI_SWAP_CHAIN_DESC1*, fullscreen desc*, output, out) */
        w64_log("[dxgi] CreateSwapChainForHwnd %#llx: %ux%u fmt %u, %u buffers, scaling %u, effect %u, flags %#x, fullscreen desc %s windowed %u",
                (unsigned long long)A(2), rd32(A(3)), rd32(A(3) + 4), rd32(A(3) + 8), rd32(A(3) + 24), rd32(A(3) + 28),
                rd32(A(3) + 32), rd32(A(3) + 40), A(4) ? "yes" : "no", A(4) ? rd32(A(4) + 16) : 1);
        goto generic;
    case NK_RESIZE_BUFFERS:     /* (this, count, w, h, fmt, flags) */
        w64_log("[dxgi] ResizeBuffers(%u, %ux%u, fmt %u, flags %#x)", AU(1), AU(2), AU(3), AU(4), AU(5));
        goto generic;
    case NK_RESIZE_TARGET: {    /* (this, DXGI_MODE_DESC*) w0 h4 refreshNum8 den12 fmt16 scanline20 scaling24 */
        static uint32_t last_w, last_h, last_fmt;
        uint32_t w = rd32(A(1)), h = rd32(A(1) + 4), fmt = rd32(A(1) + 16);
        if (w != last_w || h != last_h || fmt != last_fmt) {
            last_w = w; last_h = h; last_fmt = fmt;
            w64_log("[resdiag] ResizeTarget %ux%u refresh %u/%u fmt %u scanline %u scaling %u",
                    w, h, rd32(A(1) + 8), rd32(A(1) + 12), fmt, rd32(A(1) + 20), rd32(A(1) + 24));
        }
        goto generic;
    }
    case NK_SET_FULLSCREEN: {   /* (this, BOOL fullscreen, IDXGIOutput*) */
        static int last_fs = -1;
        int fs = AU(1) ? 1 : 0;
        if (fs != last_fs) {
            last_fs = fs;
            w64_log("[resdiag] SetFullscreenState(%d, output %#llx)", fs, (unsigned long long)A(2));
        }
        goto generic;
    }
    generic:
    default:
        if (base >= 40) {
            uint64_t a[14];
            for (int i = 0; i < 14; i++) a[i] = A(i);
            c->rax = hp_native_trace(base, fn, a);
            break;
        }
        if (base >= NK_DESC_FIRST) { c->rax = (uint64_t)(uint32_t)hp_native_desc_call(base, AP(0), fn, AP(1)); break; }
        c->rax = ((ncall_t)(uintptr_t)fn)(A(0), A(1), A(2), A(3), A(4), A(5), A(6), A(7), A(8), A(9), A(10), A(11), A(12), A(13));
        break;
    }
    c->rsp += 8;
}

/* ---- d3d11.dll / dxgi.dll ---- */
static void D3D11CreateDevice_(CPU *c)
{
    /* (pAdapter, DriverType, Software, Flags, pFeatureLevels, FeatureLevels, SDKVersion,
     *  ppDevice, pFeatureLevel, ppImmediateContext) */
    if (AU(3) & 0x800u /* D3D11_CREATE_DEVICE_VIDEO_SUPPORT */) {
        if (AP(7)) *(void **)AP(7) = NULL;
        if (AP(9)) *(void **)AP(9) = NULL;
        w64_log("[d3d11] D3D11CreateDevice(flags=0x%x VIDEO_SUPPORT) -> DXGI_ERROR_UNSUPPORTED", AU(3));
        RET(0x887A0004u);
    }
    int32_t hr = hp_d3d11_create_device(AP(0), AU(1), AU(3), AP(4), AU(5), AU(6), (void **)AP(7), AP(8), (void **)AP(9));
    /* who creates devices (Unity creates more than one): stay strictly below TEB StackBase */
    extern __thread uint8_t *w64_teb;
    uint64_t stack_top = w64_teb ? rd64((uint64_t)(uintptr_t)w64_teb + 8) : (c->rsp + 0x200);
    uint64_t scan_end = c->rsp + 0x1000;
    if (stack_top > c->rsp && stack_top < scan_end) scan_end = stack_top;
    char who[256]; int n = 0, k = 0;
    who[0] = 0;
    for (uint64_t p = c->rsp; k < 8 && p + 8 <= scan_end; p += 8) {
        uint64_t v = rd64(p);
        w64_module_t *m = w64_module_by_va(v);
        if (m && v > m->base + 0x1000) { n += snprintf(who + n, sizeof who - (size_t)n, " %#llx", (unsigned long long)v); k++; }
    }
    w64_log("[d3d11] device created from%s", who);
    RET((uint32_t)hr);
}
static void D3D11CreateDeviceAndSwapChain_(CPU *c) { w64_log("[d3d11] D3D11CreateDeviceAndSwapChain not supported"); RET(0x80004001u); }
static void CreateDXGIFactory_(CPU *c) { RET((uint32_t)hp_dxgi_create_factory(0, AP(0), (void **)AP(1))); }
static void CreateDXGIFactory2_(CPU *c) { RET((uint32_t)hp_dxgi_create_factory(AU(0), AP(1), (void **)AP(2))); }
static void DXGIGetDebugInterface1_(CPU *c) { RET(0x80004002u); }      /* E_NOINTERFACE */
static void D3DPerf_(CPU *c) { RET(0); }

/* DXVK waitable objects as guest handles (gfx/dxvk/prepare.py) */
uint64_t w64_sem_create(int32_t initial, int32_t max);
void w64_sem_release(uint64_t h);
void *hp_dxvk_sem_create(uint32_t initial, uint32_t max)
{
    uint64_t h = w64_sem_create((int32_t)initial, (int32_t)max);
    w64_log("[dxgi] frame latency waitable object %#llx (initial %u)", (unsigned long long)h, initial);
    return (void *)(uintptr_t)h;
}
void hp_dxvk_sem_release(void *h) { w64_sem_release((uint64_t)(uintptr_t)h); }
void hp_dxvk_event_set(void *h) { w64_sem_release((uint64_t)(uintptr_t)h); }
void hp_dxvk_handle_close(void *h) { w64_handle_close((uint64_t)(uintptr_t)h); }
/* DXVK also writes every line to stderr itself; on Android that goes nowhere, so the runtime log
 * (logcat) gets warnings and errors. */
void hp_dxvk_log(int level, const char *line)
{
#ifdef __ANDROID__
    static int min = -1;
    if (min < 0) { const char *e = getenv("HP_DXVK_LOG"); min = e && *e ? atoi(e) : 3; }   /* 2 = info */
    static int probe_on = -1;
    if (probe_on < 0) { const char *p = getenv("HP_DXVK_PRESENT_PROBE"); probe_on = p && p[0] == '1' && p[1] == '\0'; }
    if (level < min && !(probe_on && level == 2 && line && strstr(line, "[present-probe]"))) return;
    if (line && strstr(line, "CopyImage: Incompatible texel size")) {
        static uint32_t s_copy_img_cnt = 0;
        if (__atomic_add_fetch(&s_copy_img_cnt, 1, __ATOMIC_RELAXED) > 5) return;
    }
    w64_log("[dxvk] %s", line);
#else
    (void)level; (void)line;
#endif
}

static const w64_export_t d3d_exports[] = {
    { "d3d11.dll", "D3D11CreateDevice", D3D11CreateDevice_ },
    { "d3d11.dll", "D3D11CreateDeviceAndSwapChain", D3D11CreateDeviceAndSwapChain_ },
    { "dxgi.dll", "CreateDXGIFactory", CreateDXGIFactory_ },
    { "dxgi.dll", "CreateDXGIFactory1", CreateDXGIFactory_ },
    { "dxgi.dll", "CreateDXGIFactory2", CreateDXGIFactory2_ },
    { "dxgi.dll", "DXGIGetDebugInterface1", DXGIGetDebugInterface1_ },
    { "d3d9.dll", "D3DPERF_BeginEvent", D3DPerf_ }, { "d3d9.dll", "D3DPERF_EndEvent", D3DPerf_ },
    { 0 }
};
__attribute__((constructor(102))) static void native_call_init(void) { w64_register(d3d_exports); }

/* DXVK (gfx/dxvk/prepare.py): what to do when the game changes render targets.
 *   0 = DXVK's own timer-driven implicit flush, 1 = end the render pass + full barrier,
 *   2 = a submission (Flush). Adreno drivers draw some passes wrongly when several render
 *   passes sharing attachments sit in one command buffer (see trackmania-port-android). */
int hp_rp_mode(void)
{
    static int m = -1;
    if (m < 0) {
        const char *e = getenv("HP_RP_MODE");
        m = e && *e ? atoi(e) : 0;
        w64_log("[d3d11] render-target change: %s", m == 2 ? "flush" : m == 1 ? "barrier" : "DXVK default");
    }
    return m;
}

const char *hp_userdir(void) { return w64_userdir; }
