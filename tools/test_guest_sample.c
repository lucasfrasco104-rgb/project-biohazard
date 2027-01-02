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
#if defined(__has_include)
#if __has_include(<linux/futex.h>)
#include <linux/futex.h>
/* Compile-time guard: the op classes must follow the kernel header,
 * not a hand-copied table (lulu review, first draft had them wrong). */
_Static_assert(FUTEX_WAKE == 1 && FUTEX_REQUEUE == 3 &&
               FUTEX_CMP_REQUEUE == 4 && FUTEX_WAKE_OP == 5 &&
               FUTEX_WAKE_BITSET == 10, "futex op codes moved");
#endif
#endif

/* Stubs for the core.c hooks declared in the header. */
int w64_guest_sample_signal_all(int sig, int *skipped_idle_out)
{
    (void)sig;
    if (skipped_idle_out)
        *skipped_idle_out = 0;
    return 0;
}
long w64_guest_sample_main_tid(void) { return 0; }
int w64_guest_sample_tids(long *out, int cap)
{
    (void)out; (void)cap;
    return 0;
}
int w64_guest_sample_thread_stats(hp_gs_thread_stat_t *out, int cap)
{
    (void)out; (void)cap;
    return 0;
}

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

static void test_classify(void)
{
    /* Path -> v1 kind (same rules the maps ranges always used). */
    assert(hp_gs_classify_path("/data/app/lib/arm64/libhp_dxvk_321.so") == HP_GS_DXVK);
    assert(hp_gs_classify_path("/apex/com.android.runtime/lib64/bionic/libc.so") == HP_GS_LIBC);
    assert(hp_gs_classify_path("/data/app/lib/arm64/libc++_shared.so") == HP_GS_LIBC);
    assert(hp_gs_classify_path("/data/app/lib/arm64/libmain.so") == HP_GS_MAIN);
    assert(hp_gs_classify_path("/vendor/lib64/hw/vulkan.mali.so") == HP_GS_DRIVER);
    assert(hp_gs_classify_path("/data/app/lib/arm64/libSDL3.so") == HP_GS_OTHER);
    assert(hp_gs_classify_path(NULL) == HP_GS_OTHER);
    assert(hp_gs_classify_path("") == HP_GS_OTHER);

    /* WAIT: blocking wrappers, incl. bionic internal names. */
    assert(hp_gs_classify_symbol(HP_GS_LIBC, "pthread_cond_wait") == HP_GS2_WAIT);
    assert(hp_gs_classify_symbol(HP_GS_LIBC, "pthread_cond_timedwait") == HP_GS2_WAIT);
    assert(hp_gs_classify_symbol(HP_GS_LIBC, "__pthread_cond_timedwait") == HP_GS2_WAIT);
    assert(hp_gs_classify_symbol(HP_GS_LIBC, "__futex_wait_ex") == HP_GS2_WAIT);
    assert(hp_gs_classify_symbol(HP_GS_LIBC, "ppoll") == HP_GS2_WAIT);
    assert(hp_gs_classify_symbol(HP_GS_LIBC, "epoll_wait") == HP_GS2_WAIT);
    assert(hp_gs_classify_symbol(HP_GS_LIBC, "nanosleep") == HP_GS2_WAIT);
    assert(hp_gs_classify_symbol(HP_GS_LIBC, "clock_nanosleep") == HP_GS2_WAIT);
    assert(hp_gs_classify_symbol(HP_GS_LIBC, "sigsuspend") == HP_GS2_WAIT);
    assert(hp_gs_classify_symbol(HP_GS_LIBC, "read") == HP_GS2_WAIT);
    assert(hp_gs_classify_symbol(HP_GS_LIBC, "__write_chk") == HP_GS2_WAIT);
    /* Futex wake is a quick syscall, not waiting. */
    assert(hp_gs_classify_symbol(HP_GS_LIBC, "__futex_wake_ex") == HP_GS2_LIBC_OTHER);

    /* LOCK: own category, never folded into wait/work. */
    assert(hp_gs_classify_symbol(HP_GS_LIBC, "pthread_mutex_lock") == HP_GS2_LIBC_LOCK);
    assert(hp_gs_classify_symbol(HP_GS_LIBC, "pthread_mutex_timedlock") == HP_GS2_LIBC_LOCK);
    assert(hp_gs_classify_symbol(HP_GS_LIBC, "pthread_rwlock_rdlock") == HP_GS2_LIBC_LOCK);
    assert(hp_gs_classify_symbol(HP_GS_LIBC, "pthread_spin_lock") == HP_GS2_LIBC_LOCK);
    assert(hp_gs_classify_symbol(HP_GS_LIBC, "__cxa_guard_acquire") == HP_GS2_LIBC_LOCK);
    /* clock_* contains "lock" as substring: must NOT be lock. */
    assert(hp_gs_classify_symbol(HP_GS_LIBC, "clock_gettime") == HP_GS2_LIBC_OTHER);
    /* Unlock is not acquisition. */
    assert(hp_gs_classify_symbol(HP_GS_LIBC, "pthread_mutex_unlock") == HP_GS2_LIBC_OTHER);
    /* Trylock never blocks: quick attempt, not lock waiting. */
    assert(hp_gs_classify_symbol(HP_GS_LIBC, "pthread_mutex_trylock") == HP_GS2_LIBC_OTHER);
    assert(hp_gs_classify_symbol(HP_GS_LIBC, "pthread_spin_trylock") == HP_GS2_LIBC_OTHER);
    assert(hp_gs_classify_symbol(HP_GS_LIBC, "pthread_rwlock_tryrdlock") == HP_GS2_LIBC_OTHER);
    assert(hp_gs_classify_symbol(HP_GS_LIBC, "pthread_rwlock_trywrlock") == HP_GS2_LIBC_OTHER);
    assert(hp_gs_classify_symbol(HP_GS_LIBC, "__pthread_mutex_trylock") == HP_GS2_LIBC_OTHER);

    /* WORK: memory/string/allocator, incl. NEON/IFUNC variants. */
    assert(hp_gs_classify_symbol(HP_GS_LIBC, "memcpy") == HP_GS2_LIBC_WORK);
    assert(hp_gs_classify_symbol(HP_GS_LIBC, "__memcpy_aarch64_simd") == HP_GS2_LIBC_WORK);
    assert(hp_gs_classify_symbol(HP_GS_LIBC, "memmove") == HP_GS2_LIBC_WORK);
    assert(hp_gs_classify_symbol(HP_GS_LIBC, "memset") == HP_GS2_LIBC_WORK);
    assert(hp_gs_classify_symbol(HP_GS_LIBC, "malloc") == HP_GS2_LIBC_WORK);
    assert(hp_gs_classify_symbol(HP_GS_LIBC, "free") == HP_GS2_LIBC_WORK);
    assert(hp_gs_classify_symbol(HP_GS_LIBC, "realloc") == HP_GS2_LIBC_WORK);
    assert(hp_gs_classify_symbol(HP_GS_LIBC, "calloc") == HP_GS2_LIBC_WORK);
    assert(hp_gs_classify_symbol(HP_GS_LIBC, "_Znwm") == HP_GS2_LIBC_WORK);

    /* Unknown / unresolved: visibly other, never guessed. */
    assert(hp_gs_classify_symbol(HP_GS_LIBC, NULL) == HP_GS2_LIBC_OTHER);
    assert(hp_gs_classify_symbol(HP_GS_LIBC, "") == HP_GS2_LIBC_OTHER);
    /* "syscall" by NAME stays LIBC_OTHER: without nr/op it cannot
     * be told from syscall(getpid). That name-only path is what
     * made bionic __futex and runtime raw futex waits
     * (k32_sync.c syscall(SYS_futex,...)) count as libc work;
     * the handler now intercepts the stub by address and reads
     * nr/op from registers -- see test_syscall_stub. */
    assert(hp_gs_classify_symbol(HP_GS_LIBC, "syscall") == HP_GS2_LIBC_OTHER);
    assert(hp_gs_classify_symbol(HP_GS_LIBC, "getpid") == HP_GS2_LIBC_OTHER);

    /* Non-libc modules keep their range category even when the
     * symbol name looks like libc work/wait. */
    assert(hp_gs_classify_symbol(HP_GS_DXVK, "memcpy") == HP_GS2_DXVK);
    assert(hp_gs_classify_symbol(HP_GS_DRIVER, "pthread_cond_wait") == HP_GS2_DRIVER);
    assert(hp_gs_classify_symbol(HP_GS_MAIN, "memcpy") == HP_GS2_RUNTIME);
    assert(hp_gs_classify_symbol(HP_GS_OTHER, NULL) == HP_GS2_OTHER);
    assert(hp_gs_classify_symbol(HP_GS_NO_INDEX, NULL) == HP_GS2_NO_INDEX);
    assert(hp_gs_classify_symbol(HP_GS_GUEST, NULL) == HP_GS2_GUEST);
    printf("classify ok\n");
}

