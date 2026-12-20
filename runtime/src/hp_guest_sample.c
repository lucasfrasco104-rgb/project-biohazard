/*
 * hp_guest_sample.c - see hp_guest_sample.h for design/safety.
 *
 * Opt-in only (HP_GUEST_SAMPLE=1 exactly; launcher perf_log toggle
 * sets it, debug.re7recomp.env HP_GUEST_SAMPLE=0 wins). Period
 * override HP_GUEST_SAMPLE_MS=1..16 (default 1 ms) for overhead A/B.
 */
#define _GNU_SOURCE
#include "w64.h"
#include "hp_guest_sample.h"

#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#define GS_SLOTS 16384u
#define GS_MASK (GS_SLOTS - 1u)
#define GS_SNAPSHOT_CAP 524288u /* = arena CACHE_SLOTS */
#define GS_RANGES_CAP 512u
#define GS_MAX_OFF 0x100000ull  /* parity with lookup_host_pc cap */
#define GS_WINDOW_FRAMES 150u   /* [spike-prof] cadence */
#define GS_WINDOW_MAX_NS 30000000000ull

extern unsigned long hp_present_count(void);
extern size_t w64_jit_snapshot_code_map(uint64_t *pairs, size_t cap_pairs)
    __attribute__((weak));

typedef struct {
    hp_gs_slot_t slots[GS_SLOTS];
    _Atomic uint64_t bucket[HP_GS_NKIND];
    _Atomic uint64_t bucket_main[HP_GS_NKIND];
    _Atomic uint64_t dropped;
    _Atomic uint64_t nopdata;
} gs_table_t;

static gs_table_t g_tables[2];
static _Atomic int g_active_table;

/* Published immutable views for the handler (double-buffered; the
 * sampler rewrites only the inactive buffer, seconds after it was
 * unpublished, so a handler can never read a half-written array). */
static hp_gs_entry_t *g_snap[2];
static uint32_t g_snap_n[2];
static _Atomic int g_snap_idx;
static hp_gs_range_t g_ranges[2][GS_RANGES_CAP];
static uint32_t g_ranges_n[2];
static _Atomic int g_ranges_idx;

/* Exe .pdata, published once at sampler start (identity-mapped
 * guest memory; base/tab never move after w64_load). */
static _Atomic uint64_t g_pdata_base;
static _Atomic uint64_t g_pdata_tab;
static _Atomic uint32_t g_pdata_n;

static int g_period_ms = 1;

/* Armed only after the SIGUSR1 handler is installed. Guest
 * threads unblock SIGUSR1 in w64_thread_attach only while armed,
 * so the default-off path never touches any signal mask. */
static _Atomic int g_armed;
static _Atomic uint64_t g_unblocked;     /* guest threads unblocked */
static _Atomic uint64_t g_was_blocked;   /* ...of which were blocked */
static _Atomic uint64_t g_handler_hits;  /* every handler entry */
static _Atomic int g_selftest;           /* handler counts, no bucket */

void hp_guest_sample_unblock_self(void)
{
    if (!atomic_load_explicit(&g_armed, memory_order_acquire))
        return;
    int was = hp_gs_unblock_sigusr1();
    if (was < 0)
        return;
    atomic_fetch_add_explicit(&g_unblocked, 1, memory_order_relaxed);
    if (was == 1)
        atomic_fetch_add_explicit(&g_was_blocked, 1,
                                  memory_order_relaxed);
}

static long gs_gettid(void)
{
    return (long)syscall(SYS_gettid);
}

