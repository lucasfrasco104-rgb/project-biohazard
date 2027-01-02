/*
 * hp_superlog.h - "super log" de otimizacao (medicao completa, opt-in).
 *
 * Why: the 10102 phone log proved the heavy window is guest CPU +
 * runtime/dispatch (cpu_other 92.5%, sampler guest 41.9% + runtime
 * 20.4%, wait 26.6%), but the existing lines cannot answer the next
 * questions: how many guest->host boundary exits per window and by
 * which import, fast vs slow path share, COM calls by kind
 * (draw/dispatch/map/...), JIT compiles/cache per window, memory /
 * faults / thermal / freq per window, thread-role CPU + runqueue
 * wait sums. This module adds ONLY new [superlog] lines; no existing
 * line format changes.
 *
 * Gating: rides the launcher perf_log toggle. Re7Activity exports
 * HP_SUPERLOG=1/0 with perf_log (same opt-in as HP_GUEST_SAMPLE /
 * W64_PROF); debug.re7recomp.env HP_SUPERLOG=0 always wins (it is
 * applied after the Java exports). When HP_SUPERLOG is unset the
 * fallback is HP_GUEST_SAMPLE=1 exactly, so a bisect session that
 * only sets the sampler env also gets the super log. Off = the
 * producer sites pay one volatile load + predictable branch (same
 * pattern as g_w64_prof_enabled), no thread, no counters touched.
 *
 * Producers (hot paths, relaxed atomics only, no alloc/lock/IO):
 *  - se_dispatch_bridge (w64_jit.c): boundary category + import slot
 *    counts; 1-in-1024 calls per thread are timed (two monotonic
 *    clock reads on that call only) so per-category and per-import
 *    sampled time is measurable without timing every exit. Sampled
 *    durations include nested boundary calls and real waits (a
 *    sampled WaitForSingleObject sleep is boundary time, labelled
 *    as such in the dump).
 *  - w64_native_call / w64_native_call_fast_r (native_call.c): COM
 *    calls by kind bucket. Draw/dispatch/map/... subclasses are
 *    encoded in the high byte of the classify kind (base kind in
 *    the low byte, unchanged semantics) and only classified that
 *    way when the super log is on (gfx/hp_d3d11.cpp).
 * Everything else (JIT stats, /proc, sysfs, thread roles) is read
 * once per 150-present window by the superlog thread in
 * hp_superlog.c, never per frame.
 *
 * This header holds the pure, host-testable logic plus the inline
 * producers; it never touches resolution, swapchain, ResizeBuffers
 * or the game executable, and it does not change any default.
 */
#ifndef HP_SUPERLOG_H
#define HP_SUPERLOG_H

#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Env gate, one cached copy per TU (intentional, like
 * hp_spike_prof_on): the DXVK plugin (separate .so) and the main
 * library each resolve it from the same process env. */
static inline int hp_sl_env_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("HP_SUPERLOG");
        if (e && *e)
            on = atoi(e) != 0 ? 1 : 0;
        else {
            const char *g = getenv("HP_GUEST_SAMPLE");
            on = (g && !strcmp(g, "1")) ? 1 : 0;
        }
    }
    return on;
}

/* Boundary categories (se_dispatch_bridge outcomes). Values are
 * log-format contract; append, never renumber. */
enum {
    HP_SL_B_HLE_FAST = 0, /* sentinel import served by se_hle_fast */
    HP_SL_B_HLE_SLOW = 1, /* sentinel import via dispatch()/sync */
    HP_SL_B_COM_FAST = 2, /* native COM via w64_native_call_fast_r */
    HP_SL_B_SLOW = 3,     /* everything else via dispatch()/sync:
                             COM slow, guest thunk, unknown target */
    HP_SL_B_N = 4
};

/* COM kind subclasses, encoded as kind | (sub << 8) by
 * hp_native_classify when the super log is on. The low byte stays
 * the historic NK_* kind, so every existing switch keeps its exact
 * semantics; only the counter bucket reads the subclass. Dedup
 * bases 22..37 instead carry the vtable slot in the high byte
 * (10107, audit H1); the bucket ignores it for those bases. */