static void test_syscall_stub(void)
{
    /* aarch64 __NR_futex=98; FUTEX_WAIT=0, FUTEX_WAKE=1,
     * FUTEX_WAIT_BITSET=9, FUTEX_PRIVATE_FLAG=128,
     * FUTEX_CLOCK_REALTIME=256. */
    const uint64_t futex = 98;
    assert(hp_gs_classify_syscall(futex, futex, 0) == HP_GS2_WAIT);
    assert(hp_gs_classify_syscall(futex, futex, 128) == HP_GS2_WAIT);
    assert(hp_gs_classify_syscall(futex, futex, 0 | 256) == HP_GS2_WAIT);
    assert(hp_gs_classify_syscall(futex, futex, 0 | 128 | 256) == HP_GS2_WAIT);
    assert(hp_gs_classify_syscall(futex, futex, 9) == HP_GS2_WAIT);
    assert(hp_gs_classify_syscall(futex, futex, 9 | 128) == HP_GS2_WAIT);
    assert(hp_gs_classify_syscall(futex, futex, 9 | 256) == HP_GS2_WAIT);
    assert(hp_gs_classify_syscall(futex, futex, 9 | 128 | 256) == HP_GS2_WAIT);
    /* Wake/requeue are quick syscalls, not waiting. */
    assert(hp_gs_classify_syscall(futex, futex, 1) == HP_GS2_LIBC_OTHER);
    assert(hp_gs_classify_syscall(futex, futex, 1 | 128) == HP_GS2_LIBC_OTHER);
    assert(hp_gs_classify_syscall(futex, futex, 3) == HP_GS2_LIBC_OTHER);
    /* Other syscalls through the stub: other, never guessed wait
     * (172=getpid, 73=ppoll on aarch64 -- ppoll via the generic
     * stub stays other and shows up per-nr in the dump). */
    assert(hp_gs_classify_syscall(172, futex, 0) == HP_GS2_LIBC_OTHER);
    assert(hp_gs_classify_syscall(73, futex, 0) == HP_GS2_LIBC_OTHER);
    assert(!hp_gs_syscall_is_futex_wait(0, futex, 0));
    /* Non-wait futex op split (log 16:41: 11-13% of samples in nr=98
     * non-wait). Codes verified against /usr/include/linux/futex.h
     * (lulu review: first draft had 4/5/6/10 wrong). PRIVATE=128 and
     * CLOCK_REALTIME=256 stripped; wait ops (0/9) never reach this. */
    assert(hp_gs_futex_op_class(1) == HP_GS_FUTEX_OP_WAKE);
    assert(hp_gs_futex_op_class(1 | 128) == HP_GS_FUTEX_OP_WAKE);
    assert(hp_gs_futex_op_class(1 | 256) == HP_GS_FUTEX_OP_WAKE);
    assert(hp_gs_futex_op_class(3) == HP_GS_FUTEX_OP_REQUEUE);
    assert(hp_gs_futex_op_class(3 | 128) == HP_GS_FUTEX_OP_REQUEUE);
    assert(hp_gs_futex_op_class(4 | 128) == HP_GS_FUTEX_OP_CMP_REQUEUE);
    assert(hp_gs_futex_op_class(5 | 128) == HP_GS_FUTEX_OP_WAKE_OP);
    assert(hp_gs_futex_op_class(6) == HP_GS_FUTEX_OP_PI);
    assert(hp_gs_futex_op_class(7) == HP_GS_FUTEX_OP_PI);
    assert(hp_gs_futex_op_class(8) == HP_GS_FUTEX_OP_PI);
    assert(hp_gs_futex_op_class(10) == HP_GS_FUTEX_OP_WAKE_BITSET);
    assert(hp_gs_futex_op_class(10 | 128) == HP_GS_FUTEX_OP_WAKE_BITSET);
    assert(hp_gs_futex_op_class(11) == HP_GS_FUTEX_OP_PI);
    assert(hp_gs_futex_op_class(12 | 128) == HP_GS_FUTEX_OP_PI);
    assert(hp_gs_futex_op_class(13 | 128) == HP_GS_FUTEX_OP_PI);
    assert(hp_gs_futex_op_class(2) == HP_GS_FUTEX_OP_OTHER); /* FD */
    assert(hp_gs_futex_op_class(0xdead) == HP_GS_FUTEX_OP_OTHER);
    /* libc_other family tag (hosttop line only; categories untouched). */
    assert(hp_gs_other_family("__futex_wake_ex", "libc.so") ==
           HP_GS_FAM_FUTEX);
    assert(hp_gs_other_family("pthread_mutex_unlock", "libc.so") ==
           HP_GS_FAM_PTHREAD);
    assert(hp_gs_other_family("pthread_cond_broadcast", "libc.so") ==
           HP_GS_FAM_PTHREAD);
    assert(hp_gs_other_family("pthread_mutex_trylock", "libc.so") ==
           HP_GS_FAM_PTHREAD);
    assert(hp_gs_other_family("sem_post", "libc.so") == HP_GS_FAM_PTHREAD);
    assert(hp_gs_other_family("reallocarray", "libc.so") == HP_GS_FAM_MEM);
    assert(hp_gs_other_family("strlcpy", "libc.so") == HP_GS_FAM_MEM);
    assert(hp_gs_other_family("bzero", "libc.so") == HP_GS_FAM_MEM);
    assert(hp_gs_other_family("_ZdlPv", "libc++_shared.so") ==
           HP_GS_FAM_MEM);
    assert(hp_gs_other_family("syscall", "libc.so") == HP_GS_FAM_SYS);
    assert(hp_gs_other_family("__ioctl", "libc.so") == HP_GS_FAM_SYS);
    assert(hp_gs_other_family("gettid", "libc.so") == HP_GS_FAM_SYS);
    /* linker64 offsets are loader no matter what the name says. */
    assert(hp_gs_other_family("dlopen", "linker64") == HP_GS_FAM_LOADER);
    assert(hp_gs_other_family("futex_wake", "linker64") ==
           HP_GS_FAM_LOADER);
    /* Unknown symbol (libc+0xec14c) is never guessed into a family. */
    assert(hp_gs_other_family(NULL, "libc.so") == HP_GS_FAM_OFF);
    assert(hp_gs_other_family("", "libc.so") == HP_GS_FAM_OFF);
    assert(hp_gs_other_family("clock_gettime", "libc.so") == HP_GS_FAM_OFF);
    assert(hp_gs_other_family("sigsetjmp", "libc.so") == HP_GS_FAM_OFF);
    assert(hp_gs_other_family("pread", "libc.so") == HP_GS_FAM_OFF);
    assert(!strcmp(hp_gs_fam_name(HP_GS_FAM_FUTEX), "futex"));
    assert(!strcmp(hp_gs_fam_name(HP_GS_FAM_OFF), "off"));
    assert(!strcmp(hp_gs_fam_name(99), "off"));
    printf("syscall_stub ok\n");
}

