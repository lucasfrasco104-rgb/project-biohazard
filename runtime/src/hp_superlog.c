/*
 * hp_superlog.c - see hp_superlog.h for design/gating.
 *
 * One low-priority thread, one dump per 150 presents (same cadence
 * as [stutter]/[spike-prof]/[guest-sample]; 30 s fallback when
 * presents stall, e.g. loading/menus). All /proc + sysfs reads
 * happen here, once per window, never per frame and never in a
 * signal handler. Producer counters are exchanged to zero at dump;
 * session totals accumulate in this thread and are printed every
 * window (cumulative-so-far) plus once at clean process exit via
 * atexit, so a killed session still leaves totals in the log.
 */
#define _GNU_SOURCE
#include "w64.h"
#include "hp_superlog.h"
#include "hp_guest_sample.h" /* stat/status/schedstat parsers + tids */

#include <dirent.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#ifdef __aarch64__
#include <sys/auxv.h>
#endif

_Static_assert(HP_SL_HLE_SLOTS == W64_SENT_SLOTS,
               "superlog slot table must mirror W64_SENT_SLOTS");

volatile int g_hp_superlog_enabled = 0;
_Atomic uint64_t g_hp_sl_boundary[HP_SL_B_N];
_Atomic uint64_t g_hp_sl_boundary_sampled_n[HP_SL_B_N];
_Atomic uint64_t g_hp_sl_boundary_sampled_ns[HP_SL_B_N];
_Atomic uint64_t g_hp_sl_com[HP_SL_COM_N];
_Atomic uint64_t g_hp_sl_hle_slot[HP_SL_HLE_SLOTS];
_Atomic uint64_t g_hp_sl_hle_slot_sampled_n[HP_SL_HLE_SLOTS];
_Atomic uint64_t g_hp_sl_hle_slot_sampled_ns[HP_SL_HLE_SLOTS];
/* 10120 (secao 42): slow-only per-slot counters. */
_Atomic uint64_t g_hp_sl_hleslow_slot[HP_SL_HLE_SLOTS];
_Atomic uint64_t g_hp_sl_hleslow_slot_sampled_n[HP_SL_HLE_SLOTS];
_Atomic uint64_t g_hp_sl_hleslow_slot_sampled_ns[HP_SL_HLE_SLOTS];
_Atomic uint64_t g_hp_sl_fast_mem_bytes;
_Atomic uint64_t g_hp_sl_event_fast[HP_SL_EV_N];

extern unsigned long hp_present_count(void);
extern const char *hp_dxvk_backend_name(void) __attribute__((weak));
/* native_call.c wrapper over the DXVK plugin vtable (appended
 * field); returns 0 when no backend / no totals. */
extern int hp_superlog_reslog_totals(int64_t *live_bytes,
                                     int64_t *peak_bytes);
/* hp_wave9.c: last Android thermal status noted by Java, -1 when
 * never noted (host build / before first event). */
extern int hp_w9_thermal_status(void);
/* JIT cumulative stats (jit/src/lib.rs); weak so non-lazy/host
 * builds without libre2jit still link and log -1 deltas. */
extern void w64_jit_stats(uint64_t *compiled_out, uint64_t *cached_out)
    __attribute__((weak));
extern void w64_jit_lookup_stats(uint64_t *hits_out, uint64_t *miss_out,
                                 uint64_t *slow_out)
    __attribute__((weak));
extern void w64_jit_deep_stats(uint64_t out[9]) __attribute__((weak));
/* vk_driver.cpp (Android libmain only). */
extern const char *re2GetDetectedGpu(void) __attribute__((weak));
/* Mapa do peso (10112): cumulative wait/memory snapshots from
 * k32_sync.c and the guest sampler's last-window snapshot. Weak
 * so host harnesses without those TUs link and the block prints
 * "indisponivel" instead of fake zeros. */
extern int hp_waitmap_snapshot(hp_waitmap_t *out)
    __attribute__((weak));
extern void hp_memmap_totals(hp_memmap_t *out)
    __attribute__((weak));
extern int hp_gs_map_snapshot(hp_gs_map_t *out)
    __attribute__((weak));

#define SL_WINDOW_FRAMES 150ul
#define SL_WINDOW_MAX_NS 30000000000ull
#define SL_THR_CAP 512
#define SL_CORE_CAP 32

static pthread_mutex_t g_dump_mu = PTHREAD_MUTEX_INITIALIZER;
static uint64_t g_win_index;
static uint64_t g_sess_frames, g_sess_dt_ns, g_sess_boundary,
    g_sess_com, g_sess_jit_compiles;
static double g_worst_full_fps = -1.0;
static uint64_t g_worst_full_win;

/* Mapa do peso session accumulators (dump thread only, touched
 * only while the superlog is on; BSS stays untouched when off).
 * Per-slot session totals make the session top-import list exact
 * instead of merged from window tops. */
static uint64_t g_sess_bcat[HP_SL_B_N], g_sess_bcat_sn[HP_SL_B_N],
    g_sess_bcat_sns[HP_SL_B_N];
static uint64_t g_sess_com_bucket[HP_SL_COM_N];
static uint64_t g_sess_slot[HP_SL_HLE_SLOTS];
static uint64_t g_sess_slot_sn[HP_SL_HLE_SLOTS];
static uint64_t g_sess_slot_sns[HP_SL_HLE_SLOTS];
static uint64_t g_sess_fast_mem_bytes;
/* Wait snapshot diffing: previous window + validity. */
static hp_waitmap_t g_prev_wait;
static int g_prev_wait_valid;
/* Memory gauges: previous window, first window (growth base) and
 * peaks. -1 = invalid/not yet seen. */
typedef struct {
    int64_t rss_mb, swap_mb, avail_mb, d3d_live_mb, arena_mb,
        vmem_mb, jit_cache_mb;
} sl_mem_t;
static sl_mem_t g_prev_mem = { -1, -1, -1, -1, -1, -1, -1 };
static sl_mem_t g_first_mem = { -1, -1, -1, -1, -1, -1, -1 };
static int64_t g_peak_rss_mb = -1, g_peak_d3d_mb = -1;

/* Previous cumulative snapshots (dump thread only). */
static int g_prev_valid;
static uint64_t g_prev_jit_compiled, g_prev_jit_cached;
static uint64_t g_prev_l1_hit, g_prev_l1_miss, g_prev_l1_slow;
static uint64_t g_prev_deep[9];
static long g_prev_minflt, g_prev_majflt;

typedef struct {
    long tid;
    char comm[64];
    long processor;
    long nice_v;
    uint64_t cpu_ticks;
    uint64_t vol, invol;
    uint64_t sched_cpu_ns, sched_wait_ns, slices;
    int have_status, have_sched;
} sl_thr_t;
static sl_thr_t g_prev_thr[SL_THR_CAP];
static int g_nprev_thr;

static const char *env_or(const char *name, const char *fallback)
{
    const char *e = getenv(name);
    return (e && *e) ? e : fallback;
}

static int read_file(const char *path, char *buf, size_t cap)
{
    FILE *f = fopen(path, "r");
    if (!f)
        return 0;
    size_t n = fread(buf, 1, cap - 1, f);
    fclose(f);
    if (!n)
        return 0;
    buf[n] = 0;
    return 1;
}

static long read_sysfs_long(const char *path)
{
    char buf[64];
    if (!read_file(path, buf, sizeof buf))
        return -1;
    char *end = NULL;
    long v = strtol(buf, &end, 10);
    return end == buf ? -1 : v;
}

static void read_sysfs_str(const char *path, char *out, size_t cap)
{
    if (!read_file(path, out, cap)) {
        snprintf(out, cap, "?");
        return;
    }
    out[strcspn(out, "\r\n")] = 0;
    for (char *p = out; *p; p++)
        if (*p == ' ')
            *p = '_';
}

static int64_t meminfo_kb(const char *key)
{
    char buf[8192];
    int64_t kb = -1;
    if (read_file("/proc/meminfo", buf, sizeof buf))
        hp_sl_parse_kb_field(buf, key, &kb);
    return kb;
}