static void gs_handler(int sig, siginfo_t *si, void *uc)
{
    (void)sig;
    (void)si;
    int saved_errno = errno;
    atomic_fetch_add_explicit(&g_handler_hits, 1, memory_order_relaxed);
    if (atomic_load_explicit(&g_selftest, memory_order_relaxed)) {
        errno = saved_errno;
        return; /* self-signal proof: count the hit, no sample */
    }
    uint64_t pc = 0;
#if defined(__aarch64__)
    pc = (uint64_t)((ucontext_t *)uc)->uc_mcontext.pc;
#elif defined(__x86_64__)
    pc = (uint64_t)((ucontext_t *)uc)->uc_mcontext.gregs[REG_RIP];
#endif
    if (!pc) {
        errno = saved_errno;
        return;
    }
    gs_table_t *t = &g_tables[atomic_load_explicit(&g_active_table,
                                                   memory_order_relaxed) & 1];
    int is_main = gs_gettid() == w64_guest_sample_main_tid();

    int sidx = atomic_load_explicit(&g_snap_idx, memory_order_acquire) & 1;
    uint32_t sn = g_snap_n[sidx];
    uint64_t guest = hp_gs_snapshot_lookup(g_snap[sidx], sn, pc, GS_MAX_OFF);
    int kind;
    if (guest) {
        kind = HP_GS_GUEST;
        uint64_t key = guest;
        uint64_t base = atomic_load_explicit(&g_pdata_base,
                                             memory_order_relaxed);
        uint64_t tab = atomic_load_explicit(&g_pdata_tab,
                                            memory_order_relaxed);
        uint32_t pn = atomic_load_explicit(&g_pdata_n,
                                           memory_order_relaxed);
        uint32_t begin = 0, end = 0;
        if (base && tab && guest >= base && guest - base <= 0xFFFFFFFFull &&
            hp_gs_pdata_lookup((const uint32_t *)(uintptr_t)tab, pn,
                               (uint32_t)(guest - base), &begin, &end)) {
            key = base + begin; /* aggregate by owning function */
        } else {
            atomic_fetch_add_explicit(&t->nopdata, 1, memory_order_relaxed);
        }
        if (!hp_gs_count(t->slots, GS_MASK, key, is_main))
            atomic_fetch_add_explicit(&t->dropped, 1, memory_order_relaxed);
    } else if (!sn) {
        kind = HP_GS_NO_INDEX;
    } else {
        int ridx = atomic_load_explicit(&g_ranges_idx,
                                        memory_order_acquire) & 1;
        kind = hp_gs_range_lookup(g_ranges[ridx], g_ranges_n[ridx], pc);
    }
    atomic_fetch_add_explicit(&t->bucket[kind], 1, memory_order_relaxed);
    if (is_main)
        atomic_fetch_add_explicit(&t->bucket_main[kind], 1,
                                  memory_order_relaxed);
    errno = saved_errno;
}

static int gs_entry_cmp(const void *a, const void *b)
{
    uint64_t ha = ((const hp_gs_entry_t *)a)->host;
    uint64_t hb = ((const hp_gs_entry_t *)b)->host;
    return ha < hb ? -1 : ha > hb;
}

/* Rebuild the inactive snapshot from the JIT code table and publish
 * it. Returns entries published (0 when the JIT export is absent). */
static uint32_t gs_refresh_snapshot(void)
{
    if (!w64_jit_snapshot_code_map)
        return 0;
    int cur = atomic_load_explicit(&g_snap_idx, memory_order_relaxed) & 1;
    int nxt = cur ^ 1;
    if (!g_snap[nxt]) {
        g_snap[nxt] = malloc((size_t)GS_SNAPSHOT_CAP * sizeof(hp_gs_entry_t));
        if (!g_snap[nxt])
            return g_snap_n[cur];
    }
    size_t total = w64_jit_snapshot_code_map(
        (uint64_t *)g_snap[nxt], GS_SNAPSHOT_CAP);
    uint32_t n = total > GS_SNAPSHOT_CAP ? GS_SNAPSHOT_CAP : (uint32_t)total;
    qsort(g_snap[nxt], n, sizeof(hp_gs_entry_t), gs_entry_cmp);
    g_snap_n[nxt] = n;
    atomic_store_explicit(&g_snap_idx, nxt, memory_order_release);
    return n;
}

static uint32_t gs_classify_path(const char *path)
{
    if (strstr(path, "libhp_dxvk"))
        return HP_GS_DXVK;
    if (strstr(path, "libvulkan") || strstr(path, "panvk") ||
        strstr(path, "turnip") || strstr(path, "mesa") ||
        strstr(path, "vulkan."))
        return HP_GS_DRIVER;
    if (strstr(path, "libc.so") || strstr(path, "libc++") ||
        strstr(path, "libm.so") || strstr(path, "linker"))
        return HP_GS_LIBC;
    if (strstr(path, "libmain.so"))
        return HP_GS_MAIN;
    return HP_GS_OTHER;
}

/* Refresh executable-mapping ranges from /proc/self/maps (already
 * sorted by address). Sampler thread only; never in the handler. */
