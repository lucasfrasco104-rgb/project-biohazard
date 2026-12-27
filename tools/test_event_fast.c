/*
 * test_event_fast.c - host harness for the HLE-extra leaf
 * event/semaphore fast paths (SetEvent/ResetEvent/
 * ReleaseSemaphore + WSA aliases).
 *
 * The fast path (se_hle_fast in w64_jit.c) and the slow HLE entry
 * points share w64_event_set_fast / w64_event_reset_fast /
 * w64_sem_release_fast in k32_sync.c, so this test pins the shared
 * semantics both paths must keep: manual/auto-reset events, reset,
 * waiter wake, invalid handle, wrong-type handle (mutex SetEvent
 * returns 1 today -- mirror, not "fix"; file handle returns 0),
 * semaphore prev-out / add<=0 / overflow failure (10107 audit
 * B4: Windows semantics, count unchanged), classify kinds, and
 * the HP_HLE_EXTRA=0 kill-switch returning to slow dispatch.
 *
 * Build & run (from repo root):
 *   gcc -g -fsanitize=address,undefined -Iruntime/src \
 *       -Iruntime/include tools/test_event_fast.c \
 *       -o /tmp/test_event_fast -lpthread -lm
 *   /tmp/test_event_fast
 *   HP_HLE_EXTRA=0 /tmp/test_event_fast
 * Both runs must pass; only the classify expectations differ.
 */
#define _GNU_SOURCE
#include <assert.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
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
#include "../runtime/src/k32_sync.c"

/* Call a slow HLE entry point the way dispatch does: args in
 * rcx/rdx/r8/r9, return address at [rsp]. */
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
    assert(c.rsp == (uint64_t)(uintptr_t)&stack[9]); /* RET popped */
    return c.rax;
}

static uint32_t wait0(uint64_t h)
{
    return w64_wait_objs(1, &h, 0, 0);
}

static void *waiter_main(void *arg)
{
    uint64_t h = (uint64_t)(uintptr_t)arg;
    uint32_t rc = w64_wait_objs(1, &h, 0, 0xFFFFFFFFu);
    return (void *)(uintptr_t)rc;
}

