/*
 * test_guest_sample.c - host harness for hp_guest_sample.h pure
 * logic (.pdata binary search, JIT snapshot predecessor search,
 * host range classification, atomic per-function counting).
 * Build/run:
 *   cc -std=c11 -Wall -Wextra -Werror \
 *      -fsanitize=address,undefined \
 *      -Iruntime/src tools/test_guest_sample.c -o /tmp/test_guest_sample
 *   /tmp/test_guest_sample
 * No guest/Android code is linked (core.c hooks are stubbed below).
 */
#define _GNU_SOURCE
#include <assert.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "hp_guest_sample.h"

/* Stubs for the core.c hooks declared in the header. */
int w64_guest_sample_signal_all(int sig, int *skipped_idle_out)
{
    (void)sig;
    if (skipped_idle_out)
        *skipped_idle_out = 0;
    return 0;
}
long w64_guest_sample_main_tid(void) { return 0; }

static void test_pdata(void)
{
    /* Triples {begin,end,unwind}, sorted, with gaps. */
    static const uint32_t tab[] = {
        0x1000, 0x1100, 0x9000,
        0x1100, 0x1180, 0x9010, /* adjacent */
        0x2000, 0x3000, 0x9020, /* gap before */
        0x3000, 0x3000, 0x9030, /* degenerate: never matches */
        0x4000, 0x14000, 0x9040, /* huge function */
    };
    uint32_t b = 0, e = 0;
    assert(hp_gs_pdata_lookup(tab, 5, 0x1000, &b, &e) && b == 0x1000 && e == 0x1100);
    assert(hp_gs_pdata_lookup(tab, 5, 0x10FF, &b, &e) && b == 0x1000);
    assert(hp_gs_pdata_lookup(tab, 5, 0x1100, &b, &e) && b == 0x1100 && e == 0x1180);
    assert(!hp_gs_pdata_lookup(tab, 5, 0x1180, &b, &e)); /* gap */
    assert(!hp_gs_pdata_lookup(tab, 5, 0x0FFF, &b, &e)); /* before first */
    assert(hp_gs_pdata_lookup(tab, 5, 0x2FFF, &b, &e) && b == 0x2000);
    assert(!hp_gs_pdata_lookup(tab, 5, 0x3000, &b, &e)); /* degenerate */
    assert(hp_gs_pdata_lookup(tab, 5, 0x13FFF, &b, &e) && b == 0x4000 && e == 0x14000);
    assert(!hp_gs_pdata_lookup(tab, 5, 0x14000, &b, &e)); /* end exclusive */
    assert(!hp_gs_pdata_lookup(tab, 0, 0x1000, &b, &e));
    assert(!hp_gs_pdata_lookup(NULL, 5, 0x1000, &b, &e));
    assert(hp_gs_pdata_lookup(tab, 5, 0x1000, NULL, NULL));
    /* Single entry. */
    assert(hp_gs_pdata_lookup(tab, 1, 0x1050, &b, &e) && b == 0x1000);
    assert(!hp_gs_pdata_lookup(tab, 1, 0x2000, &b, &e));
    printf("pdata ok\n");
}

static void test_snapshot(void)
{
    static const hp_gs_entry_t e[] = {
        { 0x10000, 0x140001000ull },
        { 0x10400, 0x140002000ull },
        { 0x20000, 0x140003000ull },
    };
    assert(hp_gs_snapshot_lookup(e, 3, 0x0FFFF, 0x100000) == 0);
    assert(hp_gs_snapshot_lookup(e, 3, 0x10000, 0x100000) == 0x140001000ull);
    assert(hp_gs_snapshot_lookup(e, 3, 0x103FF, 0x100000) == 0x140001000ull);
    assert(hp_gs_snapshot_lookup(e, 3, 0x10400, 0x100000) == 0x140002000ull);
    assert(hp_gs_snapshot_lookup(e, 3, 0x1FFFF, 0x100000) == 0x140002000ull);
    assert(hp_gs_snapshot_lookup(e, 3, 0x20000, 0x100000) == 0x140003000ull);
    /* Beyond max_off from the last entry: not guest. */
    assert(hp_gs_snapshot_lookup(e, 3, 0x20000 + 0x100000, 0x100000) == 0);
    assert(hp_gs_snapshot_lookup(e, 3, 0x20000 + 0xFFFFF, 0x100000) == 0x140003000ull);
    assert(hp_gs_snapshot_lookup(e, 0, 0x10000, 0x100000) == 0);
    assert(hp_gs_snapshot_lookup(NULL, 3, 0x10000, 0x100000) == 0);
    printf("snapshot ok\n");
}

static void test_ranges(void)
{
    static const hp_gs_range_t r[] = {
        { 0x1000, 0x2000, HP_GS_DXVK, 0 },
        { 0x3000, 0x4000, HP_GS_LIBC, 0 },
        { 0x4000, 0x5000, HP_GS_MAIN, 0 },
    };
    assert(hp_gs_range_lookup(r, 3, 0x0FFF) == HP_GS_OTHER);
    assert(hp_gs_range_lookup(r, 3, 0x1000) == HP_GS_DXVK);
    assert(hp_gs_range_lookup(r, 3, 0x1FFF) == HP_GS_DXVK);
    assert(hp_gs_range_lookup(r, 3, 0x2000) == HP_GS_OTHER); /* gap */
    assert(hp_gs_range_lookup(r, 3, 0x3ABC) == HP_GS_LIBC);
    assert(hp_gs_range_lookup(r, 3, 0x4000) == HP_GS_MAIN);
    assert(hp_gs_range_lookup(r, 3, 0x9999) == HP_GS_OTHER);
    assert(hp_gs_range_lookup(r, 0, 0x1000) == HP_GS_OTHER);
    printf("ranges ok\n");
}