static void gs_refresh_ranges(void)
{
    FILE *f = fopen("/proc/self/maps", "r");
    if (!f)
        return;
    int cur = atomic_load_explicit(&g_ranges_idx, memory_order_relaxed) & 1;
    int nxt = cur ^ 1;
    uint32_t n = 0;
    char line[512];
    while (fgets(line, sizeof line, f) && n < GS_RANGES_CAP) {
        uint64_t lo = 0, hi = 0;
        char perms[8] = { 0 };
        char path[256] = { 0 };
        /* addr perms offset dev inode pathname */
        if (sscanf(line, "%llx-%llx %7s %*s %*s %*s %255[^\n]",
                   (unsigned long long *)&lo, (unsigned long long *)&hi,
                   perms, path) < 3)
            continue;
        if (!strchr(perms, 'x') || hi <= lo)
            continue;
        /* Trim leading spaces sscanf left in path. */
        char *p = path;
        while (*p == ' ')
            p++;
        uint32_t kind = gs_classify_path(p);
        if (n && g_ranges[nxt][n - 1].kind == kind &&
            g_ranges[nxt][n - 1].hi == lo) {
            g_ranges[nxt][n - 1].hi = hi; /* merge adjacent same-kind */
            continue;
        }
        g_ranges[nxt][n].lo = lo;
        g_ranges[nxt][n].hi = hi;
        g_ranges[nxt][n].kind = kind;
        g_ranges[nxt][n].pad = 0;
        n++;
    }
    fclose(f);
    g_ranges_n[nxt] = n;
    atomic_store_explicit(&g_ranges_idx, nxt, memory_order_release);
}

static void gs_publish_pdata(void)
{
    /* g_mods[0] is the exe (modules.c); pdata_rva/size parsed from
     * the PE data directory at load. Publish tab last. */
    if (g_nmods > 0 && g_mods[0].base && g_mods[0].pdata_rva &&
        g_mods[0].pdata_size >= 12) {
        atomic_store_explicit(&g_pdata_base, g_mods[0].base,
                              memory_order_relaxed);
        atomic_store_explicit(&g_pdata_n, g_mods[0].pdata_size / 12,
                              memory_order_relaxed);
        atomic_store_explicit(&g_pdata_tab,
                              g_mods[0].base + g_mods[0].pdata_rva,
                              memory_order_release);
    }
}