enum {
    HP_SL_SUB_NONE = 0,
    HP_SL_SUB_DRAW = 1,
    HP_SL_SUB_DISPATCH = 2,
    HP_SL_SUB_MAP = 3,
    HP_SL_SUB_UNMAP = 4,
    HP_SL_SUB_UPDATE = 5,
    HP_SL_SUB_COPY = 6,
    HP_SL_SUB_FLUSH = 7
};
#define HP_SL_KIND(base, sub) ((base) | ((sub) << 8))
#define HP_SL_KIND_BASE(kind) ((kind) & 0xFF)
#define HP_SL_KIND_SUB(kind) (((kind) >> 8) & 0xFF)

/* COM counter buckets. NK_* base values mirror native_call.c /
 * gfx/hp_d3d11.cpp (1 generic, 2 clear_dsv, 3/4 minlod, 5/6
 * present, 7..13 swapchain/fullscreen specials, 10 reg4, 11 reg8,
 * 16..21 desc, 40..49 trace/resource). */
enum {
    HP_SL_COM_GENERIC = 0,
    HP_SL_COM_REG4 = 1,
    HP_SL_COM_REG8 = 2,
    HP_SL_COM_DRAW = 3,
    HP_SL_COM_DISPATCH = 4,
    HP_SL_COM_MAP = 5,
    HP_SL_COM_UNMAP = 6,
    HP_SL_COM_UPDATE = 7,
    HP_SL_COM_COPY = 8,
    HP_SL_COM_FLUSH = 9,
    HP_SL_COM_PRESENT = 10,
    HP_SL_COM_DESC = 11,
    HP_SL_COM_SPECIAL = 12, /* clear/minlod/swapchain/fullscreen/
                               resource-create trace kinds */
    HP_SL_COM_N = 13
};

static inline int hp_sl_com_bucket(int kind)
{
    int base = HP_SL_KIND_BASE(kind);
    int sub = HP_SL_KIND_SUB(kind);
    /* Dedup bases: high byte is the vtable slot, not a subclass. */
    if ((base >= 22 && base <= 32) || base == 35 || base == 36)
        return HP_SL_COM_REG4;
    if (base == 33 || base == 34 || base == 37)
        return HP_SL_COM_REG8;
    switch (sub) {
    case HP_SL_SUB_DRAW: return HP_SL_COM_DRAW;
    case HP_SL_SUB_DISPATCH: return HP_SL_COM_DISPATCH;
    case HP_SL_SUB_MAP: return HP_SL_COM_MAP;
    case HP_SL_SUB_UNMAP: return HP_SL_COM_UNMAP;
    case HP_SL_SUB_UPDATE: return HP_SL_COM_UPDATE;
    case HP_SL_SUB_COPY: return HP_SL_COM_COPY;
    case HP_SL_SUB_FLUSH: return HP_SL_COM_FLUSH;
    default: break;
    }
    /* HP_D3DTRACE kinds carry the same information in the base:
     * 40 map, 41/42 update, 43..46 draws, 47..49 resource create. */
    if (base == 40) return HP_SL_COM_MAP;
    if (base == 41 || base == 42) return HP_SL_COM_UPDATE;
    if (base >= 43 && base <= 46) return HP_SL_COM_DRAW;
    if (base >= 47 && base <= 49) return HP_SL_COM_SPECIAL;
    if (base == 5 || base == 6) return HP_SL_COM_PRESENT;
    if (base >= 16 && base <= 21) return HP_SL_COM_DESC;
    if (base == 10) return HP_SL_COM_REG4;
    if (base == 11) return HP_SL_COM_REG8;
    if (base == 1) return HP_SL_COM_GENERIC;
    return HP_SL_COM_SPECIAL;
}

/* ---- producer counters (defined in hp_superlog.c, main library) --
 * C only: the DXVK plugin (C++) includes this header for the env
 * gate + kind subclass macros and never touches the counters
 * (separate .so, hidden visibility). */
#ifndef __cplusplus
extern volatile int g_hp_superlog_enabled;
extern _Atomic uint64_t g_hp_sl_boundary[HP_SL_B_N];
extern _Atomic uint64_t g_hp_sl_boundary_sampled_n[HP_SL_B_N];
extern _Atomic uint64_t g_hp_sl_boundary_sampled_ns[HP_SL_B_N];
extern _Atomic uint64_t g_hp_sl_com[HP_SL_COM_N];
/* Per-import-slot counts. 65536 mirrors W64_SENT_SLOTS (w64.h);
 * hp_superlog.c static-asserts the match. 3 x 512 KiB of BSS, only
 * touched while enabled. */
