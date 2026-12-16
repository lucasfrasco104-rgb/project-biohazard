/*
 * test_wave9.c - host harness for wave9 items 6+7 (hp_wave9.h pure logic
 * + hp_wave9.c thermal spacing). Build/run:
 *   cc -std=c11 -Wall -Wextra -Werror -Wno-error=sign-compare \
 *      -fsanitize=address,undefined \
 *      -Iruntime/src -Iruntime/include \
 *      tools/test_wave9.c runtime/src/hp_wave9.c -lpthread -o /tmp/test_wave9
 *   /tmp/test_wave9
 * w64_log is stubbed here; no guest/Android code is linked.
 */
#define _GNU_SOURCE
#include <assert.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "hp_wave9.h"

/* hp_wave9.c declarations (also in w64.h; repeated here so the harness
 * does not need the full runtime header chain for its own calls). */
void hp_w9_thermal_note(int status);
int hp_w9_telem_mult(void);
int hp_w9_telem_adapt_on(void);

static int g_log_lines;
void w64_log(const char *fmt, ...)
{
    (void)fmt;
    g_log_lines++;
}

static void test_thermal_hysteresis(void)
{
    hp_w9_thermal_t t = { 0, -1, 0, 0 };
    assert(hp_w9_thermal_state_mult(&t, 0) == 1);
    /* Rise is immediate with status. */
    hp_w9_thermal_state_note(&t, 2, 1000); /* moderate */
    assert(hp_w9_thermal_state_mult(&t, 1000) == 2);
    hp_w9_thermal_state_note(&t, 3, 2000); /* severe */
    assert(hp_w9_thermal_state_mult(&t, 2000) == 4);
    hp_w9_thermal_state_note(&t, 6, 3000); /* shutdown -> cap 8x */
    assert(hp_w9_thermal_state_mult(&t, 3000) == 8);
    /* Unknown status is ignored, state holds. */
    hp_w9_thermal_state_note(&t, 99, 4000);
    assert(hp_w9_thermal_state_mult(&t, 4000) == 8);
    /* Fall needs sustained <= light, one step per 10 s (hysteresis):
     * a brief dip does not un-space telemetry. */
    hp_w9_thermal_state_note(&t, 1, 5000);
    assert(hp_w9_thermal_state_mult(&t, 14999) == 8);
    assert(hp_w9_thermal_state_mult(&t, 15000) == 4);
    assert(hp_w9_thermal_state_mult(&t, 24999) == 4);
    assert(hp_w9_thermal_state_mult(&t, 25000) == 2);
    assert(hp_w9_thermal_state_mult(&t, 35000) == 1);
    assert(hp_w9_thermal_state_mult(&t, 999999) == 1);
    /* Flap: moderate again mid-recovery re-raises immediately and the
     * good streak restarts from zero. */
    hp_w9_thermal_state_note(&t, 3, 100000);
    assert(hp_w9_thermal_state_mult(&t, 100000) == 4);
    hp_w9_thermal_state_note(&t, 0, 101000);
    hp_w9_thermal_state_note(&t, 2, 105000); /* warm again: streak broken, level holds */
    assert(hp_w9_thermal_state_mult(&t, 200000) == 4);
    hp_w9_thermal_state_note(&t, 1, 201000);
    assert(hp_w9_thermal_state_mult(&t, 210999) == 4);
    assert(hp_w9_thermal_state_mult(&t, 211000) == 2);
    puts("thermal hysteresis ok");
}

