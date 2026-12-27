/*
 * test_audit_10107.c - host regression harness for the
 * 2026-12-27 audit fixes in runtime/src/k32_sync.c:
 *
 *   B1  SubmitThreadpoolWork with pthread_create failing must not
 *       leave pending > 0 (WaitForThreadpoolWorkCallbacks would
 *       hang forever); RegisterWaitForSingleObject /
 *       CreateTimerQueueTimer / CreateThreadpoolTimer fail
 *       cleanly instead of detaching an uninitialised pthread_t.
 *   B3  heap_alloc/heap_realloc with a size near SIZE_MAX return
 *       NULL instead of wrapping to a tiny block.
 *   B4  semaphore guest overflow fails without changing the
 *       count (incl. add near INT32_MAX), invalid creation is
 *       rejected, the internal +1 path still clamps.
 *   B6  CriticalSection with tid 0 acquires for real instead of
 *       matching a free lock's owner == 0 recursively.
 *   B8  arena free-list realloc failure keeps the old list valid
 *       (capacity only rises after success).
 *
 * pthread_create/realloc are interposed by macro rename around
 * the k32_sync.c include only, so failure can be forced.
 *
 * Build & run (from repo root):
 *   gcc -g -fsanitize=address,undefined -Iruntime/src \
 *       -Iruntime/include tools/test_audit_10107.c \
 *       -o /tmp/test_audit_10107 -lpthread -lm
 *   W64_LOWMEM=1 /tmp/test_audit_10107
 */
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "w64.h"

/* ---- host stubs for core.c/k32_sync.c externs ---- */
uint64_t es3_eh_image_base;
w64_module_t g_mods[W64_MAX_MODULES];
int g_nmods;
const w64_modspec_t w64_modspecs[1] = { { 0 } };
const int w64_nmodspecs = 0;
char w64_gamedir[1024] = ".";
char w64_userdir[1024] = "./user";
void w64_fonts_init(void) {}
void w64_memreport_start(void) {}
int w64_module_attach(w64_module_t *m) { (void)m; return 0; }
w64_module_t *w64_module_by_va(uint64_t va) { (void)va; return NULL; }
w64_module_t *w64_module_find(const char *name) { (void)name; return NULL; }
w64_module_t *w64_module_by_base(uint64_t base) { (void)base; return NULL; }
uint64_t w64_module_export(w64_module_t *m, const char *name)
{ (void)m; (void)name; return 0; }
int w64_modules_init(const char *gamedir) { (void)gamedir; return 0; }
void w64_modules_thread_attach(CPU *c) { (void)c; }
int w64_native_code(uint64_t va) { (void)va; return 0; }
void w64_native_call(CPU *c, uint64_t fn) { (void)c; (void)fn; }
int w64_reported_cpus(void) { return 8; }
uint64_t w64_tls_array_new(void)
{ return (uint64_t)(uintptr_t)calloc(1, 4096); }
void w64_tls_array_free(uint64_t arr) { free((void *)(uintptr_t)arr); }
void hp_guest_sample_start(void) {}
void hp_guest_sample_unblock_self(void) {}
void hp_superlog_start(void) {}
void hp_cheats_init(void) {}
void hp_scan_init(void) {}
int hp_w9_telem_mult(void) { return 1; }
int hp_wave4_frame_pressure(void) { return 0; }

#include "../runtime/src/core.c"

/* ---- failure interposition for k32_sync.c only ---- */
static int g_fail_create;
static int test_pthread_create(pthread_t *th, const pthread_attr_t *at,
                               void *(*fn)(void *), void *arg)
{
    if (g_fail_create) return EAGAIN;
    return pthread_create(th, at, fn, arg);
}
static int g_fail_realloc;
static void *test_realloc(void *p, size_t n)
{
    if (g_fail_realloc) return NULL;
    return realloc(p, n);
}
#define pthread_create test_pthread_create
#define realloc test_realloc
#include "../runtime/src/k32_sync.c"
#undef pthread_create
#undef realloc

static uint64_t call_hle(void (*fn)(CPU *), uint64_t a0, uint64_t a1,
                         uint64_t a2, uint64_t a3)
{
    static uint64_t stack[64];
    CPU c;
    memset(&c, 0, sizeof c);
    stack[8] = 0xDEAD0000ull;
    c.rsp = (uint64_t)(uintptr_t)&stack[8];
    c.rcx = a0;
    c.rdx = a1;
    c.r8 = a2;
    c.r9 = a3;
    fn(&c);
    assert(c.rsp == (uint64_t)(uintptr_t)&stack[9]);
    return c.rax;
}

static uint32_t wait0(uint64_t h)
{
    return w64_wait_objs(1, &h, 0, 0);
}

/* B3: giant sizes fail cleanly, old block survives realloc. */
static void test_heap_overflow(void)
{
    assert(heap_alloc(SIZE_MAX - 8, 0) == NULL);
    assert(heap_alloc(SIZE_MAX, 1) == NULL);
    assert(heap_alloc(SIZE_MAX - HHDR - 63, 0) == NULL);
    void *p = heap_alloc(64, 0);
    assert(p);
    memset(p, 0xA5, 64);
    assert(heap_realloc(p, SIZE_MAX - 8, 0) == NULL);
    assert(((uint8_t *)p)[0] == 0xA5 && ((uint8_t *)p)[63] == 0xA5);
    heap_free(p);
    printf("B3 heap overflow ok\n");
}

/* B4: guest overflow fails, count untouched; creation validated;
 * internal path clamps. */