#define HP_SL_HLE_SLOTS 65536u
extern _Atomic uint64_t g_hp_sl_hle_slot[HP_SL_HLE_SLOTS];
extern _Atomic uint64_t g_hp_sl_hle_slot_sampled_n[HP_SL_HLE_SLOTS];
extern _Atomic uint64_t g_hp_sl_hle_slot_sampled_ns[HP_SL_HLE_SLOTS];
/* 10120 (secao 42): slow-branch-only per-slot counters, fed only when
 * cat == HP_SL_B_HLE_SLOW (sentinel import via dispatch()/sync). The
 * totals above mix fast and slow, so the slow imports had no name in
 * the log. Touched only on slow sentinel calls (~663/frame in the
 * heavy scene); nothing on the fast path. */
extern _Atomic uint64_t g_hp_sl_hleslow_slot[HP_SL_HLE_SLOTS];
extern _Atomic uint64_t g_hp_sl_hleslow_slot_sampled_n[HP_SL_HLE_SLOTS];
extern _Atomic uint64_t g_hp_sl_hleslow_slot_sampled_ns[HP_SL_HLE_SLOTS];
/* Bytes moved by the HLE fast memcpy/memmove/memset path only
 * (slow-path copies are not counted; the dump labels the scope). */
extern _Atomic uint64_t g_hp_sl_fast_mem_bytes;

static inline uint64_t hp_sl_now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* Sampling decision for one boundary call on this thread. Returns
 * the start timestamp when this call is the 1-in-1024 sample, else
 * 0. Caller must already have checked g_hp_superlog_enabled. The
 * TLS counter is per-TU; only w64_jit.c calls this. */
#define HP_SL_SAMPLE_MASK 1023u
/* 10113: out of line. The per-thread counter's TLSDESC resolver is
 * only needed when the superlog is ON; keeping the body out of the
 * inlines removes it from se_dispatch_bridge (default OFF path). */
static __attribute__((noinline, cold, unused)) uint64_t hp_sl_sample_begin(void)
{
    static __thread uint32_t n;
    return ((++n & HP_SL_SAMPLE_MASK) == 0) ? hp_sl_now_ns() : 0;
}

/* Count one boundary exit. slot = import slot for sentinel targets,
 * -1 otherwise. sample_t0 from hp_sl_sample_begin() (0 = unsampled).
 * Caller must already have checked g_hp_superlog_enabled. */
/* 10105: producer batching. Telemetry sessions run with the
 * superlog ON, so its per-boundary atomic fetch_adds (boundary
 * + slot + COM bucket, shared cache lines across guest
 * threads) taxed the FPS being measured. Counts now accumulate
 * in per-thread pendings (per-TU, like hp_sl_sample_begin) and
 * flush every 1024 notes; sampled timing stays immediate.
 * Dump totals lag by <1024 notes/thread -- the same documented
 * lag class as the JIT lookup counters. 10106: OPT-IN
 * (HP_SL_BATCH=1 exactly); unset/0 = per-call atomics exactly,
 * the 10104 behaviour -- the 10105 log gave no proof of lower
 * ms (sampled hle_fast_us median 0.70 -> 1.07 us, draws>700),
 * so batching does not stay default. */
static __attribute__((noinline, cold)) int hp_sl_batch_init(int *slot)
{
    const char *e = getenv("HP_SL_BATCH");
    /* exact "1", hp_sched_env_on semantics (this header is
     * also included from gfx C++ without hp_sched.h) */
    int want = e && e[0] == '1' && e[1] == '\0';
    int expected = -1;
    if (!__atomic_compare_exchange_n(slot, &expected, want, 0,
                                     __ATOMIC_RELAXED, __ATOMIC_RELAXED))
        return expected;
    return want;
}
static inline int hp_sl_batch_on(void)
{
    /* Process-wide immutable after first parse: a relaxed atomic load
     * (same cost as the old __thread load, but no TLSDESC resolver call
     * per access on Android). Builtins are valid in C and C++ (this
     * header is also included from gfx C++). */
    static int on = -1;
    int v = __atomic_load_n(&on, __ATOMIC_RELAXED);
    if (__builtin_expect(v < 0, 0))
        v = hp_sl_batch_init(&on);
    return v;
}
/* 10106 batch bodies live out of line: with HP_SL_BATCH unset (the
 * default) the hot inlines must not carry the per-thread pending
 * structs' TLSDESC resolvers nor the flush loops in their code. */
