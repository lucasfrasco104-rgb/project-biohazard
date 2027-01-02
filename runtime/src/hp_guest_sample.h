/*
 * hp_guest_sample.h - guest-function sampling profiler (HP_GUEST_SAMPLE).
 *
 * Why this exists: [spike-prof] measures frame buckets, but cpu_other
 * (translated guest code + DXVK on guest threads) is one lump. This
 * sampler splits it by guest function so the top functions can be
 * decompiled/attacked with data instead of guesses.
 *
 * Why signal-based: there is NO safe API to read another thread's
 * current guest RIP. CPU.rip (core.c) and SeCpu.rip (w64_jit.c) are
 * only refreshed at external-call boundaries (se_dispatch_bridge /
 * dispatch set them to the caller return address); during pure JIT
 * execution they are stale. The existing W64_PROF profiler samples
 * that stale caller, and in lazy-JIT builds its func_of() dispatch
 * table is empty (modules_lazy.c ndisp=0), so it logs raw caller
 * addresses. The true executing guest function is only recoverable
 * from the host PC: SIGUSR1 handler reads ucontext PC, maps it
 * through a snapshot of the JIT code table (host ptr -> guest VA,
 * w64_jit_snapshot_code_map), then maps the guest VA to its owning
 * function via the exe .pdata intervals (binary search, same table
 * RtlLookupFunctionEntry uses). No JIT codegen change, cache v8 and
 * compiled bytes untouched.
 *
 * Safety contract:
 *  - Default OFF. Enabled only by HP_GUEST_SAMPLE=1 exactly (the
 *    launcher perf_log toggle sets it; HP_GUEST_SAMPLE=0 via
 *    debug.re7recomp.env always wins). Off = no handler, no thread,
 *    zero cost.
 *  - Handler is async-signal-safe in practice: no allocation, no
 *    locks, no logging, no getenv; only atomic increments/CAS on
 *    fixed tables and binary searches over immutable published
 *    arrays (double-buffered, swapped by the sampler thread).
 *  - Sampler thread (little-core preference) signals registered
 *    guest threads every ~1 ms, skipping threads parked in known
 *    idle imports (WaitFor..., Sleep, ...) so waiters stay parked.
 *    SA_RESTART is set. Residual risk: a thread that enters a wait
 *    between the idle check and signal delivery can see EINTR;
 *    bionic condvar/futex wrappers re-wait, but this is exactly why
 *    the sampler is opt-in and why an A/B run must show no new
 *    hang/crash before its data is trusted.
 *  - If SIGUSR1 already has a handler at start, the sampler refuses
 *    to install (fail-safe) and logs why.
 *  - 1.0.25 phone evidence: sent=1,401,967 pthread_kill successes,
 *    samples=0 in all 43 windows. pthread_kill succeeding only
 *    proves the signal was queued; a SIGUSR1 blocked in the guest
 *    threads' signal mask (inherited from Java/ART, which blocks
 *    many signals in app threads) never runs the handler. Fix:
 *    once the handler is installed (armed), every guest thread
 *    unblocks SIGUSR1 in w64_thread_attach (self only -- there is
 *    no API to change another thread's mask), and the guest main
 *    thread unblocks in hp_guest_sample_start, which runs on it.
 *    Host callback threads that attach to run guest code (XAudio2
 *    mixer, thread-pool workers) unblock the same way and are
 *    sampled like guest threads; pure host threads (DXVK render,
 *    SDL, the sampler itself apart from its self-test) never
 *    attach and are never touched. A self-signal test on
 *    the sampler thread proves the handler runs before any guest
 *    thread is signalled, the JIT snapshot rebuild is deferred
 *    until a window confirms samples>0 (the 1.0.25 rebuild cost
 *    snap_ms median 99 ms / max 760 ms per window for nothing),
 *    and two consecutive sent>0/samples==0 windows stop the
 *    sampler with a loud log instead of signalling forever.
 *
 * Dump: every 150 presents (same cadence as [spike-prof]; 30 s
 * fallback when presents stall), one [guest-sample] summary line
 * (v1 format, unchanged) plus top-30 function lines. Percentages
 * are of active samples (signals sent to non-idle guest threads).
 * DXVK's own render thread is not a guest thread and is NOT
 * sampled; DXVK time shows only where a guest thread is inside a
 * COM call (host_dxvk).
 *
 * Sampler v2 adds, per window: a "[guest-sample] v2" line splitting
 * the host_libc lump by resolved symbol (wait / libc_work /
 * libc_lock / libc_other / libc_unresolved, plus main-thread
 * split) and average busy cores from /proc CPU accounting
 * (guest tids, whole process, main thread), and up to 12
 * "[guest-sample] hosttopNN" lines naming the top host symbols.
 * The handler only counts raw host PCs in fixed atomic tables;
 * dladdr + classification run in the sampler thread at dump.
 * See SAMPLER_V2_REPORT.md.
 *
 * This header holds the pure, host-testable logic; the sampler
 * thread/handler live in hp_guest_sample.c, thread registry hooks
 * in core.c. It never touches resolution, swapchain,
 * ResizeBuffers or the game executable.
 */
#ifndef HP_GUEST_SAMPLE_H
#define HP_GUEST_SAMPLE_H

#if !defined(_GNU_SOURCE) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L /* sigset_t/pthread_sigmask, -std=c11 */
#endif
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h> /* strtoull (stat parsing) */
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Sample classification buckets. Values are log-format contract;
 * append, never renumber. */
enum {
    HP_GS_GUEST = 0,   /* host PC inside JIT-compiled guest code */
    HP_GS_DXVK = 1,    /* libhp_dxvk_*.so (guest thread in COM call) */
    HP_GS_DRIVER = 2,  /* Vulkan driver (PanVK/Turnip/vendor) */
    HP_GS_LIBC = 3,    /* libc/libc++ (memcpy, locks, futex wrappers) */
    HP_GS_MAIN = 4,    /* libmain.so runtime HLE (non-JIT) */
    HP_GS_OTHER = 5,   /* any other executable mapping */
    HP_GS_NO_INDEX = 6,/* JIT snapshot empty (nothing compiled yet) */
    HP_GS_NKIND = 7
};

