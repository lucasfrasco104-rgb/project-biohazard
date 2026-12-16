/*
 * test_wave12.c - host harness for wave12 items 2/4/6 (hp_wave12.h).
 * Build/run:
 *   cc -std=c11 -Wall -Wextra -Werror \
 *      -fsanitize=address,undefined \
 *      -Iruntime/src tools/test_wave12.c -o /tmp/test_wave12
 *   /tmp/test_wave12
 * No guest/Android code is linked; cntvct values are simulated.
 */
#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "hp_wave12.h"

static uint64_t lcg(uint64_t *s)
{
    *s = *s * 6364136223846793005ull + 1442695040888963407ull;
    return *s >> 11;
}

/* Item 2: scale exactness across plausible cntfrq values. */
static void test_tick_scale(void)
{
    static const uint64_t freqs[] = {
        1000000ull, 13000000ull, 19200000ull, 24000000ull,
        26000000ull, 10000000ull, 100000000ull
    };
    const uint64_t anchor = 123456789ull;   /* ms since boot at init */
    const uint64_t cnt0 = 987654321ull;
    for (size_t i = 0; i < sizeof freqs / sizeof freqs[0]; i++) {
        uint64_t f = freqs[i], mul = hp_w12_qpc_mul(f);
        assert(mul != 0);
        /* At init, tick is exactly the anchor (old epoch preserved). */
        assert(hp_w12_tick_ms(anchor, cnt0, cnt0, mul) == anchor);
        /* Simulated true durations: tick error vs true ms is the
         * <1 ms truncation plus fixed-point rounding (<0.1 ms/day
         * at these frequencies); assert <=2 ms even at 24 h. */
        static const uint64_t dur_ms[] = { 1, 16, 1000, 3600000ull,
                                           86400000ull };
        for (size_t j = 0; j < sizeof dur_ms / sizeof dur_ms[0]; j++) {
            uint64_t delta = (uint64_t)(((unsigned __int128)f *
                                         dur_ms[j]) / 1000);
            uint64_t tick = hp_w12_tick_ms(anchor, cnt0 + delta,
                                           cnt0, mul);
            uint64_t want = anchor + dur_ms[j];
            uint64_t err = tick > want ? tick - want : want - tick;
            assert(err <= 2);
            if (dur_ms[j] <= 3600000ull) assert(err <= 1);
        }
    }
    /* freq == reported QPC Hz: scale is identity. */
    assert(hp_w12_qpc_mul(10000000ull) == (1ull << 32));
    assert(hp_w12_qpc_elapsed(cnt0 + 10000, cnt0,
                              hp_w12_qpc_mul(10000000ull)) == 10000);
    assert(hp_w12_qpc_mul(0) == 0);
}

/* Item 2: monotonicity + exact tick/QPC consistency, incl. wraps. */
static void test_tick_monotonic_consistent(void)
{
    const uint64_t f = 13000000ull, mul = hp_w12_qpc_mul(f);
    const uint64_t anchor = 0xFFFFFFF0ull;  /* near 32-bit wrap */
    uint64_t cnt = 5000000000ull;
    const uint64_t cnt0 = cnt;
    uint64_t prev_tick = hp_w12_tick_ms(anchor, cnt, cnt0, mul);
    uint64_t prev_qpc = hp_w12_qpc_elapsed(cnt, cnt0, mul);
    uint64_t seed = 0x1234567ull;
    for (int i = 0; i < 200000; i++) {
        cnt += lcg(&seed) % 100000;         /* 0 .. ~7.7 ms steps */
        uint64_t tick = hp_w12_tick_ms(anchor, cnt, cnt0, mul);
        uint64_t qpc = hp_w12_qpc_elapsed(cnt, cnt0, mul);
        assert(tick >= prev_tick);          /* monotonic */
        assert(qpc >= prev_qpc);
        /* Consistency by construction: tick is anchor + QPC/10000,
         * so the two clocks can never drift apart. */
        assert(tick == anchor + qpc / HP_W12_QPC_PER_MS);
        prev_tick = tick;
        prev_qpc = qpc;
    }
    /* 32-bit GetTickCount wraps like Windows; 64-bit does not. */
    uint64_t t = hp_w12_tick_ms(anchor, cnt0 + f /* +1 s */, cnt0, mul);
    assert(t == anchor + 1000);
    assert((uint32_t)t == (uint32_t)(anchor + 1000));
    /* cntvct 64-bit wrap: unsigned delta stays correct. */
    uint64_t w0 = UINT64_MAX - f / 2;       /* 0.5 s before wrap */
    uint64_t w1 = f / 2 - 1;               /* 0.5 s after wrap */
    uint64_t tw = hp_w12_tick_ms(anchor, w1, w0, mul);
    assert(tw >= anchor + 998 && tw <= anchor + 1000);
}

