/*
 * test_worker_yield.c - host harness for weeks-plan item 2
 * (hp_worker_yield.h pure policy + the HP_WORKER_YIELD env gate
 * contract). Build/run:
 *   cc -std=c11 -Wall -Wextra -Werror \
 *      -fsanitize=address,undefined \
 *      -Iruntime/src tools/test_worker_yield.c -o /tmp/test_worker_yield
 *   /tmp/test_worker_yield
 * No guest/Android code is linked; tick ms values are simulated.
 * The caller (w64_yield_backoff) only calls hp_wy_decide_at when
 * the opt-in parsed on, and only on would-be sched_yield calls;
 * "off = never sleeps" is therefore the env-gate test below plus
 * the wiring checks in tools/test_build_unica.py.
 */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "hp_sched.h"        /* hp_sched_env_on: exact "1" gate */
#include "hp_wave12.h"       /* burst-gap value must stay equal */
#include "hp_worker_yield.h"

static void test_env_gate(void)
{
    /* Opt-in is exact "1" (blanks tolerated, same contract as
     * HP_CS_STATS); everything else is OFF, so an unset/typo'd
     * value can never turn the nap on. */
    assert(hp_sched_env_on("1") == 1);
    assert(hp_sched_env_on(" 1 ") == 1);
    assert(hp_sched_env_on(NULL) == 0);
    assert(hp_sched_env_on("") == 0);
    assert(hp_sched_env_on("0") == 0);
    assert(hp_sched_env_on("10") == 0);
    assert(hp_sched_env_on("true") == 0);
    assert(hp_sched_env_on("2") == 0);
}

static void test_constants(void)
{
    assert(HP_WY_GAP_MS == HP_W12_YIELD_BURST_GAP_MS);
    assert(HP_WY_YIELD_LIMIT == 32u);
    assert(HP_WY_SLEEP_NS == 100000ull);   /* 100 us, bounded */
}

static void test_isolated_never_sleeps(void)
{
    hp_wy_t w = { 0, 0 };
    /* First call ever: yield. */
    assert(hp_wy_decide_at(&w, 1000) == HP_WY_YIELD);
    /* Once-per-frame-ish yields (gap > 2 ms) yield forever and
     * never accumulate toward a sleep. */
    for (uint64_t t = 1016; t < 1000 + 16 * 500; t += 16)
        assert(hp_wy_decide_at(&w, t) == HP_WY_YIELD);
    assert(w.tight_yields == 0);
    /* Gap of exactly HP_WY_GAP_MS is still tight; 3 ms is not. */
    hp_wy_t w2 = { 0, 0 };
    assert(hp_wy_decide_at(&w2, 2000) == HP_WY_YIELD);
    assert(hp_wy_decide_at(&w2, 2002) == HP_WY_YIELD);
    assert(w2.tight_yields == 1);
    assert(hp_wy_decide_at(&w2, 2005) == HP_WY_YIELD);
    assert(w2.tight_yields == 0);          /* gap reset */
    /* Backwards clock: yield + reset, never sleep. */
    hp_wy_t w3 = { 0, 0 };
    assert(hp_wy_decide_at(&w3, 3000) == HP_WY_YIELD);
    assert(hp_wy_decide_at(&w3, 3000) == HP_WY_YIELD);
    assert(hp_wy_decide_at(&w3, 2999) == HP_WY_YIELD);
    assert(w3.tight_yields == 0);
}