/* One JIT code-table snapshot entry: native code address -> guest
 * function-entry VA it was compiled from. Sorted by host. */
typedef struct {
    uint64_t host;
    uint64_t guest;
} hp_gs_entry_t;

/* Predecessor search: guest VA of the entry with the greatest
 * host <= pc, accepted only when pc-host < max_off (same 1 MiB cap
 * as arena.rs lookup_host_pc; beyond that the PC is some other
 * mapping that happens to sit after the arena). 0 = not guest. */
static inline uint64_t hp_gs_snapshot_lookup(const hp_gs_entry_t *e,
                                             uint32_t n, uint64_t pc,
                                             uint64_t max_off)
{
    if (!e || !n || pc < e[0].host)
        return 0;
    uint32_t lo = 0, hi = n - 1;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo + 1) / 2;
        if (e[mid].host <= pc)
            lo = mid;
        else
            hi = mid - 1;
    }
    if (pc - e[lo].host >= max_off)
        return 0;
    /* A later entry starting at/before pc would have won the search,
     * so e[lo] is the only candidate owner. */
    return e[lo].guest;
}

/* .pdata lookup: tab is the RUNTIME_FUNCTION array as uint32
 * triples {BeginAddress, EndAddress, UnwindInfoAddress} (RVAs),
 * sorted by BeginAddress (PE spec). Returns 1 and the owning
 * interval when begin <= rva < end, else 0 (gap between functions,
 * funclet outside table, or rva outside .text). Tolerates empty
 * table and degenerate entries (end <= begin never matches). */
static inline int hp_gs_pdata_lookup(const uint32_t *tab, uint32_t n,
                                     uint32_t rva, uint32_t *begin_out,
                                     uint32_t *end_out)
{
    if (!tab || !n)
        return 0;
    uint32_t lo = 0, hi = n - 1;
    while (lo <= hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        uint32_t begin = tab[mid * 3];
        uint32_t end = tab[mid * 3 + 1];
        if (rva < begin) {
            if (mid == 0)
                return 0;
            hi = mid - 1;
        } else if (rva >= end) {
            lo = mid + 1;
        } else {
            if (begin_out)
                *begin_out = begin;
            if (end_out)
                *end_out = end;
            return 1;
        }
    }
    return 0;
}

/* Executable-mapping range for host classification, sorted by lo. */
typedef struct {
    uint64_t lo, hi;
    uint32_t kind;
    uint32_t pad;
} hp_gs_range_t;

static inline int hp_gs_range_lookup(const hp_gs_range_t *r, uint32_t n,
                                     uint64_t pc)
{
    if (!r || !n || pc < r[0].lo)
        return HP_GS_OTHER;
    uint32_t lo = 0, hi = n - 1;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo + 1) / 2;
        if (r[mid].lo <= pc)
            lo = mid;
        else
            hi = mid - 1;
    }
    return pc < r[lo].hi ? (int)r[lo].kind : HP_GS_OTHER;
}

/* Per-function counter slot. key 0 = empty (guest VAs are never 0).
 * Claim via CAS so concurrent signal handlers on different threads
 * cannot lose or double-claim a slot; counts are relaxed atomics. */
typedef struct {
    _Atomic uint64_t key;
    _Atomic uint64_t n;
    _Atomic uint64_t n_main;
} hp_gs_slot_t;

/* Count one sample for key. mask = slots-1 (power of two).
 * Returns 1 when counted, 0 when dropped (caller counts drops so
 * loss is visible). Probing is capped: this runs in a signal
 * handler on a guest thread, so a full table (distinct functions
 * in one window can exceed the slot count) must never turn into
 * a full-table atomic scan per sample -- that would freeze the
 * game being measured. Keys beyond the cap drop, visibly. */
#define HP_GS_MAX_PROBE 128u
static inline int hp_gs_count(hp_gs_slot_t *slots, uint32_t mask,
                              uint64_t key, int is_main)
{
    if (!key)
        return 0;
    uint32_t h = (uint32_t)((key * 0x9E3779B97F4A7C15ull) >> 32) & mask;
    uint32_t probes = mask + 1 < HP_GS_MAX_PROBE ? mask + 1
                                                 : HP_GS_MAX_PROBE;
    for (uint32_t k = 0; k < probes; k++, h = (h + 1) & mask) {
        uint64_t cur = atomic_load_explicit(&slots[h].key,
                                            memory_order_relaxed);
        if (cur == key) {
            atomic_fetch_add_explicit(&slots[h].n, 1,
                                      memory_order_relaxed);
            if (is_main)
                atomic_fetch_add_explicit(&slots[h].n_main, 1,
                                          memory_order_relaxed);
            return 1;
        }
        if (!cur) {
            uint64_t expected = 0;
            if (atomic_compare_exchange_strong_explicit(
                    &slots[h].key, &expected, key,
                    memory_order_relaxed, memory_order_relaxed)) {
                atomic_fetch_add_explicit(&slots[h].n, 1,
                                          memory_order_relaxed);
                if (is_main)
                    atomic_fetch_add_explicit(&slots[h].n_main, 1,
                                              memory_order_relaxed);
                return 1;
            }
            if (expected == key) { /* lost race to same key */
                atomic_fetch_add_explicit(&slots[h].n, 1,
                                          memory_order_relaxed);
                if (is_main)
                    atomic_fetch_add_explicit(&slots[h].n_main, 1,
                                              memory_order_relaxed);
                return 1;
            }
            /* lost race to a different key: keep probing */
        }
    }
    return 0;
}

/* Per-tid guest top (lulu, 18:14): the guesttop only splits
 * main vs worker (main_n), so a spin like 0x21b6a38 cannot be
 * pinned to one worker or to all of them. Each guest thread
 * counts its own guest function keys in a tiny fixed table
 * (GS_TIDG_N slots, reset every window like t->slots). Bounded
 * linear probe, relaxed atomics only: runs in the handler. Only
 * the thread itself writes its own tid entry, so no CAS race on
 * the claim except against the sampler's window reset. */
