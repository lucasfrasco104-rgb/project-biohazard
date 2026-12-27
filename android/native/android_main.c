/*
 * android_main.c - SDL3 entry on Android for RE Engine (2019) (RE Engine, DX11).
 * SDLActivity calls SDL_main on its SDLThread with <game dir> <user dir>.
 */
#define _GNU_SOURCE
#include "w64.h"
#include "hp_spike_prof.h"
#include "hp_wave3.h"
#include "hp_wave4.h"
#include "hp_wave7.h"
#include "prefetch.h"
#include "aux_gate.h"
#include "hp_fps_meter.h"
#include "hp_scan.h"
#include <SDL3/SDL.h>
#include <android/log.h>
#include <android/native_window.h>
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <jni.h>
#include <malloc.h>
#include <math.h>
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
void w64_jit_cache_sync(void) __attribute__((weak));
void w64_jit_precompile_note(unsigned long long presents, int paused) __attribute__((weak));
void w64_dynprio_note(unsigned long long presents, int paused) __attribute__((weak));
void w64_idle_poll_user32_stats(uint64_t out[3]) __attribute__((weak));
void w64_hotpath_user32_stats(uint64_t out[3]) __attribute__((weak));
void w64_idle_poll_sync_stats(uint64_t out[2]) __attribute__((weak));
void hp_set_fps_cap(int cap) __attribute__((weak));
void re2LoadCustomVulkanDriver(const char *tempDir);
void *re2GetVulkanInstanceProcAddr(void);
const char *re2GetVulkanDriverSummary(void);
const char *re2GetDetectedGpu(void);
int hp_dxvk_load_backend(const char *ver, const char *userdir, void *vk_gipa);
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
int hp_frame_median_ms10(void);

/* Boot stage for the Java loading overlay (polled via JNI, never blocks):
 * 0 starting, 1 Vulkan driver/DXVK backend load, 2 mapping executable +
 * JIT cache load (w64_load), 3 game entry running (Vulkan device creation
 * inside, waiting for the first DXGI present). nativeGetBootStage returns
 * 100 once a real frame has been presented, which removes the overlay. */
static volatile int g_boot_stage = 0;
static void boot_stage_set(int stage)
{
    __atomic_store_n(&g_boot_stage, stage, __ATOMIC_RELAXED);
}
void w64_xinput_set(int idx, int connected, uint16_t buttons, uint8_t lt, uint8_t rt,
                    int16_t lx, int16_t ly, int16_t rx, int16_t ry);

extern __thread uint8_t *w64_teb;
CPU *w64_cpu(void);
const char *w64_current_hostfn(void);
int w64_user32_mode(int i, int *w, int *h);

/* Crash diagnostics: mali_crash_log.txt in the user dir (same base as
 * runtime.log/stderr.log). stderr is freopen'd onto it line-buffered and
 * stdout appended to it, so DXVK stderr lines and w64_log's stderr mirror
 * land there with an fflush per line (line buffering; no fsync in the hot
 * path -- w64_log already fflushes runtime.log per line, and write() below
 * is unbuffered). The fd is pre-opened before driver/DXVK load so the
 * signal handler only ever calls async-signal-safe write()/fsync(). */
static volatile int g_crash_fd = -1;

static void crash_write(const char *s, size_t n)
{
    if (g_crash_fd >= 0) { ssize_t r = write(g_crash_fd, s, n); (void)r; }
    ssize_t r = write(STDERR_FILENO, s, n); (void)r;
}
static size_t crash_puts(char *buf, size_t pos, const char *s)
{
    while (*s && pos < 500) buf[pos++] = *s++;
    return pos;
}
static size_t crash_hex(char *buf, size_t pos, unsigned long long v)
{
    char tmp[16]; int n = 0;
    if (!v) tmp[n++] = '0';
    while (v) { tmp[n++] = "0123456789abcdef"[v & 15]; v >>= 4; }
    pos = crash_puts(buf, pos, "0x");
    while (n > 0 && pos < 500) buf[pos++] = tmp[--n];
    return pos;
}
static size_t crash_dec(char *buf, size_t pos, long v)
{
    char tmp[20]; int n = 0;
    if (v < 0) { pos = crash_puts(buf, pos, "-"); v = -v; }
    if (!v) tmp[n++] = '0';
    while (v) { tmp[n++] = (char)('0' + v % 10); v /= 10; }
    while (n > 0 && pos < 500) buf[pos++] = tmp[--n];
    return pos;
}

static void on_fault(int sig, siginfo_t *si, void *uc)
{
    /* Async-signal-safe only: no malloc/printf/dladdr/mutex (the old handler
     * called w64_log+dladdr+backtrace here, which can deadlock if the crash
     * happened inside malloc or the log mutex). Record signal, fault addr
     * and host pc/lr/sp, fsync, then restore the default handler and
     * re-raise so Android still produces its tombstone. */
    unsigned long long hpc = 0, lr = 0, sp = 0;
#if defined(__aarch64__)
    if (uc) {
        const mcontext_t *mc = &((ucontext_t *)uc)->uc_mcontext;
        hpc = (unsigned long long)mc->pc;
        lr = (unsigned long long)mc->regs[30];
        sp = (unsigned long long)mc->sp;
    }
#elif defined(__x86_64__)
    if (uc) hpc = (unsigned long long)((ucontext_t *)uc)->uc_mcontext.gregs[REG_RIP];
#endif
    char buf[512]; size_t pos = 0;
    pos = crash_puts(buf, pos, "[CRASH] signal=");
    pos = crash_dec(buf, pos, sig);
    pos = crash_puts(buf, pos, " addr=");
    pos = crash_hex(buf, pos, (unsigned long long)(uintptr_t)(si ? si->si_addr : NULL));
    pos = crash_puts(buf, pos, " host_pc=");
    pos = crash_hex(buf, pos, hpc);
    pos = crash_puts(buf, pos, " lr=");
    pos = crash_hex(buf, pos, lr);
    pos = crash_puts(buf, pos, " sp=");
    pos = crash_hex(buf, pos, sp);
    pos = crash_puts(buf, pos, "\n");
    crash_write(buf, pos);
    if (g_crash_fd >= 0) fsync(g_crash_fd);
    signal(sig, SIG_DFL);
    sigset_t set; sigemptyset(&set); sigaddset(&set, sig);
    sigprocmask(SIG_UNBLOCK, &set, NULL);
    raise(sig);
    _exit(128 + sig);
}

void w64_shutdown(int code)
{
    /* Normal exit path (quit / game returned): persist caches before _exit,
     * which would otherwise skip every DXVK/JIT destructor. */
    if (hp_dxvk_save_pipeline_cache) hp_dxvk_save_pipeline_cache();
    if (w64_jit_cache_sync) w64_jit_cache_sync();
    w64_log("[android] exit %d", code);
    _exit(code);
}

/* ---- wave3 items 6/7: containment + gradual cache shedding ----
 * Driven from cache_save_thread's existing 2 s tick: no new thread,
 * no new polling. Kill-switches HP_CONTAIN=0 / HP_MEMSHED=0 restore
 * the old behaviour exactly (saves never deferred, nothing shed).
 * Shed targets are weak: absent in a build without those modules
 * simply sheds nothing at that step. */
int hp_mf_video_active(void) __attribute__((weak));
unsigned long hp_audio_pool_shed(void) __attribute__((weak));
unsigned long hp_mf_pool_shed(void) __attribute__((weak));
unsigned long hp_wasapi_stage_shed(void) __attribute__((weak));
/* Memshed-real targets (item 6): own inactive buffers only. Weak so a
 * build without a module sheds 0 at that target instead of failing. */
unsigned long hp_steam_rs_shed(void) __attribute__((weak));
unsigned long hp_fileobj_pool_shed(void) __attribute__((weak));
unsigned long hp_io_cache_shed(unsigned pct) __attribute__((weak));
unsigned long hp_dircache_shed(void) __attribute__((weak));
void hp_io_cache_shed_restore(void) __attribute__((weak));
/* bionic/Scudo does not export malloc_trim (re2_compat.c precedent):
 * weak ref is NULL there, mallopt(M_PURGE) is the Android purge. */
__attribute__((weak)) extern int malloc_trim(size_t pad);
static volatile int g_hp_contain_on;
int hp_contain_active(void) { return g_hp_contain_on; }

static int wave3_env_on(const char *name)
{
    const char *e = getenv(name);
    return !(e && atoi(e) == 0);
}
/* samplerLodBias for every DXVK backend conf: locked default
 * 0.00 (2026-12-17 white sun/foliage fix); HP_DXVK_SAMPLER_LOD_BIAS
 * is the manual bisect override, clamped to DXVK's -2.0..1.0.
 * 10107 (audit H6): one helper for all eight backend blocks, and
 * a non-finite override (nan/inf -- strtod parses both, and NaN
 * slips past both clamp comparisons) falls back to the locked
 * 0.00 instead of emitting `samplerLodBias = nan` into the conf.
 * An unparsable value also keeps 0.00 (strtod leaves it 0). */
static double dxvk_sampler_lod_bias(void)
{
    const char *e = getenv("HP_DXVK_SAMPLER_LOD_BIAS");
    if (!e || !*e) return 0.0;
    double v = strtod(e, NULL);
    if (!isfinite(v)) return 0.0;
    if (v < -2.0) v = -2.0;
    if (v > 1.0) v = 1.0;
    return v;
}
static uint64_t wave3_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)ts.tv_nsec / 1000000ull;
}
/* MemAvailable as % of MemTotal from /proc/meminfo; 101 = unknown
 * (hp_memshed_feed never sheds on unknown input). */
static unsigned wave3_mem_avail_pct(long *avail_mb_out)
{
    FILE *f = fopen("/proc/meminfo", "r");
    if (!f) return 101;
    long total_kb = 0, avail_kb = -1;
    char line[128];
    while (fgets(line, sizeof line, f)) {
        if (sscanf(line, "MemTotal: %ld kB", &total_kb) == 1) continue;
        if (sscanf(line, "MemAvailable: %ld kB", &avail_kb) == 1) break;
    }
    fclose(f);
    if (total_kb <= 0 || avail_kb < 0) return 101;
    if (avail_mb_out) *avail_mb_out = avail_kb >> 10;
    return (unsigned)((avail_kb * 100) / total_kb);
}
/* Own RSS (kB) from /proc/self/status; -1 unknown. Used to MEASURE
 * the heap purge instead of the old hardcoded freed=0 (0.5.22 log:
 * 3 steps, freed=0 -- step 3 never measured anything, steps 1-2 pools
 * were empty/tiny, and the big own caches were never shed at all). */
static long wave3_self_rss_kb(void)
{
    FILE *f = fopen("/proc/self/status", "r");
    if (!f) return -1;
    long rss = -1;
    char line[128];
    while (fgets(line, sizeof line, f))
        if (sscanf(line, "VmRSS: %ld kB", &rss) == 1) break;
    fclose(f);
    return rss;
}

/* real=1 (default): shed every own inactive buffer we actually hold.
 * real=0 (HP_MEMSHED_REAL=0): exact old 3 steps, for bisect.
 * Never touched: guest VirtualAlloc/heap, JIT arena, DXVK pipelines,
 * active audio/MF buffers, resolution/swapchain, re7.exe. The pak
 * cache stays OFF by default (black-screen suspect); hp_io_cache_shed
 * only shrinks it when the user re-enabled it for bisect. */
static void wave3_shed_step(unsigned step, unsigned avail_pct, long avail_mb,
                            int real)
{
    unsigned long freed = 0, a = 0, b = 0, c = 0, d = 0, e = 0;
    const char *what = "?";
    long rss0 = wave3_self_rss_kb();
    switch (step) {
    case 1:
        what = real ? "audio+fileobj-pools+prefetch-cut" : "audio-obj-pool";
        if (hp_audio_pool_shed) a = hp_audio_pool_shed();
        if (real && hp_fileobj_pool_shed) b = hp_fileobj_pool_shed();
        if (real) c = hp_prefetch_shed();   /* 0 bytes, state logged */
        freed = a + b + c;
        break;
    case 2:
        what = real ? "mf+wasapi-stage+steam-rs+io-cache-shrink25+dircache"
                    : "mf-fbuf-pool+wasapi-stage";
        if (hp_mf_pool_shed) a = hp_mf_pool_shed();
        if (hp_wasapi_stage_shed) b = hp_wasapi_stage_shed();
        if (real && hp_steam_rs_shed) c = hp_steam_rs_shed();
        if (real && hp_io_cache_shed) d = hp_io_cache_shed(25);
        /* Dircache is OFF by default (black-screen suspect); this
         * only frees its listing heap if a bisect re-enabled it.
         * Shedding never re-enables anything. */
        if (real && hp_dircache_shed) e = hp_dircache_shed();
        freed = a + b + c + d + e;
        break;
    case 3: {
        what = "heap-purge-measured";
        int purge_rc = -1, trim_rc = -1;
#ifdef M_PURGE
        purge_rc = mallopt(M_PURGE, 0);
#endif
        if (malloc_trim) trim_rc = malloc_trim(0);
        long rss1 = wave3_self_rss_kb();
        long delta_kb = (rss0 >= 0 && rss1 >= 0) ? rss0 - rss1 : 0;
        freed = delta_kb > 0 ? (unsigned long)delta_kb * 1024ul : 0;
        w64_log("[wave3] memshed heap-purge mallopt_M_PURGE=%d malloc_trim=%d "
                "rss %ld->%ld kB delta=%ld kB (concurrent threads make this "
                "a measured estimate, not an exact free count)",
                purge_rc, trim_rc, rss0, rss1, delta_kb);
        break;
    }
    }
    long rss1 = wave3_self_rss_kb();
    w64_log("[wave3] memshed step %u (%s): freed %lu bytes "
            "(parts %lu+%lu+%lu+%lu+%lu) rss %ld->%ld kB, MemAvailable %u%% (%ld MB)",
            step, what, freed, a, b, c, d, e, rss0, rss1, avail_pct, avail_mb);
}