static void test_semaphore(void)
{
    uint64_t sem = call_hle(CreateSemaphoreW_, 0, 2, 3, 0);
    assert(sem);
    uint32_t prev = 999;
    assert(w64_sem_release_fast(sem, INT32_MAX,
                                (uint64_t)(uintptr_t)&prev) == 0);
    assert(prev == 999);
    assert(wait0(sem) == WAIT_OBJECT_0);
    assert(wait0(sem) == WAIT_OBJECT_0);
    assert(wait0(sem) == WAIT_TIMEOUT); /* count was still 2 */

    /* invalid creations are rejected (Windows semantics) */
    assert(call_hle(CreateSemaphoreW_, 0, (uint64_t)-1, 3, 0) == 0);
    assert(call_hle(CreateSemaphoreW_, 0, 0, 0, 0) == 0);
    assert(call_hle(CreateSemaphoreW_, 0, 0, (uint64_t)-5, 0) == 0);
    assert(call_hle(CreateSemaphoreW_, 0, 4, 3, 0) == 0);

    /* internal host path: +1 clamps at max, never fails */
    uint64_t isem = w64_sem_create(1, 1);
    assert(isem);
    w64_sem_release(isem);
    w64_sem_release(isem);
    assert(wait0(isem) == WAIT_OBJECT_0);
    assert(wait0(isem) == WAIT_TIMEOUT);
    /* internal max <= 0 meant unclamped: still creates + posts */
    uint64_t usem = w64_sem_create(0, 0);
    assert(usem);
    w64_sem_release(usem);
    assert(wait0(usem) == WAIT_OBJECT_0);
    printf("B4 semaphore ok\n");
}

/* B6: tid 0 must acquire, not recurse into a free lock. */
static void test_cs_tid0(void)
{
    static uint64_t guest_cs[8];
    memset(guest_cs, 0, sizeof guest_cs);
    cs_lock_t *m = cs_lock_of((uint64_t)(uintptr_t)guest_cs);
    assert(m);
    cs_enter(m, 0);
    assert(m->rec == 1);
    assert(atomic_load(&m->state) == 1); /* really acquired */
    /* a second tid-0 tryenter must fail: the lock is held */
    assert(cs_tryenter(m, 0) == 0);
    cs_leave(m);
    assert(atomic_load(&m->state) == 0);
    /* normal recursive path unchanged */
    cs_enter(m, 0x1000);
    cs_enter(m, 0x1000);
    assert(m->rec == 2);
    assert(cs_tryenter(m, 0x2000) == 0);
    cs_leave(m);
    cs_leave(m);
    assert(atomic_load(&m->state) == 0);
    printf("B6 cs tid0 ok\n");
}

/* B1/B2: forced pthread_create failure. */
static void test_thread_create_failure(void)
{
    uint64_t work = call_hle(CreateThreadpoolWork_, 0x1000, 0, 0, 0);
    assert(work);
    g_fail_create = 1;
    call_hle(SubmitThreadpoolWork_, work, 0, 0, 0);
    /* Must return immediately: pending was undone. Before the
     * fix this hung forever (the harness would time out). */
    call_hle(WaitForThreadpoolWorkCallbacks_, work, 0, 0, 0);
    assert(((tpw_t *)(uintptr_t)work)->pending == 0);

    assert(call_hle(CreateThreadpoolTimer_, 0x1000, 0, 0, 0) == 0);

    uint64_t out = 0xDEAD;
    CPU c;
    static uint64_t stack[64];
    memset(&c, 0, sizeof c);
    stack[8] = 0xDEAD0000ull;
    stack[13] = 0; /* arg5 flags */
    c.rsp = (uint64_t)(uintptr_t)&stack[8];
    c.rcx = (uint64_t)(uintptr_t)&out;
    c.rdx = 0; c.r8 = 0x1000; c.r9 = 0;
    RegisterWaitForSingleObject_(&c);
    assert(c.rax == 0);
    assert(out == 0);

    out = 0xDEAD;
    memset(&c, 0, sizeof c);
    stack[12] = 0; /* arg4 due */
    stack[13] = 0; /* arg5 period */
    c.rsp = (uint64_t)(uintptr_t)&stack[8];
    c.rcx = (uint64_t)(uintptr_t)&out;
    c.rdx = 0; c.r8 = 0x1000; c.r9 = 0;
    CreateTimerQueueTimer_(&c);
    assert(c.rax == 0);
    assert(out == 0);
    g_fail_create = 0;
    /* CloseThreadpoolWork leaks the object by design (guest may
     * still reference it); free it here so LeakSanitizer stays
     * meaningful for the rest of the harness. */
    tpw_t *w = (tpw_t *)(uintptr_t)work;
    pthread_mutex_destroy(&w->m);
    pthread_cond_destroy(&w->cv);
    free(w);
    printf("B1/B2 thread create failure ok\n");
}

/* B8: arena free-list realloc failure keeps the old list. */
static void test_arena_realloc_failure(void)
{
    if (!arena_on()) {
        printf("B8 arena skipped (arena off; run W64_LOWMEM=1)\n");
        return;
    }
    void *p = heap_alloc(1u << 20, 0);
    assert(p);
    assert(in_arena(p));
    /* Force the free-list grow path on free, then fail it. */
    int saved_cap = g_capfree;
    g_capfree = g_nfree;
    g_fail_realloc = 1;
    heap_free(p); /* must not crash or corrupt the list */
    g_fail_realloc = 0;
    g_capfree = saved_cap;
    assert(g_free != NULL);
    /* arena still allocates and frees normally afterwards */
    void *q = heap_alloc(1u << 20, 0);
    assert(q);
    heap_free(q);
    printf("B8 arena realloc failure ok\n");
}

int main(void)
{
    test_heap_overflow();
    test_semaphore();
    test_cs_tid0();
    test_thread_create_failure();
    test_arena_realloc_failure();
    printf("test_audit_10107 PASS\n");
    return 0;
}