static __attribute__((noinline, cold, unused)) void hp_sl_boundary_note_batch(int cat, int64_t slot)
{
    static __thread struct {
        uint32_t cat[HP_SL_B_N];
        int64_t slot[2];
        uint32_t slot_n[2];
        uint32_t total;
    } p;
    p.cat[cat]++;
    if (slot >= 0 && slot < (int64_t)HP_SL_HLE_SLOTS) {
        if (p.slot[0] == slot) p.slot_n[0]++;
        else if (p.slot[1] == slot) p.slot_n[1]++;
        else {
            int v = p.slot_n[0] <= p.slot_n[1] ? 0 : 1;
            if (p.slot_n[v])
                atomic_fetch_add_explicit(
                    &g_hp_sl_hle_slot[p.slot[v]], p.slot_n[v],
                    memory_order_relaxed);
            p.slot[v] = slot;
            p.slot_n[v] = 1;
        }
    }
    if (++p.total >= 1024) {
        p.total = 0;
        for (int i = 0; i < HP_SL_B_N; i++)
            if (p.cat[i]) {
                atomic_fetch_add_explicit(&g_hp_sl_boundary[i],
                                          p.cat[i],
                                          memory_order_relaxed);
                p.cat[i] = 0;
            }
        for (int i = 0; i < 2; i++)
            if (p.slot_n[i]) {
                atomic_fetch_add_explicit(
                    &g_hp_sl_hle_slot[p.slot[i]], p.slot_n[i],
                    memory_order_relaxed);
                p.slot_n[i] = 0;
            }
    }
}
static __attribute__((noinline, cold, unused)) void hp_sl_boundary_note(int cat, int64_t slot,
                                       uint64_t sample_t0)
{
    if (cat < 0 || cat >= HP_SL_B_N)
        return;
    /* 10120 (secao 42): slow-only slot counter, before the batch
     * branch so it is exact with HP_SL_BATCH on or off. */
    int slow_slot = (cat == HP_SL_B_HLE_SLOW && slot >= 0 &&
                     slot < (int64_t)HP_SL_HLE_SLOTS);
    if (slow_slot)
        atomic_fetch_add_explicit(&g_hp_sl_hleslow_slot[slot], 1,
                                  memory_order_relaxed);
    if (hp_sl_batch_on()) {
        hp_sl_boundary_note_batch(cat, slot);
    } else {
        atomic_fetch_add_explicit(&g_hp_sl_boundary[cat], 1,
                                  memory_order_relaxed);
        if (slot >= 0 && slot < (int64_t)HP_SL_HLE_SLOTS)
            atomic_fetch_add_explicit(&g_hp_sl_hle_slot[slot], 1,
                                      memory_order_relaxed);
    }
    if (sample_t0) {
        uint64_t dt = hp_sl_now_ns() - sample_t0;
        atomic_fetch_add_explicit(&g_hp_sl_boundary_sampled_n[cat], 1,
                                  memory_order_relaxed);
        atomic_fetch_add_explicit(&g_hp_sl_boundary_sampled_ns[cat], dt,
                                  memory_order_relaxed);
        if (slot >= 0 && slot < (int64_t)HP_SL_HLE_SLOTS) {
            atomic_fetch_add_explicit(
                &g_hp_sl_hle_slot_sampled_n[slot], 1,
                memory_order_relaxed);
            atomic_fetch_add_explicit(
                &g_hp_sl_hle_slot_sampled_ns[slot], dt,
                memory_order_relaxed);
        }
        if (slow_slot) {
            atomic_fetch_add_explicit(
                &g_hp_sl_hleslow_slot_sampled_n[slot], 1,
                memory_order_relaxed);
            atomic_fetch_add_explicit(
                &g_hp_sl_hleslow_slot_sampled_ns[slot], dt,
                memory_order_relaxed);
        }
    }
}

static __attribute__((noinline, cold, unused)) void hp_sl_com_note_batch(int b)
{
    static __thread struct {
        uint32_t cat[HP_SL_COM_N];
        uint32_t total;
    } p;
    p.cat[b]++;
    if (++p.total >= 1024) {
        p.total = 0;
        for (int i = 0; i < HP_SL_COM_N; i++)
            if (p.cat[i]) {
                atomic_fetch_add_explicit(&g_hp_sl_com[i], p.cat[i],
                                          memory_order_relaxed);
                p.cat[i] = 0;
            }
    }
}
static __attribute__((noinline, cold, unused)) void hp_sl_com_note(int kind)
{
    int b = hp_sl_com_bucket(kind);
    if (hp_sl_batch_on()) {
        hp_sl_com_note_batch(b);
        return;
    }
    atomic_fetch_add_explicit(&g_hp_sl_com[b], 1,
                              memory_order_relaxed);
}