#define HP_GS_TIDG_N 12
typedef struct {
    _Atomic uint64_t key;
    _Atomic uint64_t n;
} hp_gs_tidg_slot_t;
static inline int hp_gs_tidg_count(hp_gs_tidg_slot_t *arr, uint64_t key)
{
    if (!key)
        return 0;
    int empty = -1;
    for (int i = 0; i < HP_GS_TIDG_N; i++) {
        uint64_t cur = atomic_load_explicit(&arr[i].key,
                                            memory_order_relaxed);
        if (cur == key) {
            atomic_fetch_add_explicit(&arr[i].n, 1, memory_order_relaxed);
            return 1;
        }
        if (!cur && empty < 0)
            empty = i;
    }
    if (empty < 0)
        return 0;
    uint64_t expected = 0;
    if (atomic_compare_exchange_strong_explicit(
            &arr[empty].key, &expected, key, memory_order_relaxed,
            memory_order_relaxed)) {
        /* store, not fetch_add: an n left behind by a window reset
         * that cleared key first must not leak into the new key. */
        atomic_store_explicit(&arr[empty].n, 1, memory_order_relaxed);
        return 1;
    }
    if (expected == key) { /* window reset/claim race: same key */
        atomic_fetch_add_explicit(&arr[empty].n, 1, memory_order_relaxed);
        return 1;
    }
    return 0;
}
/* Exact-PC histogram for one known hot spin (lulu, 18:59): the
 * guesttop only counts per function (0x21b6a38, 151 bytes), so the
 * log cannot tell whether the samples sit on the PAUSE call or on
 * the flag loads. This counts guest samples by exact byte offset
 * inside [HP_GS_SPIN_RVA, HP_GS_SPIN_RVA + HP_GS_SPIN_LEN). One
 * relaxed increment in the handler, nothing else. */
#define HP_GS_SPIN_RVA 0x21b6a38ull
#define HP_GS_SPIN_LEN 0x98u
#define HP_GS_PAUSE_RVA 0x22567f0ull /* pause; ret, called at end of loop */
/* Pacer tracking (log 16:41): the guest thread(s) that reach the
 * present hook (native_call.c NK_PRESENT) pace the frames. The
 * first present on a thread notes its tid once (up to
 * HP_GS_PACER_N distinct tids; 16:41 had three: 22842, 22843,
 * 22845). Each window dump prints one "pacer" line per noted tid
 * with CPU, schedstat runqueue wait (runnable but not on a core,
 * not sleeping) and wall per frame; offcpu = wall - cpu - runq is
 * the time the pacer was blocked/sleeping on other threads. Log
 * only, never changes scheduling. Returns 1 when the tid was newly
 * recorded, 0 when already present / full / invalid. */
#define HP_GS_PACER_N 4
static inline int hp_gs_pacer_note(_Atomic long *arr, int cap, long tid)
{
    if (!arr || cap <= 0 || tid <= 0)
        return 0;
    for (int i = 0; i < cap; i++) {
        long cur = atomic_load_explicit(&arr[i], memory_order_relaxed);
        if (cur == tid)
            return 0;
        if (!cur) {
            long expected = 0;
            if (atomic_compare_exchange_strong_explicit(
                    &arr[i], &expected, tid, memory_order_relaxed,
                    memory_order_relaxed))
                return 1;
            if (expected == tid)
                return 0;
        }
    }
    return 0;
}
/* Unblock SIGUSR1 on the CALLING thread only. Returns 1 when the
 * signal was blocked before (the 1.0.25 failure mode), 0 when it
 * was already unblocked, -1 on pthread_sigmask failure. Pure
 * mask manipulation, host-testable; the caller decides whether
 * the sampler is armed and this thread is a guest thread. */
static inline int hp_gs_unblock_sigusr1(void)
{
    sigset_t set, old;
    sigemptyset(&set);
    sigaddset(&set, SIGUSR1);
    if (pthread_sigmask(SIG_UNBLOCK, &set, &old) != 0)
        return -1;
    return sigismember(&old, SIGUSR1) == 1 ? 1 : 0;
}

/* Window verdict for the delivery proof. zero_windows counts
 * consecutive sent>0/samples==0 windows BEFORE this one.
 *  CONFIRMED: samples arrived; snapshot rebuilds may proceed.
 *  NO_DATA:   nothing was sent (all guest threads idle/absent);
 *             proves nothing either way, keep waiting.
 *  WARN:      first dead window; log loudly, keep signalling,
 *             still no snapshot rebuild.
 *  STOP:      second consecutive dead window; the handler is
 *             not running on guest threads, stop the sampler
 *             instead of paying pthread_kill + snapshot cost. */
enum {
    HP_GS_VERDICT_CONFIRMED = 0,
    HP_GS_VERDICT_NO_DATA = 1,
    HP_GS_VERDICT_WARN = 2,
    HP_GS_VERDICT_STOP = 3
};
static inline int hp_gs_window_verdict(uint64_t sent, uint64_t samples,
                                       int zero_windows_before)
{
    if (samples > 0)
        return HP_GS_VERDICT_CONFIRMED;
    if (sent == 0)
        return HP_GS_VERDICT_NO_DATA;
    return zero_windows_before >= 1 ? HP_GS_VERDICT_STOP
                                    : HP_GS_VERDICT_WARN;
}

/* ---- sampler v2: symbol-level split of the host_libc lump ----
 * v1 classified a host PC only by executable-mapping path, so
 * "host_libc=65.6%" mixed threads parked in futex/cond_wait with
 * threads doing memcpy/malloc work. v2 keeps the handler exactly
 * as async-signal-safe as v1 (it only counts raw host PCs in a
 * fixed atomic table for HP_GS_LIBC / HP_GS_MAIN / HP_GS_OTHER
 * samples); symbol resolution (dladdr) and the classification
 * below run later, in the sampler thread at dump time. Nothing
 * here allocates, locks or does IO, so it is host-testable.
 *
 * Categories are a separate enum (v1 bucket values above are log
 * contract and never renumber). WAIT is only assigned from known
 * blocking-wrapper symbol names; a PC inside such a wrapper is
 * almost always the blocking syscall itself (the wrapper body is
 * a few instructions), which is the same reasoning that makes
 * wall-clock sampling of futex meaningful. Unknown libc symbols
 * stay LIBC_OTHER -- never guessed into wait/work. */
