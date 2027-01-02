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

#include <dirent.h> /* /proc/self/task scan, sampler thread only */
#include <dlfcn.h> /* dladdr: sampler thread at dump time only */
#include <errno.h>
#include <pthread.h>
#include <sched.h> /* &sched_yield: caller-LR range for yieldtop */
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
#define GS_LIBC_PC_SLOTS 4096u  /* raw libc PCs, symbol-split at dump */
#define GS_HOST_PC_SLOTS 4096u  /* raw runtime/other PCs, top-symbols */
#define GS_SYSCALL_SLOTS 256u   /* generic syscall() stub, by nr */
#define GS_WAIT_LR_SLOTS 1024u  /* raw LR of futex waiters */
#define GS_YIELD_LR_SLOTS 1024u /* 29b-1: raw LR of sched_yield callers */
#define GS_FUTEX_LR_SLOTS 512u  /* raw LR of non-wait futex stub samples */
#define GS_TID_SLOTS 512u       /* per-tid handler_hits/mask_blocked */
#define GS_WINDOW_MAX_NS 30000000000ull

extern unsigned long hp_present_count(void);
extern size_t w64_jit_snapshot_code_map(uint64_t *pairs, size_t cap_pairs)
    __attribute__((weak));

typedef struct {
    hp_gs_slot_t slots[GS_SLOTS];
    /* v2: raw host PCs for symbol classification at dump time.
     * libc gets its own table so high-cardinality DXVK/driver
     * PCs can never evict the futex/memcpy PCs the split needs;
     * DXVK/driver PCs are not recorded at all (their category is
     * already exact from the range bucket). Handler only does
     * the same bounded atomic counting as guest slots. */
    hp_gs_slot_t libc_pc[GS_LIBC_PC_SLOTS];
    hp_gs_slot_t host_pc[GS_HOST_PC_SLOTS];
    /* Generic syscall() stub samples: key = (nr<<1)|is_futex_wait
     * (nr 0 = io_setup, key 0/1; key 0 is the empty marker, so
     * nr is stored +1: key = ((nr+1)<<1)|wait). wait_lr counts
     * the raw return address of futex-wait samples only, so the
     * dump can name who waits (bionic wrapper vs runtime
     * k32_sync) via dladdr outside the handler. */
    hp_gs_slot_t syscall_nr[GS_SYSCALL_SLOTS];
    hp_gs_slot_t wait_lr[GS_WAIT_LR_SLOTS];
    /* 29b-1: raw return address of samples parked inside libc
     * sched_yield (leaf svc: x30 is the caller). Counted in the
     * same bounded way as wait_lr; resolved at dump time. */
    hp_gs_slot_t yield_lr[GS_YIELD_LR_SLOTS];
    /* Non-wait futex (nr=98, op wake/requeue/pi) stub samples: the
     * 16:41 log put 11-13% of all samples here (cat_libc_other).
     * Counted per op class and by raw LR so the dump names the
     * caller (cs_leave_wake, SRW, event, wait_on_address, bionic). */
    _Atomic uint64_t futex_op_n[HP_GS_FUTEX_OP_N];
    _Atomic uint64_t futex_op_main[HP_GS_FUTEX_OP_N];
    hp_gs_slot_t futex_lr[GS_FUTEX_LR_SLOTS];
    /* exact-PC histogram inside the 0x21b6a38 spin (see header) */
    _Atomic uint64_t spin_pc[HP_GS_SPIN_LEN];
    _Atomic uint64_t pause_n; /* samples at the pause;ret 0x22567f0 */
    _Atomic uint64_t host_dropped;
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

/* Mapa do peso (10112): last-window snapshot for the superlog
 * MAPA_DO_PESO block. Written only by the sampler thread at dump
 * time, read by the superlog thread; mutex held for one struct
 * copy per window, never in the signal handler. */
static pthread_mutex_t g_map_mu = PTHREAD_MUTEX_INITIALIZER;
static hp_gs_map_t g_map;

int hp_gs_map_snapshot(hp_gs_map_t *out)
{
    if (!out)
        return 0;
    pthread_mutex_lock(&g_map_mu);
    *out = g_map;
    pthread_mutex_unlock(&g_map_mu);
    return out->valid;
}

/* Armed only after the SIGUSR1 handler is installed. Guest
 * threads unblock SIGUSR1 in w64_thread_attach only while armed,
 * so the default-off path never touches any signal mask. */
static _Atomic int g_armed;
static _Atomic uint64_t g_unblocked;     /* guest threads unblocked */
static _Atomic uint64_t g_was_blocked;   /* ...of which were blocked */
static _Atomic uint64_t g_handler_hits;  /* every handler entry */
static _Atomic int g_selftest;           /* handler counts, no bucket */
/* Pacer tids: threads that reached NK_PRESENT (present-submit). Log
 * only, recorded once per thread from native_call.c. */
static _Atomic long g_pacer_tids[HP_GS_PACER_N];
void hp_gs_note_present_tid(long tid)
{
    if (!atomic_load_explicit(&g_armed, memory_order_acquire))
        return;
    if (hp_gs_pacer_note(g_pacer_tids, HP_GS_PACER_N, tid)) {
        /* sampler thread reads the array at dump; log here so the
         * first appearance is visible even before a window ends. */
        w64_log("[guest-sample] pacer note tid=%ld", tid);
    }
}

/* libc generic syscall() stub range, resolved once at start via
 * dladdr of syscall itself (0 = unresolved: stub samples keep
 * the old symbol-name classification). dladdr gives no size;
 * the bionic aarch64 stub is ~11 instructions, so 64 bytes
 * covers entry..ret. A sample in the first instructions (before
 * x8/x1 are loaded) could misread nr/op, but a parked futex
 * waiter sits at the svc, which is the case that matters. */
static _Atomic uint64_t g_syscall_lo;
static _Atomic uint64_t g_syscall_hi;
/* 29b-1: libc sched_yield code range (resolved once at start). */
static _Atomic uint64_t g_yield_lo;
static _Atomic uint64_t g_yield_hi;

/* Per-tid handler accounting for the main_samples=0 hunt:
 * handler_hits (this window; exchanged to 0 at dump) and
 * mask_blocked (cumulative: SIGUSR1 was blocked when this tid
 * unblocked itself at attach/start). Fixed atomic table, same
 * bounded-probe claim pattern as hp_gs_count; the handler only
 * ever increments its own tid's slot. */
typedef struct {
    _Atomic uint64_t tid;
    _Atomic uint64_t hits;
    _Atomic uint64_t mask_blocked;
    hp_gs_tidg_slot_t g[HP_GS_TIDG_N]; /* per-tid guest top, per window */
    _Atomic uint64_t gdrop;
} gs_tid_stat_t;
static gs_tid_stat_t g_tid_stats[GS_TID_SLOTS];

static gs_tid_stat_t *gs_tid_stat(long tid, int claim)
{
    if (tid <= 0)
        return NULL;
    uint32_t h = (uint32_t)(((uint64_t)tid * 0x9E3779B97F4A7C15ull) >> 32)
                 & (GS_TID_SLOTS - 1);
    for (uint32_t k = 0; k < HP_GS_MAX_PROBE; k++,
             h = (h + 1) & (GS_TID_SLOTS - 1)) {
        uint64_t cur = atomic_load_explicit(&g_tid_stats[h].tid,
                                            memory_order_relaxed);
        if (cur == (uint64_t)tid)
            return &g_tid_stats[h];
        if (!cur) {
            if (!claim)
                return NULL;
            uint64_t expected = 0;
            if (atomic_compare_exchange_strong_explicit(
                    &g_tid_stats[h].tid, &expected, (uint64_t)tid,
                    memory_order_relaxed, memory_order_relaxed))
                return &g_tid_stats[h];
            if (expected == (uint64_t)tid)
                return &g_tid_stats[h];
        }
    }
    return NULL; /* table full: visibly absent, never blocks */
}

static long gs_gettid(void);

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
    /* Per-tid record (cumulative): was SIGUSR1 blocked on THIS
     * thread when it unblocked? The dump's sigstat lines join
     * this with core.c signaled/skipped_idle and handler hits. */
    gs_tid_stat_t *ts = gs_tid_stat(gs_gettid(), 1);
    if (ts && was == 1)
        atomic_fetch_add_explicit(&ts->mask_blocked, 1,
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
    uint64_t reg_nr = 0, reg_op = 0, reg_lr = 0;
    int have_regs = 0;
#if defined(__aarch64__)
    pc = (uint64_t)((ucontext_t *)uc)->uc_mcontext.pc;
    /* At the svc inside libc's syscall() stub: x8 = syscall
     * number, x1 = second argument (futex op), x30 = caller.
     * Read raw here; classification is pure arithmetic, dladdr
     * of the LR happens at dump in the sampler thread. */
    reg_nr = (uint64_t)((ucontext_t *)uc)->uc_mcontext.regs[8];
    reg_op = (uint64_t)((ucontext_t *)uc)->uc_mcontext.regs[1];
    reg_lr = (uint64_t)((ucontext_t *)uc)->uc_mcontext.regs[30];
    have_regs = 1;
#elif defined(__x86_64__)
    pc = (uint64_t)((ucontext_t *)uc)->uc_mcontext.gregs[REG_RIP];
    /* No stub-register read on x86_64 host builds: syscall()
     * samples keep name classification there. Android target
     * is aarch64, where the registers above are available. */
#endif
    if (!pc) {
        errno = saved_errno;
        return;
    }
    gs_table_t *t = &g_tables[atomic_load_explicit(&g_active_table,
                                                   memory_order_relaxed) & 1];
    long self_tid = gs_gettid();
    int is_main = self_tid == w64_guest_sample_main_tid();
    gs_tid_stat_t *ts = gs_tid_stat(self_tid, 1);
    if (ts)
        atomic_fetch_add_explicit(&ts->hits, 1, memory_order_relaxed);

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
        if (ts && !hp_gs_tidg_count(ts->g, key))
            atomic_fetch_add_explicit(&ts->gdrop, 1, memory_order_relaxed);
        if (base && guest >= base) {
            uint64_t grva = guest - base;
            if (grva >= HP_GS_SPIN_RVA &&
                grva - HP_GS_SPIN_RVA < HP_GS_SPIN_LEN)
                atomic_fetch_add_explicit(
                    &t->spin_pc[grva - HP_GS_SPIN_RVA], 1,
                    memory_order_relaxed);
            else if (grva == HP_GS_PAUSE_RVA)
                atomic_fetch_add_explicit(&t->pause_n, 1,
                                          memory_order_relaxed);
        }
    } else if (!sn) {
        kind = HP_GS_NO_INDEX;
    } else {
        int ridx = atomic_load_explicit(&g_ranges_idx,
                                        memory_order_acquire) & 1;
        kind = hp_gs_range_lookup(g_ranges[ridx], g_ranges_n[ridx], pc);
        /* v2: record the raw PC for dump-time dladdr. Bounded
         * atomic counting only -- no allocation/lock/IO here. */
        uint64_t stub_lo = atomic_load_explicit(&g_syscall_lo,
                                                memory_order_relaxed);
        uint64_t stub_hi = atomic_load_explicit(&g_syscall_hi,
                                                memory_order_relaxed);
        if (kind == HP_GS_LIBC && have_regs && stub_lo &&
            pc >= stub_lo && pc < stub_hi) {
            /* Parked (or passing) in libc's generic syscall()
             * stub: bionic __futex and runtime raw futex waits
             * land here and used to classify libc_other by the
             * stub's name. Aggregate by syscall number instead;
             * futex WAIT ops are wait, the rest stays other.
             * Raw LR of waiters only, resolved at dump. */
            int wait = hp_gs_syscall_is_futex_wait(
                reg_nr, (uint64_t)SYS_futex, reg_op);
            uint64_t key = ((reg_nr + 1) << 1) | (uint64_t)wait;
            if (!hp_gs_count(t->syscall_nr, GS_SYSCALL_SLOTS - 1,
                             key, is_main))
                atomic_fetch_add_explicit(&t->host_dropped, 1,
                                          memory_order_relaxed);
            if (wait && reg_lr &&
                !hp_gs_count(t->wait_lr, GS_WAIT_LR_SLOTS - 1,
                             reg_lr, is_main))
                atomic_fetch_add_explicit(&t->host_dropped, 1,
                                          memory_order_relaxed);
            /* Non-wait futex: break down by op and name the caller. */
            if (!wait && reg_nr == (uint64_t)SYS_futex) {
                int oc = hp_gs_futex_op_class(reg_op);
                atomic_fetch_add_explicit(&t->futex_op_n[oc], 1,
                                          memory_order_relaxed);
                if (is_main)
                    atomic_fetch_add_explicit(&t->futex_op_main[oc], 1,
                                              memory_order_relaxed);
                if (reg_lr &&
                    !hp_gs_count(t->futex_lr, GS_FUTEX_LR_SLOTS - 1,
                                 reg_lr, is_main))
                    atomic_fetch_add_explicit(&t->host_dropped, 1,
                                              memory_order_relaxed);
            }
        } else if (kind == HP_GS_LIBC) {
            if (!hp_gs_count(t->libc_pc, GS_LIBC_PC_SLOTS - 1, pc, is_main))
                atomic_fetch_add_explicit(&t->host_dropped, 1,
                                          memory_order_relaxed);
            /* 29b-1: parked in libc sched_yield -> count who called it. */
            if (have_regs) {
                uint64_t ylo = atomic_load_explicit(&g_yield_lo,
                                                    memory_order_relaxed);
                uint64_t yhi = atomic_load_explicit(&g_yield_hi,
                                                    memory_order_relaxed);
                if (ylo && pc >= ylo && pc < yhi && reg_lr &&
                    !hp_gs_count(t->yield_lr, GS_YIELD_LR_SLOTS - 1,
                                 reg_lr, is_main))
                    atomic_fetch_add_explicit(&t->host_dropped, 1,
                                              memory_order_relaxed);
            }
        } else if (kind == HP_GS_MAIN || kind == HP_GS_OTHER) {
            if (!hp_gs_count(t->host_pc, GS_HOST_PC_SLOTS - 1, pc, is_main))
                atomic_fetch_add_explicit(&t->host_dropped, 1,
                                          memory_order_relaxed);
        }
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
        uint32_t kind = hp_gs_classify_path(p);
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


/* ---- v2 CPU-time snapshot (sampler thread only) ----
 * Wall-clock samples cannot tell "parked in futex" from "busy in
 * memcpy" when both sit in libc; kernel CPU accounting can.
 * Once per window the sampler reads utime+stime for every
 * registered guest tid (/proc/self/task/<tid>/stat) plus the
 * whole process (/proc/self/stat, which also covers host-only
 * threads the sampler never signals: DXVK render, SDL, itself).
 * Delta ticks / CLK_TCK / window seconds = average busy cores.
 * Validity is per series (hp_gs_cpu_snapshot_t in the header):
 * proc, main and each guest tid carry their own read-ok flag,
 * and a series invalid at either window boundary logs -1.00
 * for that series only -- never a fake 0.00 (main tid absent
 * from the set / stat unreadable) and never a delta against an
 * unread 0 (a thread's lifetime ticks counted as one window).
 * The guest delta sums only tids present and read ok in BOTH
 * snapshots, so a tid entering/leaving/failing mid-window is
 * excluded from both sides: under churn cpu_guest_cores is the
 * common subset (a lower bound), while proc total stays exact
 * but cannot attribute to guest vs host threads. Both are
 * logged; neither is a per-sample weight. */

static int gs_read_stat_cpu(const char *path, uint64_t *ticks_out)
{
    FILE *f = fopen(path, "r");
    if (!f)
        return 0;
    char buf[1024];
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    if (!n)
        return 0;
    buf[n] = 0;
    uint64_t u = 0, st = 0;
    if (!hp_gs_parse_stat_cpu(buf, &u, &st))
        return 0;
    *ticks_out = u + st;
    return 1;
}

static hp_gs_cpu_snapshot_t gs_cpu_snapshot(void)
{
    hp_gs_cpu_snapshot_t c;
    memset(&c, 0, sizeof c);
    c.proc_valid = gs_read_stat_cpu("/proc/self/stat", &c.proc_ticks);
    long tids[HP_GS_CPU_MAX_TIDS];
    int n = w64_guest_sample_tids(tids, HP_GS_CPU_MAX_TIDS);
    if (n < 0)
        n = 0;
    if (n > HP_GS_CPU_MAX_TIDS)
        n = HP_GS_CPU_MAX_TIDS;
    c.main_tid = w64_guest_sample_main_tid();
    c.n_tids = n;
    for (int i = 0; i < n; i++) {
        char path[64];
        snprintf(path, sizeof path, "/proc/self/task/%ld/stat", tids[i]);
        c.tids[i].tid = tids[i];
        c.tids[i].valid = gs_read_stat_cpu(path, &c.tids[i].ticks);
        if (!c.tids[i].valid) {
            c.tids[i].ticks = 0; /* unread: never a delta base */
            c.missing++;
        } else if (c.main_tid && tids[i] == c.main_tid) {
            c.main_ticks = c.tids[i].ticks;
            c.main_valid = 1;
        }
    }
    /* main_valid stays 0 when the main tid is unknown, absent
     * from the registered set, or its stat could not be read:
     * cpu_main_cores then logs -1.00, not a fake 0.00. */
    return c;
}

typedef struct {
    char sym[48];
    char mod[48];
    int cat;
    int fam; /* HP_GS_FAM_* when cat == HP_GS2_LIBC_OTHER, -1 otherwise */
    uint64_t n, n_main;
} gs_host_ent_t;
/* 29a: dladdr names only exported symbols; the hot static helpers in
 * libmain.so (and libc.so) come back as "?". Name those by module +
 * offset from dli_fbase ("libmain+0x1a2b4") so the dump says where
 * the samples are instead of lumping them into one "?" line. Runs
 * only in the sampler thread at dump time. */
static void gs_mod_offset_name(char *out, size_t cap, const char *mod,
                               uint64_t off)
{
    char base[40];
    size_t n = 0;
    for (const char *p = mod; *p && n + 1 < sizeof base; p++)
        base[n++] = *p;
    base[n] = 0;
    char *dot = strstr(base, ".so");
    if (dot)
        *dot = 0;
    if (strncmp(base, "lib", 3) == 0)
        snprintf(out, cap, "lib%s+0x%llx", base + 3,
                 (unsigned long long)off);
    else
        snprintf(out, cap, "%s+0x%llx", base, (unsigned long long)off);
}
static int gs_host_ent_cmp(const void *a, const void *b)
{
    const gs_host_ent_t *ea = a, *eb = b;
    int c = strcmp(ea->sym, eb->sym);
    return c ? c : strcmp(ea->mod, eb->mod);
}


/* ---- per-thread CPU table (sampler thread, once per window) ----
 * Scans /proc/self/task/ so threads the sampler never signals
 * (DXVK dxvk-cs/submit, driver, SDL, Java) get real CPU-time
 * attribution next to the wall-clock samples. One scan per
 * window (same 150-frame cadence as [spike-prof]/[guest-sample]),
 * never per frame. Deltas are vs the previous window; a thread
 * first seen (or with an unreadable field) prints -1 deltas
 * instead of lifetime values. Sorted by CPU delta descending. */
#define GS_THR_CAP 512
typedef struct {
    long tid;
    char comm[64];
    char cpus[32];
    long processor;
    uint64_t utime, stime;      /* ticks */
    uint64_t vol, invol;
    uint64_t sched_cpu_ns, sched_wait_ns;
    int have_status, have_sched;
    int64_t d_cpu_ms, d_sched_cpu_ms, d_sched_wait_ms;
    int64_t d_vol, d_invol;
} gs_thr_ent_t;

static int gs_read_file(const char *path, char *buf, size_t cap)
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

static int gs_thr_cmp(const void *a, const void *b)
{
    int64_t da = ((const gs_thr_ent_t *)a)->d_cpu_ms;
    int64_t db = ((const gs_thr_ent_t *)b)->d_cpu_ms;
    return da < db ? 1 : da > db ? -1 : 0;
}

static void gs_dump_threads(void)
{
    static gs_thr_ent_t prev[GS_THR_CAP];
    static int nprev;
    static gs_thr_ent_t cur[GS_THR_CAP];
    int ncur = 0, truncated = 0;
    DIR *d = opendir("/proc/self/task");
    if (!d) {
        w64_log("[guest-sample] thr scan failed (opendir)");
        return;
    }
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        char *end = NULL;
        long tid = strtol(de->d_name, &end, 10);
        if (!end || *end || tid <= 0)
            continue;
        if (ncur >= GS_THR_CAP) {
            truncated++;
            continue;
        }
        char path[96], buf[4096];
        gs_thr_ent_t *e = &cur[ncur];
        memset(e, 0, sizeof *e);
        e->tid = tid;
        e->processor = -1;
        e->d_cpu_ms = e->d_sched_cpu_ms = e->d_sched_wait_ms = -1;
        e->d_vol = e->d_invol = -1;
        snprintf(path, sizeof path, "/proc/self/task/%ld/stat", tid);
        hp_gs_stat_thread_t st;
        if (!gs_read_file(path, buf, sizeof buf) ||
            !hp_gs_parse_stat_thread(buf, &st))
            continue; /* exited mid-scan: skip, not an error */
        memcpy(e->comm, st.comm, sizeof e->comm);
        e->utime = st.utime_ticks;
        e->stime = st.stime_ticks;
        e->processor = st.processor;
        snprintf(path, sizeof path, "/proc/self/task/%ld/status",
                 tid);
        hp_gs_status_thread_t ss;
        if (gs_read_file(path, buf, sizeof buf) &&
            hp_gs_parse_status_thread(buf, &ss)) {
            e->have_status = 1;
            memcpy(e->cpus, ss.cpus_allowed, sizeof e->cpus);
            e->vol = ss.vol_ctxt;
            e->invol = ss.invol_ctxt;
            if (!ss.have_vol || !ss.have_invol)
                e->have_status = 0;
        }
        snprintf(path, sizeof path, "/proc/self/task/%ld/schedstat",
                 tid);
        if (gs_read_file(path, buf, sizeof buf))
            e->have_sched = hp_gs_parse_schedstat(
                buf, &e->sched_cpu_ns, &e->sched_wait_ns);
        ncur++;
    }
    closedir(d);
    long tck = sysconf(_SC_CLK_TCK);
    for (int i = 0; i < ncur; i++) {
        gs_thr_ent_t *e = &cur[i];
        for (int j = 0; j < nprev; j++) {
            gs_thr_ent_t *q = &prev[j];
            if (q->tid != e->tid)
                continue;
            if (tck > 0 && e->utime >= q->utime &&
                e->stime >= q->stime)
                e->d_cpu_ms = (int64_t)(((e->utime - q->utime) +
                                         (e->stime - q->stime)) *
                                        1000ull / (uint64_t)tck);
            if (e->have_status && q->have_status &&
                e->vol >= q->vol && e->invol >= q->invol) {
                e->d_vol = (int64_t)(e->vol - q->vol);
                e->d_invol = (int64_t)(e->invol - q->invol);
            }
            if (e->have_sched && q->have_sched &&
                e->sched_cpu_ns >= q->sched_cpu_ns &&
                e->sched_wait_ns >= q->sched_wait_ns) {
                e->d_sched_cpu_ms =
                    (int64_t)((e->sched_cpu_ns - q->sched_cpu_ns) /
                              1000000ull);
                e->d_sched_wait_ms =
                    (int64_t)((e->sched_wait_ns - q->sched_wait_ns) /
                              1000000ull);
            }
            break;
        }
    }
    qsort(cur, (size_t)ncur, sizeof *cur, gs_thr_cmp);
    for (int i = 0; i < ncur; i++) {
        gs_thr_ent_t *e = &cur[i];
        w64_log("[guest-sample] thr tid=%ld comm=%s cpu_ms=%lld "
                "utime_ticks=%llu stime_ticks=%llu last_cpu=%ld "
                "cpus=%s vol=%lld invol=%lld sched_cpu_ms=%lld "
                "sched_wait_ms=%lld",
                e->tid, e->comm[0] ? e->comm : "?",
                (long long)e->d_cpu_ms,
                (unsigned long long)e->utime,
                (unsigned long long)e->stime, e->processor,
                e->cpus[0] ? e->cpus : "?",
                (long long)e->d_vol, (long long)e->d_invol,
                (long long)e->d_sched_cpu_ms,
                (long long)e->d_sched_wait_ms);
    }
    if (truncated)
        w64_log("[guest-sample] thr truncated=%d (cap %d)",
                truncated, GS_THR_CAP);
    memcpy(prev, cur, (size_t)ncur * sizeof *cur);
    nprev = ncur;
}
/* Pacer lines (see hp_gs_pacer_note): once per window, one line per
 * noted present tid. Sampler thread, after gs_dump_threads. cpu_ms
 * from /proc stat ticks, runq_ms from schedstat field 2 (runnable,
 * waiting for a core), offcpu = wall - cpu - runq (blocked/sleeping
 * on other threads). Values are this window, divided by frames. */
static void gs_dump_pacer(unsigned long frames, uint64_t dt_ns)
{
    typedef struct {
        long tid;
        int seen;
        int valid;
        uint64_t ticks, sched_cpu_ns, runq_ns;
        char comm[64];
    } gs_pacer_prev_t;
    static gs_pacer_prev_t prev[HP_GS_PACER_N];
    long tck = sysconf(_SC_CLK_TCK);
    double wall_ms = (double)dt_ns / 1e6;
    double f = frames ? (double)frames : 1.0;
    for (int i = 0; i < HP_GS_PACER_N; i++) {
        long tid = atomic_load_explicit(&g_pacer_tids[i],
                                        memory_order_relaxed);
        if (tid <= 0)
            continue;
        char path[96], buf[4096];
        snprintf(path, sizeof path, "/proc/self/task/%ld/stat", tid);
        hp_gs_stat_thread_t st;
        if (!gs_read_file(path, buf, sizeof buf) ||
            !hp_gs_parse_stat_thread(buf, &st)) {
            if (prev[i].seen)
                w64_log("[guest-sample] pacer tid=%ld gone", tid);
            prev[i].seen = 0;
            prev[i].valid = 0;
            continue;
        }
        uint64_t ticks = st.utime_ticks + st.stime_ticks;
        uint64_t sc = 0, rq = 0;
        snprintf(path, sizeof path, "/proc/self/task/%ld/schedstat", tid);
        int hs = gs_read_file(path, buf, sizeof buf) &&
                 hp_gs_parse_schedstat(buf, &sc, &rq);
        if (!prev[i].seen || prev[i].tid != tid) {
            snprintf(prev[i].comm, sizeof prev[i].comm, "%s",
                     st.comm[0] ? st.comm : "?");
            prev[i].seen = 1;
            prev[i].tid = tid;
            prev[i].ticks = ticks;
            prev[i].sched_cpu_ns = sc;
            prev[i].runq_ns = rq;
            prev[i].valid = hs;
            w64_log("[guest-sample] pacer tid=%ld comm=%s first",
                    tid, prev[i].comm);
            continue;
        }
        if (tck <= 0 || ticks < prev[i].ticks) {
            /* /proc stat unreadable or reset: resync baseline only */
            prev[i].ticks = ticks;
            prev[i].valid = 0;
            continue;
        }
        double cpu_ms = (double)(ticks - prev[i].ticks) * 1000.0 /
                        (double)tck;
        int runq_ok = hs && prev[i].valid && sc >= prev[i].sched_cpu_ns &&
                      rq >= prev[i].runq_ns;
        double runq_ms = runq_ok
            ? (double)(rq - prev[i].runq_ns) / 1e6 : -1.0;
        double off_ms = -1.0;
        if (runq_ok) {
            off_ms = wall_ms - cpu_ms - runq_ms;
            if (off_ms < 0)
                off_ms = 0;
        }
        w64_log("[guest-sample] pacer tid=%ld comm=%s wall_ms=%.1f "
                "frames=%lu cpu_ms=%.1f runq_ms=%.1f offcpu_ms=%.1f "
                "wall_ms_f=%.2f cpu_ms_f=%.2f runq_ms_f=%.2f "
                "offcpu_ms_f=%.2f last_cpu=%ld",
                tid, prev[i].comm, wall_ms, frames, cpu_ms, runq_ms,
                off_ms, wall_ms / f, cpu_ms / f, runq_ms / f,
                off_ms / f, st.processor);
        prev[i].ticks = ticks;
        prev[i].sched_cpu_ns = sc;
        prev[i].runq_ns = rq;
        prev[i].valid = hs;
    }
}

/* ---- per-thread signal accounting (main_samples=0 hunt) ----
 * Joins core.c signaled/skipped_idle (window, snapshot+reset)
 * with handler hits (window, exchanged to 0 here) and
 * mask_blocked (cumulative at attach) by tid. Reading guide:
 * signaled=0 + skipped_idle>0 = idle-import filter is parking
 * it (idle_import names the import); signaled>0 + hits=0 =
 * delivery/mask problem; signaled>0 + hits>0 but main_samples=0
 * = samples exist but are not tagged main. Measurement only. */
static void gs_dump_sigstat(void)
{
    static hp_gs_thread_stat_t stats[256];
    int n = w64_guest_sample_thread_stats(stats, 256);
    for (int i = 0; i < n; i++) {
        gs_tid_stat_t *ts = gs_tid_stat(stats[i].tid, 0);
        uint64_t hits = ts ? atomic_exchange_explicit(
                                 &ts->hits, 0, memory_order_relaxed)
                           : 0;
        uint64_t masked = ts ? atomic_load_explicit(
                                   &ts->mask_blocked,
                                   memory_order_relaxed)
                             : 0;
        w64_log("[guest-sample] sigstat tid=%ld main=%d "
                "signaled=%llu skipped_idle=%llu idle_import=%s "
                "handler_hits=%llu mask_blocked=%llu",
                stats[i].tid, stats[i].is_main,
                (unsigned long long)stats[i].signaled,
                (unsigned long long)stats[i].skipped_idle,
                stats[i].idle_import ? stats[i].idle_import : "-",
                (unsigned long long)hits,
                (unsigned long long)masked);
    }
}

/* 29a/29b-1: resolve a raw-address LR table (futex wait_lr or
 * sched_yield yield_lr) into symbol+module names, merge by name,
 * log the top as "[guest-sample] <tag>NN ...". Sampler thread
 * only, at dump time; the handler never calls dladdr. */
static void gs_dump_lrtop(hp_gs_slot_t *arr, uint32_t cap,
                          const char *tag, int top, double inv)
{
    gs_host_ent_t *wents = malloc(cap * sizeof *wents);
    uint32_t nw = 0;
    if (!wents)
        return;
    for (uint32_t h = 0; h < cap; h++) {
        uint64_t lr = atomic_load_explicit(&arr[h].key,
                                           memory_order_relaxed);
        if (!lr)
            continue;
        Dl_info dli;
        memset(&dli, 0, sizeof dli);
        int have = dladdr((const void *)(uintptr_t)lr, &dli);
        const char *mod = have && dli.dli_fname ? dli.dli_fname : "?";
        const char *slash = strrchr(mod, '/');
        if (slash)
            mod = slash + 1;
        if (have && dli.dli_sname &&
            strlen(dli.dli_sname) < sizeof wents[nw].sym) {
            snprintf(wents[nw].sym, sizeof wents[nw].sym, "%s",
                     dli.dli_sname);
        } else if (have && dli.dli_fbase) {
            /* lulu/Zezé: offset from the call site (pc), not dli_saddr
             * (start of the nearest symbol): two pcs inside one big
             * function must not merge into one bucket. */
            gs_mod_offset_name(wents[nw].sym, sizeof wents[nw].sym, mod,
                               (uint64_t)(uintptr_t)lr -
                                   (uint64_t)(uintptr_t)dli.dli_fbase);
        } else {
            snprintf(wents[nw].sym, sizeof wents[nw].sym, "%s", "?");
        }
        snprintf(wents[nw].mod, sizeof wents[nw].mod, "%s", mod);
        wents[nw].cat = HP_GS2_WAIT;
        wents[nw].n = atomic_load_explicit(&arr[h].n, memory_order_relaxed);
        wents[nw].n_main = atomic_load_explicit(&arr[h].n_main,
                                                memory_order_relaxed);
        nw++;
    }
    qsort(wents, nw, sizeof *wents, gs_host_ent_cmp);
    uint32_t merged = 0;
    for (uint32_t i = 0; i < nw; i++) {
        if (merged &&
            !strcmp(wents[merged - 1].sym, wents[i].sym) &&
            !strcmp(wents[merged - 1].mod, wents[i].mod)) {
            wents[merged - 1].n += wents[i].n;
            wents[merged - 1].n_main += wents[i].n_main;
        } else {
            wents[merged++] = wents[i];
        }
    }
    for (int k = 0; k < top; k++) {
        int best = -1;
        for (uint32_t i = 0; i < merged; i++)
            if (wents[i].n && (best < 0 || wents[i].n > wents[best].n))
                best = (int)i;
        if (best < 0)
            break;
        w64_log("[guest-sample] %s%02d n=%llu pct=%.2f main_n=%llu "
                "sym=%s mod=%s",
                tag, k + 1, (unsigned long long)wents[best].n,
                wents[best].n * inv,
                (unsigned long long)wents[best].n_main,
                wents[best].sym, wents[best].mod);
        wents[best].n = 0; /* consumed */
    }
    free(wents);
}
/* Per-tid guest top: for each tid with guest samples this window,
 * print its top 3 guest functions (RVA from .pdata base, same key
 * as the guesttop lines) and reset the window. Reading guide: if
 * the spin RVA shows up on one tid only it is a single worker
 * spinning; if it shows up on all of them it is the whole pool. */
/* Exact-PC histogram of the 0x21b6a38 spin: one line per window with
 * the offsets that got samples (top 12) and the pause;ret count.
 * Reading guide: samples on the call/pause = time spent spinning;
 * samples on the flag loads (0x21b6a60..0x21b6a76) = waiting on the
 * job structure's cache lines. */
static void gs_dump_spinpc(gs_table_t *t, double inv)
{
    uint64_t pc[HP_GS_SPIN_LEN];
    uint64_t sum = 0, top = 0;
    for (uint32_t i = 0; i < HP_GS_SPIN_LEN; i++) {
        pc[i] = atomic_exchange_explicit(&t->spin_pc[i], 0,
                                         memory_order_relaxed);
        sum += pc[i];
        if (pc[i] > top)
            top = pc[i];
    }
    uint64_t pz = atomic_exchange_explicit(&t->pause_n, 0,
                                           memory_order_relaxed);
    if (!sum && !pz)
        return;
    w64_log("[guest-sample] spinpc rva=0x%llx n=%llu pct=%.2f pause_n=%llu",
            (unsigned long long)HP_GS_SPIN_RVA, (unsigned long long)sum,
            sum * inv, (unsigned long long)pz);
    for (int k = 0; k < 12 && top; k++) {
        uint32_t best = 0;
        for (uint32_t i = 1; i < HP_GS_SPIN_LEN; i++)
            if (pc[i] > pc[best])
                best = i;
        if (!pc[best])
            break;
        w64_log("[guest-sample] spinpc%02d off=0x%x n=%llu pct=%.2f",
                k + 1, (unsigned)best, (unsigned long long)pc[best],
                pc[best] * inv);
        pc[best] = 0;
    }
}
static void gs_dump_tidguest(double inv)
{
    for (uint32_t h = 0; h < GS_TID_SLOTS; h++) {
        gs_tid_stat_t *ts = &g_tid_stats[h];
        uint64_t tid = atomic_load_explicit(&ts->tid, memory_order_relaxed);
        if (!tid)
            continue;
        uint64_t k[HP_GS_TIDG_N], n[HP_GS_TIDG_N];
        uint32_t used = 0;
        uint64_t sum = 0;
        for (int i = 0; i < HP_GS_TIDG_N; i++) {
            uint64_t v = atomic_exchange_explicit(&ts->g[i].n, 0,
                                                  memory_order_relaxed);
            uint64_t key = atomic_exchange_explicit(&ts->g[i].key, 0,
                                                    memory_order_relaxed);
            if (v && key) {
                k[used] = key;
                n[used] = v;
                sum += v;
                used++;
            }
        }
        uint64_t drop = atomic_exchange_explicit(&ts->gdrop, 0,
                                                 memory_order_relaxed);
        if (!used && !drop)
            continue;
        char comm[64] = "?";
        char path[64], buf[128];
        snprintf(path, sizeof path, "/proc/self/task/%ld/comm",
                 (long)tid);
        if (gs_read_file(path, buf, sizeof buf)) {
            char *nl = strchr(buf, '\n');
            if (nl)
                *nl = 0;
            snprintf(comm, sizeof comm, "%s", buf);
        }
        uint64_t base = atomic_load_explicit(&g_pdata_base,
                                             memory_order_relaxed);
        for (int r = 0; r < 3 && used; r++) {
            uint32_t best = 0;
            for (uint32_t i = 1; i < used; i++)
                if (n[i] > n[best])
                    best = i;
            uint64_t rva = (base && k[best] >= base) ? k[best] - base : 0;
            w64_log("[guest-sample] tidguest tid=%ld comm=%s rank=%d "
                    "n=%llu pct=%.2f tid_guest_n=%llu tid_drop=%llu "
                    "rva=0x%llx",
                    (long)tid, comm, r + 1, (unsigned long long)n[best],
                    n[best] * inv, (unsigned long long)sum,
                    (unsigned long long)drop, (unsigned long long)rva);
            n[best] = 0;
            k[best] = 0;
            while (used && !n[used - 1])
                used--;
        }
    }
}
static uint64_t gs_dump(gs_table_t *t, unsigned long frames, uint64_t dt_ns,
                    uint64_t sent, uint64_t skipped_idle, uint32_t snap_n,
                    uint64_t snap_ms,
                    const hp_gs_cpu_snapshot_t *cpu_prev,
                    const hp_gs_cpu_snapshot_t *cpu_now)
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


    /* Mapa do peso snapshot pieces filled below (cat_pct +
     * hosttop from the v2 block, top[] after the top-30 scan);
     * published once at the end of the dump. */
    hp_gs_map_t map;
    memset(&map, 0, sizeof map);
    map.frames = frames;
    map.dt_ms = (double)dt_ns / 1e6;
    map.period_ms = (double)g_period_ms;
    map.samples = total;
    map.sent = sent;
    map.skipped_idle = skipped_idle;

    /* ---- v2: symbol split of host_libc + CPU-time cores ----
     * dladdr runs here, in the sampler thread, never in the
     * handler. Distinct libc PCs per window are normally far
     * below the table size; each dladdr is a lookup in the
     * already-loaded libc. Category counts for guest/dxvk/
     * driver/runtime/other/no_index stay the exact v1 buckets;
     * only the libc lump is split by symbol, with whatever the
     * PC table dropped or could not resolve reported as
     * libc_unresolved instead of silently vanishing. */
    {
        uint64_t cat_n[HP_GS2_NCAT] = { 0 }, cat_main[HP_GS2_NCAT] = { 0 };
        uint64_t classified = 0, classified_main = 0;
        gs_host_ent_t *ents = malloc(
            (GS_LIBC_PC_SLOTS + GS_HOST_PC_SLOTS) * sizeof *ents);
        uint32_t nents = 0;
        if (ents) {
            for (int tbl = 0; tbl < 2; tbl++) {
                hp_gs_slot_t *slots = tbl ? t->host_pc : t->libc_pc;
                uint32_t cap = tbl ? GS_HOST_PC_SLOTS : GS_LIBC_PC_SLOTS;
                for (uint32_t h = 0; h < cap; h++) {
                    uint64_t pc = atomic_load_explicit(
                        &slots[h].key, memory_order_relaxed);
                    if (!pc)
                        continue;
                    uint64_t n = atomic_load_explicit(
                        &slots[h].n, memory_order_relaxed);
                    uint64_t nm = atomic_load_explicit(
                        &slots[h].n_main, memory_order_relaxed);
                    Dl_info dli;
                    memset(&dli, 0, sizeof dli);
                    int have = dladdr((const void *)(uintptr_t)pc, &dli);
                    const char *mod = have && dli.dli_fname
                                          ? dli.dli_fname : "?";
                    const char *slash = strrchr(mod, '/');
                    if (slash)
                        mod = slash + 1;
                    int cat;
                    if (tbl == 0) {
                        cat = hp_gs_classify_symbol(
                            HP_GS_LIBC, have ? dli.dli_sname : NULL);
                        cat_n[cat] += n;
                        cat_main[cat] += nm;
                        classified += n;
                        classified_main += nm;
                    } else {
                        cat = hp_gs_v2_from_kind(hp_gs_classify_path(
                            have ? dli.dli_fname : NULL));
                    }
                    if (have && dli.dli_sname &&
                        strlen(dli.dli_sname) < sizeof ents[nents].sym) {
                        snprintf(ents[nents].sym, sizeof ents[nents].sym,
                                 "%s", dli.dli_sname);
                    } else if (have && dli.dli_fbase) {
                        /* 29a: unresolved static symbol -> module+offset
                         * (libmain+0x1a2b4) instead of a single "?" lump. */
                        /* 29a (Zezé/lulu review): a mangled name that
                         * would truncate falls back to module+offset of
                         * the sampled pc (not dli_saddr, the start of the
                         * nearest symbol) so distinct pcs inside one big
                         * function never merge into one cut-off bucket. */
                        gs_mod_offset_name(ents[nents].sym,
                                           sizeof ents[nents].sym, mod,
                                           (uint64_t)(uintptr_t)pc -
                                               (uint64_t)(uintptr_t)dli.dli_fbase);
                    } else {
                        snprintf(ents[nents].sym, sizeof ents[nents].sym,
                                 "%s", "?");
                    }
                    snprintf(ents[nents].mod, sizeof ents[nents].mod, "%s",
                             mod);
                    ents[nents].cat = cat;
                    /* Family tag for the libc_other lump (hosttop line
                     * only). tbl==1 is runtime/other modules, never
                     * libc_other. Unknown symbol (libc+0x...) is only
                     * named "off"; the LR side table below says who
                     * called it. */
                    ents[nents].fam =
                        (tbl == 0 && cat == HP_GS2_LIBC_OTHER)
                            ? hp_gs_other_family(
                                  have ? dli.dli_sname : NULL, mod)
                            : -1;
                    ents[nents].n = n;
                    ents[nents].n_main = nm;
                    nents++;
                }
            }
        }
        /* Generic syscall() stub samples, aggregated by number:
         * futex WAIT -> cat_wait, everything else through the
         * stub -> cat_libc_other (visible per-nr below, never
         * guessed into wait). Counted in classified so they do
         * not also appear as libc_unresolved. */
        typedef struct {
            uint64_t nr, n_wait, n_other, n_main, n_other_main;
        } gs_syscall_ent_t;
        gs_syscall_ent_t sys_ents[GS_SYSCALL_SLOTS];
        uint32_t nsys = 0;
        for (uint32_t h = 0; h < GS_SYSCALL_SLOTS; h++) {
            uint64_t key = atomic_load_explicit(
                &t->syscall_nr[h].key, memory_order_relaxed);
            if (!key)
                continue;
            uint64_t n = atomic_load_explicit(
                &t->syscall_nr[h].n, memory_order_relaxed);
            uint64_t nm = atomic_load_explicit(
                &t->syscall_nr[h].n_main, memory_order_relaxed);
            uint64_t nr = (key >> 1) - 1;
            int wait = (int)(key & 1);
            int cat = wait ? HP_GS2_WAIT : HP_GS2_LIBC_OTHER;
            cat_n[cat] += n;
            cat_main[cat] += nm;
            classified += n;
            classified_main += nm;
            uint32_t i;
            for (i = 0; i < nsys; i++)
                if (sys_ents[i].nr == nr)
                    break;
            if (i == nsys) {
                sys_ents[nsys].nr = nr;
                sys_ents[nsys].n_wait = 0;
                sys_ents[nsys].n_other = 0;
                sys_ents[nsys].n_main = 0;
                sys_ents[nsys].n_other_main = 0;
                nsys++;
            }
            if (wait)
                sys_ents[i].n_wait += n;
            else {
                sys_ents[i].n_other += n;
                sys_ents[i].n_other_main += nm;
            }
            sys_ents[i].n_main += nm;
        }
        uint64_t unresolved = bucket[HP_GS_LIBC] > classified
                                  ? bucket[HP_GS_LIBC] - classified : 0;
        uint64_t unresolved_main =
            bucket_main[HP_GS_LIBC] > classified_main
                ? bucket_main[HP_GS_LIBC] - classified_main : 0;
        /* Per-series validity: each cpu_*_cores is -1.00 when
         * its own series is unusable at either boundary, while
         * the other series still print real values. */
        long cpu_tck = sysconf(_SC_CLK_TCK);
        w64_log("[guest-sample] v2 cat_guest=%.1f cat_dxvk=%.1f "
                "cat_driver=%.1f cat_runtime=%.1f cat_wait=%.1f "
                "cat_libc_work=%.1f cat_libc_lock=%.1f "
                "cat_libc_other=%.1f cat_libc_unresolved=%.1f "
                "cat_other=%.1f cat_no_index=%.1f | "
                "main_wait=%.1f main_libc_work=%.1f "
                "main_libc_lock=%.1f main_libc_other=%.1f "
                "main_libc_unresolved=%.1f | "
                "cpu_guest_cores=%.2f cpu_proc_cores=%.2f "
                "cpu_main_cores=%.2f guest_tids=%d cpu_missing=%d "
                "host_pc_dropped=%llu",
                bucket[HP_GS_GUEST] * inv, bucket[HP_GS_DXVK] * inv,
                bucket[HP_GS_DRIVER] * inv, bucket[HP_GS_MAIN] * inv,
                cat_n[HP_GS2_WAIT] * inv, cat_n[HP_GS2_LIBC_WORK] * inv,
                cat_n[HP_GS2_LIBC_LOCK] * inv,
                cat_n[HP_GS2_LIBC_OTHER] * inv, unresolved * inv,
                bucket[HP_GS_OTHER] * inv, bucket[HP_GS_NO_INDEX] * inv,
                cat_main[HP_GS2_WAIT] * inv_main,
                cat_main[HP_GS2_LIBC_WORK] * inv_main,
                cat_main[HP_GS2_LIBC_LOCK] * inv_main,
                cat_main[HP_GS2_LIBC_OTHER] * inv_main,
                unresolved_main * inv_main,
                hp_gs_cpu_guest_cores(cpu_prev, cpu_now, dt_ns,
                                      cpu_tck),
                hp_gs_cpu_proc_cores(cpu_prev, cpu_now, dt_ns,
                                     cpu_tck),
                hp_gs_cpu_main_cores(cpu_prev, cpu_now, dt_ns,
                                     cpu_tck),
                cpu_now ? cpu_now->n_tids : 0,
                cpu_now ? cpu_now->missing : 0,
                (unsigned long long)atomic_load_explicit(
                    &t->host_dropped, memory_order_relaxed));
        /* Mapa snapshot categories: same numbers as the v2 line
         * (guest/dxvk/driver/runtime/other/no_index from v1
         * buckets, wait/libc split from cat_n, unresolved as its
         * own slice so the percentages sum to ~100). */
        map.cat_pct[HP_GS2_GUEST] = bucket[HP_GS_GUEST] * inv;
        map.cat_pct[HP_GS2_DXVK] = bucket[HP_GS_DXVK] * inv;
        map.cat_pct[HP_GS2_DRIVER] = bucket[HP_GS_DRIVER] * inv;
        map.cat_pct[HP_GS2_RUNTIME] = bucket[HP_GS_MAIN] * inv;
        map.cat_pct[HP_GS2_WAIT] = cat_n[HP_GS2_WAIT] * inv;
        map.cat_pct[HP_GS2_LIBC_WORK] = cat_n[HP_GS2_LIBC_WORK] * inv;
        map.cat_pct[HP_GS2_LIBC_LOCK] = cat_n[HP_GS2_LIBC_LOCK] * inv;
        map.cat_pct[HP_GS2_LIBC_OTHER] =
            (cat_n[HP_GS2_LIBC_OTHER] + unresolved) * inv;
        map.cat_pct[HP_GS2_OTHER] = bucket[HP_GS_OTHER] * inv;
        map.cat_pct[HP_GS2_NO_INDEX] = bucket[HP_GS_NO_INDEX] * inv;
        if (ents && nents) {
            /* Merge same symbol+module, then top-12 by count.
             * Symbol names are the evidence for the split: if
             * dladdr names look wrong on the phone, this list
             * shows it instead of hiding behind categories. */
            static const char *const cat_names[HP_GS2_NCAT] = {
                "guest", "dxvk", "driver", "runtime", "wait",
                "libc_work", "libc_lock", "libc_other", "other",
                "no_index"
            };
            qsort(ents, nents, sizeof *ents, gs_host_ent_cmp);
            uint32_t merged = 0;
            for (uint32_t i = 0; i < nents; i++) {
                if (merged && !strcmp(ents[merged - 1].sym, ents[i].sym) &&
                    !strcmp(ents[merged - 1].mod, ents[i].mod)) {
                    ents[merged - 1].n += ents[i].n;
                    ents[merged - 1].n_main += ents[i].n_main;
                } else {
                    ents[merged++] = ents[i];
                }
            }
            int shown[12];
            for (int k = 0; k < 12; k++)
                shown[k] = -1;
            for (uint32_t i = 0; i < merged; i++) {
                for (int k = 0; k < 12; k++) {
                    if (shown[k] < 0 || ents[i].n > ents[shown[k]].n) {
                        memmove(&shown[k + 1], &shown[k],
                                (size_t)(11 - k) * sizeof(int));
                        shown[k] = (int)i;
                        break;
                    }
                }
            }
            for (int k = 0; k < 12 && shown[k] >= 0; k++) {
                gs_host_ent_t *e = &ents[shown[k]];
                double est_ms = (double)e->n * (double)g_period_ms;
                if (e->fam >= 0)
                    w64_log("[guest-sample] hosttop%02d cat=%s fam=%s "
                            "n=%llu pct=%.2f main_n=%llu sym=%s mod=%s "
                            "est_thread_ms=%.0f est_ms_per_frame=%.3f "
                            "(est: 1 sample ~ %dms of 1 thread)",
                            k + 1, cat_names[e->cat],
                            hp_gs_fam_name(e->fam),
                            (unsigned long long)e->n, e->n * inv,
                            (unsigned long long)e->n_main, e->sym, e->mod,
                            est_ms,
                            frames ? est_ms / (double)frames : 0.0,
                            g_period_ms);
                else
                    w64_log("[guest-sample] hosttop%02d cat=%s n=%llu "
                            "pct=%.2f main_n=%llu sym=%s mod=%s "
                            "est_thread_ms=%.0f est_ms_per_frame=%.3f "
                            "(est: 1 sample ~ %dms of 1 thread)",
                            k + 1, cat_names[e->cat],
                            (unsigned long long)e->n, e->n * inv,
                            (unsigned long long)e->n_main, e->sym, e->mod,
                            est_ms,
                            frames ? est_ms / (double)frames : 0.0,
                            g_period_ms);
                if (k < HP_GS_MAP_HOSTTOP) {
                    hp_gs_map_hosttop_t *h = &map.hosttop[map.nhosttop++];
                    snprintf(h->sym, sizeof h->sym, "%s", e->sym);
                    snprintf(h->mod, sizeof h->mod, "%s", e->mod);
                    h->cat = e->cat;
                    h->n = e->n;
                    h->main_n = e->n_main;
                    h->pct = e->n * inv;
                    h->est_thread_ms = est_ms;
                }
            }
            /* libcfam: whole cat_libc_other of the window by family
             * (all merged entries, not only the top-12 above), plus
             * the generic syscall() stub non-wait samples that live
             * in the same category. The stub futex wake (nr=98) is
             * shown apart so the families sum to cat_libc_other
             * minus the stub part; nothing here changes a category. */
            {
                uint64_t fam_n[HP_GS_FAM_N] = { 0 };
                uint64_t fam_main[HP_GS_FAM_N] = { 0 };
                for (uint32_t i = 0; i < merged; i++) {
                    if (ents[i].cat != HP_GS2_LIBC_OTHER || ents[i].fam < 0)
                        continue;
                    fam_n[ents[i].fam] += ents[i].n;
                    fam_main[ents[i].fam] += ents[i].n_main;
                }
                uint64_t stub_other = 0, stub_other_main = 0;
                for (uint32_t i = 0; i < nsys; i++) {
                    stub_other += sys_ents[i].n_other;
                    stub_other_main += sys_ents[i].n_other_main;
                }
                w64_log("[guest-sample] libcfam futex=%llu pthread=%llu "
                        "mem=%llu sys=%llu loader=%llu off=%llu "
                        "stub_other=%llu | pct futex=%.2f pthread=%.2f "
                        "mem=%.2f sys=%.2f loader=%.2f off=%.2f "
                        "stub=%.2f | main_n off=%llu stub=%llu",
                        (unsigned long long)fam_n[HP_GS_FAM_FUTEX],
                        (unsigned long long)fam_n[HP_GS_FAM_PTHREAD],
                        (unsigned long long)fam_n[HP_GS_FAM_MEM],
                        (unsigned long long)fam_n[HP_GS_FAM_SYS],
                        (unsigned long long)fam_n[HP_GS_FAM_LOADER],
                        (unsigned long long)fam_n[HP_GS_FAM_OFF],
                        (unsigned long long)stub_other,
                        fam_n[HP_GS_FAM_FUTEX] * inv,
                        fam_n[HP_GS_FAM_PTHREAD] * inv,
                        fam_n[HP_GS_FAM_MEM] * inv,
                        fam_n[HP_GS_FAM_SYS] * inv,
                        fam_n[HP_GS_FAM_LOADER] * inv,
                        fam_n[HP_GS_FAM_OFF] * inv,
                        stub_other * inv,
                        (unsigned long long)fam_main[HP_GS_FAM_OFF],
                        (unsigned long long)stub_other_main);
            }
        }
        /* Per-syscall-number lines (top 8 by stub samples). */
        for (int k = 0; k < 8; k++) {
            int best = -1;
            for (uint32_t i = 0; i < nsys; i++) {
                uint64_t tot = sys_ents[i].n_wait + sys_ents[i].n_other;
                if (!tot)
                    continue;
                if (best < 0 || tot > sys_ents[best].n_wait +
                                          sys_ents[best].n_other)
                    best = (int)i;
            }
            if (best < 0)
                break;
            gs_syscall_ent_t *e = &sys_ents[best];
            w64_log("[guest-sample] syscalltop%02d nr=%llu "
                    "wait_n=%llu other_n=%llu pct=%.2f main_n=%llu",
                    k + 1, (unsigned long long)e->nr,
                    (unsigned long long)e->n_wait,
                    (unsigned long long)e->n_other,
                    (e->n_wait + e->n_other) * inv,
                    (unsigned long long)e->n_main);
            e->n_wait = e->n_other = 0; /* consumed */
        }
        /* Who waits: raw LRs of futex-wait stub samples, merged
         * by resolved symbol+module, top 8. This names the
         * caller (bionic cond/futex wrapper vs runtime
         * k32_sync) that the stub PC alone could not. */
        gs_dump_lrtop(t->wait_lr, GS_WAIT_LR_SLOTS, "waittop", 8, inv);
        /* 29b-1: who calls sched_yield (top 8 callers by LR). */
        gs_dump_lrtop(t->yield_lr, GS_YIELD_LR_SLOTS, "yieldtop", 8, inv);
        /* Non-wait futex (nr=98 wake/requeue/pi): op split + callers.
         * These samples stay in cat_libc_other (classification is
         * unchanged); this only names them. */
        {
            uint64_t fo[HP_GS_FUTEX_OP_N];
            uint64_t fo_main = 0, fo_tot = 0;
            for (int k = 0; k < HP_GS_FUTEX_OP_N; k++) {
                fo[k] = atomic_load_explicit(&t->futex_op_n[k],
                                             memory_order_relaxed);
                fo_main += atomic_load_explicit(&t->futex_op_main[k],
                                                memory_order_relaxed);
                fo_tot += fo[k];
            }
            w64_log("[guest-sample] futexop wake=%llu requeue=%llu "
                    "cmp_requeue=%llu wake_op=%llu wake_bitset=%llu "
                    "pi=%llu other=%llu pct=%.2f main_n=%llu",
                    (unsigned long long)fo[HP_GS_FUTEX_OP_WAKE],
                    (unsigned long long)fo[HP_GS_FUTEX_OP_REQUEUE],
                    (unsigned long long)fo[HP_GS_FUTEX_OP_CMP_REQUEUE],
                    (unsigned long long)fo[HP_GS_FUTEX_OP_WAKE_OP],
                    (unsigned long long)fo[HP_GS_FUTEX_OP_WAKE_BITSET],
                    (unsigned long long)fo[HP_GS_FUTEX_OP_PI],
                    (unsigned long long)fo[HP_GS_FUTEX_OP_OTHER],
                    (double)fo_tot * inv,
                    (unsigned long long)fo_main);
            gs_dump_lrtop(t->futex_lr, GS_FUTEX_LR_SLOTS, "futexothertop",
                          8, inv);
        }
        free(ents);
    }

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
        double est_ms = (double)top_n[k] * (double)g_period_ms;
        uint64_t rva = (base && top_key[k] >= base) ? top_key[k] - base : 0;
        w64_log("[guest-sample] top%02d %#llx size=%u n=%llu "
                "pct=%.2f pct_guest=%.2f main_n=%llu "
                "est_thread_ms=%.0f est_ms_per_frame=%.3f "
                "main_est_thread_ms=%.0f "
                "(est: 1 sample ~ %dms of 1 thread) rva=0x%llx",
                k + 1, (unsigned long long)top_key[k], size,
                (unsigned long long)top_n[k], top_n[k] * inv,
                top_n[k] * inv_guest, (unsigned long long)top_main[k],
                est_ms, frames ? est_ms / (double)frames : 0.0,
                (double)top_main[k] * (double)g_period_ms,
                g_period_ms, (unsigned long long)rva);
        if (k < HP_GS_MAP_TOP) {
            hp_gs_map_top_t *tp = &map.top[map.ntop++];
            tp->addr = top_key[k];
            tp->rva = rva;
            tp->size = size;
            tp->n = top_n[k];
            tp->main_n = top_main[k];
            tp->pct = top_n[k] * inv;
            tp->pct_guest = top_n[k] * inv_guest;
            tp->est_thread_ms = est_ms;
        }
    }
    /* Publish the mapa snapshot (session sums accumulate here,
     * sampler thread only, so no atomics needed for them). */
    pthread_mutex_lock(&g_map_mu);
    map.windows = g_map.windows + 1;
    map.sess_samples = g_map.sess_samples + total;
    for (int k = 0; k < HP_GS_NKIND; k++)
        map.sess_bucket[k] = g_map.sess_bucket[k] + bucket[k];
    map.valid = 1;
    g_map = map;
    pthread_mutex_unlock(&g_map_mu);
    gs_dump_threads();
    gs_dump_pacer(frames, dt_ns);
    gs_dump_sigstat();
    gs_dump_tidguest(inv);
    gs_dump_spinpc(t, inv);
    return total;
}