static void test_defer(void)
{
    hp_w9_defer_t d;
    memset(&d, 0, sizeof d);

    /* Normal window: emit at 150f. */
    hp_w9_defer_window_begin(&d, 0);
    assert(hp_w9_defer_decide(&d, 33.0f, 150, 5000) == 1);
    assert(d.defer_chunks == 0);

    /* Peak chunk enters deferral; hysteresis band (45..80) holds it;
     * a good chunk (<45) emits. Counters are the caller's and keep
     * accumulating across chunks -- simulated here. */
    hp_w9_defer_window_begin(&d, 10000);
    unsigned bucket_bad = 0;
    bucket_bad += 150;
    assert(hp_w9_defer_decide(&d, 120.0f, 150, 13000) == 0); /* enter */
    bucket_bad += 150;
    assert(hp_w9_defer_decide(&d, 60.0f, 300, 16000) == 0);  /* band: hold */
    bucket_bad += 150;
    assert(hp_w9_defer_decide(&d, 44.0f, 450, 19000) == 1);  /* recovered */
    assert(bucket_bad == 450);
    assert(d.defer_chunks == 2);

    /* Frame cap: 600f emits even if still bad. */
    hp_w9_defer_window_begin(&d, 0);
    assert(hp_w9_defer_decide(&d, 200.0f, 150, 1000) == 0);
    assert(hp_w9_defer_decide(&d, 200.0f, 300, 2000) == 0);
    assert(hp_w9_defer_decide(&d, 200.0f, 450, 3000) == 0);
    assert(hp_w9_defer_decide(&d, 200.0f, 600, 4000) == 1);

    /* Time cap: 10 s window age emits even if still bad. */
    hp_w9_defer_window_begin(&d, 0);
    assert(hp_w9_defer_decide(&d, 200.0f, 150, 3000) == 0);
    assert(hp_w9_defer_decide(&d, 200.0f, 300, 10000) == 1);

    /* Collapse: the first 150f already took >10 s -> never defers. */
    hp_w9_defer_window_begin(&d, 0);
    assert(hp_w9_defer_decide(&d, 900.0f, 150, 71000) == 1);
    assert(d.deferring == 0);

    /* Band chunk from normal state does not enter deferral. */
    hp_w9_defer_window_begin(&d, 0);
    assert(hp_w9_defer_decide(&d, 79.0f, 150, 5000) == 1);
    puts("defer ok");
}

static void test_percentile_idx(void)
{
    /* Pre-wave9 fixed indices at n=150 must be preserved exactly. */
    assert(hp_w9_percentile_idx(150, 50) == 75);
    assert(hp_w9_percentile_idx(150, 95) == 142);
    assert(hp_w9_percentile_idx(150, 99) == 148);
    assert(hp_w9_percentile_idx(600, 50) == 300);
    assert(hp_w9_percentile_idx(600, 99) == 594);
    assert(hp_w9_percentile_idx(1, 99) == 0);
    assert(hp_w9_percentile_idx(0, 50) == 0);
    puts("percentile ok");
}

static void test_dt_ring(void)
{
    hp_w9_dt_ring_t r;
    hp_w9_dt_ring_init(&r);
    float out[HP_W9_DT_RING_CAP];
    assert(hp_w9_dt_ring_snapshot(&r, out, HP_W9_DT_RING_CAP) == 0);
    for (unsigned i = 0; i < 700; i++)
        hp_w9_dt_ring_push(&r, (float)i);
    assert(r.count == HP_W9_DT_RING_CAP);
    assert(r.total == 700);
    assert(r.overwritten == 100);
    unsigned n = hp_w9_dt_ring_snapshot(&r, out, HP_W9_DT_RING_CAP);
    assert(n == 600);
    assert(out[0] == 100.0f && out[599] == 699.0f); /* overwrite-oldest, ordered */
    /* Snapshot smaller than count returns the newest entries. */
    float tail[3];
    assert(hp_w9_dt_ring_snapshot(&r, tail, 3) == 3);
    assert(tail[0] == 697.0f && tail[2] == 699.0f);
    /* Clear empties but keeps cumulative counters for diffing. */
    hp_w9_dt_ring_clear(&r);
    assert(r.count == 0 && r.total == 700 && r.overwritten == 100);
    hp_w9_dt_ring_push(&r, 16.0f);
    assert(hp_w9_dt_ring_snapshot(&r, out, HP_W9_DT_RING_CAP) == 1);
    assert(out[0] == 16.0f);
    puts("dt ring ok");
}

static hp_w9_dt_ring_t g_ring;
static void *pusher(void *arg)
{
    long base = (long)arg;
    for (long i = 0; i < 10000; i++)
        hp_w9_dt_ring_push(&g_ring, (float)(base + i));
    return NULL;
}