static uint64_t gs_dump(gs_table_t *t, unsigned long frames, uint64_t dt_ns,
                    uint64_t sent, uint64_t skipped_idle, uint32_t snap_n,
                    uint64_t snap_ms)
{
    uint64_t bucket[HP_GS_NKIND], bucket_main[HP_GS_NKIND];
    uint64_t total = 0, total_main = 0;
    for (int k = 0; k < HP_GS_NKIND; k++) {
        bucket[k] = atomic_load_explicit(&t->bucket[k],
                                         memory_order_relaxed);
        bucket_main[k] = atomic_load_explicit(&t->bucket_main[k],
                                              memory_order_relaxed);
        total += bucket[k];
        total_main += bucket_main[k];
    }
    uint64_t dropped = atomic_load_explicit(&t->dropped,
                                            memory_order_relaxed);
    uint64_t nopdata = atomic_load_explicit(&t->nopdata,
                                            memory_order_relaxed);
    double inv = total ? 100.0 / (double)total : 0.0;
    double inv_main = total_main ? 100.0 / (double)total_main : 0.0;
    w64_log("[guest-sample] %luf dt=%.0fms samples=%llu sent=%llu "
            "skipped_idle=%llu | guest=%.1f host_dxvk=%.1f "
            "host_driver=%.1f host_libc=%.1f host_main=%.1f "
            "host_other=%.1f no_index=%.1f | main_samples=%llu "
            "main_guest=%.1f main_host_dxvk=%.1f main_host_libc=%.1f | "
            "snap=%u snap_ms=%llu dropped=%llu nopdata=%llu "
            "sig_unblocked=%llu sig_was_blocked=%llu handler_hits=%llu",
            frames, (double)dt_ns / 1e6,
            (unsigned long long)total, (unsigned long long)sent,
            (unsigned long long)skipped_idle,
            bucket[HP_GS_GUEST] * inv, bucket[HP_GS_DXVK] * inv,
            bucket[HP_GS_DRIVER] * inv, bucket[HP_GS_LIBC] * inv,
            bucket[HP_GS_MAIN] * inv, bucket[HP_GS_OTHER] * inv,
            bucket[HP_GS_NO_INDEX] * inv,
            (unsigned long long)total_main,
            bucket_main[HP_GS_GUEST] * inv_main,
            bucket_main[HP_GS_DXVK] * inv_main,
            bucket_main[HP_GS_LIBC] * inv_main,
            snap_n, (unsigned long long)snap_ms,
            (unsigned long long)dropped, (unsigned long long)nopdata,
            (unsigned long long)atomic_load_explicit(&g_unblocked,
                                                     memory_order_relaxed),
            (unsigned long long)atomic_load_explicit(&g_was_blocked,
                                                     memory_order_relaxed),
            (unsigned long long)atomic_load_explicit(&g_handler_hits,
                                                     memory_order_relaxed));

    /* Top-30 by count (insertion, same shape as [prof] dump). */
    uint64_t top_key[30] = { 0 }, top_n[30] = { 0 }, top_main[30] = { 0 };
    for (uint32_t h = 0; h < GS_SLOTS; h++) {
        uint64_t key = atomic_load_explicit(&t->slots[h].key,
                                            memory_order_relaxed);
        if (!key)
            continue;
        uint64_t n = atomic_load_explicit(&t->slots[h].n,
                                          memory_order_relaxed);
        uint64_t nm = atomic_load_explicit(&t->slots[h].n_main,
                                           memory_order_relaxed);
        for (int k = 0; k < 30; k++) {
            if (n > top_n[k]) {
                memmove(&top_key[k + 1], &top_key[k],
                        (size_t)(29 - k) * sizeof(uint64_t));
                memmove(&top_n[k + 1], &top_n[k],
                        (size_t)(29 - k) * sizeof(uint64_t));
                memmove(&top_main[k + 1], &top_main[k],
                        (size_t)(29 - k) * sizeof(uint64_t));
                top_key[k] = key;
                top_n[k] = n;
                top_main[k] = nm;
                break;
            }
        }
    }
    uint64_t base = atomic_load_explicit(&g_pdata_base,
                                         memory_order_relaxed);
    uint64_t tab = atomic_load_explicit(&g_pdata_tab, memory_order_relaxed);
    uint32_t pn = atomic_load_explicit(&g_pdata_n, memory_order_relaxed);
    double inv_guest = bucket[HP_GS_GUEST]
                           ? 100.0 / (double)bucket[HP_GS_GUEST]
                           : 0.0;
    for (int k = 0; k < 30 && top_key[k]; k++) {
        uint32_t size = 0;
        if (base && tab && top_key[k] >= base &&
            top_key[k] - base <= 0xFFFFFFFFull) {
            uint32_t begin = 0, end = 0;
            if (hp_gs_pdata_lookup((const uint32_t *)(uintptr_t)tab, pn,
                                   (uint32_t)(top_key[k] - base),
                                   &begin, &end) &&
                base + begin == top_key[k])
                size = end - begin;
        }
        w64_log("[guest-sample] top%02d %#llx size=%u n=%llu "
                "pct=%.2f pct_guest=%.2f main_n=%llu",
                k + 1, (unsigned long long)top_key[k], size,
                (unsigned long long)top_n[k], top_n[k] * inv,
                top_n[k] * inv_guest, (unsigned long long)top_main[k]);
    }
    return total;
}

static void gs_clear_table(gs_table_t *t)
{
    for (uint32_t h = 0; h < GS_SLOTS; h++) {
        atomic_store_explicit(&t->slots[h].key, 0, memory_order_relaxed);
        atomic_store_explicit(&t->slots[h].n, 0, memory_order_relaxed);
        atomic_store_explicit(&t->slots[h].n_main, 0, memory_order_relaxed);
    }
    for (int k = 0; k < HP_GS_NKIND; k++) {
        atomic_store_explicit(&t->bucket[k], 0, memory_order_relaxed);
        atomic_store_explicit(&t->bucket_main[k], 0, memory_order_relaxed);
    }
    atomic_store_explicit(&t->dropped, 0, memory_order_relaxed);
    atomic_store_explicit(&t->nopdata, 0, memory_order_relaxed);
}