static void gs_clear_table(gs_table_t *t)
{
    for (uint32_t h = 0; h < GS_SLOTS; h++) {
        atomic_store_explicit(&t->slots[h].key, 0, memory_order_relaxed);
        atomic_store_explicit(&t->slots[h].n, 0, memory_order_relaxed);
        atomic_store_explicit(&t->slots[h].n_main, 0, memory_order_relaxed);
    }
    for (uint32_t h = 0; h < GS_LIBC_PC_SLOTS; h++) {
        atomic_store_explicit(&t->libc_pc[h].key, 0, memory_order_relaxed);
        atomic_store_explicit(&t->libc_pc[h].n, 0, memory_order_relaxed);
        atomic_store_explicit(&t->libc_pc[h].n_main, 0,
                              memory_order_relaxed);
    }
    for (uint32_t h = 0; h < GS_HOST_PC_SLOTS; h++) {
        atomic_store_explicit(&t->host_pc[h].key, 0, memory_order_relaxed);
        atomic_store_explicit(&t->host_pc[h].n, 0, memory_order_relaxed);
        atomic_store_explicit(&t->host_pc[h].n_main, 0,
                              memory_order_relaxed);
    }
    for (uint32_t h = 0; h < GS_SYSCALL_SLOTS; h++) {
        atomic_store_explicit(&t->syscall_nr[h].key, 0,
                              memory_order_relaxed);
        atomic_store_explicit(&t->syscall_nr[h].n, 0,
                              memory_order_relaxed);
        atomic_store_explicit(&t->syscall_nr[h].n_main, 0,
                              memory_order_relaxed);
    }
    for (uint32_t h = 0; h < GS_WAIT_LR_SLOTS; h++) {
        atomic_store_explicit(&t->wait_lr[h].key, 0,
                              memory_order_relaxed);
        atomic_store_explicit(&t->wait_lr[h].n, 0, memory_order_relaxed);
        atomic_store_explicit(&t->wait_lr[h].n_main, 0,
                              memory_order_relaxed);
    }
    for (uint32_t h = 0; h < GS_YIELD_LR_SLOTS; h++) {
        atomic_store_explicit(&t->yield_lr[h].key, 0,
                              memory_order_relaxed);
        atomic_store_explicit(&t->yield_lr[h].n, 0, memory_order_relaxed);
        atomic_store_explicit(&t->yield_lr[h].n_main, 0,
                              memory_order_relaxed);
    }
    for (int k = 0; k < HP_GS_FUTEX_OP_N; k++) {
        atomic_store_explicit(&t->futex_op_n[k], 0, memory_order_relaxed);
        atomic_store_explicit(&t->futex_op_main[k], 0,
                              memory_order_relaxed);
    }
    for (uint32_t h = 0; h < GS_FUTEX_LR_SLOTS; h++) {
        atomic_store_explicit(&t->futex_lr[h].key, 0,
                              memory_order_relaxed);
        atomic_store_explicit(&t->futex_lr[h].n, 0, memory_order_relaxed);
        atomic_store_explicit(&t->futex_lr[h].n_main, 0,
                              memory_order_relaxed);
    }
    for (uint32_t i = 0; i < HP_GS_SPIN_LEN; i++)
        atomic_store_explicit(&t->spin_pc[i], 0, memory_order_relaxed);
    atomic_store_explicit(&t->pause_n, 0, memory_order_relaxed);
    atomic_store_explicit(&t->host_dropped, 0, memory_order_relaxed);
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
    hp_gs_cpu_snapshot_t cpu_prev = gs_cpu_snapshot();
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
            hp_gs_cpu_snapshot_t cpu_now = gs_cpu_snapshot();
            uint64_t samples = gs_dump(&g_tables[cur],
                    frames - frames0, now - win_t0,
                    sent, skipped_idle, snap_n, snap_ms,
                    &cpu_prev, &cpu_now);
            cpu_prev = cpu_now;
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
    /* Resolve libc's generic syscall() stub once, here, so the
     * handler only compares the sampled PC against a range.
     * dladdr of the function itself; failure leaves the range
     * empty and stub samples keep name classification. */
    {
        Dl_info dli;
        memset(&dli, 0, sizeof dli);
        if (dladdr((const void *)(uintptr_t)&syscall, &dli) &&
            dli.dli_saddr) {
            uint64_t lo = (uint64_t)(uintptr_t)dli.dli_saddr;
            atomic_store_explicit(&g_syscall_lo, lo,
                                  memory_order_relaxed);
            atomic_store_explicit(&g_syscall_hi, lo + 64,
                                  memory_order_relaxed);
            w64_log("[guest-sample] syscall stub %#llx..%#llx "
                    "sym=%s (futex waits via stub count as wait)",
                    (unsigned long long)lo,
                    (unsigned long long)(lo + 64),
                    dli.dli_sname ? dli.dli_sname : "?");
        } else {
            w64_log("[guest-sample] syscall stub unresolved; "
                    "stub samples keep symbol-name classification");
        }
    }
    {
        Dl_info dli;
        memset(&dli, 0, sizeof dli);
        if (dladdr((const void *)(uintptr_t)&sched_yield, &dli) &&
            dli.dli_saddr) {
            uint64_t lo = (uint64_t)(uintptr_t)dli.dli_saddr;
            atomic_store_explicit(&g_yield_lo, lo, memory_order_relaxed);
            atomic_store_explicit(&g_yield_hi, lo + 64, memory_order_relaxed);
            w64_log("[guest-sample] sched_yield range %#llx..%#llx "
                    "sym=%s (caller LR counted in yieldtop)",
                    (unsigned long long)lo, (unsigned long long)(lo + 64),
                    dli.dli_sname ? dli.dli_sname : "?");
        } else {
            w64_log("[guest-sample] sched_yield unresolved; "
                    "yieldtop stays empty");
        }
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