int main(void)
{
    const char *extra = getenv("HP_HLE_EXTRA");
    int extra_on = !(extra && *extra && atoi(extra) == 0);
    printf("mode: HP_HLE_EXTRA %s\n", extra_on ? "on" : "off");

    /* classify + kill-switch */
    assert(classify_hle_fast("SetEvent") ==
           (extra_on ? W64_HLE_FAST_SET_EVENT : W64_HLE_FAST_NONE));
    assert(classify_hle_fast("WSASetEvent") ==
           (extra_on ? W64_HLE_FAST_SET_EVENT : W64_HLE_FAST_NONE));
    assert(classify_hle_fast("ResetEvent") ==
           (extra_on ? W64_HLE_FAST_RESET_EVENT : W64_HLE_FAST_NONE));
    assert(classify_hle_fast("WSAResetEvent") ==
           (extra_on ? W64_HLE_FAST_RESET_EVENT : W64_HLE_FAST_NONE));
    assert(classify_hle_fast("ReleaseSemaphore") ==
           (extra_on ? W64_HLE_FAST_REL_SEM : W64_HLE_FAST_NONE));
    /* neighbours stay slow in both modes */
    assert(classify_hle_fast("ReleaseMutex") == W64_HLE_FAST_NONE);
    assert(classify_hle_fast("WaitForSingleObject") ==
           W64_HLE_FAST_NONE);
    assert(classify_hle_fast("SetEventEx") == W64_HLE_FAST_NONE);
    printf("classify ok\n");

    /* manual-reset event: set stays set, reset clears */
    uint64_t man = call_hle(CreateEventW_, 0, 1, 0, 0);
    assert(man);
    assert(wait0(man) == WAIT_TIMEOUT);
    assert(w64_event_set_fast(man) == 1);
    assert(wait0(man) == WAIT_OBJECT_0);
    assert(wait0(man) == WAIT_OBJECT_0); /* manual: not consumed */
    assert(w64_event_reset_fast(man) == 1);
    assert(wait0(man) == WAIT_TIMEOUT);
    /* slow entry points agree */
    assert(call_hle(SetEvent_, man, 0, 0, 0) == 1);
    assert(wait0(man) == WAIT_OBJECT_0);
    assert(call_hle(ResetEvent_, man, 0, 0, 0) == 1);
    assert(wait0(man) == WAIT_TIMEOUT);
    printf("manual event ok\n");

    /* auto-reset event: one wait consumes the signal */
    uint64_t aut = call_hle(CreateEventW_, 0, 0, 0, 0);
    assert(aut);
    assert(w64_event_set_fast(aut) == 1);
    assert(wait0(aut) == WAIT_OBJECT_0);
    assert(wait0(aut) == WAIT_TIMEOUT);
    printf("auto event ok\n");

    /* waiter wake through the fast helper (futex path) */
    pthread_t th;
    assert(pthread_create(&th, NULL, waiter_main,
                          (void *)(uintptr_t)aut) == 0);
    usleep(50000);
    assert(w64_event_set_fast(aut) == 1);
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += 5;
    void *res = NULL;
    assert(pthread_timedjoin_np(th, &res, &ts) == 0);
    assert((uint32_t)(uintptr_t)res == WAIT_OBJECT_0);
    printf("waiter wake ok\n");

    /* invalid / wrong-type handles: exact slow-path mirror */
    assert(w64_event_set_fast(0) == 0);
    assert(w64_event_reset_fast(0) == 0);
    assert(w64_event_set_fast(0x12345678ull) == 0);
    assert(call_hle(SetEvent_, 0, 0, 0, 0) == 0);
    int dummy = 0;
    uint64_t file_h = w64_handle_new(H_FILE, &dummy);
    assert(w64_event_set_fast(file_h) == 0); /* not a waitable */
    uint64_t mutex_h = call_hle(CreateMutexW_, 0, 0, 0, 0);
    assert(mutex_h);
    /* wobj() accepts mutex/sem/thread: SetEvent returns 1 today.
     * The fast path must mirror that, not tighten it. */
    assert(w64_event_set_fast(mutex_h) == 1);
    assert(call_hle(SetEvent_, mutex_h, 0, 0, 0) == 1);
    assert(w64_event_reset_fast(mutex_h) == 1);
    printf("invalid/wrong-type ok\n");

    /* semaphore: prev-out, add<=0, wrong type, overflow failure */
    uint64_t sem = call_hle(CreateSemaphoreW_, 0, 1, 3, 0);
    assert(sem);
    uint32_t prev = 999;
    assert(w64_sem_release_fast(sem, 1, (uint64_t)(uintptr_t)&prev) ==
           1);
    assert(prev == 1); /* was 1, now 2 */
    /* 10107 (audit B4): 2 + 5 passes max 3 -- Windows fails the
     * call and leaves the count (and prev-out) untouched; the
     * old code clamped to 3 and reported success. */
    prev = 999;
    assert(w64_sem_release_fast(sem, 5, (uint64_t)(uintptr_t)&prev) ==
           0);
    assert(prev == 999);
    assert(wait0(sem) == WAIT_OBJECT_0);
    assert(wait0(sem) == WAIT_OBJECT_0);
    assert(wait0(sem) == WAIT_TIMEOUT); /* count was still 2 */
    assert(w64_sem_release_fast(sem, 0, 0) == 0);
    assert(w64_sem_release_fast(sem, -2, 0) == 0);
    assert(w64_sem_release_fast(man, 1, 0) == 0); /* event, not sem */
    assert(w64_sem_release_fast(0, 1, 0) == 0);
    /* slow entry point agrees, incl. prev-out */
    prev = 999;
    assert(call_hle(ReleaseSemaphore_, sem, 2,
                    (uint64_t)(uintptr_t)&prev, 0) == 1);
    assert(prev == 0);
    assert(wait0(sem) == WAIT_OBJECT_0);
    assert(wait0(sem) == WAIT_OBJECT_0);
    assert(wait0(sem) == WAIT_TIMEOUT);
    printf("semaphore ok\n");

    /* slow dispatch through the import slot still works in both
     * modes, and the slot kind reflects the kill-switch. */
    uint32_t slot = w64_import_slot("KERNEL32.dll", "SetEvent");
    assert(g_w64_hle_fast[slot] ==
           (extra_on ? W64_HLE_FAST_SET_EVENT : W64_HLE_FAST_NONE));
    {
        static uint64_t stack[64];
        CPU c;
        memset(&c, 0, sizeof c);
        stack[8] = 0xDEAD0000ull;
        c.rsp = (uint64_t)(uintptr_t)&stack[8];
        c.rcx = man;
        dispatch(&c, HLE_SENTINEL(slot));
        assert(c.rax == 1);
        assert(wait0(man) == WAIT_OBJECT_0);
        assert(w64_event_reset_fast(man) == 1);
    }
    printf("slow dispatch ok\n");

    printf("test_event_fast PASS (extra %s)\n",
           extra_on ? "on" : "off");
    return 0;
}