static void dump_header(void)
{
    long cores = sysconf(_SC_NPROCESSORS_ONLN);
    char gov0[64], gov7[64];
    read_sysfs_str("/sys/devices/system/cpu/cpu0/cpufreq/scaling_governor",
                   gov0, sizeof gov0);
    read_sysfs_str("/sys/devices/system/cpu/cpu7/cpufreq/scaling_governor",
                   gov7, sizeof gov7);
    int lrcpc = 0;
#ifdef __aarch64__
    /* HWCAP_LRCPC = AT_HWCAP bit 15 (same check as jit lower.rs). */
    lrcpc = (getauxval(AT_HWCAP) & (1ul << 15)) != 0;
#endif
    const char *tso = env_or("SE64_JIT_TSO", "3(unset)");
    int tso_req = atoi(tso);
    int tso_eff = (tso_req == 4 && lrcpc) ? 4 : 3;
    w64_log("[superlog] header app=%s dxvk=%s driver=%s gpu=%s "
            "screen=%s preset=%s fps_cap=%s cpu=%s vram_mb=%s "
            "async=%s frame_q=%s shader_threads=%s interlaced=%s",
            env_or("HP_APP_VERSION", "?"),
            hp_dxvk_backend_name ? hp_dxvk_backend_name() : "host",
            env_or("RE2_VK_EFFECTIVE_NAME", "?"),
            re2GetDetectedGpu ? re2GetDetectedGpu() : "?",
            env_or("W64_SCREEN", "?"),
            env_or("W64_GFX_PRESET", "balanced"),
            env_or("W64_FPS_CAP", "?"), env_or("W64_NCPU", "auto"),
            env_or("W64_VRAM_MB", "auto"),
            env_or("RE2_DXVK_ASYNC", "?"),
            env_or("HP_MAX_FRAME_LATENCY", "1"),
            env_or("HP_DXVK_ASYNC_THREADS", "3"),
            env_or("HP_RE2_INTERLACED", "auto"));
    w64_log("[superlog] header2 tso_req=%s tso_eff=%d lrcpc=%d "
            "affinity=%s topo=%s topo_adapt=%s cores=%ld gov0=%s "
            "gov7=%s ram_total_mb=%lld page=%ld suspects "
            "W64_JIT_DEEP=%s W64_JIT_DIRECT_LINK=%s HP_NEON_COPY=%s "
            "HP_DIRCACHE=%s HP_IO_CACHE=%s hle_extra=%s "
            "(HP_SUPERLOG=0 off; perf_log toggle)",
            tso, tso_eff, lrcpc, env_or("HP_AFFINITY", "on(unset)"),
            env_or("HP_TOPO", "?"), env_or("HP_TOPO_ADAPT", "?"),
            cores, gov0, gov7,
            (long long)(meminfo_kb("MemTotal") >> 10),
            sysconf(_SC_PAGESIZE),
            env_or("W64_JIT_DEEP", "0(unset)"),
            env_or("W64_JIT_DIRECT_LINK", "0(unset)"),
            env_or("HP_NEON_COPY", "?"), env_or("HP_DIRCACHE", "?"),
            env_or("HP_IO_CACHE", "?"),
            env_or("HP_HLE_EXTRA", "on(unset)"));
}

/* JIT cache directory size: few files, once per window. */
static void jit_cache_size(uint64_t *bytes_out, int *files_out)
{
    *bytes_out = 0;
    *files_out = 0;
    char dir[1200];
    snprintf(dir, sizeof dir, "%s/jit_cache",
             w64_userdir[0] ? w64_userdir : ".");
    DIR *d = opendir(dir);
    if (!d)
        return;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.')
            continue;
        char path[1600];
        snprintf(path, sizeof path, "%s/%s", dir, de->d_name);
        struct stat st;
        if (stat(path, &st) == 0 && S_ISREG(st.st_mode)) {
            *bytes_out += (uint64_t)st.st_size;
            (*files_out)++;
        }
    }
    closedir(d);
}

static void snapshot_prev(void)
{
    if (w64_jit_stats)
        w64_jit_stats(&g_prev_jit_compiled, &g_prev_jit_cached);
    if (w64_jit_lookup_stats)
        w64_jit_lookup_stats(&g_prev_l1_hit, &g_prev_l1_miss,
                             &g_prev_l1_slow);
    if (w64_jit_deep_stats)
        w64_jit_deep_stats(g_prev_deep);
    struct rusage ru;
    if (getrusage(RUSAGE_SELF, &ru) == 0) {
        g_prev_minflt = ru.ru_minflt;
        g_prev_majflt = ru.ru_majflt;
    }
    g_prev_valid = 1;
}

/* Scan /proc/self/task once; fill cur[], return count. Guest/main
 * role facts come from the core.c registry (same set the sampler
 * signals), comm only splits host threads. */
static int scan_threads(sl_thr_t *cur, int *roles_out)
{
    long guest_tids[HP_GS_CPU_MAX_TIDS];
    int nguest = w64_guest_sample_tids(guest_tids, HP_GS_CPU_MAX_TIDS);
    if (nguest < 0)
        nguest = 0;
    long main_tid = w64_guest_sample_main_tid();
    DIR *d = opendir("/proc/self/task");
    if (!d)
        return 0;
    int ncur = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL && ncur < SL_THR_CAP) {
        char *end = NULL;
        long tid = strtol(de->d_name, &end, 10);
        if (!end || *end || tid <= 0)
            continue;
        char path[96], buf[4096];
        sl_thr_t *e = &cur[ncur];
        memset(e, 0, sizeof *e);
        e->tid = tid;
        e->processor = -1;
        e->nice_v = 999;
        snprintf(path, sizeof path, "/proc/self/task/%ld/stat", tid);
        hp_gs_stat_thread_t st;
        if (!read_file(path, buf, sizeof buf) ||
            !hp_gs_parse_stat_thread(buf, &st))
            continue;
        memcpy(e->comm, st.comm, sizeof e->comm);
        e->cpu_ticks = st.utime_ticks + st.stime_ticks;
        e->processor = st.processor;
        long prio = 0, nice_v = 999;
        if (hp_sl_parse_stat_prio(buf, &prio, &nice_v))
            e->nice_v = nice_v;
        snprintf(path, sizeof path, "/proc/self/task/%ld/status", tid);
        hp_gs_status_thread_t ss;
        if (read_file(path, buf, sizeof buf) &&
            hp_gs_parse_status_thread(buf, &ss) && ss.have_vol &&
            ss.have_invol) {
            e->have_status = 1;
            e->vol = ss.vol_ctxt;
            e->invol = ss.invol_ctxt;
        }
        snprintf(path, sizeof path, "/proc/self/task/%ld/schedstat",
                 tid);
        if (read_file(path, buf, sizeof buf) &&
            hp_gs_parse_schedstat(buf, &e->sched_cpu_ns,
                                  &e->sched_wait_ns)) {
            e->have_sched = 1;
            hp_sl_parse_schedstat_slices(buf, &e->slices);
        }
        int is_guest = 0;
        for (int i = 0; i < nguest; i++)
            if (guest_tids[i] == tid) {
                is_guest = 1;
                break;
            }
        roles_out[ncur] =
            hp_sl_role_of(tid == main_tid, is_guest, e->comm);
        ncur++;
    }
    closedir(d);
    return ncur;
}

static void dump_threads(void)
{
    static sl_thr_t cur[SL_THR_CAP];
    static int roles[SL_THR_CAP];
    int ncur = scan_threads(cur, roles);
    long tck = sysconf(_SC_CLK_TCK);
    static const char *const role_names[HP_SL_ROLE_N] = {
        "main", "guest", "dxvk", "audio", "host"
    };
    struct {
        int n;
        int64_t cpu_ms, wait_ms, vol, invol, slices;
        int migr;
        long nice_lo, nice_hi;
    } agg[HP_SL_ROLE_N];
    memset(agg, 0, sizeof agg);
    for (int r = 0; r < HP_SL_ROLE_N; r++) {
        agg[r].nice_lo = 999;
        agg[r].nice_hi = -999;
    }
    int64_t core_cpu_ms[SL_CORE_CAP] = { 0 };
    int64_t core_wait_ms[SL_CORE_CAP] = { 0 };
    for (int i = 0; i < ncur; i++) {
        sl_thr_t *e = &cur[i];
        int r = roles[i];
        agg[r].n++;
        if (e->nice_v != 999) {
            if (e->nice_v < agg[r].nice_lo)
                agg[r].nice_lo = e->nice_v;
            if (e->nice_v > agg[r].nice_hi)
                agg[r].nice_hi = e->nice_v;
        }
        for (int j = 0; j < g_nprev_thr; j++) {
            sl_thr_t *q = &g_prev_thr[j];
            if (q->tid != e->tid)
                continue;
            /* Deltas only for tids present in both scans; a new
             * thread contributes n/nice but no lifetime CPU. */
            if (tck > 0 && e->cpu_ticks >= q->cpu_ticks) {
                int64_t ms = (int64_t)((e->cpu_ticks - q->cpu_ticks) *
                                       1000ull / (uint64_t)tck);
                agg[r].cpu_ms += ms;
                if (e->processor >= 0 && e->processor < SL_CORE_CAP)
                    core_cpu_ms[e->processor] += ms;
            }
            if (e->have_sched && q->have_sched &&
                e->sched_wait_ns >= q->sched_wait_ns) {
                int64_t ms =
                    (int64_t)((e->sched_wait_ns - q->sched_wait_ns) /
                              1000000ull);
                agg[r].wait_ms += ms;
                if (e->processor >= 0 && e->processor < SL_CORE_CAP)
                    core_wait_ms[e->processor] += ms;
                if (e->slices >= q->slices)
                    agg[r].slices += (int64_t)(e->slices - q->slices);
            }
            if (e->have_status && q->have_status &&
                e->vol >= q->vol && e->invol >= q->invol) {
                agg[r].vol += (int64_t)(e->vol - q->vol);
                agg[r].invol += (int64_t)(e->invol - q->invol);
            }
            /* Snapshot migration only: last_cpu changed between
             * window scans (true migration count is not in /proc;
             * slices/vol/invol above are the exact counters). */
            if (e->processor >= 0 && q->processor >= 0 &&
                e->processor != q->processor)
                agg[r].migr++;
            break;
        }
    }
    for (int r = 0; r < HP_SL_ROLE_N; r++) {
        if (!agg[r].n)
            continue;
        w64_log("[superlog] role %s n=%d cpu_ms=%lld "
                "sched_wait_ms=%lld vol=%lld invol=%lld slices=%lld "
                "migr_snap=%d nice=%ld..%ld",
                role_names[r], agg[r].n, (long long)agg[r].cpu_ms,
                (long long)agg[r].wait_ms, (long long)agg[r].vol,
                (long long)agg[r].invol, (long long)agg[r].slices,
                agg[r].migr,
                agg[r].nice_lo == 999 ? 0 : agg[r].nice_lo,
                agg[r].nice_hi == -999 ? 0 : agg[r].nice_hi);
    }
    char cpu_buf[512] = "", wait_buf[512] = "";
    size_t co = 0, wo = 0;
    for (int c = 0; c < SL_CORE_CAP; c++) {
        if (!core_cpu_ms[c] && !core_wait_ms[c])
            continue;
        co += (size_t)snprintf(cpu_buf + co, sizeof cpu_buf - co,
                               " %d:%lld", c, (long long)core_cpu_ms[c]);
        wo += (size_t)snprintf(wait_buf + wo, sizeof wait_buf - wo,
                               " %d:%lld", c,
                               (long long)core_wait_ms[c]);
    }
    if (co)
        w64_log("[superlog] cores approx_lastcpu cpu_ms%s | "
                "sched_wait_ms%s (attributed by last_cpu at scan; "
                "role lines are exact)",
                cpu_buf, wait_buf);
    memcpy(g_prev_thr, cur, (size_t)ncur * sizeof *cur);
    g_nprev_thr = ncur;
}

