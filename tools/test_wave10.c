/*
 * test_wave10.c - host harness for wave10 items 6+7 (hp_wave10.h pure
 * logic + hp_wave10.c frame-pressure wrapper). Build/run:
 *   cc -std=c11 -Wall -Wextra -Werror \
 *      -fsanitize=address,undefined \
 *      -Iruntime/src tools/test_wave10.c runtime/src/hp_wave10.c \
 *      -lpthread -o /tmp/test_wave10
 *   /tmp/test_wave10
 * No guest/Android code is linked.
 */
#define _GNU_SOURCE
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "hp_wave10.h"

#define MIB (1ull << 20)

static void test_batch_shrink_grow_hysteresis(void)
{
    hp_w10_batch_t b;
    hp_w10_batch_init(&b, HP_W10_BATCH_MIN_BYTES, HP_W10_BATCH_MAX_BYTES,
                      HP_W10_BATCH_DFLT_BYTES);
    assert(b.cur == 16 * MIB);
    /* Slow chunk (16 MiB in 16 ms = 1000 us/MiB): halve immediately. */
    assert(hp_w10_batch_observe(&b, 16 * MIB, 16000, -1) == 8 * MIB);
    assert(hp_w10_batch_observe(&b, 8 * MIB, 8000, -1) == 4 * MIB);
    /* Frame pressure shrinks even a fast chunk. */
    assert(hp_w10_batch_observe(&b, 4 * MIB, 100, 1) == 2 * MIB);
    assert(hp_w10_batch_observe(&b, 2 * MIB, 100, 1) == 1 * MIB);
    /* Floor: never below min. */
    assert(hp_w10_batch_observe(&b, 1 * MIB, 100, 1) == 1 * MIB);
    assert(b.shrinks == 4);
    /* Neutral band (250 us/MiB): hold, no grow, streak preserved. */
    assert(hp_w10_batch_observe(&b, 1 * MIB, 250, 0) == 1 * MIB);
    /* Grow only after a streak of 3 fast pressure-free chunks. */
    assert(hp_w10_batch_observe(&b, 1 * MIB, 50, 0) == 1 * MIB);
    assert(hp_w10_batch_observe(&b, 1 * MIB, 50, -1) == 1 * MIB);
    assert(hp_w10_batch_observe(&b, 1 * MIB, 50, 0) == 2 * MIB);
    assert(b.grows == 1);
    /* A slow chunk resets the streak. */
    assert(hp_w10_batch_observe(&b, 2 * MIB, 100, 0) == 2 * MIB);
    assert(hp_w10_batch_observe(&b, 2 * MIB, 100, 0) == 2 * MIB);
    assert(hp_w10_batch_observe(&b, 2 * MIB, 4000, 0) == 1 * MIB);
    assert(b.good_streak == 0);
    /* Ceiling: grow stops at max. */
    hp_w10_batch_init(&b, HP_W10_BATCH_MIN_BYTES, HP_W10_BATCH_MAX_BYTES,
                      HP_W10_BATCH_DFLT_BYTES);
    for (int i = 0; i < 30; i++)
        hp_w10_batch_observe(&b, b.cur, 10, 0);
    assert(b.cur == HP_W10_BATCH_MAX_BYTES);
    assert(b.max_seen == HP_W10_BATCH_MAX_BYTES);
    /* Invalid observation fails open (hold). */
    assert(hp_w10_batch_observe(&b, 0, 999999, 1) == HP_W10_BATCH_MAX_BYTES);
    /* Degenerate init clamps into [min, max]. */
    hp_w10_batch_init(&b, 4 * MIB, 2 * MIB, 64 * MIB);
    assert(b.min == 4 * MIB && b.max == 4 * MIB && b.cur == 4 * MIB);
}

/* Simulated prefetch advise loop: whatever adaptation does, the total
 * bytes advised equal the request exactly (work never dropped), every
 * slice is within [1, max] and the loop terminates. */
