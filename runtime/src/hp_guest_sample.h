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
 *
 * Dump: every 150 presents (same cadence as [spike-prof]; 30 s
 * fallback when presents stall), one [guest-sample] summary line
 * plus top-30 function lines. Percentages are of active samples
 * (signals sent to non-idle guest threads). DXVK's own render
 * thread is not a guest thread and is NOT sampled; DXVK time shows
 * only where a guest thread is inside a COM call (host_dxvk).
 *
 * This header holds the pure, host-testable logic; the sampler
 * thread/handler live in hp_guest_sample.c, thread registry hooks
 * in core.c. It never touches resolution, swapchain,
 * ResizeBuffers or the game executable.
 */
#ifndef HP_GUEST_SAMPLE_H
#define HP_GUEST_SAMPLE_H

#include <stdatomic.h>
#include <stdint.h>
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

/* core.c hooks (thread registry lives there). */
int w64_guest_sample_signal_all(int sig, int *skipped_idle_out);
long w64_guest_sample_main_tid(void);

/* hp_guest_sample.c entry: call once from w64_run_entry before the
 * guest entry runs. No-op unless HP_GUEST_SAMPLE=1 exactly. */
void hp_guest_sample_start(void);

#ifdef __cplusplus
}
#endif

#endif /* HP_GUEST_SAMPLE_H */