static double sampled_avg_us(uint64_t ns, uint64_t n)
{
    return n ? (double)ns / (double)n / 1000.0 : -1.0;
}

/* ---- mapa do peso: copyable summary block (10112) ----
 * One delimited plain-text block per window (plus once at clean
 * exit), so the last block in an exported log is the whole map:
 * session + last window, boundary by category/import with
 * estimated thread-time, COM per frame, wait by type, guest/host
 * hot functions with estimated time, memory growth by category.
 * Emitted every window because a killed phone session never runs
 * atexit; copy the block of the heavy stretch (lowest fps). All
 * est_ values are estimates (sampled averages / sampler hits),
 * thread-ms sums parallel waits and is NOT wall frame ms. */
typedef struct {
    uint64_t win, frames;
    double dt_ms, fps;
    uint64_t bcat[HP_SL_B_N], bcat_sn[HP_SL_B_N],
        bcat_sns[HP_SL_B_N];
    uint64_t com_bucket[HP_SL_COM_N];
    int wait_ok;          /* snapshot provider present */
    int wait_delta_valid; /* previous snapshot exists */
    hp_waitmap_t wait_now, wait_delta;
    sl_mem_t mem;
    int64_t jit_compiles; /* window delta, -1 invalid */
    double jit_compile_ms;
    int64_t l1_hit, l1_miss, l1_slow;
} sl_map_block_t;
static sl_map_block_t g_last_block;
static int g_last_block_valid;

static uint64_t clamp_delta(uint64_t prev, uint64_t now)
{
    return now >= prev ? now - prev : 0;
}