static void test_dt_ring_threads(void)
{
    hp_w9_dt_ring_init(&g_ring);
    pthread_t th[4];
    for (long i = 0; i < 4; i++)
        assert(pthread_create(&th[i], NULL, pusher, (void *)(i * 100000)) == 0);
    for (int i = 0; i < 4; i++)
        pthread_join(th[i], NULL);
    assert(g_ring.total == 40000);
    assert(g_ring.count == HP_W9_DT_RING_CAP);
    assert(g_ring.overwritten == 40000 - HP_W9_DT_RING_CAP);
    puts("dt ring threads ok");
}

static void test_spike_ring(void)
{
    hp_w9_spike_ring_t r;
    hp_w9_spike_ring_init(&r);
    for (unsigned i = 0; i < 70; i++) {
        hp_w9_spike_t s;
        memset(&s, 0, sizeof s);
        s.frame = i;
        s.dt_ms = 250.0f + (float)i;
        s.gp_n = 1;
        s.gp_us = 1000;
        hp_w9_spike_ring_push(&r, &s);
    }
    hp_w9_spike_t out[HP_W9_SPIKE_RING_CAP];
    uint64_t overwritten = 0;
    unsigned n = hp_w9_spike_ring_drain(&r, out, HP_W9_SPIKE_RING_CAP, &overwritten);
    assert(n == 64);
    assert(overwritten == 6);
    assert(out[0].frame == 6 && out[63].frame == 69);
    assert(r.count == 0 && r.total == 70);
    /* Second drain is empty; counters stay cumulative. */
    assert(hp_w9_spike_ring_drain(&r, out, HP_W9_SPIKE_RING_CAP, &overwritten) == 0);
    assert(overwritten == 6);
    puts("spike ring ok");
}

static void test_ratelimit(void)
{
    hp_w9_ratelimit_t r;
    memset(&r, 0, sizeof r);
    uint64_t suppressed = 999;
    assert(hp_w9_ratelimit_allow(&r, 0, 30000, &suppressed) == 1);
    assert(suppressed == 0);
    assert(hp_w9_ratelimit_allow(&r, 1000, 30000, &suppressed) == 0);
    assert(hp_w9_ratelimit_allow(&r, 2000, 30000, &suppressed) == 0);
    assert(hp_w9_ratelimit_allow(&r, 30000, 30000, &suppressed) == 1);
    assert(suppressed == 2); /* held-back lines are reported, not lost */
    puts("ratelimit ok");
}

static void test_env_flag(void)
{
    unsetenv("HP_W9_TEST_FLAG");
    assert(hp_w9_env_on("HP_W9_TEST_FLAG") == 1); /* default on */
    setenv("HP_W9_TEST_FLAG", "0", 1);
    assert(hp_w9_env_on("HP_W9_TEST_FLAG") == 0);
    setenv("HP_W9_TEST_FLAG", "", 1);
    assert(hp_w9_env_on("HP_W9_TEST_FLAG") == 0);
    setenv("HP_W9_TEST_FLAG", "1", 1);
    assert(hp_w9_env_on("HP_W9_TEST_FLAG") == 1);
    unsetenv("HP_W9_TEST_FLAG");
    puts("env flag ok");
}

/* hp_wave9.c end-to-end in a child so the cached flag is fresh:
 * HP_TELEM_ADAPT=0 must pin the multiplier at 1 even when hot. */
static void test_main_side_flag(void)
{
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        setenv("HP_TELEM_ADAPT", "0", 1);
        hp_w9_thermal_note(6);
        _exit(hp_w9_telem_adapt_on() == 0 && hp_w9_telem_mult() == 1 ? 0 : 1);
    }
    int status = 0;
    assert(waitpid(pid, &status, 0) == pid);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);

    pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        unsetenv("HP_TELEM_ADAPT");
        hp_w9_thermal_note(3); /* severe */
        _exit(hp_w9_telem_adapt_on() == 1 && hp_w9_telem_mult() == 4 ? 0 : 1);
    }
    assert(waitpid(pid, &status, 0) == pid);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    puts("main-side flag ok");
}

int main(void)
{
    test_thermal_hysteresis();
    test_defer();
    test_percentile_idx();
    test_dt_ring();
    test_dt_ring_threads();
    test_spike_ring();
    test_ratelimit();
    test_env_flag();
    test_main_side_flag();
    puts("ALL WAVE9 TESTS PASS");
    return 0;
}