static void test_batch_work_never_dropped(void)
{
    static const struct { uint64_t latency_us; int pressure; } script[] = {
        {16000, -1}, {10, 0}, {10, 0}, {10, 0}, {10, 1}, {9000, 1},
        {250, -1}, {10, 0}, {10, 0}, {10, 0}, {10, 0}, {10, 0}, {10, 0},
    };
    hp_w10_batch_t b;
    hp_w10_batch_init(&b, HP_W10_BATCH_MIN_BYTES, HP_W10_BATCH_MAX_BYTES,
                      HP_W10_BATCH_DFLT_BYTES);
    uint64_t want = 200 * MIB + 12345, done = 0;
    size_t step = 0, slices = 0;
    while (done < want) {
        uint64_t len = want - done;
        if (len > b.cur) len = b.cur;
        assert(len >= 1 && len <= HP_W10_BATCH_MAX_BYTES);
        done += len;
        slices++;
        assert(slices < 10000);
        hp_w10_batch_observe(&b, len, script[step % 13].latency_us,
                             script[step % 13].pressure);
        step++;
        assert(b.cur >= HP_W10_BATCH_MIN_BYTES &&
               b.cur <= HP_W10_BATCH_MAX_BYTES);
    }
    assert(done == want);
}

static void test_frame_pressure(void)
{
    hp_w10_frame_t s = {0, 0, 0};
    assert(hp_w10_frame_state_pressure(&s, 1000) == -1); /* no sample */
    /* Slack: 20 ms actual vs 33.3 ms target (~600 permille). */
    hp_w10_frame_state_note(&s, 20000000LL, 33333333LL, 1000);
    assert(hp_w10_frame_state_pressure(&s, 1000) == 0);
    /* Sustained pressure: 50 ms vs 33.3 ms (~1500 permille) pulls the
     * EMA over the pressure line, not instantly (hysteresis by EMA). */
    hp_w10_frame_state_note(&s, 50000000LL, 33333333LL, 1033);
    assert(hp_w10_frame_state_pressure(&s, 1033) != 1); /* not instantly */
    for (int i = 0; i < 40; i++)
        hp_w10_frame_state_note(&s, 50000000LL, 33333333LL, 1066 + (uint64_t)i * 33);
    assert(hp_w10_frame_state_pressure(&s, 2400) == 1);
    /* Stale signal decays to unknown (fail-open). */
    assert(hp_w10_frame_state_pressure(&s, 2400 + HP_W10_FRAME_STALE_MS + 1) == -1);
    /* Bogus samples are rejected and keep the last state. */
    uint64_t notes = s.notes;
    hp_w10_frame_state_note(&s, 500000000LL, 33333333LL, 2500); /* spike */
    hp_w10_frame_state_note(&s, 20000000LL, 0, 2500);
    hp_w10_frame_state_note(&s, -5, 33333333LL, 2500);
    assert(s.notes == notes);
    /* Neutral band: actual ~= target is neither slack nor pressure. */
    hp_w10_frame_t n = {0, 0, 0};
    hp_w10_frame_state_note(&n, 33333333LL, 33333333LL, 5000);
    assert(hp_w10_frame_state_pressure(&n, 5000) == -1);
}

static void test_frame_wrapper(void)
{
    /* Fresh process state is unknown until notes arrive; after enough
     * slack notes the wrapper reports slack. (Pressure direction is
     * covered by the pure test; wrapper state is process-global.) */
    assert(hp_w10_frame_pressure() == -1);
    for (int i = 0; i < 20; i++)
        hp_w10_frame_note(20000000LL, 33333333LL);
    assert(hp_w10_frame_pressure() == 0);
    hp_w10_frame_note(999999999LL, 33333333LL); /* rejected spike */
    assert(hp_w10_frame_pressure() == 0);
}