static void test_parse_thread(void)
{
    /* stat: pid (comm) state ... utime(14) stime(15) ...
     * processor(39). Build fields 3..39 programmatically. */
    char buf[1024];
    int off = snprintf(buf, sizeof buf, "4242 (dxvk-cs) S");
    for (int f = 4; f <= 39; f++) {
        long v = f == 14 ? 500 : f == 15 ? 60 : f == 39 ? 6 : 0;
        off += snprintf(buf + off, sizeof buf - (size_t)off,
                        " %ld", v);
    }
    hp_gs_stat_thread_t st;
    assert(hp_gs_parse_stat_thread(buf, &st));
    assert(!strcmp(st.comm, "dxvk-cs"));
    assert(st.utime_ticks == 500 && st.stime_ticks == 60);
    assert(st.processor == 6);
    /* comm with spaces/parens: first '(' to LAST ')', spaces
     * become '_' for single-token log lines. */
    off = snprintf(buf, sizeof buf, "99 (DXVK (render) thread) R");
    for (int f = 4; f <= 39; f++) {
        long v = f == 14 ? 7 : f == 15 ? 8 : f == 39 ? 2 : 0;
        off += snprintf(buf + off, sizeof buf - (size_t)off,
                        " %ld", v);
    }
    assert(hp_gs_parse_stat_thread(buf, &st));
    assert(!strcmp(st.comm, "DXVK_(render)_thread"));
    assert(st.utime_ticks == 7 && st.stime_ticks == 8);
    assert(st.processor == 2);
    /* Truncated after stime: cpu ok, processor absent (-1). */
    assert(hp_gs_parse_stat_thread(
        "7 (x) S 1 2 3 0 -1 0 0 0 0 0 11 22", &st));
    assert(st.utime_ticks == 11 && st.stime_ticks == 22);
    assert(st.processor == -1);
    assert(!hp_gs_parse_stat_thread(NULL, &st));
    assert(!hp_gs_parse_stat_thread("no parens", &st));
    assert(!hp_gs_parse_stat_thread("1 (x) S 1 2", &st));

    hp_gs_status_thread_t ss;
    assert(hp_gs_parse_status_thread(
        "Name:\tdxvk-submit\nCpus_allowed_list:\t0-7\n"
        "voluntary_ctxt_switches:\t1234\n"
        "nonvoluntary_ctxt_switches:\t56\n", &ss) == 3);
    assert(!strcmp(ss.cpus_allowed, "0-7"));
    assert(ss.vol_ctxt == 1234 && ss.invol_ctxt == 56);
    assert(ss.have_vol && ss.have_invol);
    assert(hp_gs_parse_status_thread("Name:\tx\n", &ss) == 0);
    assert(hp_gs_parse_status_thread(NULL, &ss) == 0);

    uint64_t cpu_ns = 0, wait_ns = 0;
    assert(hp_gs_parse_schedstat("123456789 987654 42\n",
                                 &cpu_ns, &wait_ns));
    assert(cpu_ns == 123456789 && wait_ns == 987654);
    assert(!hp_gs_parse_schedstat("123", &cpu_ns, &wait_ns));
    assert(!hp_gs_parse_schedstat("", &cpu_ns, &wait_ns));
    assert(!hp_gs_parse_schedstat(NULL, &cpu_ns, &wait_ns));
    printf("parse_thread ok\n");
}

