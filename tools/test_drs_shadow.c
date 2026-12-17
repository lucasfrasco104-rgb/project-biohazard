/*
 * test_drs_shadow.c - host harness for hp_drs_shadow.h (shadow-only
 * DRS controller; it never applies a resolution change).
 * Build/run:
 *   cc -std=c11 -Wall -Wextra -Werror \
 *      -fsanitize=address,undefined \
 *      -Iruntime/src tools/test_drs_shadow.c -o /tmp/test_drs_shadow
 *   /tmp/test_drs_shadow
 * No guest/Android code is linked.
 *
 * Window inputs mirror the [spike-prof] 150f aggregates at cap 30
 * (target 33.33 ms): shares are permille of window dt.
 */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>

#include "hp_drs_shadow.h"

/* Sustained presentation-bound overload steps down, one step per
 * 2 windows + cooldown; floor holds. ~20.8 fps outdoors on the phone
 * was dt~48 ms with pres 58-62%: that shape must step down. */
static void test_down_gpu_and_floor(void)
{
    hp_drs_shadow_t s;
    hp_drs_shadow_init(&s);
    assert(hp_drs_step_pct(s.step) == 100);
    /* window 1: streak only */
    assert(hp_drs_shadow_feed(&s, 30, 48000, 600, 350, 0, 0)
           == HP_DRS_HOLD_STREAK);
    assert(s.step == 0);
    /* window 2: would step to 85% */
    assert(hp_drs_shadow_feed(&s, 30, 48000, 600, 350, 0, 0)
           == HP_DRS_DOWN_GPU);
    assert(s.step == 1 && hp_drs_step_pct(s.step) == 85);
    /* cooldown suppresses the next 2 overload windows */
    assert(hp_drs_shadow_feed(&s, 30, 48000, 600, 350, 0, 0)
           == HP_DRS_HOLD_COOLDOWN);
    assert(hp_drs_shadow_feed(&s, 30, 48000, 600, 350, 0, 0)
           == HP_DRS_HOLD_COOLDOWN);
    assert(s.step == 1);
    /* then streak + step to 70%, cooldown, streak + step to 55% */
    assert(hp_drs_shadow_feed(&s, 30, 48000, 600, 350, 0, 0)
           == HP_DRS_HOLD_STREAK);
    assert(hp_drs_shadow_feed(&s, 30, 48000, 600, 350, 0, 0)
           == HP_DRS_DOWN_GPU);
    assert(hp_drs_step_pct(s.step) == 70);
    hp_drs_shadow_feed(&s, 30, 48000, 600, 350, 0, 0);
    hp_drs_shadow_feed(&s, 30, 48000, 600, 350, 0, 0);
    hp_drs_shadow_feed(&s, 30, 48000, 600, 350, 0, 0);
    assert(hp_drs_shadow_feed(&s, 30, 48000, 600, 350, 0, 0)
           == HP_DRS_DOWN_GPU);
    assert(hp_drs_step_pct(s.step) == 55);
    /* floor: further overload never goes below 55% */
    assert(hp_drs_shadow_feed(&s, 30, 60000, 700, 250, 0, 0)
           == HP_DRS_HOLD_FLOOR);
    assert(s.step == HP_DRS_STEP_COUNT - 1);
    assert(s.changes == 3);
}

/* CPU-bound overload (guest CPU/IO stalls, pres low) must never step
 * down: fewer pixels cannot fix it. Neither may gate-bound windows
 * (pause/no-surface) or invalid input. */
static void test_never_down_cpu_gate_invalid(void)
{
    hp_drs_shadow_t s;
    hp_drs_shadow_init(&s);
    for (int i = 0; i < 10; i++)
        assert(hp_drs_shadow_feed(&s, 30, 90000, 150, 800, 0, 0)
               == HP_DRS_HOLD_CPU);
    for (int i = 0; i < 10; i++)
        assert(hp_drs_shadow_feed(&s, 30, 90000, 100, 100, 0, 700)
               == HP_DRS_HOLD_GATE);
    assert(hp_drs_shadow_feed(&s, 0, 48000, 600, 350, 0, 0)
           == HP_DRS_HOLD_INVALID);
    assert(hp_drs_shadow_feed(&s, 30, 0, 600, 350, 0, 0)
           == HP_DRS_HOLD_INVALID);
    assert(hp_drs_shadow_feed(&s, 999, 48000, 600, 350, 0, 0)
           == HP_DRS_HOLD_INVALID);
    /* overload with neither pres nor cpu dominant: no evidence */
    assert(hp_drs_shadow_feed(&s, 30, 48000, 300, 300, 0, 0)
           == HP_DRS_HOLD_OK);
    assert(s.step == 0 && s.changes == 0);
}

/* At the cap with proven slack (pace share high) the step comes back
 * up, but only after 4 headroom windows + cooldown; a single good
 * window between bad ones resets the streak (no oscillation). */
static void test_up_headroom_no_oscillation(void)
{
    hp_drs_shadow_t s;
    hp_drs_shadow_init(&s);
    hp_drs_shadow_feed(&s, 30, 48000, 600, 350, 0, 0);
    assert(hp_drs_shadow_feed(&s, 30, 48000, 600, 350, 0, 0)
           == HP_DRS_DOWN_GPU);
    /* dt at target, pace 25% = real slack; cooldown eats 2 windows */
    assert(hp_drs_shadow_feed(&s, 30, 33333, 300, 400, 250, 0)
           == HP_DRS_HOLD_COOLDOWN);
    assert(hp_drs_shadow_feed(&s, 30, 33333, 300, 400, 250, 0)
           == HP_DRS_HOLD_COOLDOWN);
    for (int i = 0; i < 3; i++)
        assert(hp_drs_shadow_feed(&s, 30, 33333, 300, 400, 250, 0)
               == HP_DRS_HOLD_STREAK);
    assert(hp_drs_shadow_feed(&s, 30, 33333, 300, 400, 250, 0)
           == HP_DRS_UP_HEADROOM);
    assert(s.step == 0 && hp_drs_step_pct(s.step) == 100);
    /* alternating overload/headroom forever: never changes */
    hp_drs_shadow_t t;
    hp_drs_shadow_init(&t);
    for (int i = 0; i < 50; i++) {
        hp_drs_shadow_feed(&t, 30, 48000, 600, 350, 0, 0);
        hp_drs_shadow_feed(&t, 30, 33333, 300, 400, 250, 0);
    }
    assert(t.step == 0 && t.changes == 0);
    /* inside budget at step 0: plain hold, no streaks */
    assert(hp_drs_shadow_feed(&t, 30, 33333, 450, 450, 80, 0)
           == HP_DRS_HOLD_OK);
    /* step pct clamps */
    assert(hp_drs_step_pct(-1) == 100);
    assert(hp_drs_step_pct(99) == 55);
}

int main(void)
{
    test_down_gpu_and_floor();
    test_never_down_cpu_gate_invalid();
    test_up_headroom_no_oscillation();
    printf("test_drs_shadow: OK\n");
    return 0;
}