static void test_cold_expiry(void)
{
    /* Sweep gate: slack + large map only; everything else keeps all. */
    assert(hp_w10_cold_sweep_allowed(1, 64, 0));
    assert(hp_w10_cold_sweep_allowed(1, 3, 9 * MIB));
    assert(!hp_w10_cold_sweep_allowed(1, 63, 8 * MIB));
    assert(!hp_w10_cold_sweep_allowed(0, 10000, 100 * MIB));  /* pressure */
    assert(!hp_w10_cold_sweep_allowed(-1, 10000, 100 * MIB)); /* unknown */
    /* Age gate. */
    assert(hp_w10_cold_entry_expired(10000, 10000 - HP_W10_COLD_AGE_FRAMES));
    assert(!hp_w10_cold_entry_expired(10000, 10000 - HP_W10_COLD_AGE_FRAMES + 1));
    assert(!hp_w10_cold_entry_expired(100, 200)); /* backwards: keep */
    /* Budget: scan cap. */
    hp_w10_cold_budget_t bd = {0, 0, 0};
    for (uint32_t i = 0; i < HP_W10_COLD_SCAN_CAP; i++)
        assert(hp_w10_cold_budget_scan(&bd));
    assert(!hp_w10_cold_budget_scan(&bd));
    /* Budget: erase + byte caps; one oversized entry may go alone. */
    hp_w10_cold_budget_t e = {0, 0, 0};
    assert(hp_w10_cold_budget_erase(&e, 5 * MIB));   /* alone, over cap */
    assert(!hp_w10_cold_budget_erase(&e, 1));        /* budget spent */
    hp_w10_cold_budget_t f = {0, 0, 0};
    for (uint32_t i = 0; i < HP_W10_COLD_ERASE_CAP; i++)
        assert(hp_w10_cold_budget_erase(&f, 1024));
    assert(!hp_w10_cold_budget_erase(&f, 1024));
    hp_w10_cold_budget_t g = {0, 0, 0};
    assert(hp_w10_cold_budget_erase(&g, 1500 * 1024));
    assert(!hp_w10_cold_budget_erase(&g, 1500 * 1024)); /* would pass 2 MiB */
    assert(hp_w10_cold_budget_erase(&g, 400 * 1024));   /* fits */
}

/* Simulated g_mem sweep with the same helpers the plugin uses: hot
 * entries survive, cold ones leave in bounded steps across sweeps. */
static void test_cold_sweep_simulation(void)
{
    enum { N = 200 };
    static uint64_t touch[N];
    static int alive[N];
    for (int i = 0; i < N; i++) { touch[i] = 0; alive[i] = 1; }
    touch[0] = 9990; /* hot */
    touch[1] = 9990; /* hot */
    uint64_t now = 10000;
    int total_erased = 0;
    for (int sweep = 0; sweep < 40; sweep++) {
        int entries = 0;
        for (int i = 0; i < N; i++) entries += alive[i];
        if (!hp_w10_cold_sweep_allowed(1, (uint64_t)entries, 0)) break;
        hp_w10_cold_budget_t bd = {0, 0, 0};
        int erased = 0;
        for (int i = 0; i < N; i++) {
            if (!alive[i]) continue;
            if (!hp_w10_cold_budget_scan(&bd)) break;
            if (!hp_w10_cold_entry_expired(now, touch[i])) continue;
            if (!hp_w10_cold_budget_erase(&bd, 4096)) continue;
            alive[i] = 0;
            erased++;
        }
        assert(erased <= (int)HP_W10_COLD_ERASE_CAP);
        total_erased += erased;
        now += HP_W10_COLD_SWEEP_FRAMES;
        touch[0] = touch[1] = now; /* hot entries keep being used */
        if (!erased) break;
    }
    assert(alive[0] && alive[1]);            /* hot survived */
    assert(total_erased == N - 2 - 0 || total_erased >= 130);
    /* Remaining cold entries, if any, are only held by the size gate
     * (map no longer large), never by an unbounded step. */
    int left = 0;
    for (int i = 0; i < N; i++) left += alive[i];
    assert(left < (int)HP_W10_COLD_MIN_ENTRIES);
}

static void test_env_flags(void)
{
    /* Default on, "=0"/empty off, for both kill-switches. */
    const char *names[] = {"HP_BATCH_ADAPT", "HP_COLD_EXPIRE"};
    for (int i = 0; i < 2; i++) {
        unsetenv(names[i]);
        assert(hp_w10_env_on(names[i]) == 1);
        setenv(names[i], "0", 1);
        assert(hp_w10_env_on(names[i]) == 0);
        setenv(names[i], "", 1);
        assert(hp_w10_env_on(names[i]) == 0);
        setenv(names[i], "1", 1);
        assert(hp_w10_env_on(names[i]) == 1);
        unsetenv(names[i]);
    }
}

int main(void)
{
    test_batch_shrink_grow_hysteresis();
    test_batch_work_never_dropped();
    test_frame_pressure();
    test_frame_wrapper();
    test_cold_expiry();
    test_cold_sweep_simulation();
    test_env_flags();
    printf("test_wave10: all ok\n");
    return 0;
}
