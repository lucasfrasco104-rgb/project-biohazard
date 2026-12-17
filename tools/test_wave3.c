/*
 * test_wave3.c - host harness for hp_wave3.h (wave3 items 3/6/7).
 * Build: cc -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined \
 *          -I runtime/src tools/test_wave3.c -o /tmp/test_wave3 && /tmp/test_wave3
 */
#include "hp_wave3.h"
#include <stdio.h>
#include <stdlib.h>

static int failures;
#define CHECK(cond) do { \
    if (!(cond)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); failures++; } \
} while (0)

static void test_pool_decide(void)
{
    CHECK(hp_pool_decide(0, 0, 32) == HP_POOL_RETAIN);
    CHECK(hp_pool_decide(HP_APOOL_MAX_OBJECTS, 0, 32) == HP_POOL_DROP);
    CHECK(hp_pool_decide(0, HP_APOOL_MAX_BYTES - 16, 32) == HP_POOL_DROP);
    CHECK(hp_pool_decide(0, HP_APOOL_MAX_BYTES - 32, 32) == HP_POOL_RETAIN);
    CHECK(hp_pool_decide(0, 0, 0) == HP_POOL_DROP);
    CHECK(hp_pool_decide(0, 0, HP_APOOL_MAX_BYTES + 1) == HP_POOL_DROP);

    CHECK(hp_mf_pool_decide(0, 0, 3u * 1024 * 1024) == HP_POOL_RETAIN);
    CHECK(hp_mf_pool_decide(HP_MF_POOL_MAX_BUFS, 0, 1024) == HP_POOL_DROP);
    CHECK(hp_mf_pool_decide(3, 15u * 1024 * 1024, 2u * 1024 * 1024) == HP_POOL_DROP);
    CHECK(hp_mf_pool_decide(0, 0, HP_MF_POOL_MAX_BYTES + 1) == HP_POOL_DROP);
}

static void test_contain(void)
{
    hp_contain_t s;
    hp_contain_init(&s);
    /* One MF sample is not enough (stray frame / logo sting). */
    CHECK(hp_contain_feed(&s, 0, 1000, 0, 1) == HP_CONTAIN_OFF);
    /* Second consecutive sample enters cutscene containment. */
    CHECK(hp_contain_feed(&s, 2000, 1060, 0, 1) == HP_CONTAIN_CUTSCENE);
    CHECK(s.entries == 1);
    /* Save deferred while cutscene, within budget. */
    CHECK(hp_contain_defer_save(&s, 2000) == 1);
    CHECK(hp_contain_defer_save(&s, 62000) == 1);
    /* Budget exhausted: save runs anyway, deferral re-arms. */
    CHECK(hp_contain_defer_save(&s, 2000 + HP_CONTAIN_MAX_DEFER_MS) == 0);
    CHECK(hp_contain_defer_save(&s, 2000 + HP_CONTAIN_MAX_DEFER_MS + 2000) == 1);
    /* MF ends: containment off immediately, no deferral. */
    CHECK(hp_contain_feed(&s, 130000, 5000, 0, 0) == HP_CONTAIN_OFF);
    CHECK(hp_contain_defer_save(&s, 130000) == 0);
    /* Paused wins over MF; unpausing without MF returns to OFF. */
    hp_contain_feed(&s, 132000, 5000, 0, 1);
    CHECK(hp_contain_feed(&s, 134000, 5000, 1, 1) == HP_CONTAIN_PAUSED);
    CHECK(hp_contain_defer_save(&s, 134000) == 0);
    CHECK(hp_contain_feed(&s, 136000, 5000, 0, 0) == HP_CONTAIN_OFF);
    /* Presents alone never engage containment (menu indistinguishable). */
    for (int i = 0; i < 10; i++)
        CHECK(hp_contain_feed(&s, 140000 + (uint64_t)i * 2000,
                              5000 + (unsigned long long)i * 60, 0, 0) == HP_CONTAIN_OFF);
    /* Non-consecutive MF samples never enter. */
    hp_contain_feed(&s, 200000, 6000, 0, 1);
    hp_contain_feed(&s, 202000, 6060, 0, 0);
    CHECK(hp_contain_feed(&s, 204000, 6120, 0, 1) == HP_CONTAIN_OFF);
}