static void test_parse_stat(void)
{
    uint64_t u = 0, st = 0;
    /* fields: pid (comm) state ppid pgrp session tty tpgid flags
     * minflt cminflt majflt cmajflt utime stime ... */
    assert(hp_gs_parse_stat_cpu(
        "1234 (re7) S 1 2 3 0 -1 4194304 100 0 0 0 500 60 0 0 20 0 8",
        &u, &st) && u == 500 && st == 60);
    /* comm with spaces and parentheses: parse after LAST ')'. */
    assert(hp_gs_parse_stat_cpu(
        "99 (DXVK (render) thread) R 1 2 3 0 -1 0 0 0 0 0 12345 678 0",
        &u, &st) && u == 12345 && st == 678);
    assert(hp_gs_parse_stat_cpu("7 (x) S 1 2 3 0 -1 0 0 0 0 0 0 0",
                                &u, &st) && u == 0 && st == 0);
    assert(!hp_gs_parse_stat_cpu(NULL, &u, &st));
    assert(!hp_gs_parse_stat_cpu("no parens here", &u, &st));
    assert(!hp_gs_parse_stat_cpu("1 (x) S 1 2", &u, &st)); /* truncated */
    assert(!hp_gs_parse_stat_cpu("", &u, &st));
    printf("parse_stat ok\n");
}