/* 10113: batch body out of line (same threshold/flush): the
 * per-thread pending's TLSDESC resolver stays out of the hot
 * inlines (se_hle_fast is inlined in se_dispatch_bridge). */
static __attribute__((noinline, cold, unused)) void hp_sl_fast_mem_note_batch(uint64_t bytes)
{
    static __thread uint64_t pend;
    pend += bytes;
    if (pend >= (1u << 20)) {
        atomic_fetch_add_explicit(&g_hp_sl_fast_mem_bytes, pend,
                                  memory_order_relaxed);
        pend = 0;
    }
}
static __attribute__((noinline, cold, unused)) void hp_sl_fast_mem_note(uint64_t bytes)
{
    if (hp_sl_batch_on()) {
        hp_sl_fast_mem_note_batch(bytes);
        return;
    }
    atomic_fetch_add_explicit(&g_hp_sl_fast_mem_bytes, bytes,
                              memory_order_relaxed);
}

/* HLE-extra event/semaphore fast-path uses (SetEvent/ResetEvent/
 * ReleaseSemaphore + WSA aliases, se_hle_fast in w64_jit.c). The
 * slow count is derived at dump time as (per-slot boundary total
 * for those names) - fast, so the slow path pays nothing. */
enum {
    HP_SL_EV_SET = 0,
    HP_SL_EV_RESET = 1,
    HP_SL_EV_RELSEM = 2,
    HP_SL_EV_N = 3
};
extern _Atomic uint64_t g_hp_sl_event_fast[HP_SL_EV_N];

static __attribute__((noinline, cold, unused)) void hp_sl_event_fast_note_batch(int which)
{
    static __thread struct {
        uint32_t cat[HP_SL_EV_N];
        uint32_t total;
    } p;
    p.cat[which]++;
    if (++p.total >= 256) {
        p.total = 0;
        for (int i = 0; i < HP_SL_EV_N; i++)
            if (p.cat[i]) {
                atomic_fetch_add_explicit(&g_hp_sl_event_fast[i],
                                          p.cat[i],
                                          memory_order_relaxed);
                p.cat[i] = 0;
            }
    }
}
static __attribute__((noinline, cold, unused)) void hp_sl_event_fast_note(int which)
{
    if (which < 0 || which >= HP_SL_EV_N) return;
    if (hp_sl_batch_on()) {
        hp_sl_event_fast_note_batch(which);
        return;
    }
    atomic_fetch_add_explicit(&g_hp_sl_event_fast[which], 1,
                              memory_order_relaxed);
}
#endif /* !__cplusplus */

/* ---- mapa do peso (10112): wait-by-type + memory categories ----
 * Wait categories measured in k32_sync.c behind the same perf_log
 * telemetry gate (HP_SUPERLOG env, hp_sl_env_on above; the launcher
 * exports it from the "Log de telemetria" toggle, default OFF).
 * Lock wait is NOT re-measured here: it reuses the [cs-stats]
 * per-lock counters (10110) through the snapshot below, so the two
 * dumps can never disagree about lock wait. Yield reuses the
 * existing wave12/worker-yield counters. The new producers are
 * obj (WaitForSingle/MultipleObjects incl. MsgWait slices and the
 * RegisterWait host thread), condvar (SleepConditionVariableCS/SRW),
 * woa (WaitOnAddress) and sleep (Sleep/SleepEx >= 1 ms): one relaxed
 * atomic increment per call while ON, timing sampled 1-in-64 per
 * thread/category (two monotonic clock reads on the sampled call
 * only). OFF = one __thread load + predictable branch at those
 * entry points, no RMW, no clock. Values are log-format contract;
 * append, never renumber. */
enum {
    HP_WM_OBJ = 0,     /* event/sem/mutex/thread/multi waits */
    HP_WM_CONDVAR = 1, /* SleepConditionVariableCS/SRW */
    HP_WM_WOA = 2,     /* WaitOnAddress */
    HP_WM_SLEEP = 3,   /* Sleep/SleepEx >= 1 ms (finite) */
    HP_WM_N = 4
};

