/*
 * hp_worker_yield.h - weeks-plan item 2 (worker busy-wait), pure
 * policy. Opt-in HP_WORKER_YIELD=1 exactly (parsed by the caller
 * with hp_sched_env_on, same contract as HP_CS_STATS); unset/any
 * other value never reaches this policy and w64_yield_backoff
 * keeps its exact previous behaviour.
 *
 * Evidence (owner log 2026-12-27, build 10109): hosttop
 * sym=sched_yield at 22-32% of sampler samples in almost every
 * window, guest top 0x1421b6a38 (worker busy-wait function,
 * size=151) at pct_guest=5-15%, main_n=0 -- workers, not main.
 * The wave12 item-6 backoff (hp_wave12.h) already pauses 3 of
 * every 4 Sleep(0)/SleepEx(0)/SwitchToThread calls, but the 4th
 * still sched_yield()s, forever: a guest poll loop keeps burning
 * a core and paying a yield syscall every 4 iterations for as
 * long as whatever it waits for takes.
 *
 * Policy: count, per thread, consecutive would-be sched_yield()
 * calls that arrive tight (gap <= HP_WY_GAP_MS since the previous
 * would-be yield, same 2 ms burst gate as wave12 item 6). The
 * HP_WY_YIELD_LIMIT-th tight yield in a row is replaced by one
 * bounded nanosleep of HP_WY_SLEEP_NS and the counter resets.
 * Guarantees:
 *   - an isolated yield (first call, gap > HP_WY_GAP_MS, or a
 *     backwards clock) always sched_yield()s and resets the
 *     count -- a once-per-frame yield never sleeps;
 *   - at most one sleep per HP_WY_YIELD_LIMIT would-be yields in
 *     a tight run, so sleeps stay rare next to yields;
 *   - the sleep is bounded (100 us: ~0.13% of the ~77 ms heavy
 *     frame, ~0.6% of a 16.7 ms frame; worst case it delays this
 *     thread noticing its flag by that much, plus scheduler wake
 *     latency) and only ever replaces a sched_yield, never a
 *     wave12 pause and never Sleep(>=1);
 *   - guest semantics are untouched by construction: the caller
 *     still returns exactly what it returned before (SwitchToThread
 *     1, Sleep(0)/SleepEx(0) as before); only how long the host
 *     thread waits before returning changes.
 * 32 yields = 128 guest poll calls with the wave12 backoff on
 * (32 calls with HP_YIELD_BACKOFF=0): far past a transient wait
 * where the producer needs nanoseconds, so a loop still polling
 * there is waiting on something frame/lock-holder scale. Whether
 * napping it frees core for the frame owner or just delays real
 * work is exactly what the opt-in A/B measures (frame ms,
 * sched_yield% and 0x1421b6a38% in the sampler); no FPS claim.
 *
 * Nothing here touches resolution/ResizeBuffers/swapchain,
 * re7.exe, samplerLodBias/useEarlyDiscard, VRAM, gplAsyncCache,
 * minSwapchainLatency, the MP4 path or mali_crash_log.txt.
 */
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Tight would-be yields in a row before one is replaced by a
 * bounded sleep (see header comment for the sizing). */
#define HP_WY_YIELD_LIMIT 32u
/* Bounded nap replacing that yield: 100 us. */
#define HP_WY_SLEEP_NS 100000ull
/* HP_YIELD_FUTEX=1 (opt-in, default OFF): bounded FUTEX_WAIT_PRIVATE
 * replacing the would-be sched_yield of a tight poll burst. 200 us
 * cap (the reviewer's limit; never longer than one wave12 burst). */
#define HP_YF_TIMEOUT_NS 200000ull
/* Same burst gate as HP_W12_YIELD_BURST_GAP_MS (hp_wave12.h):
 * would-be yields further apart than this are isolated, not a
 * poll loop. Duplicated so this header stays standalone for the
 * host test; keep the values equal. */
#define HP_WY_GAP_MS 2ull

typedef struct {
    uint32_t tight_yields; /* consecutive tight yields since reset */
    uint64_t last_ms;      /* tick ms of previous would-be yield,
                              0 = none yet */
} hp_wy_t;

typedef enum {
    HP_WY_YIELD = 0,   /* sched_yield() now, as before */
    HP_WY_SLEEP = 1    /* bounded nanosleep instead of yielding */
} hp_wy_action_t;

/* Decide one would-be sched_yield at now_ms (w64_tick_ms,
 * monotonic). Call ONLY on calls that would sched_yield (the
 * wave12 pause path is not counted). Pure: no clock, no syscall,
 * no atomics -- the caller owns the env gate and the sleep. */
static inline hp_wy_action_t hp_wy_decide_at(hp_wy_t *w, uint64_t now_ms)
{
    if (!w->last_ms || now_ms < w->last_ms ||
        now_ms - w->last_ms > HP_WY_GAP_MS) {
        w->tight_yields = 0;
        w->last_ms = now_ms;
        return HP_WY_YIELD;   /* isolated: never sleeps */
    }
    w->last_ms = now_ms;
    if (++w->tight_yields >= HP_WY_YIELD_LIMIT) {
        w->tight_yields = 0;
        return HP_WY_SLEEP;
    }
    return HP_WY_YIELD;
}

/* Tight-burst gate for HP_YIELD_FUTEX=1 (pure: no clock, no
 * syscall, no atomics -- the caller owns the env gate and the futex
 * wait). Returns 1 when this would-be sched_yield arrives within
 * HP_WY_GAP_MS of the previous one (a tight poll burst, the only
 * case where the caller waits on the futex word instead of
 * sched_yield); the first call, an isolated yield (gap > 2 ms) and
 * a backwards clock return 0 and reset. Every call records now_ms
 * as the new reference. */
typedef struct {
    uint64_t last_ms; /* tick ms of previous would-be yield, 0 = none */
} hp_yf_t;
static inline int hp_yf_tight_at(hp_yf_t *f, uint64_t now_ms)
{
    int tight = f->last_ms && now_ms >= f->last_ms &&
                now_ms - f->last_ms <= HP_WY_GAP_MS;
    f->last_ms = now_ms;
    return tight;
}

#ifdef __cplusplus
}
#endif
