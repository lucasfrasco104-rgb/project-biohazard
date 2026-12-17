/*
 * test_hotpath.c - host harness for hp_hotpath.h (pump timer fast path).
 * Build/run:
 *   cc -std=c11 -Wall -Wextra -Werror \
 *      -fsanitize=address,undefined \
 *      -Iruntime/src tools/test_hotpath.c -o /tmp/test_hotpath
 *   /tmp/test_hotpath
 * No guest/Android code is linked.
 */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>

#include "hp_hotpath.h"

/* Skip decision: only when fast path on AND no live timers. Any live
 * timer (or kill-switch off) must take the exact old scan path. */
static void test_pump_skip_decision(void)
{
    assert(hp_hp_pump_skip(1, 0) == 1);   /* fast on, no timers: skip */
    assert(hp_hp_pump_skip(1, 1) == 0);   /* one timer: scan */
    assert(hp_hp_pump_skip(1, 32) == 0);  /* full table: scan */
    assert(hp_hp_pump_skip(0, 0) == 0);   /* kill-switch: old path */
    assert(hp_hp_pump_skip(0, 5) == 0);
    /* A negative count can only be a bookkeeping bug: never skip on it,
     * fall back to the authoritative scan under the lock. */
    assert(hp_hp_pump_skip(1, -1) == 0);
}

/* Timer-count bookkeeping transitions used by SetTimer/KillTimer:
 * new slot +1, replace same (hwnd,id) +0, kill existing -1,
 * kill missing +0, never below zero. */
static void test_timer_count_transitions(void)
{
    int n = 0;
    n = hp_hp_timer_count_after_set(n, 0);  assert(n == 1); /* new */
    n = hp_hp_timer_count_after_set(n, 0);  assert(n == 2); /* new */
    n = hp_hp_timer_count_after_set(n, 1);  assert(n == 2); /* replace */
    n = hp_hp_timer_count_after_kill(n, 1); assert(n == 1); /* killed 1 */
    n = hp_hp_timer_count_after_kill(n, 0); assert(n == 1); /* no match */
    n = hp_hp_timer_count_after_kill(n, 5); assert(n == 0); /* clamped */
    n = hp_hp_timer_count_after_kill(n, 1); assert(n == 0); /* floor */
}

/* Simulated pump loop: with no timers every pump skips; the moment a
 * timer exists pumps scan again; after kill they skip again. Counts
 * must add up to total pumps (telemetry consistency). */
static void test_pump_loop_accounting(void)
{
    int timers = 0;
    uint64_t calls = 0, skipped = 0;
    for (int frame = 0; frame < 1000; frame++) {
        if (frame == 100) timers = hp_hp_timer_count_after_set(timers, 0);
        if (frame == 200) timers = hp_hp_timer_count_after_kill(timers, 1);
        for (int peek = 0; peek < 4; peek++) {
            calls++;
            if (hp_hp_pump_skip(1, timers)) skipped++;
        }
    }
    assert(calls == 4000);
    assert(skipped == 3600); /* 900 timer-less frames x 4 peeks */
}

int main(void)
{
    test_pump_skip_decision();
    test_timer_count_transitions();
    test_pump_loop_accounting();
    printf("test_hotpath: OK\n");
    return 0;
}