/* Cumulative snapshot filled by hp_waitmap_snapshot (k32_sync.c,
 * weak in hp_superlog.c so host harnesses without k32_sync link).
 * calls/sampled_* are cumulative since process start; the superlog
 * thread diffs consecutive snapshots per window. lock_* come from
 * the [cs-stats] registries and are valid only when lock_valid
 * (HP_CS_STATS=1); yield_* are the pre-existing cumulative
 * paused/yielded/nap counters (counted whether or not telemetry
 * is on, so their window delta is exact either way). */
typedef struct {
    uint64_t calls[HP_WM_N];
    uint64_t sampled_n[HP_WM_N];
    uint64_t sampled_ns[HP_WM_N];
    uint64_t sleep_req_ms;   /* sum of finite Sleep/SleepEx requests */
    uint64_t sleep_inf_calls;/* SleepEx(INFINITE): counted, never timed */
    int lock_valid;
    uint64_t lock_entries;   /* CS entries + SRW entries_x+entries_s */
    uint64_t lock_contended;
    uint64_t lock_wait_ns;   /* contended spin+futex thread-wait */
    uint64_t lock_futex_ns;  /* slept subset of lock_wait_ns */
    uint64_t yield_paused;
    uint64_t yield_yielded;
    uint64_t yield_napped;   /* worker-yield naps (opt-in item 2) */
    uint64_t yield_futex_slept;   /* HP_YIELD_FUTEX tight waits (opt-in) */
    uint64_t yield_futex_yielded; /* sched_yield under HP_YIELD_FUTEX */
} hp_waitmap_t;

/* Memory categories (bytes, cumulative-live gauges, not counters).
 * arena = memfd big-block arena live (heap >= 64 KB), vmem =
 * VirtualAlloc live. These overlap RSS and each other (arena pages
 * are part of RSS; D3D resources may sit in vmem/RSS): the dump
 * labels them "do not sum". Small-heap live-by-caller exists only
 * under W64_ALLOCLOG (mutex per alloc) and is deliberately not
 * enabled by telemetry. */
typedef struct {
    uint64_t arena_bytes;
    uint64_t vmem_bytes;
} hp_memmap_t;

/* Estimated thread-ms from sampler hits: the guest sampler signals
 * each non-idle guest thread once per period, so one hit stands
 * for roughly one period of one thread. Approximate by design
 * (idle-skip + delivery loss); dumps label it est_. */
static inline double hp_sl_est_thread_ms(uint64_t samples,
                                         double period_ms)
{
    return (double)samples * period_ms;
}

/* Estimated total thread-ms for a counted call family from its
 * sampled average: calls * (sampled_ns/sampled_n). -1 when there
 * is no sample yet (never a fake 0). Includes nested calls and
 * real waits inside the sampled call, same caveat as the boundary
 * sampled_avg_us it derives from. */
static inline double hp_sl_est_total_ms(uint64_t calls,
                                        uint64_t sampled_n,
                                        uint64_t sampled_ns)
{
    if (!sampled_n)
        return -1.0;
    return (double)calls * ((double)sampled_ns / (double)sampled_n) /
           1e6;
}

static inline double hp_sl_per_frame(double v, uint64_t frames)
{
    if (v < 0)
        return -1.0; /* preserve the no-sample sentinel */
    return frames ? v / (double)frames : 0.0;
}

/* Signed growth between two gauges (MB): now-prev, or -999999
 * sentinel when either side is invalid (-1). */
static inline int64_t hp_sl_growth_mb(int64_t prev_mb, int64_t now_mb)
{
    if (prev_mb < 0 || now_mb < 0)
        return -999999;
    return now_mb - prev_mb;
}

/* ---- pure parsers / classifiers (superlog thread + host tests) -- */

/* Thread roles for the per-window role summary. Registry facts
 * (is_main / is_guest from core.c) win over comm heuristics; comm
 * only splits the remaining host threads. Guest worker comm is
 * "g_<start32>" (k32_sync.c), DXVK threads are "dxvk-*". */
enum {
    HP_SL_ROLE_MAIN = 0,
    HP_SL_ROLE_GUEST = 1,  /* registered guest threads except main
                              (workers + render/present guest thread) */
    HP_SL_ROLE_DXVK = 2,   /* comm dxvk-* (cs/submit/async/shader) */
    HP_SL_ROLE_AUDIO = 3,  /* comm contains audio/xaudio (heuristic) */
    HP_SL_ROLE_HOST = 4,   /* Java/SDL/driver/other host threads */
    HP_SL_ROLE_N = 5
};