static int approx(double a, double b)
{
    double d = a - b;
    return d < 1e-9 && d > -1e-9;
}

/* Per-series CPU validity (review finding): a series invalid at
 * either boundary is -1.0, never fake 0.0 and never a delta
 * against an unread 0 (lifetime ticks). dt=1s, tck=100, so
 * 50 ticks = 0.50 cores. */
static void test_cpu_cores(void)
{
    const uint64_t dt = 1000000000ull;
    const long tck = 100;
    hp_gs_cpu_snapshot_t prev, now;

    /* Process series: valid both ends, then each failure mode. */
    memset(&prev, 0, sizeof prev);
    memset(&now, 0, sizeof now);
    prev.proc_ticks = 1000; prev.proc_valid = 1;
    now.proc_ticks = 1150; now.proc_valid = 1;
    assert(approx(hp_gs_cpu_proc_cores(&prev, &now, dt, tck), 1.5));
    prev.proc_valid = 0;
    assert(hp_gs_cpu_proc_cores(&prev, &now, dt, tck) == -1.0);
    prev.proc_valid = 1; now.proc_valid = 0;
    assert(hp_gs_cpu_proc_cores(&prev, &now, dt, tck) == -1.0);
    now.proc_valid = 1; now.proc_ticks = 900; /* backwards */
    assert(hp_gs_cpu_proc_cores(&prev, &now, dt, tck) == -1.0);
    now.proc_ticks = 1150;
    assert(hp_gs_cpu_proc_cores(&prev, &now, 0, tck) == -1.0);
    assert(hp_gs_cpu_proc_cores(&prev, &now, dt, 0) == -1.0);
    assert(hp_gs_cpu_proc_cores(NULL, &now, dt, tck) == -1.0);
    assert(hp_gs_cpu_proc_cores(&prev, NULL, dt, tck) == -1.0);

    /* Main series: absent/unread at either end is -1.0, even
     * when the other end carries huge lifetime ticks. */
    memset(&prev, 0, sizeof prev);
    memset(&now, 0, sizeof now);
    prev.main_tid = now.main_tid = 42;
    prev.main_ticks = 500; prev.main_valid = 1;
    now.main_ticks = 550; now.main_valid = 1;
    assert(approx(hp_gs_cpu_main_cores(&prev, &now, dt, tck), 0.5));
    prev.main_valid = 0; prev.main_ticks = 0; /* unread prev */
    now.main_ticks = 100000;                  /* lifetime ticks */
    assert(hp_gs_cpu_main_cores(&prev, &now, dt, tck) == -1.0);
    now.main_valid = 0; now.main_ticks = 0;   /* unread both */
    assert(hp_gs_cpu_main_cores(&prev, &now, dt, tck) == -1.0);
    prev.main_valid = 1; prev.main_ticks = 500;
    now.main_valid = 1; now.main_ticks = 550;
    now.main_tid = 43; /* different thread: not the same series */
    assert(hp_gs_cpu_main_cores(&prev, &now, dt, tck) == -1.0);
    prev.main_tid = now.main_tid = 0; /* unknown main */
    assert(hp_gs_cpu_main_cores(&prev, &now, dt, tck) == -1.0);
    assert(hp_gs_cpu_main_cores(NULL, &now, dt, tck) == -1.0);

    /* Guest series: intersection only. Tid 10 leaves, tid 40
     * enters with huge lifetime ticks; only 20 (+50) and 30
     * (+0) count. */
    memset(&prev, 0, sizeof prev);
    memset(&now, 0, sizeof now);
    prev.n_tids = 3;
    prev.tids[0] = (hp_gs_cpu_tid_t){ 10, 100, 1 };
    prev.tids[1] = (hp_gs_cpu_tid_t){ 20, 200, 1 };
    prev.tids[2] = (hp_gs_cpu_tid_t){ 30, 300, 1 };
    now.n_tids = 3;
    now.tids[0] = (hp_gs_cpu_tid_t){ 20, 250, 1 };
    now.tids[1] = (hp_gs_cpu_tid_t){ 30, 300, 1 };
    now.tids[2] = (hp_gs_cpu_tid_t){ 40, 100000, 1 };
    assert(approx(hp_gs_cpu_guest_cores(&prev, &now, dt, tck), 0.5));

    /* Read failed on one side: that tid is excluded from both
     * sides (no lifetime delta), the common tid still counts. */
    prev.tids[1].valid = 0; prev.tids[1].ticks = 0;
    now.tids[0].ticks = 100000;
    now.tids[1].ticks = 325; /* tid 30: +25 */
    assert(approx(hp_gs_cpu_guest_cores(&prev, &now, dt, tck), 0.25));

    /* No common tid: unusable, except genuinely zero guests. */
    memset(&prev, 0, sizeof prev);
    memset(&now, 0, sizeof now);
    assert(approx(hp_gs_cpu_guest_cores(&prev, &now, dt, tck), 0.0));
    now.n_tids = 1;
    now.tids[0] = (hp_gs_cpu_tid_t){ 10, 5000, 1 }; /* all entered */
    assert(hp_gs_cpu_guest_cores(&prev, &now, dt, tck) == -1.0);
    prev = now; /* ...then all left */
    memset(&now, 0, sizeof now);
    assert(hp_gs_cpu_guest_cores(&prev, &now, dt, tck) == -1.0);
    now.n_tids = 1;
    now.tids[0] = (hp_gs_cpu_tid_t){ 20, 5000, 1 }; /* disjoint */
    assert(hp_gs_cpu_guest_cores(&prev, &now, dt, tck) == -1.0);

    /* Common tid going backwards (tid reuse) invalidates. */
    now.tids[0] = (hp_gs_cpu_tid_t){ 10, 4000, 1 };
    assert(hp_gs_cpu_guest_cores(&prev, &now, dt, tck) == -1.0);
    /* Duplicate tid in a snapshot invalidates. */
    now.n_tids = 2;
    now.tids[0] = (hp_gs_cpu_tid_t){ 10, 5050, 1 };
    now.tids[1] = (hp_gs_cpu_tid_t){ 10, 5050, 1 };
    assert(hp_gs_cpu_guest_cores(&prev, &now, dt, tck) == -1.0);
    assert(hp_gs_cpu_guest_cores(NULL, &now, dt, tck) == -1.0);
    printf("cpu_cores ok\n");
}

