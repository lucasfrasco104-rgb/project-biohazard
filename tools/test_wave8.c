/*
 * test_wave8.c - host harness for hp_wave8.h (wave8 items 6-7).
 * Build: gcc -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined \
 *          -I runtime/src tools/test_wave8.c -o /tmp/test_wave8
 */
#include "hp_wave8.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static void test_flags(void)
{
    assert(hp_w8_flag_on(NULL, 1) == 1);
    assert(hp_w8_flag_on("", 1) == 1);
    assert(hp_w8_flag_on("0", 1) == 0);
    assert(hp_w8_flag_on("1", 0) == 1);
    assert(hp_w8_flag_on("junk", 1) == 1);
    assert(hp_w8_env_u64(NULL, 32, 16, 512) == 32);
    assert(hp_w8_env_u64("", 32, 16, 512) == 32);
    assert(hp_w8_env_u64("junk", 32, 16, 512) == 32);
    assert(hp_w8_env_u64("-5", 32, 16, 512) == 32);
    assert(hp_w8_env_u64("1", 32, 16, 512) == 16);   /* clamped low */
    assert(hp_w8_env_u64("9999", 32, 16, 512) == 512); /* clamped high */
    assert(hp_w8_env_u64("64", 32, 16, 512) == 64);
    assert(hp_w8_env_u64("0", 2, 0, 20) == 0);
}

static void test_pace(void)
{
    const uint64_t MiB = 1ull << 20;
    /* Defaults as wired in prefetch.c: 32 MiB burst, 2 ms, 1500 ms cap. */
    hp_w8_pace_t p = { .enabled = 1, .burst_bytes = 32 * MiB,
                       .sleep_ms = 2, .max_delay_ms = 1500 };
    /* 16 MiB chunks: yield on every second chunk, never drop a chunk. */
    assert(hp_w8_pace_note(&p, 16 * MiB) == 0);
    assert(hp_w8_pace_note(&p, 16 * MiB) == 2);
    assert(p.yields == 1 && p.delayed_ms == 2 && p.since_yield == 0);
    assert(hp_w8_pace_note(&p, 16 * MiB) == 0);
    assert(hp_w8_pace_note(&p, 16 * MiB) == 2);
    /* A single huge note yields once and resets (no catch-up sleeps). */
    assert(hp_w8_pace_note(&p, 640 * MiB) == 2);
    assert(p.since_yield == 0);

    /* Delay cap: fail open, capped latches, no further sleeps ever. */
    hp_w8_pace_t q = { .enabled = 1, .burst_bytes = 16 * MiB,
                       .sleep_ms = 10, .max_delay_ms = 25 };
    assert(hp_w8_pace_note(&q, 16 * MiB) == 10);
    assert(hp_w8_pace_note(&q, 16 * MiB) == 10);
    assert(hp_w8_pace_note(&q, 16 * MiB) == 0); /* 20+10 > 25: cap */
    assert(q.capped == 1 && q.delayed_ms == 20 && q.yields == 2);
    assert(hp_w8_pace_note(&q, 16 * MiB) == 0);
    assert(hp_w8_pace_note(&q, 16 * MiB) == 0);

    /* Exact cap boundary is allowed. */
    hp_w8_pace_t r = { .enabled = 1, .burst_bytes = 16 * MiB,
                       .sleep_ms = 10, .max_delay_ms = 20 };
    assert(hp_w8_pace_note(&r, 16 * MiB) == 10);
    assert(hp_w8_pace_note(&r, 16 * MiB) == 10);
    assert(r.capped == 0 && r.delayed_ms == 20);

    /* Disabled / degenerate configs never sleep. */
    hp_w8_pace_t off = { .enabled = 0, .burst_bytes = 16 * MiB,
                         .sleep_ms = 2, .max_delay_ms = 1500 };
    assert(hp_w8_pace_note(&off, 1ull << 30) == 0);
    hp_w8_pace_t zb = { .enabled = 1, .burst_bytes = 0,
                        .sleep_ms = 2, .max_delay_ms = 1500 };
    assert(hp_w8_pace_note(&zb, 1ull << 30) == 0);
    hp_w8_pace_t zs = { .enabled = 1, .burst_bytes = 16 * MiB,
                        .sleep_ms = 0, .max_delay_ms = 1500 };
    assert(hp_w8_pace_note(&zs, 1ull << 30) == 0);
    assert(hp_w8_pace_note(NULL, 16 * MiB) == 0);
    /* Zero-byte notes never trigger a yield. */
    hp_w8_pace_t z = { .enabled = 1, .burst_bytes = 16 * MiB,
                       .sleep_ms = 2, .max_delay_ms = 1500 };
    assert(hp_w8_pace_note(&z, 0) == 0 && z.since_yield == 0);
}

static void test_release(void)
{
    /* enabled, allocated, readers, black_users */
    assert(hp_w8_mf_release_ok(1, 1, 0, 0) == 1);
    assert(hp_w8_mf_release_ok(0, 1, 0, 0) == 0); /* kill-switch */
    assert(hp_w8_mf_release_ok(1, 0, 0, 0) == 0); /* nothing to free */
    assert(hp_w8_mf_release_ok(1, 1, 1, 0) == 0); /* reader alive */
    assert(hp_w8_mf_release_ok(1, 1, 0, 1) == 0); /* buffer may Lock */
    assert(hp_w8_mf_release_ok(1, 1, 2, 3) == 0);
    /* Fail-closed: negative counters (corruption/underflow) never
     * release; only exactly zero on both counters does. */
    assert(hp_w8_mf_release_ok(1, 1, -1, -1) == 0);
    assert(hp_w8_mf_release_ok(1, 1, -1, 0) == 0);
    assert(hp_w8_mf_release_ok(1, 1, 0, -1) == 0);
}

int main(void)
{
    test_flags();
    test_pace();
    test_release();
    puts("test_wave8: all ok");
    return 0;
}