static void *gs_thread(void *arg)
{
    (void)arg;
    w64_thread_affinity_pref(0, "guest-sample");
    /* Self-signal proof before signalling any guest thread: if
     * the handler does not run even here (own mask unblocked
     * first), sampling cannot work -- stop instead of paying
     * pthread_kill + snapshot rebuilds like the 1.0.25 session
     * (sent=1.4M, samples=0, snap_ms median 99 ms/window).
     * Delivery of raise() to an unblocked thread is synchronous,
     * and no guest signal can interleave: the sampler is the
     * only sender and it has not started yet. */
    int self_was_blocked = hp_gs_unblock_sigusr1();
    uint64_t hits0 = atomic_load_explicit(&g_handler_hits,
                                          memory_order_relaxed);
    atomic_store_explicit(&g_selftest, 1, memory_order_release);
    raise(SIGUSR1);
    atomic_store_explicit(&g_selftest, 0, memory_order_release);
    uint64_t hits1 = atomic_load_explicit(&g_handler_hits,
                                          memory_order_relaxed);
    if (hits1 == hits0) {
        w64_log("[guest-sample] SELFTEST FAILED: SIGUSR1 handler "
                "did not run on the sampler thread itself "
                "(was_blocked=%d); sampler stopped, no guest "
                "thread will be signalled", self_was_blocked);
        atomic_store_explicit(&g_armed, 0, memory_order_release);
        return NULL;
    }
    w64_log("[guest-sample] selftest ok handler_hits=%llu "
            "sampler_was_blocked=%d",
            (unsigned long long)(hits1 - hits0), self_was_blocked);

    gs_publish_pdata();
    /* Snapshot deferred until a window confirms samples>0: the
     * first window classifies as no_index, which still proves
     * delivery. Rebuilding a 282k-entry snapshot (~99 ms median
     * on the phone) before knowing the handler runs is exactly
     * the cost 1.0.25 paid for nothing. */
    uint32_t snap_n = 0;
    uint64_t snap_ms = 0;
    int confirmed = 0, zero_windows = 0;
    gs_refresh_ranges();
    w64_log("[guest-sample] on period=%dms window=%uf snap=deferred "
            "pdata=%u main_tid=%ld (HP_GUEST_SAMPLE=0 disables; "
            "DXVK render thread not sampled)",
            g_period_ms, GS_WINDOW_FRAMES,
            atomic_load_explicit(&g_pdata_n, memory_order_relaxed),
            w64_guest_sample_main_tid());

    unsigned long frames0 = hp_present_count();
    uint64_t win_t0 = w64_now_ns();
    uint64_t sent = 0, skipped_idle = 0;
    struct timespec next;
    clock_gettime(CLOCK_MONOTONIC, &next);
    for (;;) {
        next.tv_nsec += (long)g_period_ms * 1000000L;
        while (next.tv_nsec >= 1000000000L) {
            next.tv_nsec -= 1000000000L;
            next.tv_sec++;
        }
        int rc;
        while ((rc = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME,
                                     &next, NULL)) == EINTR)
            ;
        if (rc != 0) { /* fell behind (suspend/thermal): resync */
            clock_gettime(CLOCK_MONOTONIC, &next);
        } else {
            /* clock_nanosleep with a past abstime returns 0 at
             * once; without this, a descheduled sampler would
             * burst catch-up signals at guest threads as fast as
             * it can loop. More than one period late = resync. */
            struct timespec now_ts;
            clock_gettime(CLOCK_MONOTONIC, &now_ts);
            int64_t late_ns =
                (int64_t)(now_ts.tv_sec - next.tv_sec) * 1000000000ll +
                (int64_t)(now_ts.tv_nsec - next.tv_nsec);
            if (late_ns > (int64_t)g_period_ms * 1000000ll)
                next = now_ts;
        }
        int skipped = 0;
        sent += (uint64_t)w64_guest_sample_signal_all(SIGUSR1, &skipped);
        skipped_idle += (uint64_t)skipped;

        unsigned long frames = hp_present_count();
        uint64_t now = w64_now_ns();
        if (frames - frames0 >= GS_WINDOW_FRAMES ||
            now - win_t0 >= GS_WINDOW_MAX_NS) {
            int cur = atomic_load_explicit(&g_active_table,
                                           memory_order_relaxed) & 1;
            atomic_store_explicit(&g_active_table, cur ^ 1,
                                  memory_order_release);
            /* Grace for in-flight handlers still writing the old
             * table (handler runs microseconds; 3 ms is generous).
             * A signal delivered later than this lands in the new
             * window or is lost from the old one -- bounded, and
             * visible as sent != samples. */
            struct timespec grace = { 0, 3000000L };
            nanosleep(&grace, NULL);
            uint64_t samples = gs_dump(&g_tables[cur],
                    frames - frames0, now - win_t0,
                    sent, skipped_idle, snap_n, snap_ms);
            gs_clear_table(&g_tables[cur]);
            int verdict = confirmed
                ? HP_GS_VERDICT_CONFIRMED
                : hp_gs_window_verdict(sent, samples, zero_windows);
            if (verdict == HP_GS_VERDICT_CONFIRMED && !confirmed) {
                confirmed = 1;
                w64_log("[guest-sample] delivery CONFIRMED "
                        "samples=%llu sent=%llu; snapshot rebuilds "
                        "enabled from next window",
                        (unsigned long long)samples,
                        (unsigned long long)sent);
            } else if (verdict == HP_GS_VERDICT_WARN) {
                zero_windows++;
                w64_log("[guest-sample] WARNING sent=%llu but "
                        "samples=0: handler not running on guest "
                        "threads (SIGUSR1 still blocked? "
                        "sig_was_blocked=%llu sig_unblocked=%llu); "
                        "one more dead window stops the sampler, "
                        "no snapshot rebuild meanwhile",
                        (unsigned long long)sent,
                        (unsigned long long)atomic_load_explicit(
                            &g_was_blocked, memory_order_relaxed),
                        (unsigned long long)atomic_load_explicit(
                            &g_unblocked, memory_order_relaxed));
            } else if (verdict == HP_GS_VERDICT_STOP) {
                w64_log("[guest-sample] STOPPED sent=%llu "
                        "samples=0 for 2 consecutive windows: "
                        "SIGUSR1 delivery to guest threads is "
                        "broken in this process; sampler thread "
                        "exiting (game unaffected, "
                        "HP_GUEST_SAMPLE=0 silences this)",
                        (unsigned long long)sent);
                atomic_store_explicit(&g_armed, 0,
                                      memory_order_release);
                return NULL;
            }
            frames0 = frames;
            win_t0 = w64_now_ns();
            sent = 0;
            skipped_idle = 0;
            if (confirmed) {
                uint64_t snap_t0 = w64_now_ns();
                snap_n = gs_refresh_snapshot();
                snap_ms = (w64_now_ns() - snap_t0) / 1000000ull;
            }
            gs_refresh_ranges();
            clock_gettime(CLOCK_MONOTONIC, &next);
        }
    }
    return NULL;
}