enum {
    HP_GS2_GUEST = 0,
    HP_GS2_DXVK = 1,
    HP_GS2_DRIVER = 2,
    HP_GS2_RUNTIME = 3,    /* libmain.so HLE (v1 HP_GS_MAIN) */
    HP_GS2_WAIT = 4,       /* futex/cond_wait/poll/sleep/blocking IO */
    HP_GS2_LIBC_WORK = 5,  /* memcpy/malloc/... real CPU work */
    HP_GS2_LIBC_LOCK = 6,  /* mutex/rwlock/spin acquisition */
    HP_GS2_LIBC_OTHER = 7, /* libc, symbol unknown or unclassified */
    HP_GS2_OTHER = 8,
    HP_GS2_NO_INDEX = 9,
    HP_GS2_NCAT = 10
};

static inline int hp_gs_v2_from_kind(int kind)
{
    switch (kind) {
    case HP_GS_GUEST: return HP_GS2_GUEST;
    case HP_GS_DXVK: return HP_GS2_DXVK;
    case HP_GS_DRIVER: return HP_GS2_DRIVER;
    case HP_GS_MAIN: return HP_GS2_RUNTIME;
    case HP_GS_LIBC: return HP_GS2_LIBC_OTHER;
    case HP_GS_NO_INDEX: return HP_GS2_NO_INDEX;
    default: return HP_GS2_OTHER;
    }
}

/* Executable-mapping path -> v1 kind. Moved here from
 * hp_guest_sample.c (same rules) so it is host-testable and the
 * dump-time dladdr module path uses identical classification. */