static void dump_map_block(const sl_map_block_t *b, int final)
{
    static const char *const bcat_names[HP_SL_B_N] = {
        "hle_fast", "hle_slow", "com_fast", "slow"
    };
    static const char *const com_names[HP_SL_COM_N] = {
        "generic", "reg4", "reg8", "draw", "dispatch", "map",
        "unmap", "update", "copy", "flush", "present", "desc",
        "special"
    };
    static const char *const wm_names[HP_WM_N] = {
        "obj(evento/sem/mutex/multi)", "condvar", "waitonaddress",
        "sleep"
    };
    static const char *const gs2_names[HP_GS2_NCAT] = {
        "guest", "dxvk", "driver", "runtime", "wait", "libc_work",
        "libc_lock", "libc_other", "other", "no_index"
    };
    w64_log("[MAPA_DO_PESO_INICIO] copie daqui ate "
            "MAPA_DO_PESO_FIM e cole para a Pipa/outra IA "
            "(bloco da janela pesada = menor fps)%s",
            final ? " [final: ultima janela completa]" : "");
    w64_log("mapa app=%s janela=%llu frames=%llu dt_ms=%.0f "
            "fps=%.1f ms_por_frame_medio=%.1f "
            "pior_janela_cheia_fps=%.1f (janela %llu) "
            "p50_ms=ver_[stutter]",
            env_or("HP_APP_VERSION", "?"),
            (unsigned long long)b->win,
            (unsigned long long)b->frames, b->dt_ms, b->fps,
            b->frames ? b->dt_ms / (double)b->frames : 0.0,
            g_worst_full_fps,
            (unsigned long long)g_worst_full_win);
    w64_log("mapa sessao janelas=%llu frames=%llu fps_medio=%.1f "
            "fronteira_total=%llu fronteira_por_frame=%.0f "
            "com_total=%llu draws_por_frame_sessao=%.1f "
            "jit_compiles_total=%llu",
            (unsigned long long)g_win_index,
            (unsigned long long)g_sess_frames,
            g_sess_dt_ns ? (double)g_sess_frames * 1e9 /
                               (double)g_sess_dt_ns
                         : 0.0,
            (unsigned long long)g_sess_boundary,
            hp_sl_per_frame((double)g_sess_boundary, g_sess_frames),
            (unsigned long long)g_sess_com,
            hp_sl_per_frame(
                (double)g_sess_com_bucket[HP_SL_COM_DRAW],
                g_sess_frames),
            (unsigned long long)g_sess_jit_compiles);
    for (int i = 0; i < HP_SL_B_N; i++) {
        double est = hp_sl_est_total_ms(b->bcat[i], b->bcat_sn[i],
                                        b->bcat_sns[i]);
        double sess_est = hp_sl_est_total_ms(
            g_sess_bcat[i], g_sess_bcat_sn[i], g_sess_bcat_sns[i]);
        w64_log("mapa fronteira_janela %s n=%llu por_frame=%.0f "
                "amostrado_avg_us=%.2f est_thread_ms=%.0f "
                "est_thread_ms_por_frame=%.3f | sessao n=%llu "
                "est_thread_ms=%.0f",
                bcat_names[i], (unsigned long long)b->bcat[i],
                hp_sl_per_frame((double)b->bcat[i], b->frames),
                sampled_avg_us(b->bcat_sns[i], b->bcat_sn[i]), est,
                hp_sl_per_frame(est, b->frames),
                (unsigned long long)g_sess_bcat[i], sess_est);
    }
    /* Session top-5 imports, exact from g_sess_slot (window
     * top-12 with per-frame/est is in the [superlog] hletop
     * lines of the same window). */
    {
        uint32_t top_slot[5] = { 0 };
        uint64_t top_n[5] = { 0 };
        for (uint32_t s = 0; s < HP_SL_HLE_SLOTS; s++) {
            uint64_t n = g_sess_slot[s];
            if (!n)
                continue;
            for (int k = 0; k < 5; k++)
                if (n > top_n[k]) {
                    memmove(&top_slot[k + 1], &top_slot[k],
                            (size_t)(4 - k) * sizeof top_slot[0]);
                    memmove(&top_n[k + 1], &top_n[k],
                            (size_t)(4 - k) * sizeof top_n[0]);
                    top_slot[k] = s;
                    top_n[k] = n;
                    break;
                }
        }
        for (int k = 0; k < 5 && top_n[k]; k++) {
            const char *name =
                w64_hostfn_name(HLE_SENTINEL(top_slot[k]));
            double est = hp_sl_est_total_ms(
                top_n[k], g_sess_slot_sn[top_slot[k]],
                g_sess_slot_sns[top_slot[k]]);
            w64_log("mapa fronteira_top_sessao%d %s n=%llu "
                    "por_frame_sessao=%.0f amostrado_avg_us=%.2f "
                    "est_thread_ms=%.0f est_ms_por_frame=%.3f",
                    k + 1, name ? name : "?",
                    (unsigned long long)top_n[k],
                    hp_sl_per_frame((double)top_n[k], g_sess_frames),
                    sampled_avg_us(g_sess_slot_sns[top_slot[k]],
                                   g_sess_slot_sn[top_slot[k]]),
                    est, hp_sl_per_frame(est, g_sess_frames));
        }
    }
    {
        char buf[1024];
        size_t off = 0;
        off += (size_t)snprintf(buf + off, sizeof buf - off,
                                "mapa com_janela_por_frame");
        for (int i = 0; i < HP_SL_COM_N && off < sizeof buf - 64; i++)
            off += (size_t)snprintf(
                buf + off, sizeof buf - off, " %s=%.1f",
                com_names[i],
                hp_sl_per_frame((double)b->com_bucket[i], b->frames));
        w64_log("%s", buf);
    }
    if (!b->wait_ok) {
        w64_log("mapa espera=indisponivel_neste_build");
    } else {
        const hp_waitmap_t *d = &b->wait_delta;
        const hp_waitmap_t *w = &b->wait_now;
        if (w->lock_valid)
            w64_log("mapa espera_lock janela entries=%llu "
                    "contended=%llu wait_thread_ms=%.1f "
                    "wait_ms_por_frame=%.3f futex_ms=%.1f | "
                    "sessao entries=%llu contended=%llu "
                    "wait_thread_ms=%.1f futex_ms=%.1f "
                    "(cs-stats; thread-ms soma esperas paralelas)",
                    (unsigned long long)d->lock_entries,
                    (unsigned long long)d->lock_contended,
                    (double)d->lock_wait_ns / 1e6,
                    hp_sl_per_frame((double)d->lock_wait_ns / 1e6,
                                    b->frames),
                    (double)d->lock_futex_ns / 1e6,
                    (unsigned long long)w->lock_entries,
                    (unsigned long long)w->lock_contended,
                    (double)w->lock_wait_ns / 1e6,
                    (double)w->lock_futex_ns / 1e6);
        else
            w64_log("mapa espera_lock=sem_cs_stats "
                    "(HP_CS_STATS desligado; ligue Log de "
                    "telemetria)");
        for (int i = 0; i < HP_WM_N; i++) {
            double est = hp_sl_est_total_ms(d->calls[i],
                                            d->sampled_n[i],
                                            d->sampled_ns[i]);
            double sess_est = hp_sl_est_total_ms(
                w->calls[i], w->sampled_n[i], w->sampled_ns[i]);
            w64_log("mapa espera_janela %s calls=%llu "
                    "por_frame=%.2f amostrado_avg_us=%.1f "
                    "est_wait_thread_ms=%.1f "
                    "est_wait_ms_por_frame=%.3f | sessao calls=%llu "
                    "est_wait_thread_ms=%.1f%s",
                    wm_names[i], (unsigned long long)d->calls[i],
                    hp_sl_per_frame((double)d->calls[i], b->frames),
                    sampled_avg_us(d->sampled_ns[i],
                                   d->sampled_n[i]),
                    est, hp_sl_per_frame(est, b->frames),
                    (unsigned long long)w->calls[i], sess_est,
                    i == HP_WM_SLEEP ? " (req_ms na linha abaixo)"
                                     : "");
        }
        w64_log("mapa espera_sono_yield janela sleep_req_ms=%llu "
                "sleep_inf_calls_sessao=%llu yield_paused=%llu "
                "yield_yielded=%llu yield_napped=%llu "
                "yield_futex_slept=%llu yield_futex_yielded=%llu | sessao "
                "sleep_req_ms=%llu yield_paused=%llu "
                "yield_yielded=%llu yield_napped=%llu "
                "yield_futex_slept=%llu yield_futex_yielded=%llu",
                (unsigned long long)d->sleep_req_ms,
                (unsigned long long)w->sleep_inf_calls,
                (unsigned long long)d->yield_paused,
                (unsigned long long)d->yield_yielded,
                (unsigned long long)d->yield_napped,
                (unsigned long long)d->yield_futex_slept,
                (unsigned long long)d->yield_futex_yielded,
                (unsigned long long)w->sleep_req_ms,
                (unsigned long long)w->yield_paused,
                (unsigned long long)w->yield_yielded,
                (unsigned long long)w->yield_napped,
                (unsigned long long)w->yield_futex_slept,
                (unsigned long long)w->yield_futex_yielded);
    }
    {
        hp_gs_map_t gs;
        if (hp_gs_map_snapshot && hp_gs_map_snapshot(&gs)) {
            char buf[1024];
            size_t off = 0;
            off += (size_t)snprintf(
                buf + off, sizeof buf - off,
                "mapa guest_ultima_janela frames=%lu dt_ms=%.0f "
                "samples=%llu periodo_ms=%.0f categorias_pct",
                gs.frames, gs.dt_ms,
                (unsigned long long)gs.samples, gs.period_ms);
            for (int i = 0; i < HP_GS2_NCAT && off < sizeof buf - 64;
                 i++)
                off += (size_t)snprintf(buf + off, sizeof buf - off,
                                        " %s=%.1f", gs2_names[i],
                                        gs.cat_pct[i]);
            w64_log("%s", buf);
            for (int k = 0; k < gs.ntop && k < 5; k++) {
                const hp_gs_map_top_t *t = &gs.top[k];
                w64_log("mapa guest_top%d %#llx size=%u n=%llu "
                        "pct=%.2f pct_guest=%.2f main_n=%llu "
                        "est_thread_ms=%.0f "
                        "est_ms_por_frame=%.3f rva=0x%llx",
                        k + 1, (unsigned long long)t->addr, t->size,
                        (unsigned long long)t->n, t->pct,
                        t->pct_guest, (unsigned long long)t->main_n,
                        t->est_thread_ms,
                        gs.frames ? t->est_thread_ms /
                                        (double)gs.frames
                                  : 0.0,
                        (unsigned long long)t->rva);
            }
            for (int k = 0; k < gs.nhosttop && k < HP_GS_MAP_HOSTTOP;
                 k++) {
                const hp_gs_map_hosttop_t *h = &gs.hosttop[k];
                w64_log("mapa host_top%d %s mod=%s cat=%s n=%llu "
                        "pct=%.2f main_n=%llu est_thread_ms=%.0f "
                        "est_ms_por_frame=%.3f",
                        k + 1, h->sym, h->mod,
                        (h->cat >= 0 && h->cat < HP_GS2_NCAT)
                            ? gs2_names[h->cat]
                            : "?",
                        (unsigned long long)h->n, h->pct,
                        (unsigned long long)h->main_n,
                        h->est_thread_ms,
                        gs.frames ? h->est_thread_ms /
                                        (double)gs.frames
                                  : 0.0);
            }
        } else {
            w64_log("mapa guest=sem_janela_do_sampler_ainda "
                    "(HP_GUEST_SAMPLE; detalhe em [guest-sample])");
        }
    }
    w64_log("mapa memoria rss_mb=%lld swap_mb=%lld "
            "mem_avail_mb=%lld d3d_live_mb=%lld arena_mb=%lld "
            "vmem_mb=%lld jit_cache_mb=%lld pico_rss_mb=%lld "
            "pico_d3d_mb=%lld (categorias se sobrepoem, nao somar)",
            (long long)b->mem.rss_mb, (long long)b->mem.swap_mb,
            (long long)b->mem.avail_mb,
            (long long)b->mem.d3d_live_mb,
            (long long)b->mem.arena_mb, (long long)b->mem.vmem_mb,
            (long long)b->mem.jit_cache_mb,
            (long long)g_peak_rss_mb, (long long)g_peak_d3d_mb);
    w64_log("mapa memoria_crescimento_sessao_desde_1a_janela "
            "d_rss_mb=%lld d_swap_mb=%lld d_avail_mb=%lld "
            "d_d3d_live_mb=%lld d_arena_mb=%lld d_vmem_mb=%lld "
            "d_jit_cache_mb=%lld",
            (long long)hp_sl_growth_mb(g_first_mem.rss_mb,
                                       b->mem.rss_mb),
            (long long)hp_sl_growth_mb(g_first_mem.swap_mb,
                                       b->mem.swap_mb),
            (long long)hp_sl_growth_mb(g_first_mem.avail_mb,
                                       b->mem.avail_mb),
            (long long)hp_sl_growth_mb(g_first_mem.d3d_live_mb,
                                       b->mem.d3d_live_mb),
            (long long)hp_sl_growth_mb(g_first_mem.arena_mb,
                                       b->mem.arena_mb),
            (long long)hp_sl_growth_mb(g_first_mem.vmem_mb,
                                       b->mem.vmem_mb),
            (long long)hp_sl_growth_mb(g_first_mem.jit_cache_mb,
                                       b->mem.jit_cache_mb));
    w64_log("mapa jit_janela compiles=%lld compile_ms=%.1f "
            "l1_hit=%lld l1_miss=%lld l1_slow=%lld",
            (long long)b->jit_compiles, b->jit_compile_ms,
            (long long)b->l1_hit, (long long)b->l1_miss,
            (long long)b->l1_slow);
    w64_log("mapa leitura: est_=estimativa por amostragem "
            "(fronteira/espera 1/1024 ou 1/64; guest 1 amostra "
            "~1 periodo de 1 thread); thread-ms soma threads em "
            "paralelo, nao e ms de parede do frame; fps com "
            "telemetria ligada nao compara com desligada; "
            "detalhe em [superlog]/[guest-sample]/[cs-stats]/"
            "[stutter] da mesma janela");
    w64_log("[MAPA_DO_PESO_FIM]");
}

