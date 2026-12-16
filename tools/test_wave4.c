/*
 * test_wave4.c - host harness for wave4 items 4/6/7.
 * Build: cc -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined \
 *          -Iruntime/include -Iruntime/src tools/test_wave4.c runtime/src/hp_wave4.c -lpthread
 * Run twice: plain, and HP_SCRATCH=0 HP_FRAME_RELIEF=0 HP_TRANSITION_CLEANUP=0
 * (kill-switches must restore malloc/no-pressure/no-cleanup behaviour).
 */
#define _GNU_SOURCE
#include "hp_wave4.h"
#include <assert.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* stubs for hp_wave4.c's runtime deps */
void w64_log(const char *fmt, ...) { (void)fmt; }
size_t w16len(const uint16_t *s) { size_t n = 0; if (s) while (s[n]) n++; return n; }
static int g_pool_step_calls, g_pool_step_budget;
int w64_fileobj_pool_step(int budget) { g_pool_step_calls++; g_pool_step_budget = budget; return 0; }

typedef struct { char *ptr; int slot; } hp_scratch_t;
char *hp_scratch_w16(const uint16_t *s, int len, hp_scratch_t *tok);
char *hp_scratch_dup(const char *s, hp_scratch_t *tok);
void hp_scratch_release(hp_scratch_t *tok);
void hp_wave4_note_presents(uint64_t presents, int paused);
int hp_wave4_frame_pressure(void);

static int off_mode(void) { const char *e = getenv("HP_SCRATCH"); return e && atoi(e) == 0; }

static void test_pure(void)
{
    /* scratch sizing: grow doubling, cap, oversized -> malloc (0) */
    assert(hp_scratch_want_cap(0, 10) == 512);
    assert(hp_scratch_want_cap(512, 512) == 512);
    assert(hp_scratch_want_cap(512, 513) == 1024);
    assert(hp_scratch_want_cap(2048, 4096) == 4096);
    assert(hp_scratch_want_cap(0, 4097) == 0);
    assert(hp_scratch_pick_slot(0) == 0);
    assert(hp_scratch_pick_slot(0x5) == 1);
    assert(hp_scratch_pick_slot(0xF) == -1);

    /* pressure hysteresis: 2 low to enter, band holds, 2 high to leave,
     * stall/paused/never-presented never enter */
    hp_pressure_t p = { 0, 0, 0 };
    assert(!hp_pressure_update(&p, 30, 0, 1000) && !p.on);   /* 15 fps, streak 1 */
    assert(hp_pressure_update(&p, 30, 0, 1060) && p.on);     /* streak 2 -> ON */
    assert(!hp_pressure_update(&p, 45, 0, 1150) && p.on);    /* 22.5 fps band holds */
    assert(!hp_pressure_update(&p, 60, 0, 1270) && p.on);    /* 30 fps, streak 1 */
    assert(!hp_pressure_update(&p, 0, 0, 1270) && p.on);     /* stall: hold, reset */
    assert(!hp_pressure_update(&p, 60, 0, 1390) && p.on);
    assert(hp_pressure_update(&p, 60, 0, 1510) && !p.on);    /* -> OFF */
    assert(!hp_pressure_update(&p, 0, 0, 1510) && !p.on);    /* loading != pressure */
    assert(!hp_pressure_update(&p, 10, 1, 1510) && !p.on);   /* paused */
    assert(!hp_pressure_update(&p, 10, 0, 0) && !p.on);      /* no present yet */
    assert(!hp_pressure_update(&p, 39, 0, 1600) && !p.on);
    assert(!hp_pressure_update(&p, 45, 0, 1690) && !p.on);   /* band resets streak */
    assert(!hp_pressure_update(&p, 39, 0, 1780) && !p.on);

    /* transition: resume after >=2 stall ticks only; pause resets */
    hp_transition_t t = { 0 };
    assert(!hp_transition_update(&t, 60, 0, 1000));
    assert(!hp_transition_update(&t, 0, 0, 1000));
    assert(!hp_transition_update(&t, 60, 0, 1060));          /* 1 stall tick: hitch */
    assert(!hp_transition_update(&t, 0, 0, 1060));
    assert(!hp_transition_update(&t, 0, 0, 1060));
    assert(hp_transition_update(&t, 60, 0, 1120));           /* load done */
    assert(!hp_transition_update(&t, 60, 0, 1180));          /* once only */
    assert(!hp_transition_update(&t, 0, 0, 1180));
    assert(!hp_transition_update(&t, 0, 0, 1180));
    assert(!hp_transition_update(&t, 0, 1, 1180));           /* backgrounded */
    assert(!hp_transition_update(&t, 60, 0, 1240));          /* resume != transition */
    assert(!hp_transition_update(&t, 0, 0, 0));              /* boot */

    /* cleanup step bounds */
    assert(hp_cleanup_step(64, 80, 8) == HP_CLEANUP_STEPS_PER_TICK);
    assert(hp_cleanup_step(2, 80, 8) == 2);
    assert(hp_cleanup_step(64, 10, 8) == 2);
    assert(hp_cleanup_step(64, 8, 8) == 0);
    assert(hp_cleanup_step(0, 80, 8) == 0);
    assert(hp_cleanup_step(64, 0, 8) == 0);
}