static inline uint32_t hp_gs_classify_path(const char *path)
{
    if (!path)
        return HP_GS_OTHER;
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

static inline int hp_gs_sym_prefix(const char *sym, const char *prefix)
{
    size_t n = strlen(prefix);
    return strncmp(sym, prefix, n) == 0;
}

/* Classify one resolved host symbol. Only HP_GS_LIBC samples are
 * refined by name; every other module keeps its range category
 * (a memcpy-shaped name inside DXVK is DXVK time, not libc work,
 * and driver-internal waits stay DRIVER -- only known libc
 * blocking wrappers earn WAIT). sym may be NULL (dladdr found no
 * symbol): LIBC_OTHER, visibly unresolved, never guessed. */
static inline int hp_gs_classify_symbol(int module_kind, const char *sym)
{
    if (module_kind != HP_GS_LIBC)
        return hp_gs_v2_from_kind(module_kind);
    if (!sym || !*sym)
        return HP_GS2_LIBC_OTHER;
    /* bionic internals carry leading underscores
     * (__pthread_cond_wait, __futex_wait_ex, __memcpy_aarch64). */
    const char *s = sym;
    while (*s == '_')
        s++;
    /* WAIT first: pthread_cond_wait and clock_nanosleep must win
     * over the lock/work patterns below (clock_* contains
     * "lock" as a substring -- substring lock matching would be
     * a bug, so lock uses prefixes/exact names only). */
    if (strstr(s, "futex")) /* futex wait wrappers; wake is work */
        return strstr(s, "wake") ? HP_GS2_LIBC_OTHER : HP_GS2_WAIT;
    if (hp_gs_sym_prefix(s, "pthread_cond_") && strstr(s, "wait"))
        return HP_GS2_WAIT;
    if (strstr(s, "condition_variable") && strstr(s, "wait"))
        return HP_GS2_WAIT; /* libc++ std::condition_variable */
    static const char *const wait_names[] = {
        "ppoll", "poll", "epoll_wait", "epoll_pwait", "epoll_pwait2",
        "select", "pselect", "nanosleep", "clock_nanosleep",
        "sigsuspend", "pause", "sleep", "usleep",
        "sem_wait", "sem_timedwait", "sem_clockwait",
        /* Blocking IO wrappers: the wrapper is a bare syscall
         * stub, so a wall-clock sample inside it is the thread
         * parked in the kernel, not copying data. */
        "read", "write", "readv", "writev", "pread64", "pwrite64",
        "recv", "recvfrom", "recvmsg", "send", "sendto", "sendmsg",
    };
    for (size_t i = 0; i < sizeof wait_names / sizeof wait_names[0]; i++)
        if (!strcmp(s, wait_names[i]))
            return HP_GS2_WAIT;
    if (!strcmp(s, "read_chk") || !strcmp(s, "write_chk"))
        return HP_GS2_WAIT; /* __read_chk after underscore strip */
    /* Trylock never blocks: a sample inside it is a quick
     * attempt (usually the uncontended fast path), not lock
     * waiting, so it must not fall into LIBC_LOCK below via the
     * "lock" substring (pthread_mutex_trylock,
     * pthread_rwlock_tryrdlock/trywrlock, libc++ try_lock). */
    if (strstr(s, "trylock") || strstr(s, "tryrdlock") ||
        strstr(s, "trywrlock") || strstr(s, "try_lock"))
        return HP_GS2_LIBC_OTHER;
    /* LOCK: acquisition/contended paths, own category so lock
     * waiting is not silently folded into either wait or work. */
    if ((hp_gs_sym_prefix(s, "pthread_mutex_") ||
         hp_gs_sym_prefix(s, "pthread_rwlock_") ||
         hp_gs_sym_prefix(s, "pthread_spin_")) &&
        strstr(s, "lock") && !strstr(s, "unlock"))
        return HP_GS2_LIBC_LOCK;
    if (!strcmp(s, "cxa_guard_acquire")) /* __cxa_guard_acquire */
        return HP_GS2_LIBC_LOCK;
    if (((strstr(s, "mutex") && strstr(s, "lock")) ||
         strstr(s, "unique_lock") || strstr(s, "lock_guard")) &&
        !strstr(s, "unlock"))
        return HP_GS2_LIBC_LOCK; /* libc++ mangled names */
    /* WORK: memory/string/allocator CPU work. Prefix match
     * covers IFUNC/NEON variants (memcpy_aarch64_simd etc). */
    static const char *const work_prefixes[] = {
        "memcpy", "memmove", "memset", "memchr", "memcmp",
        "malloc", "calloc", "realloc", "free", "aligned_alloc",
        "posix_memalign", "memalign", "strdup",
        "strlen", "strcpy", "strncpy", "strcat", "strncat",
        "strcmp", "strncmp", "strchr", "strrchr", "strstr",
    };
    for (size_t i = 0; i < sizeof work_prefixes / sizeof work_prefixes[0]; i++)
        if (hp_gs_sym_prefix(s, work_prefixes[i]))
            return HP_GS2_LIBC_WORK;
    if (hp_gs_sym_prefix(sym, "_Znw") || hp_gs_sym_prefix(sym, "_Zna") ||
        hp_gs_sym_prefix(sym, "_Zdl") || hp_gs_sym_prefix(sym, "_Zda"))
        return HP_GS2_LIBC_WORK; /* operator new/delete (libc++) */
    return HP_GS2_LIBC_OTHER;
}

/* 10119 (Zezé): split of the cat_libc_other lump by family, for the
 * hosttop lines ONLY. The v2 category totals above are untouched
 * (log contract): every LIBC_OTHER sample keeps its category and
 * just gets a family tag on the hosttop line ("cat=libc_other fam=futex").
 * Log 10118 showed the lump is ~10% of all samples and the hosttop
 * only named ~0.5 ms/f of it (pread, sigsetjmp, linker offsets):
 * the rest is libc+0xec14c, an unexported libc PC that only the
 * sample's LR (who called it) can attribute. Families, in order:
 *  - futex:  futex_wake/broadcast/requeue/pi (never the wait ops,
 *            those are WAIT before reaching here);
 *  - pthread: any other pthread_/sem_/cnd_ name (create, join,
 *            cond_signal/broadcast, mutex_unlock, trylock, keys...);
 *  - mem:    reallocarray, str and mem prefixed names, bzero, bcopy,
 *            C++ new/delete (operator new/delete stay WORK above
 *            when they match);
 *  - sys:    syscall()/prctl/ioctl/fcntl/close/gettid/open/dup
 *            and friends, the short kernel crossings;
 *  - loader: linker64/libdl names;
 *  - off:    everything else, including a symbol unknown by name
 *            (libc+0x offsets, unresolved) -- not guessed. */
enum {
    HP_GS_FAM_FUTEX = 0,
    HP_GS_FAM_PTHREAD = 1,
    HP_GS_FAM_MEM = 2,
    HP_GS_FAM_SYS = 3,
    HP_GS_FAM_LOADER = 4,
    HP_GS_FAM_OFF = 5,
    HP_GS_FAM_N = 6
};
static inline const char *hp_gs_fam_name(int fam)
{
    switch (fam) {
    case HP_GS_FAM_FUTEX: return "futex";
    case HP_GS_FAM_PTHREAD: return "pthread";
    case HP_GS_FAM_MEM: return "mem";
    case HP_GS_FAM_SYS: return "sys";
    case HP_GS_FAM_LOADER: return "loader";
    default: return "off";
    }
}
/* sym is the raw dladdr name (NULL/unknown -> off), mod the module
 * basename ("libc.so", "libc++_shared.so", "linker64"...). Only called
 * for samples already classified HP_GS2_LIBC_OTHER. */
static inline int hp_gs_other_family(const char *sym, const char *mod)
{
    if (mod && (strstr(mod, "linker") || strstr(mod, "libdl")))
        return HP_GS_FAM_LOADER;
    if (!sym || !*sym)
        return HP_GS_FAM_OFF;
    const char *s = sym;
    while (*s == '_')
        s++;
    if (strstr(s, "futex"))
        return HP_GS_FAM_FUTEX;
    if (hp_gs_sym_prefix(s, "pthread_") || hp_gs_sym_prefix(s, "sem_") ||
        hp_gs_sym_prefix(s, "cnd_"))
        return HP_GS_FAM_PTHREAD;
    static const char *const mem_prefixes[] = {
        "mem", "str", "bzero", "bcopy", "reallocarray", "aligned_alloc",
        "posix_memalign", "memalign", "operator new", "operator delete",
    };
    for (size_t i = 0; i < sizeof mem_prefixes / sizeof mem_prefixes[0]; i++)
        if (hp_gs_sym_prefix(s, mem_prefixes[i]))
            return HP_GS_FAM_MEM;
    if (hp_gs_sym_prefix(sym, "_Zn") || hp_gs_sym_prefix(sym, "_Zd"))
        return HP_GS_FAM_MEM; /* libc++ operator new/delete, other forms */
    static const char *const sys_prefixes[] = {
        "syscall", "prctl", "ioctl", "fcntl", "close", "open", "dup",
        "gettid", "setsockopt", "getsockopt", "eventfd",
        "pipe", "socket", "mmap", "munmap", "mprotect",
    };
    for (size_t i = 0; i < sizeof sys_prefixes / sizeof sys_prefixes[0]; i++)
        if (hp_gs_sym_prefix(s, sys_prefixes[i]))
            return HP_GS_FAM_SYS;
    return HP_GS_FAM_OFF;
}

/* Parse utime/stime (fields 14/15, clock ticks) from a
 * /proc/<pid>/stat or /proc/self/task/<tid>/stat line. comm may
 * contain spaces and parentheses, so parsing starts after the
 * LAST ')': the next token is field 3 (state), making utime
 * token 11 and stime token 12 after comm. Returns 1 on success.
 * Used by the sampler thread only (never the handler) to split
 * real CPU time from wall-clock waiting per window. */
static inline int hp_gs_parse_stat_cpu(const char *buf,
                                       uint64_t *utime_out,
                                       uint64_t *stime_out)
{
    if (!buf)
        return 0;
    const char *p = strrchr(buf, ')');
    if (!p)
        return 0;
    p++;
    uint64_t vals[2] = { 0, 0 };
    for (int tok = 0; tok <= 12; tok++) {
        while (*p == ' ')
            p++;
        if (!*p)
            return 0;
        if (tok == 11 || tok == 12) {
            char *end = NULL;
            unsigned long long v = strtoull(p, &end, 10);
            if (end == p)
                return 0;
            vals[tok - 11] = (uint64_t)v;
            p = end;
        } else {
            while (*p && *p != ' ')
                p++;
        }
    }
    if (utime_out)
        *utime_out = vals[0];
    if (stime_out)
        *stime_out = vals[1];
    return 1;
}

/* ---- sampler v2: per-series CPU-time validity ----
 * One snapshot per window boundary. Each series (whole process,
 * guest main thread, guest tids) carries its OWN validity: a
 * series whose stat read failed in either snapshot, whose main
 * tid is absent from the registered set, or whose ticks went
 * backwards (tid reuse) yields -1.0 for that series only --
 * never a fake 0.00, and never a delta against an unread 0
 * (which would count the thread's whole lifetime ticks as one
 * window). The other series stay usable.
 *
 * Guest churn design (chosen, conservative): the guest delta is
 * summed only over tids present AND successfully read in BOTH
 * snapshots (the intersection). A tid that enters, leaves, or
 * fails to read on either side contributes to neither side, so
 * its lifetime ticks can never leak into the delta. The price
 * is that under churn cpu_guest_cores is the busy cores of that
 * common subset -- a lower bound on all guest threads, not the
 * exact total; cpu_proc_cores stays exact for the process. If
 * no tid is common to both snapshots the guest series is
 * unusable (-1.0), except when both snapshots saw zero guest
 * tids, where 0.0 is genuinely true. Duplicate tids in a
 * snapshot (registry corruption) also invalidate the series. */
#define HP_GS_CPU_MAX_TIDS 256
typedef struct {
    long tid;
    uint64_t ticks; /* utime+stime, meaningful only when valid */
    int valid;      /* this tid's stat read ok in this snapshot */
} hp_gs_cpu_tid_t;
typedef struct {
    uint64_t proc_ticks;
    int proc_valid;  /* /proc/self/stat read ok */
    long main_tid;   /* 0 = unknown */
    uint64_t main_ticks;
    int main_valid;  /* main tid in the set AND its stat read ok */
    hp_gs_cpu_tid_t tids[HP_GS_CPU_MAX_TIDS];
    int n_tids;      /* registered guest tids seen (<= MAX) */
    int missing;     /* of those, stat reads that failed */
} hp_gs_cpu_snapshot_t;

/* Average busy cores for one tick series; -1.0 when either end
 * is invalid, ticks went backwards, or dt/tck are unusable. */
static inline double hp_gs_cpu_cores(uint64_t prev_ticks,
                                     uint64_t now_ticks,
                                     int prev_valid, int now_valid,
                                     uint64_t dt_ns, long tck)
{
    if (!prev_valid || !now_valid || !dt_ns || tck <= 0 ||
        now_ticks < prev_ticks)
        return -1.0;
    return (double)(now_ticks - prev_ticks) / (double)tck /
           ((double)dt_ns / 1e9);
}

static inline double hp_gs_cpu_proc_cores(
    const hp_gs_cpu_snapshot_t *prev, const hp_gs_cpu_snapshot_t *now,
    uint64_t dt_ns, long tck)
{
    if (!prev || !now)
        return -1.0;
    return hp_gs_cpu_cores(prev->proc_ticks, now->proc_ticks,
                           prev->proc_valid, now->proc_valid,
                           dt_ns, tck);
}

static inline double hp_gs_cpu_main_cores(
    const hp_gs_cpu_snapshot_t *prev, const hp_gs_cpu_snapshot_t *now,
    uint64_t dt_ns, long tck)
{
    if (!prev || !now || !prev->main_tid ||
        prev->main_tid != now->main_tid)
        return -1.0;
    return hp_gs_cpu_cores(prev->main_ticks, now->main_ticks,
                           prev->main_valid, now->main_valid,
                           dt_ns, tck);
}

static inline double hp_gs_cpu_guest_cores(
    const hp_gs_cpu_snapshot_t *prev, const hp_gs_cpu_snapshot_t *now,
    uint64_t dt_ns, long tck)
{
    if (!prev || !now || !dt_ns || tck <= 0 ||
        prev->n_tids < 0 || prev->n_tids > HP_GS_CPU_MAX_TIDS ||
        now->n_tids < 0 || now->n_tids > HP_GS_CPU_MAX_TIDS)
        return -1.0;
    for (int side = 0; side < 2; side++) {
        const hp_gs_cpu_snapshot_t *s = side ? now : prev;
        for (int i = 0; i < s->n_tids; i++)
            for (int j = i + 1; j < s->n_tids; j++)
                if (s->tids[i].tid == s->tids[j].tid)
                    return -1.0; /* duplicate tid: do not guess */
    }
    uint64_t delta = 0;
    int common = 0;
    for (int i = 0; i < now->n_tids; i++) {
        if (!now->tids[i].valid)
            continue;
        for (int j = 0; j < prev->n_tids; j++) {
            if (!prev->tids[j].valid ||
                prev->tids[j].tid != now->tids[i].tid)
                continue;
            if (now->tids[i].ticks < prev->tids[j].ticks)
                return -1.0; /* tid reuse / backwards: unusable */
            delta += now->tids[i].ticks - prev->tids[j].ticks;
            common++;
            break;
        }
    }
    if (!common)
        return prev->n_tids == 0 && now->n_tids == 0 ? 0.0 : -1.0;
    return (double)delta / (double)tck / ((double)dt_ns / 1e9);
}


/* ---- sampler v2 fix: generic syscall() stub samples ----
 * Bionic's inline __futex (libc/private/bionic_futex.h) and the
 * runtime's raw waits (k32_sync.c syscall(SYS_futex,...)) both
 * park inside libc's generic syscall() stub, whose symbol name
 * alone classified as HP_GS2_LIBC_OTHER: every futex wait was
 * counted as libc work. The handler now recognises the stub by
 * address range (resolved once at start via dladdr of syscall
 * itself) and reads the syscall number / futex op from the
 * ucontext registers (aarch64 x8/x1 at the svc). Only a futex
 * WAIT/WAIT_BITSET (private or not) earns HP_GS2_WAIT; every
 * other syscall through the stub stays HP_GS2_LIBC_OTHER, but
 * is aggregated by number in the dump so it is visible instead
 * of silently lumped. Name-only classification of "syscall"
 * deliberately stays LIBC_OTHER: without nr/op it cannot be
 * told apart from syscall(getpid). nr_futex is passed in
 * (SYS_futex at the call site) so this stays host-testable. */
static inline int hp_gs_syscall_is_futex_wait(uint64_t nr,
                                              uint64_t nr_futex,
                                              uint64_t op)
{
    if (nr != nr_futex)
        return 0;
    /* FUTEX_PRIVATE_FLAG=128, FUTEX_CLOCK_REALTIME=256;
     * FUTEX_WAIT=0, FUTEX_WAIT_BITSET=9.
     * Wake/requeue/etc. are quick syscalls, not waiting. */
    uint64_t cmd = op & ~(128ull | 256ull);
    return cmd == 0 || cmd == 9;
}
static inline int hp_gs_classify_syscall(uint64_t nr, uint64_t nr_futex,
                                         uint64_t op)
{
    return hp_gs_syscall_is_futex_wait(nr, nr_futex, op)
               ? HP_GS2_WAIT : HP_GS2_LIBC_OTHER;
}
/* Futex ops that are NOT waits (wake, requeue, pi) are quick syscalls
 * but still show up as cat_libc_other; the 16:41 log had 11-13% of all
 * samples there from nr=98 non-wait alone (Zezé). Classify the op for a
 * small per-window counter so the dump says which op dominates instead
 * of one "futex wake/other" lump. cmd = op without PRIVATE (128) and
 * CLOCK_REALTIME (256). Pure, host-tested. */
/* Codes from linux/futex.h (lulu review: the first draft had 4/5/6/10
 * wrong; verified against /usr/include/linux/futex.h):
 * 1 WAKE, 3 REQUEUE, 4 CMP_REQUEUE, 5 WAKE_OP, 6 LOCK_PI,
 * 7 UNLOCK_PI, 8 TRYLOCK_PI, 10 WAKE_BITSET, 11 WAIT_REQUEUE_PI,
 * 12 CMP_REQUEUE_PI, 13 LOCK_PI2. 0 WAIT and 9 WAIT_BITSET are the
 * wait ops (never reach this classifier). 2 FD is gone/other. */
enum {
    HP_GS_FUTEX_OP_WAKE = 0,
    HP_GS_FUTEX_OP_REQUEUE = 1,
    HP_GS_FUTEX_OP_CMP_REQUEUE = 2,
    HP_GS_FUTEX_OP_WAKE_OP = 3,
    HP_GS_FUTEX_OP_WAKE_BITSET = 4,
    HP_GS_FUTEX_OP_PI = 5,
    HP_GS_FUTEX_OP_OTHER = 6,
    HP_GS_FUTEX_OP_N = 7
};
static inline int hp_gs_futex_op_class(uint64_t op)
{
    uint64_t cmd = op & ~(128ull | 256ull);
    switch (cmd) {
    case 1: return HP_GS_FUTEX_OP_WAKE;
    case 3: return HP_GS_FUTEX_OP_REQUEUE;
    case 4: return HP_GS_FUTEX_OP_CMP_REQUEUE;
    case 5: return HP_GS_FUTEX_OP_WAKE_OP;
    case 10: return HP_GS_FUTEX_OP_WAKE_BITSET;
    case 6: case 7: case 8: case 11: case 12: case 13:
        return HP_GS_FUTEX_OP_PI;
    default: return HP_GS_FUTEX_OP_OTHER;
    }
}

/* ---- sampler v2: per-thread CPU table parsing ----
 * Once per window (never per frame, never in the handler) the
 * sampler scans /proc/self/task/ so host threads it never
 * signals (DXVK cs/submit, driver, SDL) also get real CPU-time
 * attribution. Pure parsers, host-testable. */
typedef struct {
    char comm[64];
    uint64_t utime_ticks; /* stat field 14 */
    uint64_t stime_ticks; /* stat field 15 */
    long processor;       /* stat field 39, -1 when absent */
} hp_gs_stat_thread_t;

/* comm may contain spaces/parens: it is between the FIRST '('
 * and the LAST ')'. After that, token 0 is field 3 (state), so
 * utime/stime are tokens 11/12 and processor (field 39) is
 * token 36. Returns 1 when utime/stime parsed (processor is
 * best-effort). comm is copied with spaces -> '_' so log lines
 * stay single-token parseable. */
static inline int hp_gs_parse_stat_thread(const char *buf,
                                          hp_gs_stat_thread_t *out)
{
    if (!buf || !out)
        return 0;
    memset(out, 0, sizeof *out);
    out->processor = -1;
    const char *open = strchr(buf, '(');
    const char *close = strrchr(buf, ')');
    if (!open || !close || close <= open)
        return 0;
    size_t clen = (size_t)(close - open - 1);
    if (clen >= sizeof out->comm)
        clen = sizeof out->comm - 1;
    memcpy(out->comm, open + 1, clen);
    out->comm[clen] = 0;
    for (size_t i = 0; i < clen; i++)
        if (out->comm[i] == ' ' || out->comm[i] == '\t')
            out->comm[i] = '_';
    const char *p = close + 1;
    int have_cpu = 0;
    for (int tok = 0; tok <= 36; tok++) {
        while (*p == ' ')
            p++;
        if (!*p)
            break;
        if (tok == 11 || tok == 12 || tok == 36) {
            char *end = NULL;
            long long v = strtoll(p, &end, 10);
            if (end == p)
                return 0;
            if (tok == 11)
                out->utime_ticks = (uint64_t)v;
            else if (tok == 12) {
                out->stime_ticks = (uint64_t)v;
                have_cpu = 1;
            } else
                out->processor = (long)v;
            p = end;
        } else {
            while (*p && *p != ' ')
                p++;
        }
    }
    return have_cpu;
}

typedef struct {
    char cpus_allowed[32]; /* Cpus_allowed_list, e.g. "0-7" */
    uint64_t vol_ctxt;     /* voluntary_ctxt_switches */
    uint64_t invol_ctxt;   /* nonvoluntary_ctxt_switches */
    int have_vol, have_invol;
} hp_gs_status_thread_t;

/* Parse the three fields wanted from /proc/<tid>/status text.
 * Returns count of fields found (0..3). */
static inline int hp_gs_parse_status_thread(const char *buf,
                                            hp_gs_status_thread_t *out)
{
    if (!buf || !out)
        return 0;
    memset(out, 0, sizeof *out);
    int found = 0;
    const char *p = buf;
    while (*p) {
        const char *eol = strchr(p, '\n');
        size_t len = eol ? (size_t)(eol - p) : strlen(p);
        char line[128];
        if (len >= sizeof line)
            len = sizeof line - 1;
        memcpy(line, p, len);
        line[len] = 0;
        if (!strncmp(line, "Cpus_allowed_list:", 18)) {
            const char *v = line + 18;
            while (*v == ' ' || *v == '\t')
                v++;
            size_t vl = strlen(v);
            if (vl >= sizeof out->cpus_allowed)
                vl = sizeof out->cpus_allowed - 1;
            memcpy(out->cpus_allowed, v, vl);
            out->cpus_allowed[vl] = 0;
            found++;
        } else if (!strncmp(line, "voluntary_ctxt_switches:", 24)) {
            out->vol_ctxt = strtoull(line + 24, NULL, 10);
            out->have_vol = 1;
            found++;
        } else if (!strncmp(line, "nonvoluntary_ctxt_switches:", 27)) {
            out->invol_ctxt = strtoull(line + 27, NULL, 10);
            out->have_invol = 1;
            found++;
        }
        if (!eol)
            break;
        p = eol + 1;
    }
    return found;
}

/* /proc/<tid>/schedstat: "<cpu ns> <runqueue wait ns> <slices>".
 * Returns 1 when both ns fields parsed. */
static inline int hp_gs_parse_schedstat(const char *buf,
                                        uint64_t *cpu_ns_out,
                                        uint64_t *wait_ns_out)
{
    if (!buf)
        return 0;
    char *end = NULL;
    unsigned long long cpu = strtoull(buf, &end, 10);
    if (end == buf)
        return 0;
    const char *p = end;
    unsigned long long wait = strtoull(p, &end, 10);
    if (end == p)
        return 0;
    if (cpu_ns_out)
        *cpu_ns_out = (uint64_t)cpu;
    if (wait_ns_out)
        *wait_ns_out = (uint64_t)wait;
    return 1;
}

/* Per-registered-thread signal accounting (main_samples=0 hunt):
 * core.c counts, per guest thread and per window, how often the
 * sampler signalled it vs skipped it as idle (with the import
 * name that caused the last skip). Snapshot-and-reset under the
 * registry mutex; sampler merges handler_hits/mask_blocked from
 * its own tid table. Measurement only -- policy unchanged. */
typedef struct {
    long tid;
    uint64_t signaled;
    uint64_t skipped_idle;
    const char *idle_import; /* last idle import seen, or NULL */
    int is_main;
} hp_gs_thread_stat_t;

/* core.c hooks (thread registry lives there). */
int w64_guest_sample_signal_all(int sig, int *skipped_idle_out);
long w64_guest_sample_main_tid(void);
/* Copy host tids of currently registered guest threads (the same
 * set signal_all signals). Sampler thread only; returns count
 * copied (<= cap). Lets the sampler read per-thread CPU time
 * from /proc/self/task/<tid>/stat once per window. */
int w64_guest_sample_tids(long *out, int cap);
/* Snapshot per-thread signaled/skipped_idle counters and reset
 * them for the next window. Sampler thread only. */
int w64_guest_sample_thread_stats(hp_gs_thread_stat_t *out, int cap);

/* ---- mapa do peso (10112): last-window snapshot for the
 * superlog summary block. The sampler thread publishes this at
 * each window dump (plain struct copy under a mutex, once per
 * 150 presents; the signal handler never touches it); the
 * superlog thread reads it for the copyable MAPA_DO_PESO block.
 * est_thread_ms = samples * period (one hit ~ one period of one
 * thread; idle-skip/delivery loss make it approximate, labelled
 * est_ in every dump). Session category totals are exact sample
 * sums; per-function session totals are NOT kept (tables clear
 * each window), so top[] is last-window only and labelled so. */
#define HP_GS_MAP_TOP 10
#define HP_GS_MAP_HOSTTOP 5
typedef struct {
    uint64_t addr;
    uint64_t rva;     /* 29a: addr - exe base (0 when base unknown) */
    uint32_t size;
    uint64_t n;
    uint64_t main_n;
    double pct;       /* of all samples in the window */
    double pct_guest; /* of guest-bucket samples */
    double est_thread_ms;
} hp_gs_map_top_t;
typedef struct {
    char sym[64];
    char mod[48];
    int cat; /* HP_GS2_* */
    uint64_t n;
    uint64_t main_n;
    double pct;
    double est_thread_ms;
} hp_gs_map_hosttop_t;
typedef struct {
    int valid; /* 0 until the first window dump publishes */
    uint64_t windows;
    unsigned long frames;
    double dt_ms;
    double period_ms;
    uint64_t samples;
    uint64_t sent;
    uint64_t skipped_idle;
    double cat_pct[HP_GS2_NCAT]; /* v2 categories, last window */
    uint64_t sess_samples;
    uint64_t sess_bucket[HP_GS_NKIND]; /* v1 buckets, session sum */
    int ntop;
    hp_gs_map_top_t top[HP_GS_MAP_TOP];
    int nhosttop;
    hp_gs_map_hosttop_t hosttop[HP_GS_MAP_HOSTTOP];
} hp_gs_map_t;

/* Copy the last published snapshot. Returns 1 when valid. */
int hp_gs_map_snapshot(hp_gs_map_t *out);

/* hp_guest_sample.c entry: call once from w64_run_entry before the
 * guest entry runs. No-op unless HP_GUEST_SAMPLE=1 exactly. */
void hp_guest_sample_start(void);

/* Called from w64_thread_attach for every guest thread. No-op
 * unless the sampler handler is installed (armed); then unblocks
 * SIGUSR1 on the calling guest thread and counts how many were
 * blocked (telemetry in the [guest-sample] dump). */
void hp_guest_sample_unblock_self(void);

/* Note the calling thread as a present-submit thread (native_call.c
 * NK_PRESENT, once per thread). No-op when the sampler is off. */
void hp_gs_note_present_tid(long tid);
#ifdef __cplusplus
}
#endif

#endif /* HP_GUEST_SAMPLE_H */
