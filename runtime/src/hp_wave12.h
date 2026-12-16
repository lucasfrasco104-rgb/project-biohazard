/*
 * hp_wave12.h - wave12 items 2/4/6 pure policy + layout types.
 *
 * Item 2 (timers): QPC already reads CNTVCT_EL0 scaled to the reported
 * 10 MHz (k32_sync.c). GetTickCount/GetTickCount64/timeGetTime did NOT:
 * they went through clock_gettime(CLOCK_MONOTONIC) (w64_now_ns()/1e6 in
 * the JIT fast path and GetTickCount_, a direct clock_gettime in
 * GetTickCount64_/timeGetTime_). The tick helpers below derive
 * milliseconds from the SAME cntvct sample scale as QPC:
 *   tick_ms = anchor_ms + qpc_ticks_since_init / 10000
 * where anchor_ms is CLOCK_MONOTONIC in ms sampled at the one-time
 * init, so the epoch is the old one (ms since boot, within the <1 ms
 * truncation/sampling skew of init) and the rate can never drift from
 * QPC's: tick and QPC/10000 differ only by the constant anchor offset.
 * cntvct is monotonic and the scale is a positive fixed-point
 * multiply, so tick_ms is monotonic (non-decreasing) per process.
 * No syscall, no lock on the hot path (one acquire load of the ready
 * flag, same as w64_qpc). HP_TICK_CNTVCT=0 restores the exact old
 * clock_gettime path.
 *
 * Item 4 (false sharing): hp_w12_counter64_t / hp_w12_counter32_t put
 * one hot counter per 64-byte line (A76/A55 line size). Used only
 * where different threads/cores write neighbouring counters or a
 * written counter sits next to read-mostly data (evidence in
 * NEW_OPT_WAVE12_REPORT.md). Host-only structs; no guest/ABI layout
 * changes. No runtime flag: alignment is layout, not behaviour.
 *
 * Item 6 (yield backoff): Sleep(0)/SleepEx(0)/SwitchToThread used to
 * sched_yield() unconditionally -- a syscall and, when a ready thread
 * exists on the core, a context switch that throws away locality,
 * even in tight poll loops where the producer is running on another
 * core and only needs nanoseconds. Policy: at most
 * HP_W12_YIELD_MAX_PAUSE consecutive calls return after a short,
 * escalating cpu_relax pause instead of yielding; the next call
 * always sched_yield()s and resets the burst. So a ready producer on
 * the same core is delayed by at most 3 bounded pauses, never held
 * indefinitely, and an isolated yield after a burst still yields.
 * Sleep(>=1) is untouched (shortening it would break frame pacing
 * and starve the producer it waits for). HP_YIELD_BACKOFF=0 restores
 * unconditional sched_yield.
 *
 * Nothing here touches resolution/ResizeBuffers/swapchain/SurfaceView,
 * re7.exe, VRAM, gplAsyncCache, minSwapchainLatency, ADPF, the
 * MP4/AMediaCodec path or mali_crash_log.txt.
 */
#pragma once
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- item 2: tick scale (mirrors the existing QPC fixed-point) ---- */
#define HP_W12_QPC_HZ 10000000ull        /* reported QPF, unchanged */
#define HP_W12_QPC_PER_MS 10000ull       /* HP_W12_QPC_HZ / 1000 */

/* Fixed-point multiplier cntvct -> 10 MHz ticks, rounded to nearest.
 * Identical formula to the pre-existing qpc_init_once scale. */
static inline uint64_t hp_w12_qpc_mul(uint64_t cntfrq)
{
    if (!cntfrq) return 0;
    return (uint64_t)((((unsigned __int128)HP_W12_QPC_HZ << 32) +
                       (cntfrq >> 1)) / cntfrq);
}

/* 10 MHz ticks elapsed since cnt0. Unsigned delta: correct across a
 * cntvct wrap for any realistic session. Monotonic in cnt. */
static inline uint64_t hp_w12_qpc_elapsed(uint64_t cnt, uint64_t cnt0,
                                          uint64_t mul)
{
    return (uint64_t)(((unsigned __int128)(cnt - cnt0) * mul) >> 32);
}

/* GetTickCount64/timeGetTime milliseconds: old CLOCK_MONOTONIC epoch
 * (anchor_ms) advanced at exactly the QPC rate. Constant division by
 * 10000 compiles to a magic multiply, not a divide instruction. */
static inline uint64_t hp_w12_tick_ms(uint64_t anchor_ms, uint64_t cnt,
                                      uint64_t cnt0, uint64_t mul)
{
    return anchor_ms +
           hp_w12_qpc_elapsed(cnt, cnt0, mul) / HP_W12_QPC_PER_MS;
}

/* ---- item 4: one hot counter per cache line ---- */
typedef struct {
    _Alignas(64) _Atomic uint64_t v;
} hp_w12_counter64_t;
typedef struct {
    _Alignas(64) _Atomic uint32_t v;
} hp_w12_counter32_t;
_Static_assert(sizeof(hp_w12_counter64_t) == 64,
               "counter64 must occupy one cache line");
_Static_assert(sizeof(hp_w12_counter32_t) == 64,
               "counter32 must occupy one cache line");
_Static_assert(_Alignof(hp_w12_counter64_t) == 64,
               "counter64 must be line-aligned");
_Static_assert(_Alignof(hp_w12_counter32_t) == 64,
               "counter32 must be line-aligned");

/* ---- item 6: bounded yield backoff policy (per-thread state) ---- */
#define HP_W12_YIELD_MAX_PAUSE 3u
/* Escalating relax hints per paused call; total per burst <= 336. */
static const uint32_t hp_w12_yield_pauses[HP_W12_YIELD_MAX_PAUSE] = {
    16u, 64u, 256u
};

typedef struct {
    uint32_t burst;   /* consecutive paused (non-yielding) calls */
    uint64_t last_ms; /* tick ms of previous call, 0 = none yet */
} hp_w12_yield_t;
/* Calls further apart than this are isolated yields (e.g. once per
 * frame), not a poll burst: they yield immediately, as before. */
#define HP_W12_YIELD_BURST_GAP_MS 2ull

/* Returns relax-hint count to pause (>0, do not yield) or 0 to
 * sched_yield() now. Guarantees a real yield at least every
 * HP_W12_YIELD_MAX_PAUSE+1 calls, whatever the caller does. */
static inline uint32_t hp_w12_yield_decide(hp_w12_yield_t *y)
{
    if (y->burst < HP_W12_YIELD_MAX_PAUSE)
        return hp_w12_yield_pauses[y->burst++];
    y->burst = 0;
    return 0;
}

/* Timestamped decide: a gap over HP_W12_YIELD_BURST_GAP_MS (or the
 * first call) resets the burst and yields at once, so only tight
 * poll bursts are paused. now_ms is w64_tick_ms (monotonic). */
static inline uint32_t hp_w12_yield_decide_at(hp_w12_yield_t *y,
                                              uint64_t now_ms)
{
    if (!y->last_ms || now_ms < y->last_ms ||
        now_ms - y->last_ms > HP_W12_YIELD_BURST_GAP_MS)
        y->burst = HP_W12_YIELD_MAX_PAUSE;   /* force yield below */
    y->last_ms = now_ms;
    return hp_w12_yield_decide(y);
}

#ifdef __cplusplus
}
#endif
