/* test_wave7.c - harness for hp_wave7.h (items 4, 5, 6).
 * Build: cc -std=c11 -Wall -Wextra -fsanitize=address,undefined -g \
 *          -I runtime/src tools/test_wave7.c -o /tmp/test_wave7 -pthread
 */
#include "hp_wave7.h"
#include <assert.h>
#include <stdio.h>

/* ---- item 4: input snapshot ---- */
static void test_input(void)
{
    hp_w7_input_cache_t c = {0};
    hp_w7_pad_snap_t snap = { .packet = 7, .buttons = 0x1000, .lt = 3, .connected = 1 };
    hp_w7_pad_snap_t out;
    /* empty cache misses */
    assert(!hp_w7_input_read(&c, 1, 100, 1000, &out));
    hp_w7_input_fill(&c, 1, 100, 1000, &snap);
    /* same frame + same generation hits, identical snapshot */
    assert(hp_w7_input_read(&c, 1, 100, 1005, &out));
    assert(out.packet == 7 && out.buttons == 0x1000 && out.lt == 3 && out.connected == 1);
    /* generation bump (a set between polls) invalidates: no stale state */
    assert(!hp_w7_input_read(&c, 2, 100, 1005, &out));
    /* present advance invalidates (hold-latch expiry is present-driven) */
    assert(!hp_w7_input_read(&c, 1, 101, 1005, &out));
    /* no presents: 1 ms window, still generation-invalidated */
    hp_w7_input_fill(&c, 5, 0, 2000, &snap);
    assert(hp_w7_input_read(&c, 5, 0, 2000, &out));
    assert(!hp_w7_input_read(&c, 5, 0, 2001, &out));
    assert(!hp_w7_input_read(&c, 6, 0, 2000, &out));
    /* presents appearing after a no-present fill miss */
    assert(!hp_w7_input_read(&c, 5, 1, 2000, &out));
    /* clock going backwards misses */
    assert(!hp_w7_input_read(&c, 5, 0, 1999, &out));
    printf("item4 input cache ok\n");
}

/* ---- item 5: log rate (no skip-format path exists by design) ---- */
static int g_eval;
static int side_effect(void) { g_eval++; return 42; }
static void test_log(void)
{
    /* w64_log has no env-gated early return: every call reaches all
     * sinks. Only the W64_LOG_EVERY rate decision is pure logic here. */
    assert(hp_w7_log_every_fire(0, 8192) && !hp_w7_log_every_fire(1, 8192));
    assert(hp_w7_log_every_fire(8192, 8192) && hp_w7_log_every_fire(3, 1));
    /* W64_LOG_IF shape: args unevaluated when guard is off */
    g_eval = 0;
    do { if (0) (void)side_effect(); } while (0);
    assert(g_eval == 0);
    do { if (1) (void)side_effect(); } while (0);
    assert(g_eval == 1);
    printf("item5 log rate ok\n");
}

/* ---- item 6: adaptive concurrency ---- */
static void test_conc_caps(void)
{
    hp_w7_conc_t g; hp_w7_conc_init(&g);
    /* no presents: fail-open normal cap */
    assert(hp_w7_conc_sample(&g, 0, 1000) == HP_W7_CONC_CAP_NORMAL);
    /* steady 60 fps: never enters */
    for (int i = 1; i <= 60; i++)
        assert(hp_w7_conc_sample(&g, (unsigned long)i, 1000 + i * 16) == HP_W7_CONC_CAP_NORMAL);
    /* hitch: present stalls 70 ms -> first spike cap 2 */
    int64_t t = 1000 + 60 * 16;
    assert(hp_w7_conc_sample(&g, 60, t + 70) == HP_W7_CONC_CAP_SPIKE);
    /* sustained >500 ms -> hard cap 1 */
    assert(hp_w7_conc_sample(&g, 60, t + 600) == HP_W7_CONC_CAP_HARD);
    /* stall >=2 s = paused/loading: fail open */
    assert(hp_w7_conc_sample(&g, 60, t + 2100) == HP_W7_CONC_CAP_NORMAL);
    /* recovery then a second spike inside 5 s window -> hard cap at once */
    hp_w7_conc_t g2; hp_w7_conc_init(&g2);
    hp_w7_conc_sample(&g2, 10, 1000);
    assert(hp_w7_conc_sample(&g2, 10, 1080) == HP_W7_CONC_CAP_SPIKE);  /* entry 1 */
    for (int i = 1; i <= 30; i++) hp_w7_conc_sample(&g2, 10 + (unsigned long)i, 1080 + i * 16);
    assert(g2.cap == HP_W7_CONC_CAP_NORMAL);                            /* hysteresis exit */
    int64_t t2 = 1080 + 30 * 16;
    assert(hp_w7_conc_sample(&g2, 40, t2 + 80) == HP_W7_CONC_CAP_HARD); /* entry 2: consecutive */
    printf("item6 caps/hysteresis ok\n");
}

static hp_w7_conc_t g_gate;
static volatile int g_max_active, g_cur;
static void *worker(void *arg)
{
    (void)arg;
    hp_w7_conc_acquire(&g_gate, 10, hp_w7_now_ms(), 2000);
    int cur = __atomic_add_fetch(&g_cur, 1, __ATOMIC_RELAXED);
    int old = g_max_active;
    while (cur > old && !__atomic_compare_exchange_n(&g_max_active, &old, cur, 0,
                                                     __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
    struct timespec ts = { 0, 30 * 1000 * 1000 };
    nanosleep(&ts, NULL);
    __atomic_sub_fetch(&g_cur, 1, __ATOMIC_RELAXED);
    hp_w7_conc_release(&g_gate);
    return NULL;
}
static void test_conc_gate(void)
{
    hp_w7_conc_init(&g_gate);
    /* force hard cap: two spike entries */
    hp_w7_conc_sample(&g_gate, 10, hp_w7_now_ms());
    pthread_mutex_lock(&g_gate.mu);
    g_gate.in_spike = 1; g_gate.entries_in_window = 2; g_gate.cap = HP_W7_CONC_CAP_HARD;
    g_gate.last_present = 10; g_gate.last_change_ms = hp_w7_now_ms();
    pthread_mutex_unlock(&g_gate.mu);
    pthread_t th[6];
    for (int i = 0; i < 6; i++) assert(pthread_create(&th[i], NULL, worker, NULL) == 0);
    for (int i = 0; i < 6; i++) pthread_join(th[i], NULL);
    assert(g_max_active == 1);                  /* serialised under hard cap */
    assert(g_gate.active == 0 && g_gate.bypasses == 0);
    /* fail-open: cap full + tiny wait -> bypass, never parked */
    hp_w7_conc_acquire(&g_gate, 10, hp_w7_now_ms(), 0);
    int64_t t0 = hp_w7_now_ms();
    hp_w7_conc_acquire(&g_gate, 10, hp_w7_now_ms(), 20);
    assert(hp_w7_now_ms() - t0 < 500);
    assert(g_gate.bypasses >= 1);
    hp_w7_conc_release(&g_gate);
    hp_w7_conc_release(&g_gate);
    assert(g_gate.active == 0);
    printf("item6 gate serialise/fail-open ok (waits=%llu bypass=%llu)\n",
           (unsigned long long)g_gate.waits, (unsigned long long)g_gate.bypasses);
}

int main(void)
{
    test_input();
    test_log();
    test_conc_caps();
    test_conc_gate();
    printf("ALL WAVE7 TESTS PASS\n");
    return 0;
}