static void dump_window(unsigned long presents_from,
                        unsigned long presents_to, uint64_t dt_ns)
{
    uint64_t frames = presents_to >= presents_from
                          ? presents_to - presents_from
                          : 0;
    double fps = dt_ns ? (double)frames * 1e9 / (double)dt_ns : 0.0;
    g_win_index++;
    g_sess_frames += frames;
    g_sess_dt_ns += dt_ns;
    if (frames >= SL_WINDOW_FRAMES &&
        (g_worst_full_fps < 0 || fps < g_worst_full_fps)) {
        g_worst_full_fps = fps;
        g_worst_full_win = g_win_index;
    }
    w64_log("[superlog] win=%llu presents=%lu..%lu frames=%llu "
            "dt_ms=%.0f fps=%.1f (p50/hist=[stutter] shares="
            "[spike-prof] cats=[guest-sample] frame=[superlog] "
            "frame)",
            (unsigned long long)g_win_index, presents_from, presents_to,
            (unsigned long long)frames, (double)dt_ns / 1e6, fps);

    /* Boundary + per-import top (exchange: counts arriving during
     * the scan belong to the next window). */
    uint64_t b[HP_SL_B_N], bn[HP_SL_B_N], bns[HP_SL_B_N];
    uint64_t btot = 0;
    for (int i = 0; i < HP_SL_B_N; i++) {
        b[i] = atomic_exchange_explicit(&g_hp_sl_boundary[i], 0,
                                        memory_order_relaxed);
        bn[i] = atomic_exchange_explicit(
            &g_hp_sl_boundary_sampled_n[i], 0, memory_order_relaxed);
        bns[i] = atomic_exchange_explicit(
            &g_hp_sl_boundary_sampled_ns[i], 0, memory_order_relaxed);
        btot += b[i];
    }
    g_sess_boundary += btot;
    for (int i = 0; i < HP_SL_B_N; i++) {
        g_sess_bcat[i] += b[i];
        g_sess_bcat_sn[i] += bn[i];
        g_sess_bcat_sns[i] += bns[i];
    }
    uint64_t mem_bytes = atomic_exchange_explicit(
        &g_hp_sl_fast_mem_bytes, 0, memory_order_relaxed);
    uint64_t ev_fast[HP_SL_EV_N];
    for (int i = 0; i < HP_SL_EV_N; i++)
        ev_fast[i] = atomic_exchange_explicit(&g_hp_sl_event_fast[i],
                                              0, memory_order_relaxed);
    w64_log("[superlog] boundary total=%llu hle_fast=%llu "
            "hle_slow=%llu com_fast=%llu slow=%llu fast_pct=%.1f "
            "per_frame=%.0f sampled_avg_us hle_fast=%.2f "
            "hle_slow=%.2f com_fast=%.2f slow=%.2f "
            "(1/1024 sampled, incl nested+waits) fast_mem_mb=%.2f "
            "(fast memcpy/memmove/memset only) "
            "per_frame hle_fast=%.0f hle_slow=%.0f com_fast=%.0f "
            "slow=%.0f est_thread_ms_per_frame hle_fast=%.3f "
            "hle_slow=%.3f com_fast=%.3f slow=%.3f "
            "(est from sampled avg, incl nested+waits)",
            (unsigned long long)btot,
            (unsigned long long)b[HP_SL_B_HLE_FAST],
            (unsigned long long)b[HP_SL_B_HLE_SLOW],
            (unsigned long long)b[HP_SL_B_COM_FAST],
            (unsigned long long)b[HP_SL_B_SLOW],
            btot ? 100.0 * (double)(b[HP_SL_B_HLE_FAST] +
                                    b[HP_SL_B_COM_FAST]) /
                       (double)btot
                 : 0.0,
            frames ? (double)btot / (double)frames : 0.0,
            sampled_avg_us(bns[HP_SL_B_HLE_FAST],
                           bn[HP_SL_B_HLE_FAST]),
            sampled_avg_us(bns[HP_SL_B_HLE_SLOW],
                           bn[HP_SL_B_HLE_SLOW]),
            sampled_avg_us(bns[HP_SL_B_COM_FAST],
                           bn[HP_SL_B_COM_FAST]),
            sampled_avg_us(bns[HP_SL_B_SLOW], bn[HP_SL_B_SLOW]),
            (double)mem_bytes / 1048576.0,
            hp_sl_per_frame((double)b[HP_SL_B_HLE_FAST], frames),
            hp_sl_per_frame((double)b[HP_SL_B_HLE_SLOW], frames),
            hp_sl_per_frame((double)b[HP_SL_B_COM_FAST], frames),
            hp_sl_per_frame((double)b[HP_SL_B_SLOW], frames),
            hp_sl_per_frame(hp_sl_est_total_ms(
                                b[HP_SL_B_HLE_FAST],
                                bn[HP_SL_B_HLE_FAST],
                                bns[HP_SL_B_HLE_FAST]),
                            frames),
            hp_sl_per_frame(hp_sl_est_total_ms(
                                b[HP_SL_B_HLE_SLOW],
                                bn[HP_SL_B_HLE_SLOW],
                                bns[HP_SL_B_HLE_SLOW]),
                            frames),
            hp_sl_per_frame(hp_sl_est_total_ms(
                                b[HP_SL_B_COM_FAST],
                                bn[HP_SL_B_COM_FAST],
                                bns[HP_SL_B_COM_FAST]),
                            frames),
            hp_sl_per_frame(hp_sl_est_total_ms(b[HP_SL_B_SLOW],
                                               bn[HP_SL_B_SLOW],
                                               bns[HP_SL_B_SLOW]),
                            frames));
    g_sess_fast_mem_bytes += mem_bytes;

    enum { TOP = 12 };
    uint32_t top_slot[TOP] = { 0 };
    uint64_t top_n[TOP] = { 0 }, top_sn[TOP] = { 0 },
             top_sns[TOP] = { 0 };
    uint64_t ev_total[HP_SL_EV_N] = { 0, 0, 0 };
    for (uint32_t s = 0; s < HP_SL_HLE_SLOTS; s++) {
        uint64_t n = atomic_exchange_explicit(&g_hp_sl_hle_slot[s], 0,
                                              memory_order_relaxed);
        uint64_t sn = atomic_exchange_explicit(
            &g_hp_sl_hle_slot_sampled_n[s], 0, memory_order_relaxed);
        uint64_t sns = atomic_exchange_explicit(
            &g_hp_sl_hle_slot_sampled_ns[s], 0, memory_order_relaxed);
        if (!n)
            continue;
        g_sess_slot[s] += n;
        g_sess_slot_sn[s] += sn;
        g_sess_slot_sns[s] += sns;
        const char *name = w64_hostfn_name(HLE_SENTINEL(s));
        if (name) {
            if (!strcmp(name, "SetEvent") ||
                !strcmp(name, "WSASetEvent"))
                ev_total[HP_SL_EV_SET] += n;
            else if (!strcmp(name, "ResetEvent") ||
                     !strcmp(name, "WSAResetEvent"))
                ev_total[HP_SL_EV_RESET] += n;
            else if (!strcmp(name, "ReleaseSemaphore"))
                ev_total[HP_SL_EV_RELSEM] += n;
        }
        for (int k = 0; k < TOP; k++) {
            if (n > top_n[k]) {
                memmove(&top_slot[k + 1], &top_slot[k],
                        (size_t)(TOP - 1 - k) * sizeof top_slot[0]);
                memmove(&top_n[k + 1], &top_n[k],
                        (size_t)(TOP - 1 - k) * sizeof top_n[0]);
                memmove(&top_sn[k + 1], &top_sn[k],
                        (size_t)(TOP - 1 - k) * sizeof top_sn[0]);
                memmove(&top_sns[k + 1], &top_sns[k],
                        (size_t)(TOP - 1 - k) * sizeof top_sns[0]);
                top_slot[k] = s;
                top_n[k] = n;
                top_sn[k] = sn;
                top_sns[k] = sns;
                break;
            }
        }
    }
    for (int k = 0; k < TOP && top_n[k]; k++) {
        const char *name = w64_hostfn_name(HLE_SENTINEL(top_slot[k]));
        double est_ms = hp_sl_est_total_ms(top_n[k], top_sn[k],
                                           top_sns[k]);
        w64_log("[superlog] hletop%02d name=%s n=%llu "
                "pct_boundary=%.2f sampled_n=%llu "
                "sampled_avg_us=%.2f per_frame=%.1f "
                "est_thread_ms=%.1f est_ms_per_frame=%.3f",
                k + 1, name ? name : "?", (unsigned long long)top_n[k],
                btot ? 100.0 * (double)top_n[k] / (double)btot : 0.0,
                (unsigned long long)top_sn[k],
                sampled_avg_us(top_sns[k], top_sn[k]),
                hp_sl_per_frame((double)top_n[k], frames), est_ms,
                hp_sl_per_frame(est_ms, frames));
    }
    /* 10120 (secao 42): top slow-branch imports of this window.
     * hletop above counts fast+slow together; this only sees the
     * HP_SL_B_HLE_SLOW calls (663/frame in the 10119 heavy scene,
     * sampled avg ~599 us including any wait inside the call).
     * Arrays are exchanged (window-scoped, not added to session
     * totals) and scanned only when the window had slow calls. */
    {
        enum { SL_TOP = 8 };
        uint32_t sl_slot[SL_TOP] = { 0 };
        uint64_t sl_n[SL_TOP] = { 0 }, sl_sn[SL_TOP] = { 0 },
                 sl_sns[SL_TOP] = { 0 };
        int sl_any = 0;
        if (b[HP_SL_B_HLE_SLOW] > 0) {
            for (uint32_t s = 0; s < HP_SL_HLE_SLOTS; s++) {
                uint64_t n = atomic_exchange_explicit(
                    &g_hp_sl_hleslow_slot[s], 0, memory_order_relaxed);
                uint64_t sn = atomic_exchange_explicit(
                    &g_hp_sl_hleslow_slot_sampled_n[s], 0,
                    memory_order_relaxed);
                uint64_t sns = atomic_exchange_explicit(
                    &g_hp_sl_hleslow_slot_sampled_ns[s], 0,
                    memory_order_relaxed);
                if (!n)
                    continue;
                sl_any = 1;
                for (int k = 0; k < SL_TOP; k++) {
                    if (n > sl_n[k]) {
                        memmove(&sl_slot[k + 1], &sl_slot[k],
                                (size_t)(SL_TOP - 1 - k) *
                                    sizeof sl_slot[0]);
                        memmove(&sl_n[k + 1], &sl_n[k],
                                (size_t)(SL_TOP - 1 - k) *
                                    sizeof sl_n[0]);
                        memmove(&sl_sn[k + 1], &sl_sn[k],
                                (size_t)(SL_TOP - 1 - k) *
                                    sizeof sl_sn[0]);
                        memmove(&sl_sns[k + 1], &sl_sns[k],
                                (size_t)(SL_TOP - 1 - k) *
                                    sizeof sl_sns[0]);
                        sl_slot[k] = s;
                        sl_n[k] = n;
                        sl_sn[k] = sn;
                        sl_sns[k] = sns;
                        break;
                    }
                }
            }
        }
        if (!sl_any) {
            w64_log("[superlog] hleslow none");
        } else {
            for (int k = 0; k < SL_TOP && sl_n[k]; k++) {
                const char *name =
                    w64_hostfn_name(HLE_SENTINEL(sl_slot[k]));
                double est_ms = hp_sl_est_total_ms(sl_n[k], sl_sn[k],
                                                   sl_sns[k]);
                w64_log("[superlog] hleslow%02d name=%s n=%llu "
                        "per_frame=%.1f sampled_n=%llu "
                        "sampled_avg_us=%.2f est_ms_per_frame=%.3f",
                        k + 1, name ? name : "?",
                        (unsigned long long)sl_n[k],
                        hp_sl_per_frame((double)sl_n[k], frames),
                        (unsigned long long)sl_sn[k],
                        sampled_avg_us(sl_sns[k], sl_sn[k]),
                        hp_sl_per_frame(est_ms, frames));
            }
        }
    }
    /* Fast vs slow proof for the HLE-extra event/semaphore paths:
     * slow is derived (slot total - fast), never counted on the
     * slow path itself. HP_HLE_EXTRA=0 => fast=0, all slow. */
    w64_log("[superlog] eventfast set fast=%llu slow=%llu | reset "
            "fast=%llu slow=%llu | relsem fast=%llu slow=%llu "
            "(HP_HLE_EXTRA=0 forces slow)",
            (unsigned long long)ev_fast[HP_SL_EV_SET],
            (unsigned long long)(ev_total[HP_SL_EV_SET] >=
                                         ev_fast[HP_SL_EV_SET]
                                     ? ev_total[HP_SL_EV_SET] -
                                           ev_fast[HP_SL_EV_SET]
                                     : 0),
            (unsigned long long)ev_fast[HP_SL_EV_RESET],
            (unsigned long long)(ev_total[HP_SL_EV_RESET] >=
                                         ev_fast[HP_SL_EV_RESET]
                                     ? ev_total[HP_SL_EV_RESET] -
                                           ev_fast[HP_SL_EV_RESET]
                                     : 0),
            (unsigned long long)ev_fast[HP_SL_EV_RELSEM],
            (unsigned long long)(ev_total[HP_SL_EV_RELSEM] >=
                                         ev_fast[HP_SL_EV_RELSEM]
                                     ? ev_total[HP_SL_EV_RELSEM] -
                                           ev_fast[HP_SL_EV_RELSEM]
                                     : 0));

    uint64_t com[HP_SL_COM_N], comtot = 0;
    for (int i = 0; i < HP_SL_COM_N; i++) {
        com[i] = atomic_exchange_explicit(&g_hp_sl_com[i], 0,
                                          memory_order_relaxed);
        comtot += com[i];
    }
    g_sess_com += comtot;
    for (int i = 0; i < HP_SL_COM_N; i++)
        g_sess_com_bucket[i] += com[i];
    w64_log("[superlog] com total=%llu draw=%llu dispatch=%llu "
            "map=%llu unmap=%llu update=%llu copy=%llu flush=%llu "
            "reg4=%llu reg8=%llu generic=%llu present=%llu desc=%llu "
            "special=%llu draw_per_frame=%.1f com_per_frame=%.0f",
            (unsigned long long)comtot,
            (unsigned long long)com[HP_SL_COM_DRAW],
            (unsigned long long)com[HP_SL_COM_DISPATCH],
            (unsigned long long)com[HP_SL_COM_MAP],
            (unsigned long long)com[HP_SL_COM_UNMAP],
            (unsigned long long)com[HP_SL_COM_UPDATE],
            (unsigned long long)com[HP_SL_COM_COPY],
            (unsigned long long)com[HP_SL_COM_FLUSH],
            (unsigned long long)com[HP_SL_COM_REG4],
            (unsigned long long)com[HP_SL_COM_REG8],
            (unsigned long long)com[HP_SL_COM_GENERIC],
            (unsigned long long)com[HP_SL_COM_PRESENT],
            (unsigned long long)com[HP_SL_COM_DESC],
            (unsigned long long)com[HP_SL_COM_SPECIAL],
            frames ? (double)com[HP_SL_COM_DRAW] / (double)frames
                   : 0.0,
            frames ? (double)comtot / (double)frames : 0.0);
    w64_log("[superlog] com_per_frame draw=%.1f dispatch=%.1f "
            "map=%.1f unmap=%.1f update=%.1f copy=%.1f flush=%.1f "
            "reg4=%.1f reg8=%.1f generic=%.1f present=%.1f "
            "desc=%.1f special=%.1f",
            hp_sl_per_frame((double)com[HP_SL_COM_DRAW], frames),
            hp_sl_per_frame((double)com[HP_SL_COM_DISPATCH], frames),
            hp_sl_per_frame((double)com[HP_SL_COM_MAP], frames),
            hp_sl_per_frame((double)com[HP_SL_COM_UNMAP], frames),
            hp_sl_per_frame((double)com[HP_SL_COM_UPDATE], frames),
            hp_sl_per_frame((double)com[HP_SL_COM_COPY], frames),
            hp_sl_per_frame((double)com[HP_SL_COM_FLUSH], frames),
            hp_sl_per_frame((double)com[HP_SL_COM_REG4], frames),
            hp_sl_per_frame((double)com[HP_SL_COM_REG8], frames),
            hp_sl_per_frame((double)com[HP_SL_COM_GENERIC], frames),
            hp_sl_per_frame((double)com[HP_SL_COM_PRESENT], frames),
            hp_sl_per_frame((double)com[HP_SL_COM_DESC], frames),
            hp_sl_per_frame((double)com[HP_SL_COM_SPECIAL], frames));

    /* JIT: deltas of the cumulative counters lib.rs already keeps
     * (deep[6]/deep[7] = compiles/compile_us all paths). */
    uint64_t jc = 0, jcached = 0, l1h = 0, l1m = 0, l1s = 0;
    uint64_t deep[9] = { 0 };
    int jit_ok = w64_jit_stats && w64_jit_lookup_stats &&
                 w64_jit_deep_stats;
    if (jit_ok) {
        w64_jit_stats(&jc, &jcached);
        w64_jit_lookup_stats(&l1h, &l1m, &l1s);
        w64_jit_deep_stats(deep);
    }
    int64_t d_compiles = hp_sl_delta(g_prev_deep[6], deep[6],
                                     jit_ok && g_prev_valid);
    int64_t d_compile_us = hp_sl_delta(g_prev_deep[7], deep[7],
                                       jit_ok && g_prev_valid);
    if (d_compiles > 0)
        g_sess_jit_compiles += (uint64_t)d_compiles;
    uint64_t cache_bytes = 0;
    int cache_files = 0;
    jit_cache_size(&cache_bytes, &cache_files);
    /* Captured for the mapa block (g_prev_* update below). */
    int64_t blk_l1_hit = hp_sl_delta(g_prev_l1_hit, l1h,
                                     jit_ok && g_prev_valid);
    int64_t blk_l1_miss = hp_sl_delta(g_prev_l1_miss, l1m,
                                      jit_ok && g_prev_valid);
    int64_t blk_l1_slow = hp_sl_delta(g_prev_l1_slow, l1s,
                                      jit_ok && g_prev_valid);
    w64_log("[superlog] jit compiles=%lld compile_ms=%.1f "
            "compile_avg_us=%lld demand_compiled_total=%llu "
            "cache_loaded_total=%llu l1_hit=%lld l1_miss=%lld "
            "l1_slow=%lld link_hit=%lld link_miss=%lld "
            "tail_hops=%lld direct_calls=%lld cache_files=%d "
            "cache_mb=%.1f",
            (long long)d_compiles,
            d_compile_us >= 0 ? (double)d_compile_us / 1000.0 : -1.0,
            d_compiles > 0 && d_compile_us >= 0
                ? (long long)(d_compile_us / d_compiles)
                : -1LL,
            (unsigned long long)jc, (unsigned long long)jcached,
            (long long)hp_sl_delta(g_prev_l1_hit, l1h,
                                   jit_ok && g_prev_valid),
            (long long)hp_sl_delta(g_prev_l1_miss, l1m,
                                   jit_ok && g_prev_valid),
            (long long)hp_sl_delta(g_prev_l1_slow, l1s,
                                   jit_ok && g_prev_valid),
            (long long)hp_sl_delta(g_prev_deep[0], deep[0],
                                   jit_ok && g_prev_valid),
            (long long)hp_sl_delta(g_prev_deep[1], deep[1],
                                   jit_ok && g_prev_valid),
            (long long)hp_sl_delta(g_prev_deep[3], deep[3],
                                   jit_ok && g_prev_valid),
            (long long)hp_sl_delta(g_prev_deep[8], deep[8],
                                   jit_ok && g_prev_valid),
            cache_files, (double)cache_bytes / 1048576.0);
    if (jit_ok) {
        g_prev_jit_compiled = jc;
        g_prev_jit_cached = jcached;
        g_prev_l1_hit = l1h;
        g_prev_l1_miss = l1m;
        g_prev_l1_slow = l1s;
        memcpy(g_prev_deep, deep, sizeof deep);
    }

    /* Memory + faults + reported-vs-live VRAM. */
    sl_mem_t cur_mem = { -1, -1, -1, -1, -1, -1, -1 };
    char status_buf[4096];
    int64_t rss_kb = -1, swap_kb = -1;
    long threads = -1;
    if (read_file("/proc/self/status", status_buf, sizeof status_buf)) {
        hp_sl_parse_kb_field(status_buf, "VmRSS", &rss_kb);
        hp_sl_parse_kb_field(status_buf, "VmSwap", &swap_kb);
        int64_t th = -1;
        if (hp_sl_parse_kb_field(status_buf, "Threads", &th))
            threads = (long)th;
    }
    struct rusage ru;
    long minflt = -1, majflt = -1;
    if (getrusage(RUSAGE_SELF, &ru) == 0) {
        minflt = ru.ru_minflt;
        majflt = ru.ru_majflt;
    }
    int64_t res_live = -1, res_peak = -1;
    hp_superlog_reslog_totals(&res_live, &res_peak);
    w64_log("[superlog] mem rss_mb=%lld swap_mb=%lld "
            "mem_avail_mb=%lld mem_total_mb=%lld swap_free_mb=%lld "
            "minflt=%lld majflt=%lld threads=%ld "
            "vram_reported_mb=%s d3d_res_live_mb=%lld "
            "d3d_res_peak_mb=%lld (live=tracked D3D resources, "
            "approx)",
            (long long)(rss_kb >> 10), (long long)(swap_kb >> 10),
            (long long)(meminfo_kb("MemAvailable") >> 10),
            (long long)(meminfo_kb("MemTotal") >> 10),
            (long long)(meminfo_kb("SwapFree") >> 10),
            (long long)hp_sl_delta((uint64_t)g_prev_minflt,
                                   (uint64_t)minflt,
                                   g_prev_valid && minflt >= 0),
            (long long)hp_sl_delta((uint64_t)g_prev_majflt,
                                   (uint64_t)majflt,
                                   g_prev_valid && majflt >= 0),
            threads, env_or("W64_VRAM_MB", "auto"),
            (long long)(res_live >= 0 ? res_live >> 20 : -1),
            (long long)(res_peak >= 0 ? res_peak >> 20 : -1));
    if (minflt >= 0) {
        g_prev_minflt = minflt;
        g_prev_majflt = majflt;
    }
    /* Mapa memory categories + growth (10112): gauges that
     * already existed (RSS/swap/avail/D3D live above, JIT cache
     * in the jit line) plus arena/VirtualAlloc live from
     * k32_sync. Categories overlap RSS and each other -- growth
     * per category is the signal, never their sum. Window delta
     * and growth since the first window; -999999 = invalid. */
    {
        hp_memmap_t mm = { 0, 0 };
        int mm_ok = hp_memmap_totals != NULL;
        if (mm_ok)
            hp_memmap_totals(&mm);
        cur_mem.rss_mb = rss_kb >= 0 ? rss_kb >> 10 : -1;
        cur_mem.swap_mb = swap_kb >= 0 ? swap_kb >> 10 : -1;
        int64_t avail_kb = meminfo_kb("MemAvailable");
        cur_mem.avail_mb = avail_kb >= 0 ? avail_kb >> 10 : -1;
        cur_mem.d3d_live_mb = res_live >= 0 ? res_live >> 20 : -1;
        cur_mem.arena_mb = mm_ok ? (int64_t)(mm.arena_bytes >> 20) : -1;
        cur_mem.vmem_mb = mm_ok ? (int64_t)(mm.vmem_bytes >> 20) : -1;
        cur_mem.jit_cache_mb = (int64_t)(cache_bytes >> 20);
        if (g_first_mem.rss_mb < 0)
            g_first_mem = cur_mem;
        if (cur_mem.rss_mb > g_peak_rss_mb)
            g_peak_rss_mb = cur_mem.rss_mb;
        if (cur_mem.d3d_live_mb > g_peak_d3d_mb)
            g_peak_d3d_mb = cur_mem.d3d_live_mb;
        w64_log("[superlog] memcat arena_mb=%lld vmem_mb=%lld "
                "d3d_live_mb=%lld jit_cache_mb=%lld | "
                "crescimento_janela d_rss_mb=%lld d_swap_mb=%lld "
                "d_avail_mb=%lld d_d3d_mb=%lld d_arena_mb=%lld "
                "d_vmem_mb=%lld d_jit_cache_mb=%lld | "
                "crescimento_sessao d_rss_mb=%lld d_swap_mb=%lld "
                "d_avail_mb=%lld d_d3d_mb=%lld d_arena_mb=%lld "
                "d_vmem_mb=%lld d_jit_cache_mb=%lld "
                "(categorias se sobrepoem, nao somar; "
                "sessao=desde a 1a janela)",
                (long long)cur_mem.arena_mb,
                (long long)cur_mem.vmem_mb,
                (long long)cur_mem.d3d_live_mb,
                (long long)cur_mem.jit_cache_mb,
                (long long)hp_sl_growth_mb(g_prev_mem.rss_mb,
                                           cur_mem.rss_mb),
                (long long)hp_sl_growth_mb(g_prev_mem.swap_mb,
                                           cur_mem.swap_mb),
                (long long)hp_sl_growth_mb(g_prev_mem.avail_mb,
                                           cur_mem.avail_mb),
                (long long)hp_sl_growth_mb(g_prev_mem.d3d_live_mb,
                                           cur_mem.d3d_live_mb),
                (long long)hp_sl_growth_mb(g_prev_mem.arena_mb,
                                           cur_mem.arena_mb),
                (long long)hp_sl_growth_mb(g_prev_mem.vmem_mb,
                                           cur_mem.vmem_mb),
                (long long)hp_sl_growth_mb(g_prev_mem.jit_cache_mb,
                                           cur_mem.jit_cache_mb),
                (long long)hp_sl_growth_mb(g_first_mem.rss_mb,
                                           cur_mem.rss_mb),
                (long long)hp_sl_growth_mb(g_first_mem.swap_mb,
                                           cur_mem.swap_mb),
                (long long)hp_sl_growth_mb(g_first_mem.avail_mb,
                                           cur_mem.avail_mb),
                (long long)hp_sl_growth_mb(g_first_mem.d3d_live_mb,
                                           cur_mem.d3d_live_mb),
                (long long)hp_sl_growth_mb(g_first_mem.arena_mb,
                                           cur_mem.arena_mb),
                (long long)hp_sl_growth_mb(g_first_mem.vmem_mb,
                                           cur_mem.vmem_mb),
                (long long)hp_sl_growth_mb(g_first_mem.jit_cache_mb,
                                           cur_mem.jit_cache_mb));
        g_prev_mem = cur_mem;
    }

    /* Thermal/freq per window ([sys] keeps its 30 s snapshot;
     * [spike-prof] th= is the same Android status). */
    long c0 = read_sysfs_long(
        "/sys/devices/system/cpu/cpu0/cpufreq/scaling_cur_freq");
    long c2 = read_sysfs_long(
        "/sys/devices/system/cpu/cpu2/cpufreq/scaling_cur_freq");
    long c7 = read_sysfs_long(
        "/sys/devices/system/cpu/cpu7/cpufreq/scaling_cur_freq");
    long tz = read_sysfs_long("/sys/class/thermal/thermal_zone0/temp");
    w64_log("[superlog] thermal status=%d temp_c=%.1f "
            "cpu_mhz=%ld/%ld/%ld",
            hp_w9_thermal_status(),
            tz > 0 ? (tz > 1000 ? tz / 1000.0 : (double)tz) : -1.0,
            c0 > 0 ? c0 / 1000 : -1, c2 > 0 ? c2 / 1000 : -1,
            c7 > 0 ? c7 / 1000 : -1);

    dump_threads();

    w64_log("[superlog] session windows=%llu frames=%llu "
            "avg_fps=%.1f worst_full_win_fps=%.1f "
            "boundary_total=%llu com_total=%llu "
            "jit_compiles_total=%llu (cumulative so far)",
            (unsigned long long)g_win_index,
            (unsigned long long)g_sess_frames,
            g_sess_dt_ns ? (double)g_sess_frames * 1e9 /
                               (double)g_sess_dt_ns
                         : 0.0,
            g_worst_full_fps,
            (unsigned long long)g_sess_boundary,
            (unsigned long long)g_sess_com,
            (unsigned long long)g_sess_jit_compiles);

    /* Mapa do peso: wait-by-type window line + copyable block. */
    {
        sl_map_block_t blk;
        memset(&blk, 0, sizeof blk);
        blk.win = g_win_index;
        blk.frames = frames;
        blk.dt_ms = (double)dt_ns / 1e6;
        blk.fps = fps;
        for (int i = 0; i < HP_SL_B_N; i++) {
            blk.bcat[i] = b[i];
            blk.bcat_sn[i] = bn[i];
            blk.bcat_sns[i] = bns[i];
        }
        for (int i = 0; i < HP_SL_COM_N; i++)
            blk.com_bucket[i] = com[i];
        blk.mem = cur_mem;
        blk.jit_compiles = d_compiles;
        blk.jit_compile_ms =
            d_compile_us >= 0 ? (double)d_compile_us / 1000.0 : -1.0;
        blk.l1_hit = blk_l1_hit;
        blk.l1_miss = blk_l1_miss;
        blk.l1_slow = blk_l1_slow;
        if (hp_waitmap_snapshot) {
            blk.wait_ok = 1;
            hp_waitmap_snapshot(&blk.wait_now);
            hp_waitmap_t *d = &blk.wait_delta;
            const hp_waitmap_t *w = &blk.wait_now;
            const hp_waitmap_t *q = &g_prev_wait;
            blk.wait_delta_valid = g_prev_wait_valid;
            for (int i = 0; i < HP_WM_N; i++) {
                d->calls[i] = g_prev_wait_valid
                                  ? clamp_delta(q->calls[i],
                                                w->calls[i])
                                  : w->calls[i];
                d->sampled_n[i] = g_prev_wait_valid
                                      ? clamp_delta(q->sampled_n[i],
                                                    w->sampled_n[i])
                                      : w->sampled_n[i];
                d->sampled_ns[i] = g_prev_wait_valid
                                       ? clamp_delta(q->sampled_ns[i],
                                                     w->sampled_ns[i])
                                       : w->sampled_ns[i];
            }
            d->sleep_req_ms = g_prev_wait_valid
                                  ? clamp_delta(q->sleep_req_ms,
                                                w->sleep_req_ms)
                                  : w->sleep_req_ms;
            d->lock_valid = w->lock_valid;
            d->lock_entries = g_prev_wait_valid
                                  ? clamp_delta(q->lock_entries,
                                                w->lock_entries)
                                  : w->lock_entries;
            d->lock_contended = g_prev_wait_valid
                                    ? clamp_delta(q->lock_contended,
                                                  w->lock_contended)
                                    : w->lock_contended;
            d->lock_wait_ns = g_prev_wait_valid
                                  ? clamp_delta(q->lock_wait_ns,
                                                w->lock_wait_ns)
                                  : w->lock_wait_ns;
            d->lock_futex_ns = g_prev_wait_valid
                                   ? clamp_delta(q->lock_futex_ns,
                                                 w->lock_futex_ns)
                                   : w->lock_futex_ns;
            d->yield_paused = g_prev_wait_valid
                                  ? clamp_delta(q->yield_paused,
                                                w->yield_paused)
                                  : w->yield_paused;
            d->yield_yielded = g_prev_wait_valid
                                   ? clamp_delta(q->yield_yielded,
                                                 w->yield_yielded)
                                   : w->yield_yielded;
            d->yield_napped = g_prev_wait_valid
                                  ? clamp_delta(q->yield_napped,
                                                w->yield_napped)
                                  : w->yield_napped;
            d->yield_futex_slept = g_prev_wait_valid
                                       ? clamp_delta(q->yield_futex_slept,
                                                     w->yield_futex_slept)
                                       : w->yield_futex_slept;
            d->yield_futex_yielded = g_prev_wait_valid
                                         ? clamp_delta(
                                               q->yield_futex_yielded,
                                               w->yield_futex_yielded)
                                         : w->yield_futex_yielded;
            g_prev_wait = blk.wait_now;
            g_prev_wait_valid = 1;
            w64_log("[superlog] waitmap lock_valid=%d "
                    "lock_entries=%llu lock_contended=%llu "
                    "lock_wait_ms=%.1f lock_wait_ms_per_frame=%.3f "
                    "lock_futex_ms=%.1f | obj calls=%llu "
                    "per_frame=%.2f est_wait_ms=%.1f "
                    "est_wait_ms_per_frame=%.3f | condvar "
                    "calls=%llu est_wait_ms=%.1f | woa calls=%llu "
                    "est_wait_ms=%.1f | sleep calls=%llu "
                    "req_ms=%llu est_actual_ms=%.1f | yield "
                    "paused=%llu yielded=%llu napped=%llu "
                    "futex_slept=%llu futex_yielded=%llu "
                    "(janela; est=1/64 amostrado; lock=cs-stats; "
                    "obj inclui fatias MsgWait)",
                    w->lock_valid,
                    (unsigned long long)d->lock_entries,
                    (unsigned long long)d->lock_contended,
                    (double)d->lock_wait_ns / 1e6,
                    hp_sl_per_frame((double)d->lock_wait_ns / 1e6,
                                    frames),
                    (double)d->lock_futex_ns / 1e6,
                    (unsigned long long)d->calls[HP_WM_OBJ],
                    hp_sl_per_frame((double)d->calls[HP_WM_OBJ],
                                    frames),
                    hp_sl_est_total_ms(d->calls[HP_WM_OBJ],
                                       d->sampled_n[HP_WM_OBJ],
                                       d->sampled_ns[HP_WM_OBJ]),
                    hp_sl_per_frame(
                        hp_sl_est_total_ms(d->calls[HP_WM_OBJ],
                                           d->sampled_n[HP_WM_OBJ],
                                           d->sampled_ns[HP_WM_OBJ]),
                        frames),
                    (unsigned long long)d->calls[HP_WM_CONDVAR],
                    hp_sl_est_total_ms(d->calls[HP_WM_CONDVAR],
                                       d->sampled_n[HP_WM_CONDVAR],
                                       d->sampled_ns[HP_WM_CONDVAR]),
                    (unsigned long long)d->calls[HP_WM_WOA],
                    hp_sl_est_total_ms(d->calls[HP_WM_WOA],
                                       d->sampled_n[HP_WM_WOA],
                                       d->sampled_ns[HP_WM_WOA]),
                    (unsigned long long)d->calls[HP_WM_SLEEP],
                    (unsigned long long)d->sleep_req_ms,
                    hp_sl_est_total_ms(d->calls[HP_WM_SLEEP],
                                       d->sampled_n[HP_WM_SLEEP],
                                       d->sampled_ns[HP_WM_SLEEP]),
                    (unsigned long long)d->yield_paused,
                    (unsigned long long)d->yield_yielded,
                    (unsigned long long)d->yield_napped,
                    (unsigned long long)d->yield_futex_slept,
                    (unsigned long long)d->yield_futex_yielded);
        }
        g_last_block = blk;
        g_last_block_valid = 1;
        dump_map_block(&blk, 0);
    }
}