static void test_scratch(void)
{
    static const uint16_t path[] = u"C:\\Game\\re_chunk_000.pak";
    hp_scratch_t a, b, c, d, e;
    char *sa = hp_scratch_w16(path, -1, &a);
    assert(sa && !strcmp(sa, "C:\\Game\\re_chunk_000.pak"));
    if (off_mode()) assert(a.slot == -1); else assert(a.slot >= 0);

    /* nested borrows are independent (different slots / allocations) */
    char *sb = hp_scratch_dup("tmp", &b);
    assert(sb && !strcmp(sb, "tmp") && sb != sa);
    assert(!strcmp(sa, "C:\\Game\\re_chunk_000.pak"));
    char *sc = hp_scratch_w16(u"abc", 3, &c);
    char *sd = hp_scratch_w16(u"def", 3, &d);
    char *se = hp_scratch_w16(u"ghi", 3, &e);   /* 5th borrow: malloc fallback */
    assert(sc && sd && se);
    assert(!strcmp(sc, "abc") && !strcmp(sd, "def") && !strcmp(se, "ghi"));
    if (!off_mode()) assert(e.slot == -1);
    hp_scratch_release(&a); hp_scratch_release(&b); hp_scratch_release(&c);
    hp_scratch_release(&d); hp_scratch_release(&e);
    hp_scratch_release(&e);                     /* double release: no-op */

    /* reuse after release, surrogate pairs, NULL, explicit length */
    hp_scratch_t t;
    char *s1 = hp_scratch_w16(u"\U0001F600x", -1, &t);
    assert(s1 && !strcmp(s1, "\xF0\x9F\x98\x80x"));
    hp_scratch_release(&t);
    char *s2 = hp_scratch_w16(NULL, -1, &t);
    assert(s2 && s2[0] == 0);
    hp_scratch_release(&t);
    char *s3 = hp_scratch_w16(u"abcdef", 3, &t);
    assert(s3 && !strcmp(s3, "abc"));
    hp_scratch_release(&t);

    /* oversized (>4 KiB utf8) falls back to malloc and still converts */
    static uint16_t big[3000];
    for (int i = 0; i < 2999; i++) big[i] = 'x';
    big[2999] = 0;
    char *sbig = hp_scratch_w16(big, -1, &t);
    assert(sbig && strlen(sbig) == 2999 && t.slot == -1);
    hp_scratch_release(&t);
}

static void *thread_borrow(void *arg)
{
    (void)arg;
    for (int i = 0; i < 2000; i++) {
        hp_scratch_t t;
        char *s = hp_scratch_w16(u"C:\\Game\\save\\win64_save_data000.bin", -1, &t);
        assert(s && strstr(s, "win64_save_data000"));
        hp_scratch_release(&t);
    }
    return NULL;    /* TLS destructor frees slots; ASan leak-checks */
}

static void test_note_presents(void)
{
    uint64_t presents = 0;
    hp_wave4_note_presents(presents, 0);
    /* 15 fps for 2 ticks (delta 30/2s) */
    presents += 30; hp_wave4_note_presents(presents, 0);
    presents += 30; hp_wave4_note_presents(presents, 0);
    if (off_mode()) assert(!hp_wave4_frame_pressure());
    else assert(hp_wave4_frame_pressure());
    /* recover at 30 fps */
    presents += 60; hp_wave4_note_presents(presents, 0);
    presents += 60; hp_wave4_note_presents(presents, 0);
    assert(!hp_wave4_frame_pressure());
    /* load: 2 stall ticks then resume -> cleanup armed, pool stepped */
    int before = g_pool_step_calls;
    hp_wave4_note_presents(presents, 0);
    hp_wave4_note_presents(presents, 0);
    presents += 60; hp_wave4_note_presents(presents, 0);
    if (off_mode()) assert(g_pool_step_calls == before);
    else {
        assert(g_pool_step_calls > before);
        assert(g_pool_step_budget == HP_CLEANUP_BUDGET);
    }
    /* scratch still works after the trim generation bump */
    hp_scratch_t t;
    char *s = hp_scratch_w16(u"after-load", -1, &t);
    assert(s && !strcmp(s, "after-load"));
    hp_scratch_release(&t);
}

int main(void)
{
    test_pure();
    test_scratch();
    pthread_t th[8];
    for (int i = 0; i < 8; i++) assert(!pthread_create(&th[i], NULL, thread_borrow, NULL));
    for (int i = 0; i < 8; i++) assert(!pthread_join(th[i], NULL));
    test_note_presents();
    printf("wave4 harness: all checks passed (%s)\n", off_mode() ? "kill-switches off" : "default on");
    return 0;
}
