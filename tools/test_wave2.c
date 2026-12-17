/*
 * test_wave2.c - host harness for wave2 pure logic (runtime/src/hp_wave2.h).
 *
 * Build & run (host, no Android/game files):
 *   gcc -O1 -Wall -Wextra -Werror -Iruntime/src \
 *       -fsanitize=address,undefined tools/test_wave2.c -o /tmp/test_wave2
 *   /tmp/test_wave2
 *
 * Covers: dynprio mode parse (default protect-only/demote OFF,
 * HP_DYNPRIO=1 demote for bisect, =0 registry off), demote-machine
 * engage only after sustained slow fps in gameplay,
 * hysteresis release, anti-starvation relief cycle, pause/pregame/
 * counter-reset restore, protected (negative base nice) workers, nice
 * cap, poll backoff and idle wait-slice arithmetic.
 */
#include <stdio.h>
#include <stdlib.h>
#include "hp_wave2.h"

static int failures;
#define CHECK(cond) do { \
    if (!(cond)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); failures++; } \
} while (0)

/* Feed samples every 2 s at a constant fps; returns last action and
 * counts transitions into demotes/restores when non-NULL. */
static int feed(hp_dynp_t *m, uint64_t *now, uint64_t *presents,
                int fps, int seconds, int paused,
                int *demotes, int *restores)
{
    int last = HP_DYNP_NONE;
    for (int t = 0; t < seconds; t += 2) {
        *now += 2000;
        *presents += (uint64_t)fps * 2;
        int reason = HP_DYNP_R_NONE;
        int a = hp_dynp_note(m, *now, *presents, paused, &reason);
        if (a == HP_DYNP_DEMOTE && demotes) (*demotes)++;
        if (a == HP_DYNP_RESTORE && restores) (*restores)++;
        if (a != HP_DYNP_NONE) last = a;
    }
    return last;
}

static void test_parse_mode(void)
{
    /* Default (unset/empty): protect-only, demotion OFF -- the
     * 0.5.22 regression fix. Demotion needs an explicit opt-in. */
    CHECK(hp_dynp_parse_mode(NULL) == HP_DYNP_MODE_PROTECT);
    CHECK(hp_dynp_parse_mode("") == HP_DYNP_MODE_PROTECT);
    CHECK(hp_dynp_parse_mode("1") == HP_DYNP_MODE_DEMOTE);
    CHECK(hp_dynp_parse_mode("2") == HP_DYNP_MODE_DEMOTE);
    CHECK(hp_dynp_parse_mode("-1") == HP_DYNP_MODE_DEMOTE);
    CHECK(hp_dynp_parse_mode("0") == HP_DYNP_MODE_OFF);
    CHECK(hp_dynp_parse_mode("abc") == HP_DYNP_MODE_OFF);
    CHECK(hp_dynp_parse_mode(" 0") == HP_DYNP_MODE_OFF);
}

static void test_target_nice(void)
{
    CHECK(hp_dynp_target_nice(0, 5) == 5);          /* normal -> +5      */
    CHECK(hp_dynp_target_nice(4, 5) == 9);          /* below-normal      */
    CHECK(hp_dynp_target_nice(10, 5) == 12);        /* idle: capped      */
    CHECK(hp_dynp_target_nice(15, 5) == 15);        /* past cap: no-op   */
    CHECK(hp_dynp_target_nice(-6, 5) == HP_DYNP_PROTECTED);  /* above   */
    CHECK(hp_dynp_target_nice(-16, 5) == HP_DYNP_PROTECTED); /* audio   */
    CHECK(hp_dynp_target_nice(0, 0) == 1);          /* delta clamped     */
    CHECK(hp_dynp_target_nice(0, 99) == 8);
}

static void test_engage_and_release(void)
{
    hp_dynp_t m; hp_dynp_init(&m);
    uint64_t now = 0, presents = 5000;   /* already in gameplay */
    int reason = HP_DYNP_R_NONE;
    CHECK(hp_dynp_note(&m, now, presents, 0, &reason) == HP_DYNP_NONE);
    int dem = 0, res = 0;
    /* 30 fps: never engages. */
    feed(&m, &now, &presents, 30, 20, 0, &dem, &res);
    CHECK(dem == 0 && m.state == HP_DYNP_OFF);
    /* 12 fps for 2 s: not yet sustained (needs >= 3 s observed; the
     * first slow sample credits its own 2 s interval, no more). */
    feed(&m, &now, &presents, 12, 2, 0, &dem, &res);
    CHECK(dem == 0);
    /* 4 s observed slow total: engages exactly once (not after the
     * old extra feed period, which needed 6 s observed). */
    feed(&m, &now, &presents, 12, 2, 0, &dem, &res);
    CHECK(dem == 1 && m.state == HP_DYNP_DEMOTED);
    feed(&m, &now, &presents, 12, 2, 0, &dem, &res);
    CHECK(dem == 1 && m.state == HP_DYNP_DEMOTED);
    CHECK(m.fps_x10 == 120);
    /* Hysteresis band 21 fps: stays demoted, no flapping. */
    feed(&m, &now, &presents, 21, 6, 0, &dem, &res);
    CHECK(dem == 1 && res == 0 && m.state == HP_DYNP_DEMOTED);
    /* Recovery: one 2 s sample at 30 fps already proves >= 2 s fast
     * (interval credit), so it restores without an extra feed period. */
    feed(&m, &now, &presents, 30, 2, 0, &dem, &res);
    CHECK(res == 1 && m.state == HP_DYNP_OFF);
    feed(&m, &now, &presents, 30, 8, 0, &dem, &res);
    CHECK(m.state == HP_DYNP_OFF);
    CHECK(res >= 1);
    CHECK(m.demoted_total_ms > 0);
}