static void dump_final(void)
{
    if (pthread_mutex_trylock(&g_dump_mu) != 0)
        return; /* a window dump is in flight; its session line is
                   already the cumulative record */
    uint64_t btot = 0, comtot = 0;
    for (int i = 0; i < HP_SL_B_N; i++)
        btot += atomic_load_explicit(&g_hp_sl_boundary[i],
                                     memory_order_relaxed);
    for (int i = 0; i < HP_SL_COM_N; i++)
        comtot += atomic_load_explicit(&g_hp_sl_com[i],
                                       memory_order_relaxed);
    w64_log("[superlog] session-final windows=%llu frames=%llu "
            "avg_fps=%.1f worst_full_win_fps=%.1f "
            "boundary_total=%llu com_total=%llu "
            "jit_compiles_total=%llu",
            (unsigned long long)g_win_index,
            (unsigned long long)g_sess_frames,
            g_sess_dt_ns ? (double)g_sess_frames * 1e9 /
                               (double)g_sess_dt_ns
                         : 0.0,
            g_worst_full_fps,
            (unsigned long long)(g_sess_boundary + btot),
            (unsigned long long)(g_sess_com + comtot),
            (unsigned long long)g_sess_jit_compiles);
    /* Mapa final block: last complete window + session totals
     * (pending partial-window counters stay in the session-final
     * line above; the block never mixes a partial window in). */
    if (g_last_block_valid)
        dump_map_block(&g_last_block, 1);
    pthread_mutex_unlock(&g_dump_mu);
}