/* Item 6: bounded burst, guaranteed periodic yield. */
static void test_yield_policy(void)
{
    hp_w12_yield_t y = { 0, 0 };
    assert(hp_w12_yield_decide(&y) == 16);
    assert(hp_w12_yield_decide(&y) == 64);
    assert(hp_w12_yield_decide(&y) == 256);
    assert(hp_w12_yield_decide(&y) == 0);   /* real sched_yield */
    assert(y.burst == 0);
    assert(hp_w12_yield_decide(&y) == 16);  /* burst restarts */

    /* In any window, a yield happens at least every MAX+1 calls and
     * total pause per burst is bounded (16+64+256=336 hints). */
    hp_w12_yield_t y2 = { 0, 0 };
    int since_yield = 0, yields = 0;
    uint64_t pauses = 0;
    for (int i = 0; i < 10000; i++) {
        uint32_t p = hp_w12_yield_decide(&y2);
        if (p == 0) {
            yields++;
            since_yield = 0;
        } else {
            pauses += p;
            assert(++since_yield <= (int)HP_W12_YIELD_MAX_PAUSE);
        }
    }
    assert(yields == 2500);
    assert(pauses == 2500ull * 336ull);

    /* Timestamped gate: first/isolated calls yield at once; only a
     * tight burst pauses, and a >2 ms gap resets it. */
    hp_w12_yield_t y3 = { 0, 0 };
    assert(hp_w12_yield_decide_at(&y3, 1000) == 0);  /* first: yield */
    assert(hp_w12_yield_decide_at(&y3, 1000) == 16); /* burst starts */
    assert(hp_w12_yield_decide_at(&y3, 1001) == 64);
    assert(hp_w12_yield_decide_at(&y3, 1003) == 256); /* gap 2: burst */
    assert(hp_w12_yield_decide_at(&y3, 1003) == 0);   /* burst cap */
    assert(hp_w12_yield_decide_at(&y3, 1020) == 0);   /* isolated */
    assert(hp_w12_yield_decide_at(&y3, 1020) == 16);
    assert(hp_w12_yield_decide_at(&y3, 2000) == 0);   /* gap resets */
    assert(hp_w12_yield_decide_at(&y3, 1999) == 0);   /* backwards: yield */
}

/* Item 4: counter layout -- distinct lines, exact stride. */
static hp_w12_counter64_t spin_like[6];
static hp_w12_counter32_t bucket_like[64];
static void test_counter_layout(void)
{
    for (int i = 0; i < 6; i++) {
        assert(((uintptr_t)&spin_like[i] % 64) == 0);
        if (i) assert((char *)&spin_like[i] -
                      (char *)&spin_like[i - 1] == 64);
    }
    for (int i = 0; i < 64; i++) {
        assert(((uintptr_t)&bucket_like[i] % 64) == 0);
        if (i) assert((char *)&bucket_like[i] -
                      (char *)&bucket_like[i - 1] == 64);
    }
    /* Mirror of the wobj_t hot tail: consecutive _Alignas(64) fields
     * land on distinct lines (production asserts the real struct). */
    struct hot_tail {
        char cold[100];
        _Alignas(64) _Atomic int32_t signaled;
        _Alignas(64) _Atomic int32_t count;
        _Alignas(64) _Atomic uint32_t waiters;
        _Alignas(64) _Atomic uint32_t spinners;
        _Alignas(64) _Atomic uint32_t multi_waiters;
    };
    assert(offsetof(struct hot_tail, signaled) % 64 == 0);
    assert(offsetof(struct hot_tail, count) -
           offsetof(struct hot_tail, signaled) == 64);
    assert(offsetof(struct hot_tail, waiters) -
           offsetof(struct hot_tail, count) == 64);
    assert(offsetof(struct hot_tail, spinners) -
           offsetof(struct hot_tail, waiters) == 64);
    assert(offsetof(struct hot_tail, multi_waiters) -
           offsetof(struct hot_tail, spinners) == 64);
    assert(sizeof(struct hot_tail) % 64 == 0);
}

int main(void)
{
    test_tick_scale();
    test_tick_monotonic_consistent();
    test_yield_policy();
    test_counter_layout();
    printf("test_wave12: all ok\n");
    return 0;
}