static void test_tidg(void)
{
    static hp_gs_tidg_slot_t g[HP_GS_TIDG_N];
    memset(g, 0, sizeof g);
    assert(!hp_gs_tidg_count(g, 0)); /* key 0 invalid */
    assert(hp_gs_tidg_count(g, 0x14021b6a38ull));
    assert(hp_gs_tidg_count(g, 0x14021b6a38ull));
    assert(hp_gs_tidg_count(g, 0x1402325be0ull));
    assert(atomic_load(&g[0].n) == 2 && atomic_load(&g[0].key) == 0x14021b6a38ull);
    assert(atomic_load(&g[1].n) == 1 && atomic_load(&g[1].key) == 0x1402325be0ull);
    for (int i = 2; i < HP_GS_TIDG_N; i++)
        assert(hp_gs_tidg_count(g, 0x140000000ull + (uint64_t)i * 0x1000ull));
    assert(!hp_gs_tidg_count(g, 0x1409999990ull)); /* full: drop, no overwrite */
    assert(hp_gs_tidg_count(g, 0x14021b6a38ull));  /* existing key still counts */
    assert(atomic_load(&g[0].n) == 3);
    /* window reset cleared key but left a stale n: new key starts at 1 */
    atomic_store(&g[2].key, 0);
    atomic_store(&g[2].n, 77);
    assert(hp_gs_tidg_count(g, 0x140abcdef0ull));
    assert(atomic_load(&g[2].key) == 0x140abcdef0ull);
    assert(atomic_load(&g[2].n) == 1);
}