static void *superlog_thread(void *arg)
{
    (void)arg;
    w64_thread_affinity_pref(0, "superlog");
    dump_header();
    snapshot_prev();
    /* Baseline wait snapshot so the first window's wait delta is
     * the window itself, not cumulative-since-process-start
     * (lock/yield counters run from boot; same baseline pattern
     * as the JIT/thread deltas above). Session totals in the
     * block stay cumulative from process start. */
    if (hp_waitmap_snapshot) {
        hp_waitmap_snapshot(&g_prev_wait);
        g_prev_wait_valid = 1;
    }
    /* Baseline thread scan so the first window has real deltas. */
    {
        static sl_thr_t cur[SL_THR_CAP];
        static int roles[SL_THR_CAP];
        g_nprev_thr = scan_threads(cur, roles);
        memcpy(g_prev_thr, cur, (size_t)g_nprev_thr * sizeof *cur);
    }
    unsigned long prev_presents = hp_present_count();
    uint64_t prev_ns = hp_sl_now_ns();
    for (;;) {
        usleep(10000); /* 10 ms poll: window edge error << 1% */
        unsigned long now_presents = hp_present_count();
        uint64_t now_ns = hp_sl_now_ns();
        if (now_presents - prev_presents >= SL_WINDOW_FRAMES ||
            now_ns - prev_ns >= SL_WINDOW_MAX_NS) {
            pthread_mutex_lock(&g_dump_mu);
            dump_window(prev_presents, now_presents, now_ns - prev_ns);
            pthread_mutex_unlock(&g_dump_mu);
            prev_presents = now_presents;
            prev_ns = now_ns;
        }
    }
    return NULL;
}

void hp_superlog_start(void)
{
    static int started = 0;
    if (started || !hp_sl_env_on())
        return;
    started = 1;
    g_hp_superlog_enabled = 1;
    atexit(dump_final);
    pthread_t th;
    if (pthread_create(&th, NULL, superlog_thread, NULL) != 0) {
        g_hp_superlog_enabled = 0;
        w64_log("[superlog] pthread_create failed; super log off");
        return;
    }
    pthread_detach(th);
    w64_log("[superlog] on window=%luf (HP_SUPERLOG=0 off)",
            SL_WINDOW_FRAMES);
}