void hp_guest_sample_start(void)
{
    const char *e = getenv("HP_GUEST_SAMPLE");
    if (!e || strcmp(e, "1") != 0)
        return; /* default off; =0 is the kill-switch */
    const char *ms = getenv("HP_GUEST_SAMPLE_MS");
    if (ms && atoi(ms) >= 1 && atoi(ms) <= 16)
        g_period_ms = atoi(ms);
    if (!w64_jit_snapshot_code_map) {
        w64_log("[guest-sample] HP_GUEST_SAMPLE=1 but JIT snapshot "
                "export missing; sampler not started");
        return;
    }
    struct sigaction old;
    memset(&old, 0, sizeof old);
    if (sigaction(SIGUSR1, NULL, &old) == 0 &&
        old.sa_handler != SIG_DFL && old.sa_handler != SIG_IGN) {
        w64_log("[guest-sample] SIGUSR1 already has a handler; "
                "sampler not started (fail-safe)");
        return;
    }
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = gs_handler;
    sa.sa_flags = SA_SIGINFO | SA_RESTART;
    sigemptyset(&sa.sa_mask);
    sigaddset(&sa.sa_mask, SIGUSR1);
    if (sigaction(SIGUSR1, &sa, NULL) != 0) {
        w64_log("[guest-sample] sigaction(SIGUSR1) failed (%s); "
                "sampler not started", strerror(errno));
        return;
    }
    /* Handler installed: arm guest-thread unblocking, then
     * unblock the calling thread -- w64_run_entry calls this on
     * the guest main thread, which attached before the sampler
     * existed and so missed the attach-time unblock. was_blocked
     * in this log is the direct test of the 1.0.25 hypothesis
     * (SIGUSR1 blocked by the inherited Java/ART mask). */
    atomic_store_explicit(&g_armed, 1, memory_order_release);
    hp_guest_sample_unblock_self();
    w64_log("[guest-sample] armed; guest main thread SIGUSR1 "
            "unblocked (sig_was_blocked=%llu so far)",
            (unsigned long long)atomic_load_explicit(
                &g_was_blocked, memory_order_relaxed));
    pthread_t th;
    if (pthread_create(&th, NULL, gs_thread, NULL) != 0) {
        atomic_store_explicit(&g_armed, 0, memory_order_release);
        sigaction(SIGUSR1, &old, NULL); /* leave no orphan handler */
        w64_log("[guest-sample] pthread_create failed; sampler "
                "not started");
        return;
    }
    pthread_detach(th);
}