static void test_relief_cycle(void)
{
    hp_dynp_t m; hp_dynp_init(&m);
    uint64_t now = 0, presents = 5000;
    hp_dynp_note(&m, now, presents, 0, NULL);
    int dem = 0, res = 0;
    /* Continuous 10 fps for 60 s: demote/relief must alternate so
     * workers periodically run at base priority (no starvation), and
     * demoted time must be bounded by the 12 s ceiling per cycle. */
    feed(&m, &now, &presents, 10, 60, 0, &dem, &res);
    CHECK(dem >= 3);
    CHECK(res >= 2);                 /* reliefs happened */
    CHECK(m.reliefs >= 2);
    CHECK(dem - res <= 1);           /* never double-demoted */
    /* Pause restores immediately, whatever the state. */
    now += 2000; presents += 20;
    int a = hp_dynp_note(&m, now, presents, 1, NULL);
    CHECK(m.state == HP_DYNP_OFF);
    if (a == HP_DYNP_RESTORE) res++;
    /* After pause, slow fps must re-sustain before re-engaging. */
    dem = 0;
    feed(&m, &now, &presents, 10, 2, 0, &dem, NULL);
    CHECK(dem == 0);
}

static void test_pregame_and_reset(void)
{
    hp_dynp_t m; hp_dynp_init(&m);
    uint64_t now = 0, presents = 100;    /* menu/loading */
    hp_dynp_note(&m, now, presents, 0, NULL);
    int dem = 0;
    feed(&m, &now, &presents, 5, 30, 0, &dem, NULL);
    /* presents crossed 1800 during the feed at 5 fps only after
     * (1800-100)/10 = 170 s, so still pregame here: no demote. */
    CHECK(presents < HP_DYNP_MIN_PRESENTS);
    CHECK(dem == 0 && m.state == HP_DYNP_OFF);

    /* Counter reset while demoted restores. */
    hp_dynp_t m2; hp_dynp_init(&m2);
    now = 0; presents = 9000;
    hp_dynp_note(&m2, now, presents, 0, NULL);
    feed(&m2, &now, &presents, 10, 8, 0, NULL, NULL);
    CHECK(m2.state == HP_DYNP_DEMOTED);
    now += 2000;
    int reason = HP_DYNP_R_NONE;
    int a = hp_dynp_note(&m2, now, 10, 0, &reason);
    CHECK(a == HP_DYNP_RESTORE && reason == HP_DYNP_R_RESET);
    CHECK(m2.state == HP_DYNP_OFF);
}

static void test_poll_and_slice(void)
{
    /* Backoff: 50us-style doubling with cap, reset on change. Here in
     * ms units: 1,2,4,8,8... */
    uint32_t cur = 1;
    cur = hp_poll_next_ms(cur, 0, 1, 8); CHECK(cur == 2);
    cur = hp_poll_next_ms(cur, 0, 1, 8); CHECK(cur == 4);
    cur = hp_poll_next_ms(cur, 0, 1, 8); CHECK(cur == 8);
    cur = hp_poll_next_ms(cur, 0, 1, 8); CHECK(cur == 8);
    cur = hp_poll_next_ms(cur, 1, 1, 8); CHECK(cur == 1);

    /* Idle slice: heartbeat cap when nothing pending. */
    CHECK(hp_idle_slice_ms(UINT32_MAX, UINT32_MAX, 0, 100) == 100);
    /* Deadline wins. */
    CHECK(hp_idle_slice_ms(30, UINT32_MAX, 0, 100) == 30);
    /* WM_TIMER due wins over heartbeat. */
    CHECK(hp_idle_slice_ms(UINT32_MAX, 7, 0, 100) == 7);
    /* Host pump cadence wins (preserves old 5 ms behaviour). */
    CHECK(hp_idle_slice_ms(UINT32_MAX, UINT32_MAX, 5, 100) == 5);
    /* Never zero (would busy-spin). */
    CHECK(hp_idle_slice_ms(0, 0, 0, 100) == 1);
}

int main(void)
{
    test_parse_mode();
    test_target_nice();
    test_engage_and_release();
    test_relief_cycle();
    test_pregame_and_reset();
    test_poll_and_slice();
    if (failures) { printf("FAIL (%d checks)\n", failures); return 1; }
    printf("OK wave2 logic (dynprio + idle-poll)\n");
    return 0;
}