static void *cache_save_thread(void *arg)
{
    (void)arg;
    w64_thread_affinity_pref(0, "cache-save");
    /* 0.4.5: first save at 60 s (boot compiles most pipelines early; killing the
     * app before the old 300 s tick lost them), then every 300 s.
     * 0.4.6: also feed the JIT precompile duty-cycle a phase signal
     * (presents + paused) every 2 s; save times are unchanged
     * (60 s, 360 s, 660 s, then every 300 s).
     * The note feed must NOT stop at 600 s: the manifest window ends
     * there, but the opt-in .pdata sweep runs for tens of minutes and
     * its background/foreground duty depends on a fresh paused flag.
     * Freezing the signal left duty decisions to lifecycle events alone
     * (a missed foreground event parked the sweep for the session). */
    int boot_marker_cleared = 0;
    hp_contain_t contain;
    hp_contain_init(&contain);
    hp_memshed_t memshed;
    hp_memshed_init(&memshed);
    const int contain_on = wave3_env_on("HP_CONTAIN");
    const int memshed_on = wave3_env_on("HP_MEMSHED");
    const int memshed_real = wave3_env_on("HP_MEMSHED_REAL");
    unsigned low_pct = HP_MEMSHED_LOW_PCT_DEFAULT;
    unsigned high_pct = HP_MEMSHED_HIGH_PCT_DEFAULT;
    { const char *e = getenv("HP_MEMSHED_LOW_PCT");
      if (e && atoi(e) > 0 && atoi(e) < 90) low_pct = (unsigned)atoi(e); }
    { const char *e = getenv("HP_MEMSHED_HIGH_PCT");
      if (e && atoi(e) > 0 && atoi(e) < 95) high_pct = (unsigned)atoi(e); }
    int save_pending = 0;   /* a periodic save deferred by containment */
    { char rearm_buf[48];
      if (memshed_real)
          snprintf(rearm_buf, sizeof rearm_buf, "%llus",
                   (unsigned long long)(HP_MEMSHED_REARM_MS / 1000));
      else
          snprintf(rearm_buf, sizeof rearm_buf, "off(HP_MEMSHED_REAL=0)");
      w64_log("[wave3] contain %s memshed %s real %s (low %u%% high %u%% rearm %s)",
              contain_on ? "on" : "off(HP_CONTAIN=0)",
              memshed_on ? "on" : "off(HP_MEMSHED=0)",
              memshed_real ? "on" : "off(HP_MEMSHED_REAL=0, old steps)",
              low_pct, high_pct, rearm_buf); }
    for (int elapsed = 0;; elapsed += 2) {
        /* System+Mali pipeline-cache guard: reaching a present proves the
         * native driver validated/used the cache, so clear the incomplete-
         * boot marker; a crash before this leaves it for the next boot.
         * wave4 item 6: the marker is only created at boot (before the
         * first present), so unlinking it every 2 s forever was pure
         * syscall churn; clear it once. HP_FRAME_RELIEF=0 keeps the old
         * every-tick unlink. The precompile note feed below is NOT
         * relieved: its freshness drives the JIT duty-cycle. */
        unsigned long presents = hp_present_count();
        if (presents > 0 && (!boot_marker_cleared || !hp_wave4_relief_on())) {
            char mp[1200];
            snprintf(mp, sizeof mp, "%s/.system_boot_incomplete", w64_userdir);
            unlink(mp);
            boot_marker_cleared = 1;
        }
        /* wave4 items 6/7: frame-pressure + transition state machines on
         * the presents counter this tick already samples. */
        hp_wave4_note_presents((unsigned long long)presents, g_w64_paused);
        if (w64_jit_precompile_note)
            w64_jit_precompile_note((unsigned long long)presents, g_w64_paused);
        /* Wave2 item 6: same phase feed drives dynamic worker priority;
         * piggybacking here means no new polling thread/timer. */
        if (w64_dynprio_note)
            w64_dynprio_note((unsigned long long)hp_present_count(), g_w64_paused);
        /* Wave3 item 6/7 sample (same 2 s tick, no extra wakeups). */
        uint64_t now_ms = wave3_now_ms();
        if (contain_on) {
            enum hp_contain_state prev = contain.state;
            int mf = hp_mf_video_active ? hp_mf_video_active() : 0;
            hp_contain_feed(&contain, now_ms,
                            (unsigned long long)hp_present_count(),
                            g_w64_paused, mf);
            g_hp_contain_on = (contain.state == HP_CONTAIN_CUTSCENE);
            if (contain.state != prev)
                w64_log("[wave3] contain %s (mf %d paused %d presents %lu entries %lu deferrals %lu)",
                        contain.state == HP_CONTAIN_CUTSCENE ? "CUTSCENE" :
                        contain.state == HP_CONTAIN_PAUSED ? "PAUSED" : "OFF",
                        mf, g_w64_paused, hp_present_count(),
                        contain.entries, contain.deferrals);
        }
        if (memshed_on && !g_w64_paused) {
            long avail_mb = -1;
            unsigned pct = wave3_mem_avail_pct(&avail_mb);
            int was_pressure = memshed.in_pressure;
            unsigned step = hp_memshed_feed(&memshed, now_ms, pct, low_pct, high_pct,
                                            memshed_real);
            if (step) wave3_shed_step(step, pct, avail_mb, memshed_real);
            if (was_pressure && !memshed.in_pressure) {
                /* Recovered above high: pak cap (if any) lifts. */
                w64_log("[wave3] memshed pressure over (MemAvailable %u%%), episodes %lu steps %lu",
                        pct, memshed.episodes, memshed.steps_total);
                if (memshed_real && hp_io_cache_shed_restore)
                    hp_io_cache_shed_restore();
            }
        } else if (memshed_on) {
            /* No samples while paused: drop the pre-pause streak/
             * episode so resume re-proves pressure from fresh samples
             * instead of shedding (or never shedding) on stale state.
             * The background path already purged the heap. Restore the
             * pak cap BEFORE the reset: reset clears in_pressure, so
             * the recovery branch above would never fire after resume
             * and a shrunk cap would stick for the whole session. */
            if (memshed.in_pressure && memshed_real &&
                hp_io_cache_shed_restore)
                hp_io_cache_shed_restore();
            hp_memshed_reset(&memshed);
        }
        sleep(2);
        int t = elapsed + 2;
        if (t == 60 || t == 360 || (t >= 660 && (t - 660) % 300 == 0))
            save_pending = 1;
        if (save_pending) {
            /* Wave3 item 6: defer the periodic save I/O burst while a
             * cutscene plays, bounded by HP_CONTAIN_MAX_DEFER_MS.
             * Background/exit saves are separate paths and are
             * never deferred. With HP_CONTAIN=0 this is the old
             * unconditional save at the same tick. */
            if (contain_on && hp_contain_defer_save(&contain, wave3_now_ms())) {
                if (contain.deferrals == 1 || contain.deferrals % 30 == 0)
                    w64_log("[wave3] cache save deferred (cutscene, deferral %lu)",
                            contain.deferrals);
            } else {
                save_pending = 0;
                /* Wave5 items 3+6: under spike/thermal pressure defer
                 * this background IO up to 10 s; exit/background sync
                 * (nativeSyncCaches) is never gated. */
                hp_aux_gate_wait("cache-save", 10000);
                /* Wave7 item 6: serialise vs other aux workers in spikes
                 * (max 50 ms wait, fail-open). */
                hp_aux_conc_acquire("cache-save", 50);
                if (hp_dxvk_save_pipeline_cache) hp_dxvk_save_pipeline_cache();
                if (w64_jit_cache_sync) w64_jit_cache_sync();
                hp_aux_conc_release("cache-save");
                if (t == 60) w64_log("[boot] phase=cache_save_60s");
                /* Wave2 item 8 telemetry, rate-limited to the save cadence. */
                if (w64_idle_poll_user32_stats && w64_idle_poll_sync_stats) {
                    uint64_t u[3] = {0}, s[2] = {0};
                    w64_idle_poll_user32_stats(u);
                    w64_idle_poll_sync_stats(s);
                    w64_log("[idle-poll] msgwait_cond_waits=%llu getmsg_waits=%llu msgwait_slices=%llu initonce_waits=%llu initonce_backed_off=%llu",
                            (unsigned long long)u[0], (unsigned long long)u[1],
                            (unsigned long long)u[2], (unsigned long long)s[0],
                            (unsigned long long)s[1]);
                }
                /* Hotpaths telemetry, same cadence; counters only run
                 * under HP_HOTPATH_STAT=1, so silence means stat off. */
                if (w64_hotpath_user32_stats) {
                    uint64_t h[3] = {0};
                    w64_hotpath_user32_stats(h);
                    if (h[0])
                        w64_log("[hotpath] pump_calls=%llu pump_skipped_empty=%llu timers_used=%llu",
                                (unsigned long long)h[0], (unsigned long long)h[1],
                                (unsigned long long)h[2]);
                }
            }
        }
    }
    return NULL;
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

/* Tela preta 0.5.15/0.5.16 -- suspect isolation, NOT broad safe mode
 * (see TELA_PRETA_SUSPEITAS_REPORT.md). Evidence: presents/HUD alive,
 * guest never reaches save-read/audio/MF, and the RemoteStorage path
 * arrives truncated at exactly 8 chars ("./win64_") where 0.5.13 had
 * the full "./win64_save/data00-128.bin". Only integration items with
 * a direct mechanism to corrupt guest memory/strings or feed the
 * guest wrong data/metadata before that point were OFF by default
 * (0.5.17-0.5.25). 6.0.0 owner order 2026-12-17 night ("ativar os
 * outros, JIT deep FORA") turned NEON/IO/DIRCACHE default ON and
 * the black screen RETURNED on the owner's 6.0.0 phone test.
 * 6.0.1 owner order: HP_IO_CACHE default OFF again (explicit "0"
 * in defaults_on_603() below; io_cache.c treats unset as enabled,
 * so merely dropping it from the ON list would NOT disable it),
 * NEON/DIRCACHE stayed ON. The black screen PERSISTED on the
 * owner's 6.0.2 phone test, so 6.0.3 also turns HP_NEON_COPY and
 * HP_DIRCACHE default OFF, same explicit "0" (hp_wave13.h treats
 * unset as enabled for both). Manual re-enable for bisect:
 * debug.re7recomp.env NAME=1 (env_from_property() runs first and
 * every default below is setenv overwrite=0, so an explicit
 * property always wins). Still OFF:
 *   - jit-deep codegen (fusion/DFE/direct-link) + cache v8, gated in
 *     the JIT itself (W64_JIT_DEEP=1 re-enables; v6/v7 never load);
 *   - HP_NEON_COPY: HLE memcpy/memset/memmove write guest buffers
 *     directly (17..4096 B window covers path-sized copies);
 *   - HP_IO_CACHE: .pak block LRU fills guest buffers from cached
 *     blocks (wrong block/offset = corrupted guest data pre-#13);
 *   - HP_DIRCACHE: guest-visible stat/listing metadata + host-path
 *     resolution cache (stat hit logged right before the truncated
 *     #13; stale metadata can divert the guest before save-read).
 * (All three above are default OFF as of 6.0.3.) Everything else
 * from the integration stays ON (dynprio
 * protect-only -- worker demotion OFF by default since the 0.5.22
 * log, HP_DYNPRIO=1 re-enables for bisect --, idle-poll,
 * yield, tick, xinput cache, scratch, contain, memshed, frame-relief,
 * transition cleanup, aux gates/conc, lock fast paths, audio/MF
 * pools, compile backpressure, log early-out, MF release, profiler,
 * launcher features): audit + log timing give them no mechanism to
 * truncate a guest string or stall the guest before save-read (see
 * report, item by item). env_from_property() applies first, so an
 * explicit NAME=0/=1 there always wins over the 6.0.3 defaults. */
static void black_screen_suspects_defaults(void)
{
    /* 6.0.3: nothing forced off here. JIT-deep/direct-link stay
     * off by their own JIT-side gate (unset = off, owner order);
     * NEON/DIRCACHE/HP_IO_CACHE default OFF live in
     * defaults_on_603(). */
}

/* 6.0.3 (black screen returned on the 6.0.0 phone test, HP_IO_CACHE
 * default OFF since 6.0.1, and it PERSISTED on the 6.0.2 phone
 * test): the gated experiments below default ON; the three
 * black-screen suspects HP_NEON_COPY / HP_DIRCACHE / HP_IO_CACHE
 * default OFF via explicit setenv(NAME,"0",0) -- required because
 * hp_wave13.h (NEON/DIRCACHE) and io_cache.c (IO_CACHE) treat
 * unset as enabled, so merely dropping them from the ON list
 * would NOT disable them. setenv(...,0) after env_from_property()
 * means an explicit debug.re7recomp.env NAME=0 (kill-switch) or
 * NAME=1 (manual re-enable for bisect) always wins, no rebuild
 * needed. W64_JIT_DEEP / direct-link are deliberately NOT in
 * this list (owner: JIT deep stays out) and cache stays v8 (no
 * v9, v5/v8 untouched). No FPS gain is claimed for any of these;
 * the phone test decides. */
static void defaults_on_603(void)
{
    static const char *const on_by_default[] = {
        "HP_TOPO", /* disjoint masks big 0xc0/workers 0x3c/audio-io 0x03 */
        "HP_SPIN32", /* CS/SRW/event spin cap 32 before futex */
        "HP_ADPF_MULTI", /* ADPF setThreads protected+workers */
        "HP_SWAPCHAIN_MAX3", /* swapchain cap 3, MAILBOX intacto */
    };
    for (size_t i = 0; i < sizeof on_by_default / sizeof *on_by_default; i++)
        setenv(on_by_default[i], "1", 0);
    /* 6.0.3: suspeitas tela-preta OFF por padrao (HP_IO_CACHE desde
     * a 6.0.1; HP_NEON_COPY e HP_DIRCACHE a partir da 6.0.3, tela
     * preta persistiu na 6.0.2). overwrite=0: debug.re7recomp.env
     * NAME=1 reativa manualmente p/ bisect, uma por vez. */
    setenv("HP_NEON_COPY", "0", 0);
    setenv("HP_DIRCACHE", "0", 0);
    setenv("HP_IO_CACHE", "0", 0);
    /* 6.0.4: HP_UCLAMP default OFF. On the owner's Android 16 the
     * sched_setattr util_min=768 always failed rc=-1 errno=1
     * (EPERM) -- apps cannot raise uclamp there -- so the call only
     * cost a syscall per worker spawn. Guest workers get
     * setpriority(-8) instead (k32_sync.c, HP_WORKER_BOOST=0
     * kill-switch). Explicit debug.re7recomp.env HP_UCLAMP=1 still
     * re-enables for bisect; k32_sync disables it after the first
     * EPERM so it cannot spam. */
    setenv("HP_UCLAMP", "0", 0);
    /* HP_TOPO_ADAPT default ON since 1.0.0 (owner order; launcher
     * pref topo_adapt defaults true, a saved choice always wins,
     * exported as HP_TOPO_ADAPT=1/0 by Re7Activity before SDL_main;
     * explicit debug.re7recomp.env HP_TOPO_ADAPT=1/0 wins over
     * both). Protections unchanged: 2+6 topology only, nice
     * hierarchy, session refused without dynprio. The setenv
     * overwrite=0 only covers launches without the pref. */
    setenv("HP_TOPO_ADAPT", "1", 0);
}

static int g_rc = -1;
static void *game_thread(void *arg)
{
    (void)arg;
    /* HP_TOPO_ADAPT (default ON since 1.0.0): decide the adapt session and
     * apply the main nice ladder before placement/protect, so
     * guest workers spawned from the entry already see the final
     * mask class and worker cap. No-op with the toggle off. */
    w64_topo_adapt_boost_self("game-main");
    w64_thread_affinity_pref(1, "game-main");
    w64_dynprio_protect_self("game-main");
    boot_stage_set(2);
    w64_log("[boot] phase=load_start");
    if (w64_load(w64_gamedir)) { w64_log("[android] cannot load the game from %s", w64_gamedir); g_rc = 2; return NULL; }
    boot_stage_set(3);
    w64_log("[boot] phase=load_done entry_start");
    g_rc = w64_run_entry();
    w64_log("[android] game returned %d", g_rc);
    w64_shutdown(g_rc);
    return NULL;
}

static SDL_Window *g_win;
static SDL_AudioStream *g_astream;
static int g_ach = 2;
static pthread_mutex_t g_audio_mu = PTHREAD_MUTEX_INITIALIZER;

/* Returns 1 when a live surface was attached. A null SDL window
 * pointer (surface not recreated yet on resume) must NOT be pushed
 * into the WSI as a detach + unpause: that left the game presenting
 * into no window (black screen, FPS counter only) until some later
 * window event happened to reattach. Callers keep the WSI paused and
 * the WINDOW_RESTORED/SHOWN/EXPOSED handler retries the attach. */
static int attach_surface(void)
{
    ANativeWindow *nw = g_win ? SDL_GetPointerProperty(SDL_GetWindowProperties(g_win), SDL_PROP_WINDOW_ANDROID_WINDOW_POINTER, NULL) : NULL;
    if (!nw) {
        w64_log("[android] surface attach skipped (null window, staying paused)");
        return 0;
    }
    hp_wsi_set_window(nw);
    w64_log("[android] surface %p", (void *)nw);
    return 1;
}

#define WM_ACTIVATEAPP 0x001C

/* Single resume sequence for "a live surface is attached again":
 * unpause the WSI, resume the audio device paused on background, and
 * tell the guest the app is active. Both resume paths MUST go through
 * here -- DID_ENTER_FOREGROUND (surface already back) and the
 * WINDOW_RESTORED/SHOWN/EXPOSED retry (surface was still null at
 * foreground time). The window-event path used to unpause the WSI and
 * post WM_ACTIVATEAPP but never resume audio, so a resume whose
 * surface arrived late came back with picture and no sound until the
 * next background/foreground cycle. */
static void resume_with_surface(void)
{
    g_w64_paused = 0;
    hp_wsi_pause(0, 0);
    if (g_astream) SDL_ResumeAudioStreamDevice(g_astream);
    w64_user32_post_input(WM_ACTIVATEAPP, 1, 0);
    /* Phase consumers learn "unpaused" only here, after a live
     * surface is attached. DID_ENTER_FOREGROUND used to notify
     * before attach_surface(): with the surface still null the game
     * stayed paused (g_w64_paused=1) while dynprio/precompile had
     * already been told paused=0, and the late-surface window-event
     * path never notified at all (only the ~2 s periodic feed
     * self-healed it). Same notes, correct moment, both paths. */
    if (w64_jit_precompile_note) w64_jit_precompile_note((unsigned long long)hp_present_count(), 0);
    if (w64_dynprio_note) w64_dynprio_note((unsigned long long)hp_present_count(), 0);
}

static void heap_trim(void)
{
#ifdef M_PURGE
    mallopt(M_PURGE, 0);
#endif
}

/* Single pause sequence for "the surface is going away": phase notes,
 * audio pause, guest deactivation, WSI pause+detach (present gate
 * waits instead of presenting into a dead surface -- the
 * VK_ERROR_SURFACE_LOST_KHR path), cache sync, heap purge. Idempotent:
 * HIDDEN/MINIMIZED and WILL_ENTER_BACKGROUND can both fire for one
 * backgrounding, and the second must not re-sync/re-purge. Resume is
 * the existing attach_surface()+resume_with_surface() pair. Nothing
 * here touches swapchain/resolution/buffer count: detach only drops
 * our ANativeWindow reference, DXVK recreates its surface on the next
 * attach exactly as it already did after backgrounding. */
static void pause_for_surface_loss(const char *reason)
{
    if (g_w64_paused) return;
    g_w64_paused = 1;
    if (w64_jit_precompile_note) w64_jit_precompile_note((unsigned long long)hp_present_count(), 1);
    if (w64_dynprio_note) w64_dynprio_note((unsigned long long)hp_present_count(), 1);   /* restore workers at once */
    if (g_astream) {
        SDL_PauseAudioStreamDevice(g_astream);
        SDL_ClearAudioStream(g_astream);
    }
    w64_user32_post_input(WM_ACTIVATEAPP, 0, 0);
    hp_wsi_pause(1, 2000);
    hp_wsi_set_window(NULL);
    if (hp_dxvk_save_pipeline_cache) hp_dxvk_save_pipeline_cache();
    if (w64_jit_cache_sync) w64_jit_cache_sync();
    void w64_rumble_set(uint16_t left, uint16_t right);
    w64_rumble_set(0, 0);
    heap_trim();
    w64_log("[android] paused (%s, surface detached, heap purged)", reason);
}

static bool SDLCALL app_lifecycle_watch(void *userdata, SDL_Event *e)
{
    (void)userdata;
    if (e->type == SDL_EVENT_WILL_ENTER_BACKGROUND) {
        pause_for_surface_loss("background");
    } else if (e->type == SDL_EVENT_WINDOW_HIDDEN ||
               e->type == SDL_EVENT_WINDOW_MINIMIZED) {
        /* Surface lost without a background transition (split-screen,
         * surface teardown): previously nothing detached/paused, so
         * presents kept targeting the dead surface. Only after the
         * first present -- before that, boot still needs the surface
         * for Vulkan device creation and a stray HIDDEN must not
         * detach it. SHOWN/RESTORED/EXPOSED reattaches + resumes. */
        if (hp_present_count() > 0)
            pause_for_surface_loss(e->type == SDL_EVENT_WINDOW_HIDDEN
                                       ? "window-hidden" : "window-minimized");
    } else if (e->type == SDL_EVENT_DID_ENTER_FOREGROUND) {
        /* Surface may still be null here: stay paused (g_w64_paused
         * and the dynprio/precompile phase notes included) and let
         * the WINDOW_RESTORED/SHOWN/EXPOSED handler run the same
         * resume sequence once the surface exists. */
        if (attach_surface()) resume_with_surface();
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
    /* Sliding ~1 s window (hp_fps_meter.h): the old unbounded
     * since-last-poll window averaged loading spikes and polling
     * gaps into the reading long after recovery, so the HUD read
     * far below the perceived frame rate. Still presents/time,
     * spikes inside the window still count. */
    static hp_fps_meter_t s_meter;
    return (jint)hp_fps_meter_sample(&s_meter, mono_ms(),
                                     hp_present_count());
}

/* Typical (median) frame time in tenths of ms, 0 when unknown.
 * Shown beside the mean FPS so a spike-dragged mean does not
 * hide the frame time the player is actually feeling. */
JNIEXPORT jint JNICALL Java_ch_plum_re7recomp_Re7Activity_nativeGetFrameMedianMsTenths(JNIEnv *env, jclass cls)
{
    (void)env; (void)cls;
    return (jint)hp_frame_median_ms10();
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

/* Polled by the Java loading overlay every ~250 ms on the UI thread:
 * atomic reads only, no locks, no allocation. 100 = first real DXGI
 * present happened, overlay removes itself. */
JNIEXPORT jint JNICALL Java_ch_plum_re7recomp_Re7Activity_nativeGetBootStage(JNIEnv *env, jclass cls)
{
    (void)env; (void)cls;
    if (hp_present_count() > 0) return 100;
    return (jint)__atomic_load_n(&g_boot_stage, __ATOMIC_RELAXED);
}

/* Called from Re7Activity.onDestroy before killProcess: flush the JIT code
 * cache and DXVK pipeline cache to stable storage so a back-button exit
 * never loses compiled functions/pipelines since the last periodic save. */
JNIEXPORT void JNICALL Java_ch_plum_re7recomp_Re7Activity_nativeSetFpsCap(JNIEnv *env, jclass cls, jint cap)
{
    (void)env; (void)cls;
    if (hp_set_fps_cap) hp_set_fps_cap((int)cap);
}

/* A2 telemetry sinks: Java thermal/memory events land in runtime.log
 * (w64_log) next to [stutter]/[sys], so an exported log can correlate
 * frame-time collapse with Android thermal status / memory pressure
 * instead of guessing. Log-only here; any cap change already happened
 * in Java via nativeSetFpsCap. */
JNIEXPORT void JNICALL Java_ch_plum_re7recomp_Re7Activity_nativeThermalEvent(JNIEnv *env, jclass cls, jint status, jint headroom_milli, jint user_cap, jint effective_cap, jboolean adaptive)
{
    (void)env; (void)cls;
    /* Wave5 item 6: same headroom sample also feeds the aux gate
     * (>=0.85 suspends our background chores; cap policy unchanged). */
    hp_aux_note_thermal_headroom((int)headroom_milli);
    static const char *const names[] = { "none", "light", "moderate", "severe", "critical", "emergency", "shutdown" };
    const char *name = (status >= 0 && status < 7) ? names[status] : "unknown";
    hp_spike_set_thermal((int)status, (int)headroom_milli, (int)effective_cap);
    /* Wave9 item 6: feed the telemetry-spacing state. The [thermal] line
     * below is always logged (sparse, correlation evidence); only the
     * periodic profiler/memreport collectors space out under heat. */
    hp_w9_thermal_note((int)status);
    if (headroom_milli >= 0)
        w64_log("[thermal] status=%d(%s) headroom=%.2f adaptive=%s user_cap=%d effective_cap=%d",
                (int)status, name, headroom_milli / 1000.0,
                adaptive ? "on" : "off", (int)user_cap, (int)effective_cap);
    else
        w64_log("[thermal] status=%d(%s) headroom=n/a adaptive=%s user_cap=%d effective_cap=%d",
                (int)status, name, adaptive ? "on" : "off",
                (int)user_cap, (int)effective_cap);
}

/* Wave5 item 6: periodic headroom-only feed (Java polls
 * getThermalHeadroom every 15 s; thermal status events alone are too
 * sparse to catch a headroom crossing). No [thermal] line here - the
 * aux gate logs its own rate-limited transitions. */
JNIEXPORT void JNICALL Java_ch_plum_re7recomp_Re7Activity_nativeThermalHeadroom(JNIEnv *env, jclass cls, jint headroom_milli)
{
    (void)env; (void)cls;
    hp_aux_note_thermal_headroom((int)headroom_milli);
}

JNIEXPORT void JNICALL Java_ch_plum_re7recomp_Re7Activity_nativeMemoryEvent(JNIEnv *env, jclass cls, jint trim_level, jlong avail_mb, jlong threshold_mb, jboolean low_memory)
{
    (void)env; (void)cls;
    hp_spike_set_memory((int)trim_level, low_memory ? 1 : 0);
    w64_log("[memory] trim_level=%d avail=%lld MiB threshold=%lld MiB low_memory=%s",
            (int)trim_level, (long long)avail_mb, (long long)threshold_mb,
            low_memory ? "yes" : "no");
    /* Memshed on the system's own critical signal, not only on the
     * 2 s MemAvailable tick: TRIM_MEMORY_RUNNING_CRITICAL (15) /
     * BACKGROUND+ (>=40) / low_memory runs the same 3 own-buffer
     * steps immediately, rate-limited to once per 60 s so a trim
     * storm cannot stall the UI thread shedding empty pools.
     * Kill-switches: HP_MEMSHED=0 (all) / HP_MEMSHED_TRIM=0 (this
     * trigger only, tick path unchanged). Never guest/DXVK/JIT. */
    if ((trim_level >= 15 || low_memory) &&
        wave3_env_on("HP_MEMSHED") && wave3_env_on("HP_MEMSHED_TRIM")) {
        static volatile uint64_t last_trim_shed_ms;
        uint64_t now = wave3_now_ms();
        uint64_t last = __atomic_load_n(&last_trim_shed_ms, __ATOMIC_RELAXED);
        if (!last || now - last >= 60000ull) {
            __atomic_store_n(&last_trim_shed_ms, now, __ATOMIC_RELAXED);
            long avail_mb2 = -1;
            unsigned pct = wave3_mem_avail_pct(&avail_mb2);
            int real = wave3_env_on("HP_MEMSHED_REAL");
            w64_log("[wave3] memshed trim-trigger level=%d low=%d MemAvailable %u%%: shedding own buffers now",
                    (int)trim_level, low_memory ? 1 : 0, pct);
            for (unsigned step = 1; step <= 3; step++)
                wave3_shed_step(step, pct, avail_mb2, real);
        }
    }
}

/* Read-only cheat-profile scanner (hp_scan.c): Quick Menu mark tap.
 * Returns the scanner state (HP_SCAN_*); the scan itself runs on
 * its own low-priority thread and only reads guest memory. */
JNIEXPORT jint JNICALL Java_ch_plum_re7recomp_Re7Activity_nativeScanMark(JNIEnv *env, jclass cls)
{
    (void)env; (void)cls;
    return (jint)hp_scan_mark();
}

/* Packed scanner status for the Quick Menu label, polled while the
 * drawer is open: state | marks_done<<8 | candidates<<16 (capped). */
JNIEXPORT jlong JNICALL Java_ch_plum_re7recomp_Re7Activity_nativeScanStatus(JNIEnv *env, jclass cls)
{
    (void)env; (void)cls;
    uint64_t cand = hp_scan_candidates();
    if (cand > 0xFFFFFFFFull) cand = 0xFFFFFFFFull;
    return (jlong)((uint64_t)(hp_scan_state() & 0xFF) |
                   ((uint64_t)(hp_scan_marks_done() & 0xFF) << 8) |
                   (cand << 16));
}

JNIEXPORT void JNICALL Java_ch_plum_re7recomp_Re7Activity_nativeSyncCaches(JNIEnv *env, jclass cls)
{
    (void)env; (void)cls;
    if (hp_dxvk_save_pipeline_cache) hp_dxvk_save_pipeline_cache();
    if (w64_jit_cache_sync) w64_jit_cache_sync();
    w64_log("[android] caches synced on exit");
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
    /* 0.4.7 Mali defaults (low-RAM devices, e.g. Mali-G57): Interlaced on by
     * default, ImageQualityRate 0.7, AO/SSSS/Bloom/LensFlare off (below).
     * An explicit launcher choice always wins: HP_RE2_INTERLACED=0 keeps
     * Normal, and the High preset keeps its full effect set. Interlaced
     * forces FXAA+TAA below (checkerboard needs TAA to reconstruct). */
    int mali_defaults = (low_ram && !is_high);
    /* Light in-game profile (owner test build 2026-12-27, default
     * ON via launcher pref, HP_RE7_LIGHT_PROFILE=0 turns it off):
     * forces the light effect set below using ONLY verified seed
     * keys/values (the low preset's own values). Resolution,
     * ImageQualityRate, RenderingMethod and -- under Interlaced --
     * AntiAliasing are deliberately untouched (checkerboard needs
     * TAA); samplerLodBias/useEarlyDiscard are DXVK conf, not here.
     * The flag is part of the config signature, so toggling
     * reseeds on next start and turning it off reseeds the preset
     * config (in-game edits made meanwhile are not preserved --
     * same contract as a preset/resolution change). */
    const char *light_env = getenv("HP_RE7_LIGHT_PROFILE");
    int light_profile = !(light_env && *light_env && atoi(light_env) == 0);
    int rmethod = (il_env && *il_env) ? (atoi(il_env) != 0 ? 1 : 0) : (mali_defaults ? 1 : 0);
    const char *iqr = mali_defaults ? "0.7" : "1";
    char want_sig[128], have_sig[128] = "";
    /* :mali1 suffix forces a one-time reseed on existing installs so the new
     * defaults actually land; after that the signature matches and the
     * config is preserved (never rewritten per boot). */
    snprintf(want_sig, sizeof want_sig, "%s:%d:%dx%d:r%d:m%d:mali1:light%d\n",
             preset ? preset : "balanced", fps_cap, sw, sh, low_ram, rmethod,
             light_profile);
    FILE *mf = fopen(mp, "rb");
    if (mf) {
        size_t n = fread(have_sig, 1, sizeof have_sig - 1, mf);
        have_sig[n] = 0;
        fclose(mf);
    }
    /* 0.4.5 resdiag: the mode list is capped at the render size and the seed already
     * points FullScreenDisplayMode at the render mode (always the last). The remaining
     * hole is a preserved config whose index the game rewrote. Log both, every boot. */
    int res_idx = 0, n_modes = 0;
    char modes_str[512] = "";
    for (int i = 0, mw = 0, mh = 0; w64_user32_mode(i, &mw, &mh); i++) {
        if (mw == sw && mh == sh) res_idx = i;
        n_modes = i + 1;
        char one[24];
        snprintf(one, sizeof one, "%s%dx%d", i ? "," : "", mw, mh);
        strncat(modes_str, one, sizeof modes_str - strlen(modes_str) - 1);
    }
    int cfg_idx = -1;
    char cfg_win[32] = "?", cfg_fs[16] = "?", cfg_iqr[16] = "?";
    {
        FILE *cf = fopen(p, "rb");
        if (cf) {
            char buf[8192];
            size_t n = fread(buf, 1, sizeof buf - 1, cf);
            buf[n] = 0;
            fclose(cf);
            const char *k;
            if ((k = strstr(buf, "FullScreenDisplayMode=")) != NULL) cfg_idx = atoi(k + 22);
            if ((k = strstr(buf, "WindowMode=")) != NULL) sscanf(k + 11, "%31[^\r\n]", cfg_win);
            if ((k = strstr(buf, "FullScreenMode=")) != NULL) sscanf(k + 15, "%15[^\r\n]", cfg_fs);
            if ((k = strstr(buf, "ImageQualityRate=")) != NULL) sscanf(k + 17, "%15[^\r\n]", cfg_iqr);
        }
    }
    const char *fix_env = getenv("HP_RES_IDX_FIX");
    int idx_fix = !(fix_env && *fix_env && atoi(fix_env) == 0); /* default ON, toggle is the kill-switch */
    int sig_match = (access(p, F_OK) == 0 && strcmp(have_sig, want_sig) == 0);
    w64_log("[resdiag] render=%dx%d modes=[%s] render_idx=%d config_idx=%d window=%s fullscreen=%s iqr=%s idx_fix=%s action=%s",
            sw, sh, modes_str, res_idx, cfg_idx, cfg_win, cfg_fs, cfg_iqr,
            idx_fix ? "on" : "off", sig_match ? "kept" : "wrote");
    if (sig_match) {
        if (idx_fix && cfg_idx != res_idx) {
            /* Patch only the FullScreenDisplayMode line, preserving every other setting. */
            FILE *cf = fopen(p, "rb");
            if (cf) {
                fseek(cf, 0, SEEK_END);
                long sz = ftell(cf);
                fseek(cf, 0, SEEK_SET);
                char *buf = (sz > 0 && sz < (1 << 20)) ? malloc((size_t)sz + 64) : NULL;
                if (buf && fread(buf, 1, (size_t)sz, cf) == (size_t)sz) {
                    buf[sz] = 0;
                    char *k = strstr(buf, "FullScreenDisplayMode=");
                    if (k) {
                        char *num = k + 22, *end = num;
                        while (*end && *end != '\r' && *end != '\n') end++;
                        char tail[64];
                        snprintf(tail, sizeof tail, "%d", res_idx);
                        FILE *of = fopen(p, "wb");
                        if (of) {
                            fwrite(buf, 1, (size_t)(num - buf), of);
                            fputs(tail, of);
                            fwrite(end, 1, strlen(end), of);
                            fclose(of);
                            w64_log("[resdiag] patched FullScreenDisplayMode %d -> %d (preserved config)", cfg_idx, res_idx);
                        }
                    } else {
                        w64_log("[resdiag] warn: FullScreenDisplayMode line absent, config left untouched");
                    }
                }
                free(buf);
            }
            if (cf) fclose(cf);
        }
        w64_log("[android] light_profile=%d (config preserved, signature match)", light_profile);
        return;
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
    if (mali_defaults) {
        /* Heavy fragment-shader effects off on Mali/low-RAM (verified seed keys).
         * No verified INI key for Volumetric Lighting exists in this seed, so
         * EffectVolume is left as-is rather than inventing a key.
         * Post chain audit (0.5.11-exp): MotionBlurEnable=false and
         * ChromaticAberration=false are already hardcoded in the template
         * below for every preset; DepthOfFiledEnable (exact RE7 spelling,
         * verified in the seed and in the exe RenderConfig key list) is
         * forced false here too, so the Mali seed never depends on the
         * preset table above. FilmGrain, LensDistortion, ContactShadows
         * and Particle have NO RenderConfig INI key in RE7: FilmGrain/
         * LensDistortion exist only as via.render.* pass classes in the
         * exe strings, and PCFilmGrainNoise/PCLensDistortion/
         * PCContactShadow/PCParticleLight were RE2 (2019) keys removed in
         * the RE7 adaptation (50178d4) -- do not re-add them here.
         * AntiAliasing is deliberately untouched: Interlaced needs TAA. */
        ao = "NONE"; ssss = "OFF"; bloom = "false"; flare = "false"; dof = "false";
        /* Shadow map cost on Mali: LOW is the game's own smallest
         * shadow quality (the low preset already seeds it; balanced
         * on low-RAM seeded MIDDLE). This is the safe form of
         * "shadow downscale": the engine sizes its own shadow
         * targets, viewport/UV stay consistent. Halving guest
         * depth textures behind its back (DXVK/D3D11 intercept)
         * would desync GetDesc/viewport/scissor and is refused.
         * No signature bump: existing configs are preserved, this
         * lands on fresh seed / preset change only. */
        shd = "LOW";
    }
    if (light_profile) {
        /* Light set: every value is the low preset's own verified
         * value for a key already in this seed. AO/SSSS/Bloom/
         * LensFlare/DOF/SSR off, shadow/texture/mesh LOW, sampler
         * Anisotropic2. MotionBlur/Chromatic/DynamicShadow/
         * TransparentBuffer are already off/NONE in the template
         * for every preset. No invented keys: FilmGrain,
         * LensDistortion, ContactShadows, Particle and volumetric
         * lighting have no verified RE7 RenderConfig key (see the
         * mali_defaults audit above) and stay out. */
        tex = "LOW"; samp = "Anisotropic2"; mesh = "LOW";
        shd = "LOW"; ao = "NONE"; ssr = "OFF"; ssss = "OFF";
        bloom = "false"; flare = "false"; dof = "false";
        if (!rmethod) aa = "FXAA"; /* Normal only; Interlaced keeps TAA below */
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
        "ImageQualityRate=%s\r\n"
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
        rmethod ? "Interlaced" : "Normal", iqr,
        res_idx, aa, dof, shd, mesh, tex, samp, ao, ssr, ssss, bloom, flare);
    fclose(f);
    mf = fopen(mp, "wb");
    if (mf) { fputs(want_sig, mf); fclose(mf); }
    w64_log("[android] wrote re7_config.ini (DX11 Borderless %dx%d, preset=%s, %d fps, rmethod=%s, iqr=%s, ao=%s, ssss=%s, bloom=%s, flare=%s, dof=%s, shadow=%s, motionblur=false, chromatic=false, mali_defaults=%d, tex=%s, low_ram=%d, res_idx=%d of %d modes)",
            sw, sh, preset ? preset : "balanced", fps_cap, rmethod ? "Interlaced" : "Normal", iqr, ao, ssss, bloom, flare, dof, shd, mali_defaults, tex, low_ram, res_idx, n_modes);
    w64_log("[android] light_profile=%d (HP_RE7_LIGHT_PROFILE; known keys only, resolution/IQR untouched, AA=%s)", light_profile, aa);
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
    black_screen_suspects_defaults();
    defaults_on_603();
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
        /* mali_crash_log.txt: stderr (DXVK lines + w64_log mirror) truncated
         * per session and line-buffered (fflush per line); stdout appended
         * to the same file. runtime.log stays the primary session log.
         * Crash fd pre-opened O_APPEND for the async-signal-safe handler. */
        char errp[1200];
        snprintf(errp, sizeof errp, "%s/mali_crash_log.txt", w64_userdir);
        if (freopen(errp, "w", stderr)) setvbuf(stderr, NULL, _IOLBF, 0);
        if (freopen(errp, "a", stdout)) setvbuf(stdout, NULL, _IOLBF, 0);
        g_crash_fd = open(errp, O_WRONLY | O_APPEND | O_CREAT, 0666);
        fprintf(stderr, "[crashlog] mali_crash_log.txt session start (stderr/stdout/DXVK stderr)\n");
        fflush(stderr);
    }
    setenv("DXVK_LOG_LEVEL", "info", 0); /* DXVK's own *_d3d11/_dxgi logs in DXVK_LOG_PATH=userdir */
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
    /* Log the EFFECTIVE suspect state, not just the default: a bisect
     * session (debug.re7recomp.env NAME=1) used to print the same
     * "off by default" line, so its log could not prove which suspect
     * was actually re-enabled. Values are post env_from_property() +
     * black_screen_suspects_defaults() + defaults_on_603(); unset jit-deep = off. */
    w64_log("[tela-preta] suspects effective: W64_JIT_DEEP=%s W64_JIT_DIRECT_LINK=%s HP_NEON_COPY=%s HP_DIRCACHE=%s HP_IO_CACHE=%s (6.0.3: JIT-deep OFF por ordem do dono, NEON/DIRCACHE/HP_IO_CACHE OFF por padrao, cache v8; reativar p/ bisect com debug.re7recomp.env NAME=1)",
            getenv("W64_JIT_DEEP") ? getenv("W64_JIT_DEEP") : "0(unset)",
            getenv("W64_JIT_DIRECT_LINK") ? getenv("W64_JIT_DIRECT_LINK") : "0(unset,deep-gated)",
            getenv("HP_NEON_COPY") ? getenv("HP_NEON_COPY") : "?",
            getenv("HP_DIRCACHE") ? getenv("HP_DIRCACHE") : "?",
            getenv("HP_IO_CACHE") ? getenv("HP_IO_CACHE") : "?");
    w64_log("[1.0.1] defaults effective: HP_TOPO=%s HP_SPIN32=%s HP_ADPF_MULTI=%s HP_UCLAMP=%s HP_SWAPCHAIN_MAX3=%s HP_TOPO_ADAPT=%s HP_NEON_COPY=%s HP_DIRCACHE=%s HP_IO_CACHE=%s (TOPO/SPIN32/ADPF_MULTI/SWAPCHAIN_MAX3 ON por padrao, UCLAMP OFF (EPERM Android 16; workers nice -8), TOPO_ADAPT ON por padrao desde 1.0.0 (botao no launcher desliga; escolha salva vence; vale no proximo inicio do jogo), NEON/DIRCACHE/HP_IO_CACHE OFF por padrao; kill-switch debug.re7recomp.env NAME=0, reativar suspeitas com NAME=1; JIT-deep fora)",
            getenv("HP_TOPO") ? getenv("HP_TOPO") : "?",
            getenv("HP_SPIN32") ? getenv("HP_SPIN32") : "?",
            getenv("HP_ADPF_MULTI") ? getenv("HP_ADPF_MULTI") : "?",
            getenv("HP_UCLAMP") ? getenv("HP_UCLAMP") : "?",
            getenv("HP_SWAPCHAIN_MAX3") ? getenv("HP_SWAPCHAIN_MAX3") : "?",
            getenv("HP_TOPO_ADAPT") ? getenv("HP_TOPO_ADAPT") : "?",
            getenv("HP_NEON_COPY") ? getenv("HP_NEON_COPY") : "?",
            getenv("HP_DIRCACHE") ? getenv("HP_DIRCACHE") : "?",
            getenv("HP_IO_CACHE") ? getenv("HP_IO_CACHE") : "?");
    if (getenv("W64_TRACE")) w64_trace = atoi(getenv("W64_TRACE"));
    { extern int g_eh_trace; if (getenv("W64_EH_TRACE")) g_eh_trace = 1; }
    if (chdir(w64_gamedir)) {}

    /* A1: async WILLNEED warm-up of JIT/DXVK caches, pak heads and saves,
     * overlapping kernel readahead with the Vulkan driver + DXVK load
     * below. Detached low-priority thread, budgeted, HP_PREFETCH=0 kills
     * it; [prefetch] log lines are the on-device proof. */
    hp_prefetch_start();

    boot_stage_set(1);
    /* Load selected Vulkan driver (Auto Adreno-6xx Turnip / System / Custom user .zip/.so) BEFORE DXVK init. */
    const char *vk_tmp = getenv("RE2_VK_TEMP_DIR");
    re2LoadCustomVulkanDriver(vk_tmp ? vk_tmp : w64_userdir);

    /* Dynamically load selected DXVK backend (3.2.1 definitive
     * default since 6.0.4, 2.6.9-gplall fallback, 1.10.3-async,
     * 1.9.2) with automatic fallback to 2.6.9 then 1.9.2 when the
     * requested .so fails to load. Device-creation fallback: the
     * driver probe (vk_driver.cpp) already rejected candidates
     * lacking the DXVK 3.2.1 Vulkan 1.3 + required-extension set
     * while a fallback driver remained; if the effective driver
     * still lacks them (RE2_VK_DXVK321_OK=0), downgrade the
     * backend to 2.6.9 here, before any device creation, instead
     * of letting DXVK 3.2.1 fail inside the game. */
    const char *dxvk_req = getenv("RE2_DXVK_BACKEND");
    int dxvk321_downgraded = 0;
    /* Mirror hp_dxvk_load_backend's parse (and vk_driver.cpp):
     * unset/empty/unknown requests load the 6.0.4 default 3.2.1,
     * so the requirements downgrade applies to them too; only an
     * explicit known other backend opts out. */
    /* Explicit 3.1.1 shares the 3.2.1 required-extension set
     * (v3.1.1 dxvk_device_info.cpp), so it takes the same
     * requirements downgrade below -- logged with its own name,
     * never silently masked as a working 3.1.1. */
    /* Explicit 3.2.0 (exact "3.2.0"/"320", matched before the
     * generic "3.2" below since "3.2.0" contains "3.2") shares
     * the same required-extension set (v3.2 dxvk_device_info.cpp:
     * Vulkan 1.3, maintenance5/6, load_store_op_none,
     * depth_clip_enable, robustness2), so it takes the same
     * requirements downgrade -- logged as 3.2.0, never masked
     * as the 3.2.1 default. */
    int dxvk_req_is_320 = dxvk_req && *dxvk_req
        && (strstr(dxvk_req, "3.2.0") || strstr(dxvk_req, "320"));
    /* Explicit 3.1.0 (exact "3.1.0"/"310", matched before the
     * generic "3.1" of 3.1.1 below since "3.1.0" contains "3.1")
     * shares the same required-extension set (v3.1
     * dxvk_device_info.cpp: Vulkan 1.3, maintenance5/6,
     * load_store_op_none, depth_clip_enable, robustness2), so it
     * takes the same requirements downgrade -- logged as 3.1.0,
     * never masked as 3.1.1. Bare "310" must also opt out of the
     * 3.2.1 branch below (it matches no opt-out there). */
    int dxvk_req_is_310 = dxvk_req && *dxvk_req
        && (strstr(dxvk_req, "3.1.0") || strstr(dxvk_req, "310"));
    int dxvk_req_is_311 = !dxvk_req_is_310 && dxvk_req && *dxvk_req
        && (strstr(dxvk_req, "3.1") || strstr(dxvk_req, "311"));
    int dxvk_req_is_321 = !dxvk_req_is_320 && !dxvk_req_is_310 && !(dxvk_req && *dxvk_req
        && !strstr(dxvk_req, "3.2") && !strstr(dxvk_req, "321")
        && !strstr(dxvk_req, "3.1") && !strstr(dxvk_req, "311")
        && (strstr(dxvk_req, "pan") || strstr(dxvk_req, "Pan")
            || strstr(dxvk_req, "Mali")
            || strstr(dxvk_req, "1.10") || strstr(dxvk_req, "1103")
            || strstr(dxvk_req, "async1103")
            || strstr(dxvk_req, "2.7") || strstr(dxvk_req, "271")
            || strstr(dxvk_req, "270")
            || strstr(dxvk_req, "2.6.2") || strstr(dxvk_req, "262")
            || dxvk_req[0] == '2' || strstr(dxvk_req, "gpl")
            || strstr(dxvk_req, "269")
            /* 1.7.3/1.7.2/1.5.5 are Vulkan 1.1 backends: no 3.x
             * requirements downgrade. Full "1.7.3"/"173",
             * "1.7.2"/"172" and "1.5.5"/"155" matches only,
             * never "1.7"/"1.5", so none of them can collide. */
            || strstr(dxvk_req, "1.7.3") || strstr(dxvk_req, "173")
            || strstr(dxvk_req, "1.7.2") || strstr(dxvk_req, "172")
            || strstr(dxvk_req, "1.5.5") || strstr(dxvk_req, "155")
            || strstr(dxvk_req, "1.9") || strstr(dxvk_req, "192")));
    if (dxvk_req_is_321 || dxvk_req_is_311 || dxvk_req_is_320 || dxvk_req_is_310) {
        const char *ok321 = getenv("RE2_VK_DXVK321_OK");
        if (ok321 && atoi(ok321) == 0) {
            w64_log("[dxvk] fallback: effective driver '%s' lacks DXVK %s requirements; using DXVK 2.6.9 (requested %s)",
                    getenv("RE2_VK_EFFECTIVE_NAME") ? getenv("RE2_VK_EFFECTIVE_NAME") : "?",
                    dxvk_req_is_320 ? "3.2.0" : dxvk_req_is_310 ? "3.1.0" : dxvk_req_is_311 ? "3.1.1" : "3.2.1",
                    dxvk_req ? dxvk_req : "(null=default 3.2.1)");
            dxvk_req = "2.6.9";
            dxvk321_downgraded = 1;
        }
    }
    if (hp_dxvk_load_backend(dxvk_req, w64_userdir, re2GetVulkanInstanceProcAddr()) != 0) {
        w64_log("[android] FATAL: failed to load any DXVK backend");
        return 1;
    }
    {
        pthread_t cache_th;
        if (pthread_create(&cache_th, NULL, cache_save_thread, NULL) == 0)
            pthread_detach(cache_th);
        else
            w64_log("[android] cache save thread create failed; exit/background saves still active");
    }
    /* Backend identity comes from the LOADED backend's name (after any
     * loader fallback), never from the request: cache dir and dxvk.conf
     * keys must match the code that is actually running. */
    enum { DXVK_BACKEND_192 = 0, DXVK_BACKEND_269 = 1, DXVK_BACKEND_1103 = 2, DXVK_BACKEND_321 = 3, DXVK_BACKEND_271 = 4, DXVK_BACKEND_311 = 5, DXVK_BACKEND_173 = 6, DXVK_BACKEND_172 = 7, DXVK_BACKEND_155 = 8, DXVK_BACKEND_PAN = 9, DXVK_BACKEND_320 = 10, DXVK_BACKEND_310 = 11, DXVK_BACKEND_270 = 12, DXVK_BACKEND_262 = 13 };
    const char *dxvk_loaded_name = hp_dxvk_backend_name();
    int dxvk_backend = DXVK_BACKEND_192;
    if (strstr(dxvk_loaded_name, "3.2.0") != NULL)
        /* Exact loaded name "3.2.0" FIRST: it contains "3.2", so
         * the generic 3.2.1 branch below would misread it as the
         * default (wrong cache dir + conf identity). */
        dxvk_backend = DXVK_BACKEND_320;
    else if (strstr(dxvk_loaded_name, "3.1.0") != NULL)
        /* Exact loaded name "3.1.0" before generic "3.1": it
         * contains "3.1", so the 3.1.1 branch below would misread
         * it as 3.1.1 (wrong cache dir + conf identity). */
        dxvk_backend = DXVK_BACKEND_310;
    else if (strstr(dxvk_loaded_name, "3.1") != NULL)
        /* Before "3.2"/generics: a loaded 3.1.1 must never be
         * misread as the 3.2.1 default (wrong cache dir + conf
         * keys that do not exist in 3.1.1). */
        dxvk_backend = DXVK_BACKEND_311;
    else if (strstr(dxvk_loaded_name, "3.2") != NULL)
        dxvk_backend = DXVK_BACKEND_321;
    else if (strstr(dxvk_loaded_name, "2.7.0") != NULL)
        /* Exact loaded name "2.7.0" before generic "2.7": it
         * contains "2.7", so the 2.7.1 branch below would misread
         * it as 2.7.1 (wrong cache dir + conf identity). */
        dxvk_backend = DXVK_BACKEND_270;
    else if (strstr(dxvk_loaded_name, "2.7") != NULL)
        /* Before "2.6": a loaded 2.7.1 must never be misread as the
         * 2.6.9-gplall backend (wrong cache dir + dead conf keys). */
        dxvk_backend = DXVK_BACKEND_271;
    else if (strstr(dxvk_loaded_name, "2.6.2") != NULL)
        /* Exact loaded name "2.6.2" before generic "2.6": it
         * contains "2.6", so the 2.6.9 branch below would misread
         * it as 2.6.9 (wrong cache dir + conf identity). */
        dxvk_backend = DXVK_BACKEND_262;
    else if (strstr(dxvk_loaded_name, "2.6") != NULL)
        dxvk_backend = DXVK_BACKEND_269;
    else if (strstr(dxvk_loaded_name, "1.7.3") != NULL)
        /* Exact loaded name "1.7.3", before "1.10"/the 1.9.2
         * default: a loaded 1.7.3 must never be misread as another
         * backend (wrong cache dir + dead conf keys). */
        dxvk_backend = DXVK_BACKEND_173;
    else if (strstr(dxvk_loaded_name, "1.7.2") != NULL)
        /* Exact loaded name "1.7.2", same reasoning; it does not
         * match the "1.7.3" branch above and must not fall to the
         * 1.9.2 default. */
        dxvk_backend = DXVK_BACKEND_172;
    else if (strstr(dxvk_loaded_name, "1.5.5") != NULL)
        /* Exact loaded name "1.5.5", same reasoning; before
         * "1.10"/the 1.9.2 default so it cannot be misread. */
        dxvk_backend = DXVK_BACKEND_155;
    else if (strstr(dxvk_loaded_name, "Mali") != NULL)
        /* Exact loaded name "1.10 Mali" (panDXVK), BEFORE the
         * generic "1.10" branch: a loaded panDXVK must never be
         * misread as 1.10.3-async (wrong cache dir + dead conf
         * keys), and "1.10.3-async" contains no "Mali". */
        dxvk_backend = DXVK_BACKEND_PAN;
    else if (strstr(dxvk_loaded_name, "1.10") != NULL)
        dxvk_backend = DXVK_BACKEND_1103;
    int is_dxvk_269 = (dxvk_backend == DXVK_BACKEND_269);
    int is_dxvk_1103 = (dxvk_backend == DXVK_BACKEND_1103);
    int is_dxvk_321 = (dxvk_backend == DXVK_BACKEND_321);
    int is_dxvk_271 = (dxvk_backend == DXVK_BACKEND_271);
    int is_dxvk_311 = (dxvk_backend == DXVK_BACKEND_311);
    int is_dxvk_173 = (dxvk_backend == DXVK_BACKEND_173);
    int is_dxvk_172 = (dxvk_backend == DXVK_BACKEND_172);
    int is_dxvk_155 = (dxvk_backend == DXVK_BACKEND_155);
    int is_dxvk_pan = (dxvk_backend == DXVK_BACKEND_PAN);
    int is_dxvk_320 = (dxvk_backend == DXVK_BACKEND_320);
    int is_dxvk_310 = (dxvk_backend == DXVK_BACKEND_310);
    int is_dxvk_270 = (dxvk_backend == DXVK_BACKEND_270);
    int is_dxvk_262 = (dxvk_backend == DXVK_BACKEND_262);
    /* 1.7.2/1.7.3 share one conf block: their option sets were
     * verified identical (dxvk/d3d11/dxgi_options.cpp byte-equal
     * between v1.7.2 and v1.7.3, maxFeatureLevel read in
     * d3d11_device.cpp in both). 1.5.5 shares that block too:
     * dxvk_options.cpp/dxgi_options.cpp are byte-identical to
     * v1.7.2 and d3d11_options.cpp differs only by the missing
     * dxgi.tearFree read -- so the one place tearFree is emitted
     * below stays gated on is_dxvk_17x, never on 1.5.5 (no
     * tearFree key in either spelling there). Cache dirs and
     * log names stay per-backend. */
    int is_dxvk_17x = (is_dxvk_173 || is_dxvk_172);
    int is_dxvk_legacy = (is_dxvk_17x || is_dxvk_155);
    /* Boot log of the EFFECTIVE DXVK version (after any loader
     * fallback), so a phone log always proves which backend ran. */
    {
        /* Light-shader swap infrastructure (opt-in, default OFF,
         * HP_SHADER_LIGHT_SWAP=1): NO expensive-shader candidate
         * is registered yet -- there is no per-shader GPU-time
         * evidence from the owner's phone identifying a safe
         * replacement, and inventing one risks the image. The
         * toggle/env/log path exists so a candidate identified
         * from a phone log (shader hash + measured cost) can be
         * registered here behind the same default-OFF toggle in
         * a later build. Until then ON is an explicit logged
         * no-op and the image is bit-identical either way. */
        static const char *const hp_shader_light_candidates[] = { NULL };
        const char *sl = getenv("HP_SHADER_LIGHT_SWAP");
        int sl_on = (sl && *sl && atoi(sl) != 0);
        w64_log("[shader-light] swap=%s candidates=%d (infrastructure only; no candidate registered, no shader replaced)",
                sl_on ? "on" : "off",
                (int)(sizeof hp_shader_light_candidates / sizeof hp_shader_light_candidates[0]) - 1);
    }
    w64_log("[dxvk] effective backend=%s requested=%s fallback=%s driver='%s' (6.0.4: 3.2.1+FristOneRR definitive default, 2.6.9+rc17 fallback)",
            dxvk_loaded_name, dxvk_req ? dxvk_req : "(null)",
            dxvk321_downgraded ? (dxvk_req_is_320 ? "dxvk320-requirements" : dxvk_req_is_310 ? "dxvk310-requirements" : dxvk_req_is_311 ? "dxvk311-requirements" : "dxvk321-requirements") : "none",
            getenv("RE2_VK_EFFECTIVE_NAME") ? getenv("RE2_VK_EFFECTIVE_NAME") : "?");
    if (is_dxvk_269 || is_dxvk_1103 || is_dxvk_321 || is_dxvk_271 || is_dxvk_311 || is_dxvk_legacy || is_dxvk_pan || is_dxvk_320 || is_dxvk_310 || is_dxvk_270 || is_dxvk_262) {
        char cdir[1200];
        snprintf(cdir, sizeof cdir, "%s/%s", w64_userdir,
                 is_dxvk_269 ? "dxvk269_cache"
                 : is_dxvk_321 ? "dxvk321_cache"
                 : is_dxvk_311 ? "dxvk311_cache"
                 : is_dxvk_271 ? "dxvk271_cache"
                 : is_dxvk_173 ? "dxvk173_cache"
                 : is_dxvk_172 ? "dxvk172_cache"
                 : is_dxvk_155 ? "dxvk155_cache"
                 : is_dxvk_pan ? "dxvkpan_cache"
                 : is_dxvk_320 ? "dxvk320_cache"
                 : is_dxvk_310 ? "dxvk310_cache"
                 : is_dxvk_270 ? "dxvk270_cache"
                 : is_dxvk_262 ? "dxvk262_cache" : "dxvk1103_cache");
        mkdirs(cdir);
        setenv("DXVK_STATE_CACHE_PATH", cdir, 1);
        /* Profile-guided shader warmup (owner request
         * 2026-12-19): the combinations recorded while playing
         * live in this per-backend cache dir; DXVK's own
         * state-cache workers precompile them in the background
         * on this boot. No config/GPL/sampler change here --
         * only an inventory log line proving what was recorded
         * (the launcher keeps an atomic backup + inventory in
         * ShaderWarmup.java). RE2_SHADER_WARMUP=0 silences the
         * log and the launcher bookkeeping; DXVK caching itself
         * is untouched either way. */
        {
            const char *warm = getenv("RE2_SHADER_WARMUP");
            if (!warm || strcmp(warm, "0") != 0) {
                DIR *d = opendir(cdir);
                long long total = 0;
                int nfiles = 0;
                if (d) {
                    struct dirent *e;
                    while ((e = readdir(d)) != NULL) {
                        char fp[1400];
                        struct stat st;
                        if (e->d_name[0] == '.') continue;
                        snprintf(fp, sizeof fp, "%s/%s", cdir, e->d_name);
                        if (stat(fp, &st) == 0 && S_ISREG(st.st_mode)
                                && !strstr(e->d_name, ".warmup-bak")
                                && !strstr(e->d_name, ".tmp")) {
                            total += (long long)st.st_size;
                            nfiles++;
                        }
                    }
                    closedir(d);
                }
                w64_log("[shader-warmup] backend cache dir=%s files=%d bytes=%lld recorded combinations preserved; DXVK precompiles them in background this boot (no FPS promised)", cdir, nfiles, total);
            }
        }
        /* Upstream 3.2.1/3.1.1/3.2.0/3.1.0 shader cache env
         * (dxvk_shader_cache.cpp); same separate per-backend dir,
         * never mixed with dxvk269_cache or each other. */
        if (is_dxvk_321 || is_dxvk_311 || is_dxvk_320 || is_dxvk_310)
            setenv("DXVK_SHADER_CACHE_PATH", cdir, 1);
    }
    const char *async_mode = getenv("RE2_DXVK_ASYNC");
    if (!async_mode || !*async_mode) async_mode = "gpl_async";
    int async_on = (strcmp(async_mode, "off") != 0);
    int gpl_on = (strcmp(async_mode, "async") != 0);
    /* Driver preflight (vk_driver.cpp) sets RE2_VK_NO_GPL when the selected
     * Vulkan driver lacks VK_EXT_graphics_pipeline_library: requesting GPL in
     * dxvk.conf there can fail DXVK logical-device creation. Degrade to regular
     * pipeline compilation (async stays on) instead of aborting. */
    if (gpl_on && getenv("RE2_VK_NO_GPL") && atoi(getenv("RE2_VK_NO_GPL")) != 0) {
        gpl_on = 0;
        w64_log("[android] GPL disabled by driver preflight (no VK_EXT_graphics_pipeline_library); async pipeline compile fallback");
    }
    /* Mali/PanVK + 2.6.9-gplall: GPL off (Eai request 2026-12-15).
     * enableGraphicsPipelineLibrary=Auto + gplAsyncCache=True grow the
     * pipeline cache (~7 MB in his log) and weigh on PanVK after some
     * minutes; async pipeline compile stays on without GPL. Mali scope:
     * vendor 0x13B5 (System preflight) or detected GPU name (PanVK path
     * does not set the vendor env). Resolution/swapchain/VRAM untouched. */
    const char *gpu_name = re2GetDetectedGpu();
    const char *vendor_pre = getenv("RE2_VK_VENDOR_ID");
    int is_mali_gpu = (vendor_pre && strtol(vendor_pre, NULL, 0) == 0x13B5)
        || (gpu_name && strstr(gpu_name, "Mali") != NULL);
    /* kfail470 (owner's 6.0.3 log): FristOneRR's Kraid shader
     * compiler panics on a fragment shader with a
     * VK_FORMAT_B10G11R11_UFLOAT_PACK32 color attachment
     * (fs.55f71f17..., error -13, "Kraid off for this process").
     * The DXVK 3.2.1 build remaps DXGI_FORMAT_R11G11B10_FLOAT to
     * VK_FORMAT_R16G16B16A16_SFLOAT when HP_R11G11B10_RGBA16F=1
     * (prepare_321.py patch in DXGIVkFormatTable). Gate it on
     * exactly the proven-broken combo -- Mali + effective
     * FristOneRR driver + DXVK 3.2.1 (the mali_g99 definitive
     * profile) -- so rc17/2.6.9 paths keep the packed format.
     * setenv overwrite=0: an explicit debug.re7recomp.env
     * HP_R11G11B10_RGBA16F=0/1 always wins (kill-switch/bisect).
     * Cost: RGBA16F is 8 B/texel vs 4 B packed (2x bandwidth and
     * memory for those targets), accepted to avoid the panic. */
    {
        const char *eff_drv = getenv("RE2_VK_EFFECTIVE_NAME");
        int frist_effective = eff_drv && strstr(eff_drv, "FristOneRR") != NULL;
        /* 3.1.1, 3.2.0 and 3.1.0 have the same
         * formatsAreBufferCopyCompatible copy path as 3.2.1, so
         * prepare_311.py/prepare_320.py/prepare_310.py port the
         * remap unchanged and they take the same Mali+FristOneRR
         * gate. */
        if ((is_dxvk_321 || is_dxvk_311 || is_dxvk_320 || is_dxvk_310) && is_mali_gpu && frist_effective)
            setenv("HP_R11G11B10_RGBA16F", "1", 0);
        w64_log("[dxvk] R11G11B10->RGBA16F remap=%s (kfail470 Kraid guard; mali=%d frist=%d dxvk321=%d dxvk311=%d dxvk320=%d dxvk310=%d dxvk270=%d dxvk262=%d dxvk271=%d; HP_R11G11B10_RGBA16F=0 disables)",
                getenv("HP_R11G11B10_RGBA16F") ? getenv("HP_R11G11B10_RGBA16F") : "0(unset)",
                is_mali_gpu, frist_effective, is_dxvk_321, is_dxvk_311, is_dxvk_320, is_dxvk_310, is_dxvk_270, is_dxvk_262, is_dxvk_271);
        /* HP hot-first shader compilation (owner-authorized
         * 2026-12-20, AOT variant experiment): prepare_321.py
         * step 16 records shaders bound while still uncompiled
         * in dxvk321_cache/hp_hotfirst.txt and, on the next boot,
         * queues the first 1024 recorded at High priority (all
         * compiler workers); everything else stays Normal
         * (upstream -- unrecorded is never demoted, the signal
         * is incomplete: compute/already-compiled never record).
         * DXVK 3.2.1 only; other backends have no such patch.
         * Default ON in this AOT tree; setenv overwrite=0 so an
         * explicit HP_DXVK_HOTFIRST=0 always wins (kill-switch =
         * exact upstream scheduling, no file touched). Porting
         * to the main line needs the owner's explicit decision.
         * Master catalog (1.0.23-aot.1): the launcher installs
         * dxvk321_cache/hp_hotfirst_master.txt (bundled asset or
         * user update file, validated in HotFirstCatalog.java);
         * DXVK grants it only the High slots the local recording
         * does not use, gameplay-tagged first, so a new install
         * starts mapped and an established user is never
         * reordered. Same kill-switch disables both files. */
        if (is_dxvk_321) {
            setenv("HP_DXVK_HOTFIRST", "1", 0);
            w64_log("[dxvk] hot-first=%s (3.2.1 only; compile-miss order in dxvk321_cache/hp_hotfirst.txt + master catalog hp_hotfirst_master.txt filling unused High slots; HP_DXVK_HOTFIRST=0 disables)",
                    getenv("HP_DXVK_HOTFIRST") ? getenv("HP_DXVK_HOTFIRST") : "0(unset)");
        }
        if (is_dxvk_legacy && is_mali_gpu && frist_effective)
            /* prepare_173/172/155.py do not port the remap
             * (1.7.3/1.7.2/1.5.5 have no formatsAreBufferCopyCompatible
             * copy path; same blocker as 2.7.1). Same Kraid panic
             * class may recur on this combo; it was non-fatal in
             * the 6.0.4 session (Kraid off, game continued). */
            w64_log("[dxvk] %s+Mali+FristOneRR: R11G11B10 remap NOT applied (not ported to %s); kfail470 Kraid panic class possible",
                    dxvk_loaded_name, dxvk_loaded_name);
        if (is_dxvk_pan && is_mali_gpu && frist_effective)
            /* prepare_pan.py does not port the remap (panDXVK is
             * 1.10.3-based and has no formatsAreBufferCopyCompatible
             * copy path; same blocker as 2.7.1/legacy). Same
             * Kraid panic class may recur on this combo; it was
             * non-fatal in the 6.0.4 session (Kraid off, game
             * continued). */
            w64_log("[dxvk] 1.10 Mali+Mali+FristOneRR: R11G11B10 remap NOT applied (not ported to panDXVK); kfail470 Kraid panic class possible");
        if (is_dxvk_271 && is_mali_gpu && frist_effective)
            /* prepare_271.py does not port the remap (2.7.1 copy
             * paths differ from 3.2.1; see its header). Same Kraid
             * panic class may recur on this combo; it was non-fatal
             * in the 6.0.4 session (Kraid off, game continued). */
            w64_log("[dxvk] 2.7.1+Mali+FristOneRR: R11G11B10 remap NOT applied (not ported to 2.7.1); kfail470 Kraid panic class possible");
        if (is_dxvk_270 && is_mali_gpu && frist_effective)
            /* prepare_270.py does not port the remap (2.7.0 has no
             * formatsAreBufferCopyCompatible copy path, same
             * blocker as 2.7.1; see its header). Same Kraid panic
             * class may recur on this combo; it was non-fatal in
             * the 6.0.4 session (Kraid off, game continued). */
            w64_log("[dxvk] 2.7.0+Mali+FristOneRR: R11G11B10 remap NOT applied (not ported to 2.7.0); kfail470 Kraid panic class possible");
        if (is_dxvk_262 && is_mali_gpu && frist_effective)
            /* prepare_262.py does not port the remap (2.6.2 has no
             * formatsAreBufferCopyCompatible copy path, same
             * blocker as 2.7.0/2.7.1; see its header). Same Kraid
             * panic class may recur on this combo; it was non-fatal
             * in the 6.0.4 session (Kraid off, game continued). */
            w64_log("[dxvk] 2.6.2+Mali+FristOneRR: R11G11B10 remap NOT applied (not ported to 2.6.2); kfail470 Kraid panic class possible");
    }
    int mali_269_no_gpl = is_dxvk_269 && is_mali_gpu;
    /* White/blown foliage on 0.5.17 (visual report, no texture/shader
     * error in log): dxvk.useEarlyDiscard=True and
     * d3d11.floatControls=False were both emitted, neither proven
     * guilty. One default at a time (owner request 2026-12-17):
     * floatControls flipped first (True on Mali, below) and the
     * on-phone test still showed blown-white foliage/sky with
     * floatControls=True confirmed in the log, so that hypothesis
     * alone did not resolve it. Next single step: the Mali default
     * for useEarlyDiscard flips to False. Hypothesis only, unproven:
     * the early-discard path may interact badly with PanVK/TBDR in
     * the foliage/sky passes; only the same-scene phone test decides. Explicit env still wins both
     * ways (HP_DXVK_USE_EARLY_DISCARD=1 restores True on Mali, =0
     * forces False); unset/empty uses the Mali=False / non-Mali=True
     * default, so non-Mali behaviour is unchanged. Emitted in the
     * Mali 2.6.9 + 1.10.3 blocks below. Possible cost: losing the
     * early-discard optimization may cost some GPU time on Mali --
     * no FPS gain or loss is claimed either way.
     *
     * floatControls evidence: the proven guard is Qualcomm-proprietary
     * only -- prepare.py/prepare_1103.py patch DXVK so floatControls
     * defaults off solely when driverID == VK_DRIVER_ID_QUALCOMM_
     * PROPRIETARY_KHR (Adreno 830: SignedZeroInfNanPreserve makes
     * gl_FragCoord read (0,0), collapsing the post chain to one
     * texel); on every other driver DXVK's own default is True.
     * PanVK is Mesa, not Qualcomm proprietary, so that bug class does
     * not apply here; the unconditional False in the common conf
     * block came from the Adreno-oriented base fork and was never
     * validated as needed on Mali -- it only overrode DXVK's True
     * default. Without float controls the driver is free to flush /
     * fast-math NaN/Inf in lighting/bloom, a plausible (unproven)
     * mechanism for blown-white foliage. So: Mali defaults to True
     * (DXVK's intended default), non-Mali keeps False exactly (the
     * proven Adreno guard cannot be overridden by env), and
     * HP_DXVK_FLOAT_CONTROLS=0 is the kill-switch back to False on
     * Mali if the post chain breaks. prepare_269.py has no
     * floatControls patch at all, so on the 2.6.9 play backend the
     * conf value below is the only control. */
    const char *ued_env = getenv("HP_DXVK_USE_EARLY_DISCARD");
    int use_early_discard = (ued_env && *ued_env)
        ? (atoi(ued_env) != 0)
        : !is_mali_gpu;
    const char *fc_env = getenv("HP_DXVK_FLOAT_CONTROLS");
    int float_controls = is_mali_gpu
        && !(fc_env && *fc_env && atoi(fc_env) == 0);
    if (is_dxvk_legacy && gpl_on) {
        /* 1.7.3/1.7.2/1.5.5: no GPL/async keys exist upstream
         * (enableGraphicsPipelineLibrary/enableAsync/gplAsyncCache
         * all absent in v1.7.3, v1.7.2 and v1.5.5) and the async
         * pipeline patch is not ported, so there is nothing to
         * enable; upstream state-cache workers still precompile.
         * dxvk.useEarlyDiscard DOES exist in all three and is
         * emitted in the shared legacy conf block below. */
        gpl_on = 0;
        w64_log("[dxvk] %s: GPL/async off (no GPL/async keys in upstream %s, async not ported; disableMsaa/samplerLodBias/floatControls/ignoreGraphicsBarriers/hideNvidiaGpu keys do not exist, not emitted)",
                dxvk_loaded_name, dxvk_loaded_name);
    }
    if (is_dxvk_270 && gpl_on) {
        /* 2.7.0: GPL off (owner rule, same as 3.2.1 and Mali
         * 2.6.9). No gplAsyncCache key upstream;
         * enableGraphicsPipelineLibrary=False in the 2.7.0 conf
         * block below is the whole control. */
        gpl_on = 0;
        w64_log("[dxvk] 2.7.0: GPL off (enableGraphicsPipelineLibrary=False; gplAsyncCache/useEarlyDiscard/framePace/minSwapchainLatency/enableAsync keys do not exist upstream, not emitted)");
    }
    if (is_dxvk_262 && gpl_on) {
        /* 2.6.2: GPL off (owner rule, same as 3.2.1 and Mali
         * 2.6.9). No gplAsyncCache key upstream;
         * enableGraphicsPipelineLibrary=False in the 2.6.2 conf
         * block below is the whole control. */
        gpl_on = 0;
        w64_log("[dxvk] 2.6.2: GPL off (enableGraphicsPipelineLibrary=False; gplAsyncCache/useEarlyDiscard/framePace/minSwapchainLatency/enableAsync/enableDescriptorBuffer keys do not exist upstream, not emitted)");
    }
    if (is_dxvk_271 && gpl_on) {
        /* 2.7.1: GPL off (owner rule, same as 3.2.1 and Mali
         * 2.6.9). No gplAsyncCache key upstream;
         * enableGraphicsPipelineLibrary=False in the 2.7.1 conf
         * block below is the whole control. */
        gpl_on = 0;
        w64_log("[dxvk] 2.7.1: GPL off (enableGraphicsPipelineLibrary=False; gplAsyncCache/useEarlyDiscard/framePace/minSwapchainLatency/enableAsync keys do not exist upstream, not emitted)");
    }
    if (is_dxvk_310 && gpl_on) {
        /* 3.1.0: GPL off (owner rule, same as 3.2.1). No
         * gplAsyncCache key upstream; enableGraphicsPipelineLibrary
         * =False in the 3.1.0 conf block below is the whole control. */
        gpl_on = 0;
        w64_log("[dxvk] 3.1.0: GPL off (enableGraphicsPipelineLibrary=False; gplAsyncCache/useEarlyDiscard/framePace/minSwapchainLatency/enablePresentTiming/zeroShaderScratchMemory keys do not exist in 3.1.0, not emitted)");
    }
    if (is_dxvk_311 && gpl_on) {
        /* 3.1.1: GPL off (owner rule, same as 3.2.1). No
         * gplAsyncCache key upstream; enableGraphicsPipelineLibrary
         * =False in the 3.1.1 conf block below is the whole control. */
        gpl_on = 0;
        w64_log("[dxvk] 3.1.1: GPL off (enableGraphicsPipelineLibrary=False; gplAsyncCache/useEarlyDiscard/framePace/minSwapchainLatency/enablePresentTiming/zeroShaderScratchMemory keys do not exist in 3.1.1, not emitted)");
    }
    if (is_dxvk_320 && gpl_on) {
        /* 3.2.0: GPL off (owner rule, same as 3.2.1). No
         * gplAsyncCache key upstream; enableGraphicsPipelineLibrary
         * =False in the 3.2.0 conf block below is the whole control. */
        gpl_on = 0;
        w64_log("[dxvk] 3.2.0: GPL off (enableGraphicsPipelineLibrary=False; gplAsyncCache/useEarlyDiscard/framePace/minSwapchainLatency keys do not exist upstream, not emitted)");
    }
    if (is_dxvk_321 && gpl_on) {
        /* 3.2.1: GPL off (owner rule, same as Mali 2.6.9). There is
         * no gplAsyncCache key upstream; enableGraphicsPipelineLibrary
         * =False in the 3.2.1 conf block below is the whole control. */
        gpl_on = 0;
        w64_log("[dxvk] 3.2.1: GPL off (enableGraphicsPipelineLibrary=False; gplAsyncCache/useEarlyDiscard/framePace/minSwapchainLatency keys do not exist upstream, not emitted)");
    }
    if (mali_269_no_gpl && gpl_on) {
        gpl_on = 0;
        w64_log("[dxvk] Mali 2.6.9: GPL off (enableGraphicsPipelineLibrary=False, gplAsyncCache=False, dxvk.useEarlyDiscard=%s, enableAsync=%s)",
                use_early_discard ? "True" : "False",
                async_on ? "True" : "False");
    }
    setenv("DXVK_ASYNC", async_on ? "1" : "0", 1);
    setenv("DXVK_GPLASYNCCACHE", (is_dxvk_269 && async_on && gpl_on) ? "1" : "0", 1);
    /* System (stock) driver on ARM Mali (vendor 0x13B5, from vk_driver
     * preflight): light DXVK defaults + 2048 MB VRAM cap + pipeline-cache
     * guard, scoped to this mode only -- PanVK/custom path untouched. */
    const char *vendor_env = getenv("RE2_VK_VENDOR_ID");
    int system_mali = getenv("RE2_VK_SYSTEM") && atoi(getenv("RE2_VK_SYSTEM")) != 0
        && vendor_env && strtol(vendor_env, NULL, 0) == 0x13B5;
    const char *vram_manual_env = getenv("W64_VRAM_MB");
    int vram_manual = vram_manual_env && *vram_manual_env;
    /* Reported VRAM budget cap emitted as dxgi.maxDeviceMemory
     * below (all DXVK branches): auto/1800 keeps the proven 1800;
     * a manual value BELOW 1800 (the CPU4+VRAM1500 test preset)
     * now emits that value -- previously any manual != 1800
     * emitted NO cap, so DXVK reported the real ~2.24 GiB budget
     * and a "lower VRAM" test would have raised the DXGI-side
     * budget while lowering only the D3DKMT one (re2_compat.c),
     * inverting half the experiment. Manual ABOVE 1800 keeps the
     * exact previous behaviour (manual choice wins, no cap).
     * This is a reported budget the streaming pool sizes against,
     * not a hard allocation cap. */
    int vram_cap_mb = 1800;
    int vram_emit_cap = 1;
    if (vram_manual) {
        long v = strtol(vram_manual_env, NULL, 10);
        if (v >= 1024 && v < 1800)
            vram_cap_mb = (int)v;
        else if (v > 1800)
            vram_emit_cap = 0;
    }
    if (system_mali) {
        if (!vram_manual) setenv("W64_VRAM_MB", "1800", 1);
        char mp[1200], cp[1200];
        snprintf(mp, sizeof mp, "%s/.system_boot_incomplete", w64_userdir);
        if (access(mp, F_OK) == 0) {
            /* Previous System boot never reached a present: the native
             * driver may have failed validating the pipeline cache.
             * Drop it (DXVK rebuilds) instead of feeding it back. */
            snprintf(cp, sizeof cp, "%s/vk_pipeline.cache", w64_userdir); unlink(cp);
            snprintf(cp, sizeof cp, "%s/vk_pipeline.cache.tmp", w64_userdir); unlink(cp);
            w64_log("[dxvk] System+Mali: previous boot incomplete, vk_pipeline.cache cleared");
        }
        FILE *mf = fopen(mp, "w"); if (mf) fclose(mf);
        w64_log("[dxvk] System+Mali (0x13B5): VRAM cap %s MB, compilerThreads=2, tearFree=False, disableMsaa=True, tbdrSafe=%s",
                vram_manual ? vram_manual_env : "1800", tbdr_safe ? "on" : "off");
    }
    const char *sh_env = getenv("HP_DXVK_ASYNC_THREADS");
    /* 6.0.4: default 3 compiler threads (mali_g99 profile value;
     * the launcher pref defaults to "3" and the preset writes "3").
     * An explicit launcher choice always wins via the env; unset
     * (native-only launch) also gets 3. dxvk.conf is read once at
     * device creation, so the count is boot-time only. */
    int compiler_threads = (sh_env && *sh_env) ? atoi(sh_env) : 3;
    if (compiler_threads < 1) compiler_threads = 1;
    if (compiler_threads > 6) compiler_threads = 6;
    w64_log("[dxvk] numCompilerThreads=%d source=%s (default 3 since 6.0.4; explicit launcher choice wins, conf is boot-time only)",
            compiler_threads, (sh_env && *sh_env) ? "HP_DXVK_ASYNC_THREADS" : "default");

    if (!getenv("DXVK_CONFIG_FILE")) {
        char confp[1200];
        snprintf(confp, sizeof confp, "%s/dxvk.conf", w64_userdir);
        FILE *cf = fopen(confp, "w");
        if (cf) {
            /* Mali-G57 TBDR defaults (2026-12-15, Eai request; keys verified
             * against the DXVK dxvk.conf reference, present since 1.9.2):
             * maxFeatureLevel=11_0 caps the reported D3D11 level at what
             * RE7 (DX11 non-RT) needs, avoiding 11_1/12_x code paths PanVK
             * may expose poorly; maxTessFactor=8 is the minimum supported
             * cap (8..64) -- it limits tessellation cost, it does NOT
             * disable tessellation, and there is no safe DXVK key to
             * disable compute shaders (RE7 uses compute for effects;
             * killing it would break rendering), so none is emitted.
             * relaxedBarriers=True is the requested Mali default and is no
             * longer gated by TBDR Safe (that toggle still gates
             * ignoreGraphicsBarriers + the TBDR_OPT/RP_OPT env shortcuts);
             * HP_DXVK_RELAXED_BARRIERS=0 is the kill-switch if corruption
             * appears. Risk class: ignored UAV hazards can corrupt
             * textures/decals -- unproven on Eai's phone until his test. */
            const char *rb_env = getenv("HP_DXVK_RELAXED_BARRIERS");
            int relaxed_barriers = !(rb_env && *rb_env && atoi(rb_env) == 0);
            /* d3d11.disableMsaa does NOT exist in upstream
             * 1.7.3/1.7.2/1.5.5 (verified d3d11_options.cpp in
             * all three), so it is not emitted for them -- MSAA
             * there follows the game's own requests.
             * d3d11.maxFeatureLevel DOES exist in all three (read
             * in d3d11_device.cpp GetMaxFeatureLevel, not
             * d3d11_options.cpp; "11_0" is a valid value), so it
             * stays in the common block for every backend. */
            if (!is_dxvk_legacy)
                fprintf(cf, "d3d11.disableMsaa = True\n");
            fprintf(cf,
                "d3d11.maxFeatureLevel = 11_0\n"
                "d3d11.maxTessFactor = 8\n"
                "d3d11.relaxedBarriers = %s\n"
                "dxgi.maxFrameLatency = %d\n",
                relaxed_barriers ? "True" : "False",
                frame_q);
            /* d3d11.floatControls exists in 1.9.2/1.10.3/2.6.9-gplall
             * and 2.7.1/2.7.0/2.6.2 but NOT in upstream 3.2.1/3.1.1 (no such
             * config key; float controls are decided from device
             * features there), so it is not emitted for them -- a
             * dead key would only look like control we do not have. */
            if (!is_dxvk_321 && !is_dxvk_311 && !is_dxvk_320 && !is_dxvk_310 && !is_dxvk_legacy)
                fprintf(cf, "d3d11.floatControls = %s\n",
                        float_controls ? "True" : "False");
            /* System (stock) driver mode, marked by vk_driver.cpp preflight
             * (RE2_VK_SYSTEM=1): hideNvidiaGpu is a real dxvk.conf key
             * (present since 1.9.2) -- some games take NVIDIA code paths
             * from the reported vendor and crash on Mali; reporting a
             * non-NVIDIA GPU avoids that. maxFeatureLevel=11_0 above is in
             * the common block, so System is already covered. PanVK/custom
             * path does not emit this (proven working, untouched). */
            if (getenv("RE2_VK_SYSTEM") && atoi(getenv("RE2_VK_SYSTEM")) != 0) {
                /* Reviewer fix (6.0.2): upstream 3.2.1 has no
                 * dxvk.hideNvidiaGpu key -- the real key there is
                 * dxgi.hideNvidiaGpu (dxgi_options.cpp). Emit the
                 * real key for 3.2.1 only; older backends keep the
                 * exact previous line (proven path untouched). */
                /* Same for upstream 2.7.1/2.7.0/2.6.2/3.1.1/3.2.0/3.1.0 (dxgi_options.cpp). */
                if (is_dxvk_legacy || is_dxvk_pan)
                    /* 1.7.3/1.7.2/1.5.5 and panDXVK have no
                     * hideNvidiaGpu key
                     * in either spelling (verified dxgi_options.cpp
                     * in all three); the real vendor-spoof control is
                     * dxgi.nvapiHack (default True upstream, pinned
                     * so a per-app profile cannot flip it). */
                    fprintf(cf, "dxgi.nvapiHack = True\n");
                else
                    fprintf(cf, (is_dxvk_321 || is_dxvk_271 || is_dxvk_270 || is_dxvk_262 || is_dxvk_311 || is_dxvk_320 || is_dxvk_310) ? "dxgi.hideNvidiaGpu = True\n"
                                            : "dxvk.hideNvidiaGpu = True\n");
                if (system_mali && !is_dxvk_155)
                    /* dxvk.tearFree is a real DXVK key (present since
                     * 1.9.2; dxgi.tearFree in 1.7.x); False avoids
                     * tear-free present paths the stock Mali WSI
                     * handles poorly. 1.5.5 has NO tearFree key in
                     * either spelling (verified: grep zero in
                     * v1.5.5), so nothing is emitted for it -- a
                     * dead key would only look like control we do
                     * not have. maxFeatureLevel=11_0 is already in
                     * the common block above. */
                    fprintf(cf, (is_dxvk_17x || is_dxvk_pan) ? "dxgi.tearFree = False\n" : "dxvk.tearFree = False\n");
                if (is_dxvk_legacy || is_dxvk_pan)
                    w64_log("[dxvk] System driver mode: dxgi.nvapiHack=True (%s has no hideNvidiaGpu key)", dxvk_loaded_name);
                else
                    w64_log("[dxvk] System driver mode: dxvk.hideNvidiaGpu=True, d3d11.maxFeatureLevel=11_0");
            }
            /* WinlatorMali evidence (Eai's own logs, 2026-12-12): the
             * wrapper-leegao stack runs DXVK 1.10.3-async with an aggressive
             * conf. Keys are adopted only where support is evidenced:
             * ignoreGraphicsBarriers exists in the 1.9.2/1.10.3 sources
             * (prepare.py/prepare_1103.py patch its config read) and is a
             * barrier-relaxing option with the same visual-corruption risk
             * class as relaxedBarriers, so it follows the TBDR Safe toggle
             * (default safe = False). Not emitted for 2.6.9: no evidence in
             * prepare_269.py that the key exists there. */
            /* ignoreGraphicsBarriers also does not exist in 3.2.1/2.7.1/2.7.0/2.6.2/3.1.1/3.2.0/3.1.0. */
            if (!is_dxvk_269 && !is_dxvk_321 && !is_dxvk_271 && !is_dxvk_270 && !is_dxvk_262 && !is_dxvk_311 && !is_dxvk_320 && !is_dxvk_310 && !is_dxvk_legacy)
                fprintf(cf, "d3d11.ignoreGraphicsBarriers = %s\n",
                        tbdr_safe ? "False" : "True");
            if (is_dxvk_269) {
                /* 2.6.9-gplall only: framepacer + minSwapchainLatency exist
                 * here (prepare_269.py patches dxvk_presenter.cpp's
                 * options.minSwapchainLatency bool and dxvk_device.cpp
                 * includes framepacer/dxvk_framepacer.h). Neither key is
                 * emitted for 1.9.2/1.10.3: their prepare scripts have no
                 * framepacer/minSwapchainLatency at all, and an unknown or
                 * low-latency pacing mode is a crash risk on Mali.
                 * framePace pinned to the safe "max-frame-latency" (the
                 * gplall default since 2.6.8) EXCEPT on Mali/PanVK, where
                 * Eai requested (2026-12-15) "low-latency" +
                 * minSwapchainLatency=False: with True the CPU blocks
                 * waiting on the GPU, stalling XAudio2 and the Lazy JIT.
                 * Both values verified against the gplall fork docs
                 * (framePace is a quoted string; minSwapchainLatency is a
                 * BOOL, not a count -- the old code wrote the FrameQ
                 * integer, an undefined parse). Risk noted: low-latency
                 * pacing can misbehave on mobile GPUs without 64-bit
                 * timestamps; the on-phone test decides. Non-Mali keeps
                 * max-frame-latency and True only at FrameQ=1 (minimum
                 * swapchain images); FrameQ 2/3 keep the extra image
                 * their deeper queue can use. dxvk.conf keys only --
                 * ResizeBuffers/resolution/swapchain creation untouched. */
                fprintf(cf,
                    "dxvk.enableGraphicsPipelineLibrary = %s\n"
                    "dxvk.enableAsync = %s\n"
                    "dxvk.gplAsyncCache = %s\n"
                    "dxvk.numCompilerThreads = %d\n"
                    "dxvk.framePace = \"%s\"\n"
                    "dxvk.minSwapchainLatency = %s\n",
                    gpl_on ? "Auto" : "False",
                    async_on ? "True" : "False",
                    (async_on && gpl_on) ? "True" : "False",
                    compiler_threads,
                    is_mali_gpu ? "low-latency" : "max-frame-latency",
                    (!is_mali_gpu && frame_q == 1) ? "True" : "False");
                if (is_mali_gpu)
                    w64_log("[dxvk] Mali 2.6.9: framePace=low-latency minSwapchainLatency=False");
                /* Real key is dxvk.useEarlyDiscard (DxvkOptions), not
                 * d3d11.*; same key already emitted for 1.10.3 above.
                 * zeroWorkgroupMemory/forceSampleRateShading pinned to
                 * their DXVK defaults (False) for Mali: True would add
                 * compute groupshared zero-init cost / per-sample shading
                 * cost (the latter moot with disableMsaa=True in the
                 * common block, and expensive on TBDR if MSAA ever came
                 * back). Pinning preserves the validated behaviour
                 * against default or per-app profile drift; no FPS gain
                 * is claimed. dxvk.maxChunkSize is deliberately NOT
                 * emitted: upstream removed it in 2.4.1 (dynamic chunk
                 * sizing) and this backend is 2.6.9-gplall (base 2.6.2),
                 * so it would be a dead key here. Same for the
                 * non-existent dxvk.enableSampleShading. */
                if (mali_269_no_gpl) {
                    /* Verified DXVK keys (dxvk.conf reference):
                     * d3d11.samplerAnisotropy caps AF for every sampler
                     * (0 disables, -1 = game choice). The cap was 2
                     * (matching the RE7 low preset's Anisotropic2 and
                     * stopping a preserved Anisotropic8/16 config from
                     * costing Mali texture bandwidth); it entered
                     * untested in the 0.5.15 integration (2959256) and
                     * stayed. 2026-12-17 GPU round (owner request, one
                     * item at a time): Mali default 2 -> 1, hypothesis
                     * only -- pres=58-62% of frame at ~20.8 FPS outdoors
                     * suggests texture bandwidth may matter on the
                     * Mali-G57 MC2, but no FPS gain is proven and the
                     * phone test decides. Not a no-op: the seed presets
                     * ask Anisotropic2 (low) / 8 (balanced) / 16 (high),
                     * so a cap of 1 sits below every preset's request
                     * for samplers the game creates as anisotropic.
                     * Possible cost is visual (more blur/shimmer at
                     * grazing angles), not the samplerLodBias white-
                     * foliage class: LOD bias itself stays 0.00 below.
                     * HP_DXVK_SAMPLER_ANISO overrides for A/B without a
                     * rebuild (2 restores the previous cap, -1 = game
                     * choice, 0 = AF off; clamped to -1..16, invalid
                     * value keeps the default 1), following the
                     * HP_DXVK_SAMPLER_LOD_BIAS pattern right below.
                     * d3d11.samplerLodBias adds to the
                     * game's mip LOD bias (range -2.0..1.0; positive =
                     * coarser mips, less bandwidth, slight blur). The
                     * +0.5 Mali default entered untested in the 0.5.15
                     * integration and is reverted to 0.0 (DXVK/game
                     * behaviour, no added bias) while the blown-white
                     * foliage is bisected one default at a time; no
                     * causal claim either way. HP_DXVK_SAMPLER_LOD_BIAS
                     * still overrides (0.5 restores the old value).
                     * No FPS gain is claimed; on-phone test decides. */
                    double lod_bias = dxvk_sampler_lod_bias();
                    const char *aniso_env = getenv("HP_DXVK_SAMPLER_ANISO");
                    int sampler_aniso = 1;
                    if (aniso_env && *aniso_env) {
                        char *aniso_end = NULL;
                        long aniso_val = strtol(aniso_env, &aniso_end, 10);
                        if (aniso_end != aniso_env) {
                            if (aniso_val < -1) aniso_val = -1;
                            if (aniso_val > 16) aniso_val = 16;
                            sampler_aniso = (int)aniso_val;
                        }
                    }
                    /* 2026-12-17 shaders round (one item): emit
                     * d3d11.invariantPosition=False on Mali 2.6.9.
                     * Evidence the key exists in this backend: the
                     * dxvk-gplall fork's own dxvk.conf options guide
                     * documents d3d11.invariantPosition (default True,
                     * recommended False, per-game perf tweak: declaring
                     * vertex positions invariant solves Z-fighting at a
                     * small performance cost). The other two backends
                     * already default it off on Android via patch
                     * (prepare.py / prepare_1103.py flip the
                     * d3d11_options.cpp default true->false under
                     * __ANDROID__), but prepare_269.py has no such patch
                     * and this conf never emitted the key, so the 2.6.9
                     * play backend alone ran with invariant position on.
                     * This aligns it; no FPS gain is claimed (hypothesis:
                     * PanVK/Mali vertex path may pay for the Invariant
                     * decoration, phone test decides). Risk class is
                     * visual only: Z-fighting / position mismatch between
                     * passes (e.g. shadow vs main) if RE7 relies on it.
                     * Kill-switch reuses the house env from the patched
                     * backends with identical semantics:
                     * HP_DXVK_NO_INVPOS=0 restores True, any other set
                     * value (incl. empty) keeps False, unset = False here.
                     * Changing it changes the emitted SPIR-V, so the
                     * first boot after the flip may recompile pipelines
                     * (pipeline/state cache miss, not corruption). */
                    const char *inv_env = getenv("HP_DXVK_NO_INVPOS");
                    int invariant_position = (inv_env && strcmp(inv_env, "0") == 0);
                    fprintf(cf,
                        "dxvk.useEarlyDiscard = %s\n"
                        "d3d11.zeroWorkgroupMemory = False\n"
                        "d3d11.forceSampleRateShading = False\n"
                        "d3d11.samplerAnisotropy = %d\n"
                        "d3d11.samplerLodBias = %.2f\n"
                        "d3d11.invariantPosition = %s\n",
                        use_early_discard ? "True" : "False",
                        sampler_aniso,
                        lod_bias,
                        invariant_position ? "True" : "False");
                    w64_log("[dxvk] Mali 2.6.9: useEarlyDiscard=%s zeroWorkgroupMemory=False forceSampleRateShading=False disableMsaa=True maxFeatureLevel=11_0 samplerAnisotropy=%d samplerLodBias=%.2f invariantPosition=%s",
                            use_early_discard ? "True" : "False", sampler_aniso, lod_bias,
                            invariant_position ? "True" : "False");
                }
                /* Verified DXVK keys (dxvk.conf reference, since 1.9.2):
                 * cap reported device/shared memory so texture streaming
                 * stays under the real PanVK budget. vram_emit_cap/
                 * vram_cap_mb (above): auto/1800 = proven 1800, manual
                 * below 1800 emits that value (test preset), manual
                 * above 1800 emits no cap (manual choice wins). Not a
                 * hard allocation cap; d3dkmt budget is the other half. */
                if (vram_emit_cap) {
                    /* Device memory = vram_cap_mb (1800 proven default). Shared
                     * memory 1024 -> 768 on Mali only: the reported
                     * shared budget is what the game's streaming pool
                     * sizes against on unified-memory PanVK; a smaller
                     * report keeps that pool from competing with the
                     * 1800 device budget. Verified key (dxvk.conf
                     * reference, since 1.9.2); non-Mali keeps 1024.
                     * Authorized guess, unproven until the phone test. */
                    int shared_mb = is_mali_gpu ? 768 : 1024;
                    fprintf(cf,
                        "dxgi.maxDeviceMemory = %d\n"
                        "dxgi.maxSharedMemory = %d\n", vram_cap_mb, shared_mb);
                    w64_log("[dxvk] 2.6.9 VRAM cap: dxgi.maxDeviceMemory=%d dxgi.maxSharedMemory=%d", vram_cap_mb, shared_mb);
                }
            } else if (is_dxvk_1103) {
                /* 1.10.3+async (dxvk-async fork): only keys that branch
                 * supports. No GPL keys (no enableGraphicsPipelineLibrary /
                 * gplAsyncCache); dxgi.maxFrameLatency is already in the
                 * common block above. "off" async mode disables async;
                 * "gpl_async"/"async" both mean async on here. */
                fprintf(cf,
                    "dxvk.enableAsync = %s\n"
                    "dxvk.numCompilerThreads = %d\n",
                    async_on ? "True" : "False",
                    compiler_threads);
                /* Remaining WinlatorMali 1.10.3-async keys, all evidenced
                 * as effective in the Eai's dxgi log on this exact backend
                 * version. useEarlyDiscard/shrinkBindingSlots are
                 * descriptor/discard optimizations with no barrier
                 * semantics; maxQueuedFrames=1 matches the FrameQ=1
                 * default queue depth; allowMapFlagNoWait avoids map
                 * stalls. Not emitted for 1.9.2/2.6.9 (support not
                 * evidenced in their prepare scripts). maxDeviceMemory /
                 * nvapiHack from that conf are refused: lying about VRAM
                 * on a device already dying of low memory in Winlator is
                 * the wrong direction. */
                fprintf(cf,
                    "dxvk.useEarlyDiscard = %s\n"
                    "dxvk.shrinkBindingSlots = True\n"
                    "d3d11.maxQueuedFrames = 1\n"
                    "d3d11.allowMapFlagNoWait = True\n",
                    use_early_discard ? "True" : "False");
            } else if (is_dxvk_pan) {
                /* panDXVK v1.10.3-panVK.5 "1.10 Mali" (isygold,
                 * based on DXVK v1.10.3; optional test backend --
                 * default stays 3.2.1, fallback 2.6.9; BC->ASTC
                 * CPU transcode benefit doubtful/unproven, see
                 * PANDXVK_REPORT.md). Only keys verified in the
                 * pinned panDXVK source (dxvk_options.cpp /
                 * d3d11_options.cpp / dxgi_options.cpp, plus
                 * d3d11.maxFeatureLevel read in d3d11_device.cpp)
                 * are emitted. The common block above already
                 * emitted disableMsaa/maxFeatureLevel/
                 * maxTessFactor/relaxedBarriers/maxFrameLatency/
                 * floatControls/ignoreGraphicsBarriers, all
                 * verified present in panDXVK. Keys that do NOT
                 * exist in panDXVK and are therefore NOT emitted:
                 * dxvk.enableAsync (project async is env-driven
                 * via DXVK_ASYNC in prepare_pan.py, same as
                 * 1.10.3-async), dxvk.useEarlyDiscard (locked
                 * False on 2.6.9; no equivalent control here),
                 * dxvk.shrinkBindingSlots, d3d11.maxQueuedFrames,
                 * d3d11.allowMapFlagNoWait, d3d11.samplerLodBias
                 * (locked 0.00 cannot be expressed here -- white
                 * foliage risk documented in PANDXVK_REPORT.md),
                 * dxvk/dxgi.hideNvidiaGpu (dxgi.nvapiHack is the
                 * real control, emitted in System mode above),
                 * and every GPL/framePace/minSwapchainLatency
                 * key. Mali-only, same values/hypotheses as the
                 * other backends: samplerAnisotropy=1
                 * (HP_DXVK_SAMPLER_ANISO override) and
                 * invariantPosition=False with the house
                 * HP_DXVK_NO_INVPOS=0 kill-switch.
                 * d3d11.zeroInitWorkgroupMemory=False is the
                 * panDXVK spelling (upstream default False,
                 * pinned so a per-app profile cannot flip it).
                 * VRAM cap = vram_cap_mb (1800 proven default). */
                fprintf(cf,
                    "dxvk.numCompilerThreads = %d\n"
                    "d3d11.zeroInitWorkgroupMemory = False\n",
                    compiler_threads);
                if (is_mali_gpu) {
                    const char *aniso_pan_env = getenv("HP_DXVK_SAMPLER_ANISO");
                    int sampler_aniso_pan = 1;
                    if (aniso_pan_env && *aniso_pan_env) {
                        char *aniso_end = NULL;
                        long aniso_val = strtol(aniso_pan_env, &aniso_end, 10);
                        if (aniso_end != aniso_pan_env) {
                            if (aniso_val < -1) aniso_val = -1;
                            if (aniso_val > 16) aniso_val = 16;
                            sampler_aniso_pan = (int)aniso_val;
                        }
                    }
                    const char *inv_pan_env = getenv("HP_DXVK_NO_INVPOS");
                    int invariant_position_pan = (inv_pan_env && strcmp(inv_pan_env, "0") == 0);
                    fprintf(cf,
                        "d3d11.samplerAnisotropy = %d\n"
                        "d3d11.invariantPosition = %s\n",
                        sampler_aniso_pan,
                        invariant_position_pan ? "True" : "False");
                    w64_log("[dxvk] Mali 1.10 Mali: samplerAnisotropy=%d invariantPosition=%s (no useEarlyDiscard/samplerLodBias keys in panDXVK; hypothesis, phone test decides)",
                            sampler_aniso_pan,
                            invariant_position_pan ? "True" : "False");
                }
                if (vram_emit_cap) {
                    int shared_mb = is_mali_gpu ? 768 : 1024;
                    fprintf(cf,
                        "dxgi.maxDeviceMemory = %d\n"
                        "dxgi.maxSharedMemory = %d\n", vram_cap_mb, shared_mb);
                    w64_log("[dxvk] 1.10 Mali VRAM cap: dxgi.maxDeviceMemory=%d dxgi.maxSharedMemory=%d", vram_cap_mb, shared_mb);
                }
            } else if (is_dxvk_320) {
                /* DXVK 3.2.0 (upstream doitsujin; optional test
                 * backend -- default stays 3.2.1, fallback 2.6.9).
                 * Only
                 * keys verified in
                 * the v3.2 source (dxvk_options.cpp /
                 * d3d11_options.cpp / dxgi_options.cpp / dxvk.conf)
                 * are emitted. Adapted from the validated Mali 2.6.9
                 * set: GPL off, compiler threads, samplerLodBias
                 * 0.00 (locked winning value; HP_DXVK_SAMPLER_LOD_BIAS
                 * A/B override kept, same as 2.6.9),
                 * forceSampleRateShading=False, VRAM 1800 cap.
                 * Keys that do NOT exist in 3.2.0 and are therefore
                 * NOT emitted (gplall-fork only): dxvk.gplAsyncCache,
                 * dxvk.enableAsync, dxvk.framePace,
                 * dxvk.minSwapchainLatency, dxvk.useEarlyDiscard
                 * (locked False on 2.6.9; no equivalent control
                 * upstream), d3d11.floatControls,
                 * d3d11.invariantPosition, d3d11.zeroWorkgroupMemory,
                 * d3d11.ignoreGraphicsBarriers. Async pipeline
                 * compilation is upstream's own worker model here;
                 * there is no enableAsync toggle to adapt.
                 * New 3.x paths pinned off for PanVK/Mali safety:
                 * descriptor heap/buffer and present timing are
                 * extension-gated upstream (Auto), pinning False
                 * keeps the first phone test on the proven binding
                 * model; NV raw access chains is an NVIDIA extension.
                 * dxvk.tilerMode=True on Mali is a hypothesis (TBDR
                 * render-pass/memory hints; upstream Auto only
                 * auto-detects Turnip), phone test decides. */
                double lod_bias_320 = dxvk_sampler_lod_bias();
                fprintf(cf,
                    "dxvk.enableGraphicsPipelineLibrary = False\n"
                    "dxvk.numCompilerThreads = %d\n"
                    "dxvk.enableDescriptorHeap = False\n"
                    "dxvk.enableDescriptorBuffer = False\n"
                    "dxvk.enablePresentTiming = False\n"
                    "dxvk.zeroShaderScratchMemory = False\n"
                    "d3d11.samplerLodBias = %.2f\n"
                    "d3d11.forceSampleRateShading = False\n",
                    compiler_threads, lod_bias_320);
                if (is_mali_gpu) {
                    const char *aniso320_env = getenv("HP_DXVK_SAMPLER_ANISO");
                    int sampler_aniso_320 = 1;
                    if (aniso320_env && *aniso320_env) {
                        char *aniso_end = NULL;
                        long aniso_val = strtol(aniso320_env, &aniso_end, 10);
                        if (aniso_end != aniso320_env) {
                            if (aniso_val < -1) aniso_val = -1;
                            if (aniso_val > 16) aniso_val = 16;
                            sampler_aniso_320 = (int)aniso_val;
                        }
                    }
                    fprintf(cf,
                        "dxvk.tilerMode = True\n"
                        "dxvk.enableNvRawAccessChains = False\n"
                        "d3d11.samplerAnisotropy = %d\n",
                        sampler_aniso_320);
                    w64_log("[dxvk] Mali 3.2.0: tilerMode=True samplerAnisotropy=%d samplerLodBias=%.2f disableMsaa=True maxFeatureLevel=11_0 (hypothesis, phone test decides)",
                            sampler_aniso_320, lod_bias_320);
                }
                if (vram_emit_cap) {
                    int shared_mb = is_mali_gpu ? 768 : 1024;
                    fprintf(cf,
                        "dxgi.maxDeviceMemory = %d\n"
                        "dxgi.maxSharedMemory = %d\n", vram_cap_mb, shared_mb);
                    w64_log("[dxvk] 3.2.0 VRAM cap: dxgi.maxDeviceMemory=%d dxgi.maxSharedMemory=%d", vram_cap_mb, shared_mb);
                }
            } else if (is_dxvk_321) {
                /* DXVK 3.2.1 (upstream doitsujin; definitive default
                 * + Mali preset since 6.0.4, 2.6.9 fallback). Only
                 * keys verified in
                 * the v3.2.1 source (dxvk_options.cpp /
                 * d3d11_options.cpp / dxgi_options.cpp / dxvk.conf)
                 * are emitted. Adapted from the validated Mali 2.6.9
                 * set: GPL off, compiler threads, samplerLodBias
                 * 0.00 (locked winning value; HP_DXVK_SAMPLER_LOD_BIAS
                 * A/B override kept, same as 2.6.9),
                 * forceSampleRateShading=False, VRAM 1800 cap.
                 * Keys that do NOT exist in 3.2.1 and are therefore
                 * NOT emitted (gplall-fork only): dxvk.gplAsyncCache,
                 * dxvk.enableAsync, dxvk.framePace,
                 * dxvk.minSwapchainLatency, dxvk.useEarlyDiscard
                 * (locked False on 2.6.9; no equivalent control
                 * upstream), d3d11.floatControls,
                 * d3d11.invariantPosition, d3d11.zeroWorkgroupMemory,
                 * d3d11.ignoreGraphicsBarriers. Async pipeline
                 * compilation is upstream's own worker model here;
                 * there is no enableAsync toggle to adapt.
                 * New 3.x paths pinned off for PanVK/Mali safety:
                 * descriptor heap/buffer and present timing are
                 * extension-gated upstream (Auto), pinning False
                 * keeps the first phone test on the proven binding
                 * model; NV raw access chains is an NVIDIA extension.
                 * dxvk.tilerMode=True on Mali is a hypothesis (TBDR
                 * render-pass/memory hints; upstream Auto only
                 * auto-detects Turnip), phone test decides. */
                double lod_bias_321 = dxvk_sampler_lod_bias();
                fprintf(cf,
                    "dxvk.enableGraphicsPipelineLibrary = False\n"
                    "dxvk.numCompilerThreads = %d\n"
                    "dxvk.enableDescriptorHeap = False\n"
                    "dxvk.enableDescriptorBuffer = False\n"
                    "dxvk.enablePresentTiming = False\n"
                    "dxvk.zeroShaderScratchMemory = False\n"
                    "d3d11.samplerLodBias = %.2f\n"
                    "d3d11.forceSampleRateShading = False\n",
                    compiler_threads, lod_bias_321);
                if (is_mali_gpu) {
                    const char *aniso321_env = getenv("HP_DXVK_SAMPLER_ANISO");
                    int sampler_aniso_321 = 1;
                    if (aniso321_env && *aniso321_env) {
                        char *aniso_end = NULL;
                        long aniso_val = strtol(aniso321_env, &aniso_end, 10);
                        if (aniso_end != aniso321_env) {
                            if (aniso_val < -1) aniso_val = -1;
                            if (aniso_val > 16) aniso_val = 16;
                            sampler_aniso_321 = (int)aniso_val;
                        }
                    }
                    fprintf(cf,
                        "dxvk.tilerMode = True\n"
                        "dxvk.enableNvRawAccessChains = False\n"
                        "d3d11.samplerAnisotropy = %d\n",
                        sampler_aniso_321);
                    w64_log("[dxvk] Mali 3.2.1: tilerMode=True samplerAnisotropy=%d samplerLodBias=%.2f disableMsaa=True maxFeatureLevel=11_0 (hypothesis, phone test decides)",
                            sampler_aniso_321, lod_bias_321);
                }
                if (vram_emit_cap) {
                    int shared_mb = is_mali_gpu ? 768 : 1024;
                    fprintf(cf,
                        "dxgi.maxDeviceMemory = %d\n"
                        "dxgi.maxSharedMemory = %d\n", vram_cap_mb, shared_mb);
                    w64_log("[dxvk] 3.2.1 VRAM cap: dxgi.maxDeviceMemory=%d dxgi.maxSharedMemory=%d", vram_cap_mb, shared_mb);
                }
            } else if (is_dxvk_270) {
                /* DXVK 2.7.0 (upstream doitsujin; optional test
                 * backend -- default stays 3.2.1, fallback 2.6.9).
                 * Only keys verified in the v2.7 source
                 * (dxvk_options.cpp / d3d11_options.cpp /
                 * dxgi_options.cpp) are emitted. Adapted from the
                 * validated Mali set: GPL off, compiler threads,
                 * samplerLodBias 0.00 (locked winning value;
                 * HP_DXVK_SAMPLER_LOD_BIAS A/B override kept),
                 * forceSampleRateShading=False, VRAM 1800 cap.
                 * d3d11.floatControls exists in 2.7.0 and is
                 * already emitted in the common block above.
                 * Keys that do NOT exist in 2.7.0 and are therefore
                 * NOT emitted (gplall-fork only): dxvk.gplAsyncCache,
                 * dxvk.enableAsync, dxvk.framePace,
                 * dxvk.minSwapchainLatency, dxvk.useEarlyDiscard
                 * (locked False on 2.6.9; no equivalent control
                 * upstream), d3d11.zeroWorkgroupMemory,
                 * d3d11.ignoreGraphicsBarriers,
                 * dxvk.enableDescriptorHeap/enablePresentTiming/
                 * enableNvRawAccessChains/zeroShaderScratchMemory
                 * (3.x only). dxvk.enableDescriptorBuffer exists
                 * in 2.7.0 (Tristate, Auto) and is pinned False
                 * for the first phone test, same as 3.2.1.
                 * Mali-only, same values/hypotheses as the other
                 * backends: tilerMode=True (TBDR; upstream Auto
                 * only auto-detects Turnip), samplerAnisotropy=1
                 * (HP_DXVK_SAMPLER_ANISO override), and
                 * invariantPosition=False with the house
                 * HP_DXVK_NO_INVPOS=0 kill-switch (same semantics
                 * as Mali 2.6.9). Phone test decides; no FPS
                 * claim. */
                double lod_bias_270 = dxvk_sampler_lod_bias();
                fprintf(cf,
                    "dxvk.enableGraphicsPipelineLibrary = False\n"
                    "dxvk.numCompilerThreads = %d\n"
                    "dxvk.enableDescriptorBuffer = False\n"
                    "d3d11.samplerLodBias = %.2f\n"
                    "d3d11.forceSampleRateShading = False\n",
                    compiler_threads, lod_bias_270);
                if (is_mali_gpu) {
                    const char *aniso270_env = getenv("HP_DXVK_SAMPLER_ANISO");
                    int sampler_aniso_270 = 1;
                    if (aniso270_env && *aniso270_env) {
                        char *aniso_end = NULL;
                        long aniso_val = strtol(aniso270_env, &aniso_end, 10);
                        if (aniso_end != aniso270_env) {
                            if (aniso_val < -1) aniso_val = -1;
                            if (aniso_val > 16) aniso_val = 16;
                            sampler_aniso_270 = (int)aniso_val;
                        }
                    }
                    const char *inv270_env = getenv("HP_DXVK_NO_INVPOS");
                    int invariant_position_270 = (inv270_env && strcmp(inv270_env, "0") == 0);
                    fprintf(cf,
                        "dxvk.tilerMode = True\n"
                        "d3d11.samplerAnisotropy = %d\n"
                        "d3d11.invariantPosition = %s\n",
                        sampler_aniso_270,
                        invariant_position_270 ? "True" : "False");
                    w64_log("[dxvk] Mali 2.7.0: tilerMode=True samplerAnisotropy=%d samplerLodBias=%.2f invariantPosition=%s disableMsaa=True maxFeatureLevel=11_0 (hypothesis, phone test decides)",
                            sampler_aniso_270, lod_bias_270,
                            invariant_position_270 ? "True" : "False");
                }
                if (vram_emit_cap) {
                    int shared_mb = is_mali_gpu ? 768 : 1024;
                    fprintf(cf,
                        "dxgi.maxDeviceMemory = %d\n"
                        "dxgi.maxSharedMemory = %d\n", vram_cap_mb, shared_mb);
                    w64_log("[dxvk] 2.7.0 VRAM cap: dxgi.maxDeviceMemory=%d dxgi.maxSharedMemory=%d", vram_cap_mb, shared_mb);
                }
            } else if (is_dxvk_262) {
                /* DXVK 2.6.2 (upstream doitsujin; optional test
                 * backend -- default stays 3.2.1, fallback 2.6.9).
                 * Only keys verified in the v2.6.2 source
                 * (dxvk_options.cpp / d3d11_options.cpp /
                 * dxgi_options.cpp) are emitted. Adapted from the
                 * validated Mali set: GPL off, compiler threads,
                 * samplerLodBias 0.00 (locked winning value;
                 * HP_DXVK_SAMPLER_LOD_BIAS A/B override kept),
                 * forceSampleRateShading=False, VRAM 1800 cap.
                 * d3d11.floatControls exists in 2.6.2 and is
                 * already emitted in the common block above.
                 * Keys that do NOT exist in 2.6.2 and are therefore
                 * NOT emitted (gplall-fork only): dxvk.gplAsyncCache,
                 * dxvk.enableAsync, dxvk.framePace,
                 * dxvk.minSwapchainLatency, dxvk.useEarlyDiscard
                 * (locked False on 2.6.9; no equivalent control
                 * upstream), d3d11.zeroWorkgroupMemory,
                 * d3d11.ignoreGraphicsBarriers,
                 * dxvk.enableDescriptorHeap/enablePresentTiming/
                 * enableNvRawAccessChains/zeroShaderScratchMemory
                 * (3.x only) and dxvk.enableDescriptorBuffer
                 * (added after 2.6.2; verified absent in the
                 * v2.6.2 dxvk_options.cpp).
                 * Mali-only, same values/hypotheses as the other
                 * backends: tilerMode=True (TBDR; upstream Auto
                 * only auto-detects Turnip), samplerAnisotropy=1
                 * (HP_DXVK_SAMPLER_ANISO override), and
                 * invariantPosition=False with the house
                 * HP_DXVK_NO_INVPOS=0 kill-switch (same semantics
                 * as Mali 2.6.9). Phone test decides; no FPS
                 * claim. */
                double lod_bias_262 = dxvk_sampler_lod_bias();
                fprintf(cf,
                    "dxvk.enableGraphicsPipelineLibrary = False\n"
                    "dxvk.numCompilerThreads = %d\n"
                    "d3d11.samplerLodBias = %.2f\n"
                    "d3d11.forceSampleRateShading = False\n",
                    compiler_threads, lod_bias_262);
                if (is_mali_gpu) {
                    const char *aniso262_env = getenv("HP_DXVK_SAMPLER_ANISO");
                    int sampler_aniso_262 = 1;
                    if (aniso262_env && *aniso262_env) {
                        char *aniso_end = NULL;
                        long aniso_val = strtol(aniso262_env, &aniso_end, 10);
                        if (aniso_end != aniso262_env) {
                            if (aniso_val < -1) aniso_val = -1;
                            if (aniso_val > 16) aniso_val = 16;
                            sampler_aniso_262 = (int)aniso_val;
                        }
                    }
                    const char *inv262_env = getenv("HP_DXVK_NO_INVPOS");
                    int invariant_position_262 = (inv262_env && strcmp(inv262_env, "0") == 0);
                    fprintf(cf,
                        "dxvk.tilerMode = True\n"
                        "d3d11.samplerAnisotropy = %d\n"
                        "d3d11.invariantPosition = %s\n",
                        sampler_aniso_262,
                        invariant_position_262 ? "True" : "False");
                    w64_log("[dxvk] Mali 2.6.2: tilerMode=True samplerAnisotropy=%d samplerLodBias=%.2f invariantPosition=%s disableMsaa=True maxFeatureLevel=11_0 (hypothesis, phone test decides)",
                            sampler_aniso_262, lod_bias_262,
                            invariant_position_262 ? "True" : "False");
                }
                if (vram_emit_cap) {
                    int shared_mb = is_mali_gpu ? 768 : 1024;
                    fprintf(cf,
                        "dxgi.maxDeviceMemory = %d\n"
                        "dxgi.maxSharedMemory = %d\n", vram_cap_mb, shared_mb);
                    w64_log("[dxvk] 2.6.2 VRAM cap: dxgi.maxDeviceMemory=%d dxgi.maxSharedMemory=%d", vram_cap_mb, shared_mb);
                }
            } else if (is_dxvk_271) {
                /* DXVK 2.7.1 (upstream doitsujin; optional test
                 * backend -- default stays 3.2.1, fallback 2.6.9).
                 * Only keys verified in the v2.7.1 source
                 * (dxvk_options.cpp / d3d11_options.cpp /
                 * dxgi_options.cpp) are emitted. Adapted from the
                 * validated Mali set: GPL off, compiler threads,
                 * samplerLodBias 0.00 (locked winning value;
                 * HP_DXVK_SAMPLER_LOD_BIAS A/B override kept),
                 * forceSampleRateShading=False, VRAM 1800 cap.
                 * d3d11.floatControls exists in 2.7.1 and is
                 * already emitted in the common block above.
                 * Keys that do NOT exist in 2.7.1 and are therefore
                 * NOT emitted (gplall-fork only): dxvk.gplAsyncCache,
                 * dxvk.enableAsync, dxvk.framePace,
                 * dxvk.minSwapchainLatency, dxvk.useEarlyDiscard
                 * (locked False on 2.6.9; no equivalent control
                 * upstream), d3d11.zeroWorkgroupMemory,
                 * d3d11.ignoreGraphicsBarriers,
                 * dxvk.enableDescriptorHeap/enablePresentTiming/
                 * enableNvRawAccessChains/zeroShaderScratchMemory
                 * (3.x only). dxvk.enableDescriptorBuffer exists
                 * in 2.7.1 (Tristate, Auto) and is pinned False
                 * for the first phone test, same as 3.2.1.
                 * Mali-only, same values/hypotheses as the other
                 * backends: tilerMode=True (TBDR; upstream Auto
                 * only auto-detects Turnip), samplerAnisotropy=1
                 * (HP_DXVK_SAMPLER_ANISO override), and
                 * invariantPosition=False with the house
                 * HP_DXVK_NO_INVPOS=0 kill-switch (same semantics
                 * as Mali 2.6.9). Phone test decides; no FPS
                 * claim. */
                double lod_bias_271 = dxvk_sampler_lod_bias();
                fprintf(cf,
                    "dxvk.enableGraphicsPipelineLibrary = False\n"
                    "dxvk.numCompilerThreads = %d\n"
                    "dxvk.enableDescriptorBuffer = False\n"
                    "d3d11.samplerLodBias = %.2f\n"
                    "d3d11.forceSampleRateShading = False\n",
                    compiler_threads, lod_bias_271);
                if (is_mali_gpu) {
                    const char *aniso271_env = getenv("HP_DXVK_SAMPLER_ANISO");
                    int sampler_aniso_271 = 1;
                    if (aniso271_env && *aniso271_env) {
                        char *aniso_end = NULL;
                        long aniso_val = strtol(aniso271_env, &aniso_end, 10);
                        if (aniso_end != aniso271_env) {
                            if (aniso_val < -1) aniso_val = -1;
                            if (aniso_val > 16) aniso_val = 16;
                            sampler_aniso_271 = (int)aniso_val;
                        }
                    }
                    const char *inv271_env = getenv("HP_DXVK_NO_INVPOS");
                    int invariant_position_271 = (inv271_env && strcmp(inv271_env, "0") == 0);
                    fprintf(cf,
                        "dxvk.tilerMode = True\n"
                        "d3d11.samplerAnisotropy = %d\n"
                        "d3d11.invariantPosition = %s\n",
                        sampler_aniso_271,
                        invariant_position_271 ? "True" : "False");
                    w64_log("[dxvk] Mali 2.7.1: tilerMode=True samplerAnisotropy=%d samplerLodBias=%.2f invariantPosition=%s disableMsaa=True maxFeatureLevel=11_0 (hypothesis, phone test decides)",
                            sampler_aniso_271, lod_bias_271,
                            invariant_position_271 ? "True" : "False");
                }
                if (vram_emit_cap) {
                    int shared_mb = is_mali_gpu ? 768 : 1024;
                    fprintf(cf,
                        "dxgi.maxDeviceMemory = %d\n"
                        "dxgi.maxSharedMemory = %d\n", vram_cap_mb, shared_mb);
                    w64_log("[dxvk] 2.7.1 VRAM cap: dxgi.maxDeviceMemory=%d dxgi.maxSharedMemory=%d", vram_cap_mb, shared_mb);
                }
            } else if (is_dxvk_310) {
                /* DXVK 3.1.0 (upstream doitsujin; optional test
                 * backend -- default stays 3.2.1, fallback 2.6.9;
                 * no FPS gain expected or claimed). Only keys
                 * verified in the v3.1 source (dxvk_options.cpp /
                 * d3d11_options.cpp / dxgi_options.cpp) are emitted.
                 * Same validated set as 3.2.1 minus the keys 3.1.0
                 * does not have: dxvk.enablePresentTiming and
                 * dxvk.zeroShaderScratchMemory exist only in 3.2.x
                 * and are NOT emitted here. Also absent in 3.1.0
                 * (not emitted): dxvk.gplAsyncCache,
                 * dxvk.enableAsync, dxvk.framePace,
                 * dxvk.minSwapchainLatency, dxvk.useEarlyDiscard
                 * (locked False on 2.6.9; no equivalent control
                 * upstream), d3d11.floatControls,
                 * d3d11.invariantPosition, d3d11.zeroWorkgroupMemory,
                 * d3d11.ignoreGraphicsBarriers. Present in 3.1.0 and
                 * pinned off like 3.2.1: enableDescriptorHeap,
                 * enableDescriptorBuffer (extension-gated upstream;
                 * False keeps the proven binding model) and, on
                 * Mali, enableNvRawAccessChains (NVIDIA extension).
                 * GPL off, compiler threads, samplerLodBias 0.00
                 * (locked winning value; HP_DXVK_SAMPLER_LOD_BIAS
                 * A/B override kept), forceSampleRateShading=False,
                 * VRAM 1800 cap. Mali-only tilerMode=True is the
                 * same TBDR hypothesis as 3.2.1 (upstream Auto only
                 * auto-detects Turnip), phone test decides. */
                double lod_bias_310 = dxvk_sampler_lod_bias();
                fprintf(cf,
                    "dxvk.enableGraphicsPipelineLibrary = False\n"
                    "dxvk.numCompilerThreads = %d\n"
                    "dxvk.enableDescriptorHeap = False\n"
                    "dxvk.enableDescriptorBuffer = False\n"
                    "d3d11.samplerLodBias = %.2f\n"
                    "d3d11.forceSampleRateShading = False\n",
                    compiler_threads, lod_bias_310);
                if (is_mali_gpu) {
                    const char *aniso310_env = getenv("HP_DXVK_SAMPLER_ANISO");
                    int sampler_aniso_310 = 1;
                    if (aniso310_env && *aniso310_env) {
                        char *aniso_end = NULL;
                        long aniso_val = strtol(aniso310_env, &aniso_end, 10);
                        if (aniso_end != aniso310_env) {
                            if (aniso_val < -1) aniso_val = -1;
                            if (aniso_val > 16) aniso_val = 16;
                            sampler_aniso_310 = (int)aniso_val;
                        }
                    }
                    fprintf(cf,
                        "dxvk.tilerMode = True\n"
                        "dxvk.enableNvRawAccessChains = False\n"
                        "d3d11.samplerAnisotropy = %d\n",
                        sampler_aniso_310);
                    w64_log("[dxvk] Mali 3.1.0: tilerMode=True samplerAnisotropy=%d samplerLodBias=%.2f disableMsaa=True maxFeatureLevel=11_0 (hypothesis, phone test decides)",
                            sampler_aniso_310, lod_bias_310);
                }
                if (vram_emit_cap) {
                    int shared_mb = is_mali_gpu ? 768 : 1024;
                    fprintf(cf,
                        "dxgi.maxDeviceMemory = %d\n"
                        "dxgi.maxSharedMemory = %d\n", vram_cap_mb, shared_mb);
                    w64_log("[dxvk] 3.1.0 VRAM cap: dxgi.maxDeviceMemory=%d dxgi.maxSharedMemory=%d", vram_cap_mb, shared_mb);
                }
            } else if (is_dxvk_311) {
                /* DXVK 3.1.1 (upstream doitsujin; optional test
                 * backend -- default stays 3.2.1, fallback 2.6.9;
                 * no FPS gain expected or claimed). Only keys
                 * verified in the v3.1.1 source (dxvk_options.cpp /
                 * d3d11_options.cpp / dxgi_options.cpp) are emitted.
                 * Same validated set as 3.2.1 minus the keys 3.1.1
                 * does not have: dxvk.enablePresentTiming and
                 * dxvk.zeroShaderScratchMemory exist only in 3.2.1
                 * and are NOT emitted here. Also absent in 3.1.1
                 * (not emitted): dxvk.gplAsyncCache,
                 * dxvk.enableAsync, dxvk.framePace,
                 * dxvk.minSwapchainLatency, dxvk.useEarlyDiscard
                 * (locked False on 2.6.9; no equivalent control
                 * upstream), d3d11.floatControls,
                 * d3d11.invariantPosition, d3d11.zeroWorkgroupMemory,
                 * d3d11.ignoreGraphicsBarriers. Present in 3.1.1 and
                 * pinned off like 3.2.1: enableDescriptorHeap,
                 * enableDescriptorBuffer (extension-gated upstream;
                 * False keeps the proven binding model) and, on
                 * Mali, enableNvRawAccessChains (NVIDIA extension).
                 * GPL off, compiler threads, samplerLodBias 0.00
                 * (locked winning value; HP_DXVK_SAMPLER_LOD_BIAS
                 * A/B override kept), forceSampleRateShading=False,
                 * VRAM 1800 cap. Mali-only tilerMode=True is the
                 * same TBDR hypothesis as 3.2.1 (upstream Auto only
                 * auto-detects Turnip), phone test decides. */
                double lod_bias_311 = dxvk_sampler_lod_bias();
                fprintf(cf,
                    "dxvk.enableGraphicsPipelineLibrary = False\n"
                    "dxvk.numCompilerThreads = %d\n"
                    "dxvk.enableDescriptorHeap = False\n"
                    "dxvk.enableDescriptorBuffer = False\n"
                    "d3d11.samplerLodBias = %.2f\n"
                    "d3d11.forceSampleRateShading = False\n",
                    compiler_threads, lod_bias_311);
                if (is_mali_gpu) {
                    const char *aniso311_env = getenv("HP_DXVK_SAMPLER_ANISO");
                    int sampler_aniso_311 = 1;
                    if (aniso311_env && *aniso311_env) {
                        char *aniso_end = NULL;
                        long aniso_val = strtol(aniso311_env, &aniso_end, 10);
                        if (aniso_end != aniso311_env) {
                            if (aniso_val < -1) aniso_val = -1;
                            if (aniso_val > 16) aniso_val = 16;
                            sampler_aniso_311 = (int)aniso_val;
                        }
                    }
                    fprintf(cf,
                        "dxvk.tilerMode = True\n"
                        "dxvk.enableNvRawAccessChains = False\n"
                        "d3d11.samplerAnisotropy = %d\n",
                        sampler_aniso_311);
                    w64_log("[dxvk] Mali 3.1.1: tilerMode=True samplerAnisotropy=%d samplerLodBias=%.2f disableMsaa=True maxFeatureLevel=11_0 (hypothesis, phone test decides)",
                            sampler_aniso_311, lod_bias_311);
                }
                if (vram_emit_cap) {
                    int shared_mb = is_mali_gpu ? 768 : 1024;
                    fprintf(cf,
                        "dxgi.maxDeviceMemory = %d\n"
                        "dxgi.maxSharedMemory = %d\n", vram_cap_mb, shared_mb);
                    w64_log("[dxvk] 3.1.1 VRAM cap: dxgi.maxDeviceMemory=%d dxgi.maxSharedMemory=%d", vram_cap_mb, shared_mb);
                }
            } else if (is_dxvk_legacy) {
                /* DXVK 1.7.3/1.7.2/1.5.5 (upstream doitsujin,
                 * Vulkan 1.1; optional test backends -- default
                 * stays 3.2.1, fallback 2.6.9; no FPS gain
                 * expected or claimed). Only keys verified in
                 * the v1.7.3, v1.7.2 AND v1.5.5 sources are
                 * emitted (dxvk_options.cpp/dxgi_options.cpp
                 * byte-identical across the three tags;
                 * d3d11_options.cpp identical except 1.5.5 lacks
                 * the dxgi.tearFree read, handled above):
                 * compiler threads, dxvk.useEarlyDiscard
                 * (Tristate, exists in all three; locked False
                 * on Mali via use_early_discard, same
                 * env/defaults as 1.10.3),
                 * d3d11.zeroInitWorkgroupMemory=False (the
                 * legacy spelling; upstream default True, pinned
                 * off like the other backends' zero-workgroup
                 * control), VRAM 1800 cap
                 * (dxgi.maxDeviceMemory/maxSharedMemory exist in
                 * all three). d3d11.maxTessFactor/relaxedBarriers
                 * and dxgi.maxFrameLatency are already in the
                 * common block. Keys that do NOT exist in
                 * 1.7.3/1.7.2/1.5.5 and are therefore NOT emitted:
                 * d3d11.disableMsaa, d3d11.samplerLodBias (no
                 * equivalent control -- the white-foliage risk
                 * on these optional backends is documented in
                 * DXVK173/172/155_REPORT.md; the locked
                 * samplerLodBias=0.00 cannot be expressed here),
                 * d3d11.floatControls,
                 * d3d11.ignoreGraphicsBarriers,
                 * d3d11.forceSampleRateShading,
                 * dxvk/dxgi.hideNvidiaGpu, dxvk.enableAsync and
                 * every GPL/framePace/minSwapchainLatency/
                 * descriptor/tilerMode key (plus tearFree in
                 * either spelling on 1.5.5). Mali-only, same
                 * values/hypotheses as the other backends:
                 * samplerAnisotropy=1 (HP_DXVK_SAMPLER_ANISO
                 * override) and invariantPosition=False with the
                 * house HP_DXVK_NO_INVPOS=0 kill-switch. Phone
                 * test decides; no FPS claim. */
                fprintf(cf,
                    "dxvk.numCompilerThreads = %d\n"
                    "dxvk.useEarlyDiscard = %s\n"
                    "d3d11.zeroInitWorkgroupMemory = False\n",
                    compiler_threads,
                    use_early_discard ? "True" : "False");
                if (is_mali_gpu) {
                    const char *aniso_old_env = getenv("HP_DXVK_SAMPLER_ANISO");
                    int sampler_aniso_old = 1;
                    if (aniso_old_env && *aniso_old_env) {
                        char *aniso_end = NULL;
                        long aniso_val = strtol(aniso_old_env, &aniso_end, 10);
                        if (aniso_end != aniso_old_env) {
                            if (aniso_val < -1) aniso_val = -1;
                            if (aniso_val > 16) aniso_val = 16;
                            sampler_aniso_old = (int)aniso_val;
                        }
                    }
                    const char *inv_old_env = getenv("HP_DXVK_NO_INVPOS");
                    int invariant_position_old = (inv_old_env && strcmp(inv_old_env, "0") == 0);
                    fprintf(cf,
                        "d3d11.samplerAnisotropy = %d\n"
                        "d3d11.invariantPosition = %s\n",
                        sampler_aniso_old,
                        invariant_position_old ? "True" : "False");
                    w64_log("[dxvk] Mali %s: samplerAnisotropy=%d useEarlyDiscard=False invariantPosition=%s (no disableMsaa/samplerLodBias keys in %s; hypothesis, phone test decides)",
                            dxvk_loaded_name, sampler_aniso_old,
                            invariant_position_old ? "True" : "False", dxvk_loaded_name);
                }
                if (vram_emit_cap) {
                    int shared_mb = is_mali_gpu ? 768 : 1024;
                    fprintf(cf,
                        "dxgi.maxDeviceMemory = %d\n"
                        "dxgi.maxSharedMemory = %d\n", vram_cap_mb, shared_mb);
                    w64_log("[dxvk] %s VRAM cap: dxgi.maxDeviceMemory=%d dxgi.maxSharedMemory=%d", dxvk_loaded_name, vram_cap_mb, shared_mb);
                }
            }
            fclose(cf);
            setenv("DXVK_CONFIG_FILE", confp, 0);
            w64_log("[dxvk] conf: backend=%s frameQ=%d framePace=%s minSwapchainLatency=%s floatControls=%s useEarlyDiscard=%s",
                    hp_dxvk_backend_name(), frame_q,
                    is_dxvk_269 ? (is_mali_gpu ? "low-latency" : "max-frame-latency") : "(not emitted)",
                    is_dxvk_269 ? ((!is_mali_gpu && frame_q == 1) ? "True" : "False") : "(not emitted)",
                    /* 3.2.1: neither key exists upstream, neither is
                     * emitted -- the log must not claim otherwise. */
                    (is_dxvk_321 || is_dxvk_311 || is_dxvk_320 || is_dxvk_310 || is_dxvk_legacy) ? "(not emitted)" : (float_controls ? "True" : "False"),
                    (is_dxvk_321 || is_dxvk_271 || is_dxvk_270 || is_dxvk_262 || is_dxvk_311 || is_dxvk_320 || is_dxvk_310 || is_dxvk_pan) ? "(not emitted)" : (use_early_discard ? "True" : "False"));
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
    /* Same domain as the Java FpsCap {30,40,48,60,0=Livre}: a
     * Quick-Menu 40 used to parse as 60 here (seed signature + diag)
     * while the pacer ran 40, and Livre (0, uncapped in the pacer)
     * must not seed/diag as 60 either. disp_hz stays 60 except for
     * 48 (exact-multiple reporting below). */
    int fps_cap = (parsed_fps == 0 || parsed_fps == 30 || parsed_fps == 40 || parsed_fps == 48 || parsed_fps == 60) ? parsed_fps : 60;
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
    w64_log("[diag] GPU: %s | DXVK: %s | Async: %s | VRAM: %s | Rumble: %d",
            re2GetDetectedGpu(), hp_dxvk_backend_name(), async_mode,
            getenv("W64_VRAM_MB") && *getenv("W64_VRAM_MB") ? getenv("W64_VRAM_MB") : "auto",
            __atomic_load_n(&g_rumble_mode, __ATOMIC_RELAXED));
    w64_log("[diag] %s", re2GetVulkanDriverSummary());
    w64_log("[boot] phase=diag render=%dx%d jitCompat=%s resIdxFix=%s", g_sw, g_sh,
            (getenv("W64_JIT_FULL_RELOAD") && atoi(getenv("W64_JIT_FULL_RELOAD")) != 0) ? "on" : "off",
            (getenv("HP_RES_IDX_FIX") && atoi(getenv("HP_RES_IDX_FIX")) == 0) ? "off" : "on");
    w64_log("[diag] Render: %dx%d | Preset: %s | FPS cap: %d | FrameQ: %d | TbdrSafe: %s | CPU: %s | Shaders: %s | Interlaced: %s | Telemetry: %s | GpuProf: %s | HUD: %s | Turbo: %s | JIT: re2jit-v4",
            g_sw, g_sh, preset, fps_cap, frame_q, tbdr_safe ? "on" : "off",
            getenv("W64_NCPU") && *getenv("W64_NCPU") ? getenv("W64_NCPU") : "auto",
            getenv("HP_DXVK_ASYNC_THREADS") && *getenv("HP_DXVK_ASYNC_THREADS") ? getenv("HP_DXVK_ASYNC_THREADS") : "3",
            (getenv("HP_RE2_INTERLACED") && *getenv("HP_RE2_INTERLACED")) ? (atoi(getenv("HP_RE2_INTERLACED")) ? "on" : "off") : "auto",
            (getenv("W64_PROF") && atoi(getenv("W64_PROF")) != 0) ? "on" : "off",
            (getenv("HP_GPU_PROF") && atoi(getenv("HP_GPU_PROF")) != 0) ? "on" : "off",
            /* Android PadView HUD is the only FPS counter by default;
             * DXVK_HUD is forced empty in Re7Activity and only a
             * debug.re7recomp.env override brings it back (bisect). */
            (getenv("DXVK_HUD") && *getenv("DXVK_HUD")) ? getenv("DXVK_HUD")
                : (getenv("HP_FPS_HUD_ANDROID") && atoi(getenv("HP_FPS_HUD_ANDROID")) != 0)
                    ? "android" : "off",
            (getenv("RE2_ADRENO_TURBO") && atoi(getenv("RE2_ADRENO_TURBO")) != 0) ? "on" : "off");
    w64_log("[diag] Game: %s | User: %s | Saves: %s", w64_gamedir, w64_userdir,
            getenv("W64_SAVEDIR") ? getenv("W64_SAVEDIR") : "(default)");
    {
        char diagp[1200];
        snprintf(diagp, sizeof diagp, "%s/last_diag.txt", w64_userdir);
        FILE *df = fopen(diagp, "w");
        if (df) {
            fprintf(df, "GPU: %s\n%s\nRender: %dx%d | Preset: %s | FPS: %d | JIT: re2jit-v4\n",
                    re2GetDetectedGpu(), re2GetVulkanDriverSummary(), g_sw, g_sh, preset, fps_cap);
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
                    if (attach_surface()) resume_with_surface();
                }
                break;
            case SDL_EVENT_TERMINATING:
            case SDL_EVENT_QUIT:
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
            }
        }
    }
    return 0;
}