static void test_memshed(void)
{
    hp_memshed_t s;
    hp_memshed_init(&s);
    const unsigned lo = HP_MEMSHED_LOW_PCT_DEFAULT;
    const unsigned hi = HP_MEMSHED_HIGH_PCT_DEFAULT;
    /* Healthy: nothing. */
    CHECK(hp_memshed_feed(&s, 0, 50, lo, hi, 1) == 0);
    /* One low sample: not yet (transient guard). */
    CHECK(hp_memshed_feed(&s, 2000, 5, lo, hi, 1) == 0);
    /* Recovery resets the streak. */
    CHECK(hp_memshed_feed(&s, 4000, 50, lo, hi, 1) == 0);
    CHECK(hp_memshed_feed(&s, 6000, 5, lo, hi, 1) == 0);
    /* Second consecutive low: episode starts, step 1 now. */
    CHECK(hp_memshed_feed(&s, 8000, 5, lo, hi, 1) == 1);
    CHECK(s.episodes == 1);
    /* Too soon for step 2 (gradual: one step per tick). */
    CHECK(hp_memshed_feed(&s, 9000, 5, lo, hi, 1) == 0);
    CHECK(hp_memshed_feed(&s, 10000, 5, lo, hi, 1) == 2);
    CHECK(hp_memshed_feed(&s, 12000, 5, lo, hi, 1) == 3);
    /* Steps exhausted: no repeat within the episode. */
    CHECK(hp_memshed_feed(&s, 14000, 5, lo, hi, 1) == 0);
    /* Hysteresis: between low and high stays in pressure, no steps. */
    CHECK(hp_memshed_feed(&s, 16000, (lo + hi) / 2, lo, hi, 1) == 0);
    CHECK(s.in_pressure == 1);
    /* Above high: episode ends. */
    CHECK(hp_memshed_feed(&s, 18000, hi + 5, lo, hi, 1) == 0);
    CHECK(s.in_pressure == 0);
    /* New episode can shed again from step 1. */
    CHECK(hp_memshed_feed(&s, 20000, 5, lo, hi, 1) == 0);
    CHECK(hp_memshed_feed(&s, 22000, 5, lo, hi, 1) == 1);
    CHECK(s.episodes == 2);
    /* Unknown input never sheds and does not break state. */
    CHECK(hp_memshed_feed(&s, 24000, 101, lo, hi, 1) == 0);
    /* Pause reset: stale streak/episode must not shed (or block
     * shedding) after resume; pressure re-proves from fresh samples
     * and sheds gradually from step 1, telemetry preserved. */
    hp_memshed_reset(&s);
    CHECK(s.in_pressure == 0 && s.low_streak == 0 && s.steps_done == 0);
    CHECK(s.episodes == 2 && s.steps_total > 0);
    CHECK(hp_memshed_feed(&s, 26000, 5, lo, hi, 1) == 0);  /* 1st fresh low */
    CHECK(hp_memshed_feed(&s, 28000, 5, lo, hi, 1) == 1);  /* 2nd: step 1 */
    CHECK(s.episodes == 3);
    /* Sustained pressure re-arm: steps exhausted but availability
     * still below low after HP_MEMSHED_REARM_MS -> shed again from
     * step 1 (refilled buffers); before that, and in the hysteresis
     * band, no repeat. Fresh state machine for clean timestamps. */
    hp_memshed_t s3;
    hp_memshed_init(&s3);
    CHECK(hp_memshed_feed(&s3, 0, 5, lo, hi, 1) == 0);
    CHECK(hp_memshed_feed(&s3, 2000, 5, lo, hi, 1) == 1);
    CHECK(hp_memshed_feed(&s3, 4000, 5, lo, hi, 1) == 2);
    CHECK(hp_memshed_feed(&s3, 6000, 5, lo, hi, 1) == 3);
    CHECK(hp_memshed_feed(&s3, 6000 + HP_MEMSHED_REARM_MS - 2000, 5, lo, hi, 1) == 0);
    /* Hysteresis band does not re-arm even after the interval. */
    CHECK(hp_memshed_feed(&s3, 6000 + HP_MEMSHED_REARM_MS, (lo + hi) / 2, lo, hi, 1) == 0);
    CHECK(hp_memshed_feed(&s3, 8000 + HP_MEMSHED_REARM_MS, 5, lo, hi, 1) == 1);
    CHECK(s3.in_pressure == 1 && s3.episodes == 1);
    /* rearm_on=0 (HP_MEMSHED_REAL=0 bisect): sustained pressure
     * never re-arms -- old steps once per episode, even long past
     * the re-arm interval; recovery + new episode still works. */
    hp_memshed_t s4;
    hp_memshed_init(&s4);
    CHECK(hp_memshed_feed(&s4, 0, 5, lo, hi, 0) == 0);
    CHECK(hp_memshed_feed(&s4, 2000, 5, lo, hi, 0) == 1);
    CHECK(hp_memshed_feed(&s4, 4000, 5, lo, hi, 0) == 2);
    CHECK(hp_memshed_feed(&s4, 6000, 5, lo, hi, 0) == 3);
    CHECK(hp_memshed_feed(&s4, 6000 + HP_MEMSHED_REARM_MS * 4, 5, lo, hi, 0) == 0);
    CHECK(s4.in_pressure == 1 && s4.steps_done == HP_MEMSHED_STEPS);
    CHECK(hp_memshed_feed(&s4, 8000 + HP_MEMSHED_REARM_MS * 4, hi + 5, lo, hi, 0) == 0);
    CHECK(s4.in_pressure == 0);
    CHECK(hp_memshed_feed(&s4, 10000 + HP_MEMSHED_REARM_MS * 4, 5, lo, hi, 0) == 0);
    CHECK(hp_memshed_feed(&s4, 12000 + HP_MEMSHED_REARM_MS * 4, 5, lo, hi, 0) == 1);
    /* Degenerate thresholds are repaired (high = low+1). */
    hp_memshed_t s2;
    hp_memshed_init(&s2);
    CHECK(hp_memshed_feed(&s2, 0, 5, 12, 12, 1) == 0);
    CHECK(hp_memshed_feed(&s2, 2000, 5, 12, 12, 1) == 1);
    CHECK(hp_memshed_feed(&s2, 4000, 50, 12, 12, 1) == 0);
    CHECK(s2.in_pressure == 0);
}

int main(void)
{
    test_pool_decide();
    test_contain();
    test_memshed();
    if (failures) {
        printf("test_wave3: %d failure(s)\n", failures);
        return 1;
    }
    printf("test_wave3: all checks passed\n");
    return 0;
}