int main(void)
{
    {
        _Atomic long pa[HP_GS_PACER_N];
        memset((void *)&pa, 0, sizeof pa);
        assert(!hp_gs_pacer_note(pa, HP_GS_PACER_N, 0));   /* invalid */
        assert(!hp_gs_pacer_note(pa, HP_GS_PACER_N, -5));  /* invalid */
        assert(hp_gs_pacer_note(pa, HP_GS_PACER_N, 22842)); /* first */
        assert(!hp_gs_pacer_note(pa, HP_GS_PACER_N, 22842)); /* dup */
        assert(hp_gs_pacer_note(pa, HP_GS_PACER_N, 22843));
        assert(hp_gs_pacer_note(pa, HP_GS_PACER_N, 22845));
        assert(atomic_load(&pa[0]) == 22842 && atomic_load(&pa[1]) == 22843);
        assert(hp_gs_pacer_note(pa, HP_GS_PACER_N, 22999));
        assert(!hp_gs_pacer_note(pa, HP_GS_PACER_N, 23000)); /* full */
        assert(!hp_gs_pacer_note(NULL, HP_GS_PACER_N, 1));
        printf("pacer ok\n");
    }
    test_pdata();
    test_snapshot();
    test_ranges();
    test_count();
    test_verdict();
    test_unblock();
    test_classify();
    test_syscall_stub();
    test_parse_thread();
    test_parse_stat();
    test_cpu_cores();
    test_tidg();
    printf("test_guest_sample PASS\n");
    return 0;
}