static inline int hp_sl_role_of(int is_main, int is_guest,
                                const char *comm)
{
    if (is_main)
        return HP_SL_ROLE_MAIN;
    if (is_guest)
        return HP_SL_ROLE_GUEST;
    if (comm) {
        if (!strncmp(comm, "dxvk", 4))
            return HP_SL_ROLE_DXVK;
        /* case-insensitive "audio" substring, bounded scan */
        for (const char *p = comm; *p; p++) {
            const char *w = "audio";
            int i = 0;
            while (w[i] && p[i] &&
                   (p[i] == w[i] || p[i] == w[i] - 'a' + 'A'))
                i++;
            if (!w[i])
                return HP_SL_ROLE_AUDIO;
        }
    }
    return HP_SL_ROLE_HOST;
}

/* Saturating delta for cumulative counters: returns now-prev, or
 * -1 when the series went backwards / either side invalid (the
 * dump prints -1, never a fake 0). */
static inline int64_t hp_sl_delta(uint64_t prev, uint64_t now, int valid)
{
    if (!valid || now < prev)
        return -1;
    uint64_t d = now - prev;
    return d > (uint64_t)INT64_MAX ? INT64_MAX : (int64_t)d;
}

/* Parse "Key: 123 kB" style fields from /proc/meminfo or
 * /proc/self/status text. Returns 1 and the kB value when found. */
static inline int hp_sl_parse_kb_field(const char *buf, const char *key,
                                       int64_t *kb_out)
{
    if (!buf || !key)
        return 0;
    size_t klen = strlen(key);
    const char *p = buf;
    while (*p) {
        if (!strncmp(p, key, klen) && p[klen] == ':') {
            char *end = NULL;
            long long v = strtoll(p + klen + 1, &end, 10);
            if (end == p + klen + 1)
                return 0;
            if (kb_out)
                *kb_out = (int64_t)v;
            return 1;
        }
        const char *eol = strchr(p, '\n');
        if (!eol)
            break;
        p = eol + 1;
    }
    return 0;
}

/* Priority/nice from a /proc/<tid>/stat line. After the last ')'
 * token 0 is field 3 (state), so priority (field 18) is token 15
 * and nice (field 19) is token 16. Returns 1 when both parsed. */
static inline int hp_sl_parse_stat_prio(const char *buf, long *prio_out,
                                        long *nice_out)
{
    if (!buf)
        return 0;
    const char *p = strrchr(buf, ')');
    if (!p)
        return 0;
    p++;
    long vals[2] = { 0, 0 };
    int have = 0;
    for (int tok = 0; tok <= 16; tok++) {
        while (*p == ' ')
            p++;
        if (!*p)
            break;
        if (tok == 15 || tok == 16) {
            char *end = NULL;
            long v = strtol(p, &end, 10);
            if (end == p)
                return 0;
            vals[tok - 15] = v;
            have++;
            p = end;
        } else {
            while (*p && *p != ' ')
                p++;
        }
    }
    if (have != 2)
        return 0;
    if (prio_out)
        *prio_out = vals[0];
    if (nice_out)
        *nice_out = vals[1];
    return 1;
}

/* /proc/<tid>/schedstat third field: number of timeslices.
 * Returns 1 when parsed. (First two fields are already parsed by
 * hp_gs_parse_schedstat in hp_guest_sample.h.) */
static inline int hp_sl_parse_schedstat_slices(const char *buf,
                                               uint64_t *slices_out)
{
    if (!buf)
        return 0;
    const char *p = buf;
    for (int i = 0; i < 2; i++) {
        char *end = NULL;
        (void)strtoull(p, &end, 10);
        if (end == p)
            return 0;
        p = end;
    }
    char *end = NULL;
    unsigned long long v = strtoull(p, &end, 10);
    if (end == p)
        return 0;
    if (slices_out)
        *slices_out = (uint64_t)v;
    return 1;
}

/* hp_superlog.c entry: call once from w64_run_entry next to
 * hp_guest_sample_start. No-op unless hp_sl_env_on(). */
void hp_superlog_start(void);

#ifdef __cplusplus
}
#endif

#endif /* HP_SUPERLOG_H */