#define T_SLOTS 1024u
static hp_gs_slot_t t_slots[T_SLOTS];

static void *count_worker(void *arg)
{
    long id = (long)arg;
    for (int i = 0; i < 10000; i++) {
        /* Same hot key from every thread + one per-thread key. */
        assert(hp_gs_count(t_slots, T_SLOTS - 1, 0x140001000ull, id == 0));
        assert(hp_gs_count(t_slots, T_SLOTS - 1,
                           0x140100000ull + (uint64_t)id * 0x1000ull, 0));
    }
    return NULL;
}

static void test_count(void)
{
    memset(t_slots, 0, sizeof t_slots);
    assert(!hp_gs_count(t_slots, T_SLOTS - 1, 0, 0)); /* key 0 invalid */
    pthread_t th[8];
    for (long i = 0; i < 8; i++)
        assert(pthread_create(&th[i], NULL, count_worker, (void *)i) == 0);
    for (int i = 0; i < 8; i++)
        pthread_join(th[i], NULL);
    uint64_t hot = 0, hot_main = 0, total = 0;
    for (uint32_t h = 0; h < T_SLOTS; h++) {
        uint64_t key = atomic_load(&t_slots[h].key);
        if (!key)
            continue;
        total += atomic_load(&t_slots[h].n);
        if (key == 0x140001000ull) {
            hot = atomic_load(&t_slots[h].n);
            hot_main = atomic_load(&t_slots[h].n_main);
        }
    }
    assert(hot == 80000);
    assert(hot_main == 10000);
    assert(total == 160000);
    /* Full table: new keys dropped, existing keys still count. */
    static hp_gs_slot_t small[4];
    memset(small, 0, sizeof small);
    for (uint64_t k = 1; k <= 4; k++)
        assert(hp_gs_count(small, 3, 0x140000000ull + k * 0x1000ull, 0));
    assert(!hp_gs_count(small, 3, 0x140099000ull, 0));
    assert(hp_gs_count(small, 3, 0x140001000ull, 1));
    printf("count ok\n");
}

static volatile sig_atomic_t g_test_hits;
static void test_sigusr1_handler(int sig) { (void)sig; g_test_hits++; }

static void test_verdict(void)
{
    /* Delivery proof state machine (1.0.25: sent>0, samples=0). */
    assert(hp_gs_window_verdict(1000, 900, 0) == HP_GS_VERDICT_CONFIRMED);
    assert(hp_gs_window_verdict(0, 5, 0) == HP_GS_VERDICT_CONFIRMED);
    assert(hp_gs_window_verdict(0, 0, 0) == HP_GS_VERDICT_NO_DATA);
    assert(hp_gs_window_verdict(0, 0, 5) == HP_GS_VERDICT_NO_DATA);
    assert(hp_gs_window_verdict(1000, 0, 0) == HP_GS_VERDICT_WARN);
    assert(hp_gs_window_verdict(1000, 0, 1) == HP_GS_VERDICT_STOP);
    assert(hp_gs_window_verdict(1000, 0, 7) == HP_GS_VERDICT_STOP);
    printf("verdict ok\n");
}

static void test_unblock(void)
{
    /* Reproduce the 1.0.25 mask, then prove the fix on self. */
    sigset_t set, cur;
    sigemptyset(&set);
    sigaddset(&set, SIGUSR1);
    assert(pthread_sigmask(SIG_BLOCK, &set, NULL) == 0);
    assert(hp_gs_unblock_sigusr1() == 1); /* was blocked */
    assert(pthread_sigmask(SIG_BLOCK, NULL, &cur) == 0);
    assert(sigismember(&cur, SIGUSR1) == 0); /* now unblocked */
    assert(hp_gs_unblock_sigusr1() == 0); /* idempotent */
    /* Handler + unblocked mask = synchronous delivery on
     * raise (the sampler self-test mechanism). While blocked,
     * the same raise only pends -- the 1.0.25 failure. */
    struct sigaction sa, old;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = test_sigusr1_handler;
    sigemptyset(&sa.sa_mask);
    assert(sigaction(SIGUSR1, &sa, &old) == 0);
    g_test_hits = 0;
    raise(SIGUSR1);
    assert(g_test_hits == 1);
    assert(pthread_sigmask(SIG_BLOCK, &set, NULL) == 0);
    raise(SIGUSR1);
    assert(g_test_hits == 1); /* pending, handler did not run */
    assert(hp_gs_unblock_sigusr1() == 1);
    assert(g_test_hits == 2); /* pending signal delivered */
    assert(sigaction(SIGUSR1, &old, NULL) == 0);
    printf("unblock ok\n");
}

int main(void)
{
    test_pdata();
    test_snapshot();
    test_ranges();
    test_count();
    test_verdict();
    test_unblock();
    printf("test_guest_sample PASS\n");
    return 0;
}