static void test_tight_poll_sleeps_at_limit(void)
{
    hp_wy_t w = { 0, 0 };
    /* Initial isolated yield, then tight yields at the same ms:
     * sleeps exactly on the HP_WY_YIELD_LIMIT-th tight call,
     * replacing that yield, and resets. */
    assert(hp_wy_decide_at(&w, 5000) == HP_WY_YIELD);
    for (uint32_t i = 1; i < HP_WY_YIELD_LIMIT; i++)
        assert(hp_wy_decide_at(&w, 5000) == HP_WY_YIELD);
    assert(hp_wy_decide_at(&w, 5000) == HP_WY_SLEEP);
    assert(w.tight_yields == 0);
    /* After a sleep the run restarts: another full limit of
     * tight yields before the next sleep (sleep stays rare:
     * at most 1 per HP_WY_YIELD_LIMIT would-be yields). */
    for (uint32_t i = 1; i < HP_WY_YIELD_LIMIT; i++)
        assert(hp_wy_decide_at(&w, 5000) == HP_WY_YIELD);
    assert(hp_wy_decide_at(&w, 5000) == HP_WY_SLEEP);
    /* Long tight run: exact sleep/yield ratio. First call is the
     * isolated yield; then every LIMIT-th tight call sleeps. */
    hp_wy_t w2 = { 0, 0 };
    uint64_t sleeps = 0, yields = 0;
    for (uint64_t i = 0; i < 1 + 32ull * 1000; i++) {
        if (hp_wy_decide_at(&w2, 6000) == HP_WY_SLEEP) sleeps++;
        else yields++;
    }
    assert(sleeps == 1000);
    assert(yields == 1 + 31ull * 1000);
}

static void test_gap_resets_partial_run(void)
{
    hp_wy_t w = { 0, 0 };
    assert(hp_wy_decide_at(&w, 7000) == HP_WY_YIELD);
    for (uint32_t i = 1; i < HP_WY_YIELD_LIMIT; i++)
        assert(hp_wy_decide_at(&w, 7000) == HP_WY_YIELD);
    /* One call away from sleeping, then real work happens
     * (gap > 2 ms): that yield is isolated, count resets, and a
     * fresh full run is needed before any sleep. */
    assert(hp_wy_decide_at(&w, 7100) == HP_WY_YIELD);
    assert(w.tight_yields == 0);
    for (uint32_t i = 1; i < HP_WY_YIELD_LIMIT; i++)
        assert(hp_wy_decide_at(&w, 7100) == HP_WY_YIELD);
    assert(hp_wy_decide_at(&w, 7100) == HP_WY_SLEEP);
}

/* HP_YIELD_FUTEX=1 gate (hp_yf_tight_at): only a tight poll burst
 * (gap <= 2 ms since the previous would-be yield) may wait on the
 * futex word; the first call, an isolated yield and a backwards
 * clock return 0 and reset the reference. Timeout cap is 200 us. */
static void test_yield_futex_tight_gate(void)
{
    assert(HP_YF_TIMEOUT_NS == 200000ull);   /* 200 us cap */
    assert(HP_YF_TIMEOUT_NS <= 200000ull);
    hp_yf_t f = { 0 };
    assert(hp_yf_tight_at(&f, 1000) == 0);   /* first: isolated */
    assert(f.last_ms == 1000);
    assert(hp_yf_tight_at(&f, 1000) == 1);   /* same ms: tight */
    assert(hp_yf_tight_at(&f, 1002) == 1);   /* gap == 2 ms: tight */
    assert(hp_yf_tight_at(&f, 1005) == 0);   /* gap 3 ms: isolated */
    assert(f.last_ms == 1005);
    assert(hp_yf_tight_at(&f, 1005) == 1);   /* burst restarts */
    assert(hp_yf_tight_at(&f, 1004) == 0);   /* backwards: isolated */
    assert(f.last_ms == 1004);
    /* Once-per-frame-ish yields never become tight. */
    hp_yf_t g = { 0 };
    assert(hp_yf_tight_at(&g, 2000) == 0);
    for (uint64_t t = 2016; t < 2000 + 16 * 500; t += 16)
        assert(hp_yf_tight_at(&g, t) == 0);
    /* Tight run at the same ms stays tight every call (no limit
     * here: the bounded 200 us timeout itself is the limit). */
    hp_yf_t h = { 0 };
    assert(hp_yf_tight_at(&h, 3000) == 0);
    for (int i = 0; i < 1000; i++)
        assert(hp_yf_tight_at(&h, 3000) == 1);
}

int main(void)
{
    test_env_gate();
    test_constants();
    test_isolated_never_sleeps();
    test_tight_poll_sleeps_at_limit();
    test_gap_resets_partial_run();
    test_yield_futex_tight_gate();
    printf("test_worker_yield: ALL OK\n");
    return 0;
}
