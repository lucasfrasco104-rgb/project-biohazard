/*
 * test_superlog.c - host harness for hp_superlog.h pure logic plus
 * a real hp_superlog.c window dump against stubs (fake presents,
 * fake JIT stats, captured w64_log lines). Asserts every new
 * [superlog] line family is emitted with the fed counters, which
 * also serves as the format example for the phone log.
 *
 * Build & run (from repo root):
 *   gcc -g -fsanitize=address,undefined -Iruntime/src \
 *       -Iruntime/include tools/test_superlog.c \
 *       -o /tmp/test_superlog -lpthread -lm
 *   /tmp/test_superlog
 */
#define _GNU_SOURCE
#include <assert.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>

#include "hp_superlog.h"
#include "hp_guest_sample.h" /* hp_gs_map_t for the fake snapshot */

/* ---- stubs for hp_superlog.c externs ---- */
char w64_userdir[1024] = "/tmp";
static char g_log[262144];
static size_t g_log_len;
static pthread_mutex_t g_log_mu = PTHREAD_MUTEX_INITIALIZER;
void w64_log(const char *fmt, ...)
{
    char line[2048];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    pthread_mutex_lock(&g_log_mu);
    size_t n = strlen(line);
    if (g_log_len + n + 2 < sizeof g_log) {
        memcpy(g_log + g_log_len, line, n);
        g_log_len += n;
        g_log[g_log_len++] = '\n';
        g_log[g_log_len] = 0;
    }
    pthread_mutex_unlock(&g_log_mu);
    printf("%s\n", line);
}
static _Atomic unsigned long g_presents;
unsigned long hp_present_count(void)
{
    return atomic_load_explicit(&g_presents, memory_order_relaxed);
}
int hp_superlog_reslog_totals(int64_t *live, int64_t *peak)
{
    *live = 300ll << 20;
    *peak = 340ll << 20;
    return 1;
}
int hp_w9_thermal_status(void) { return 2; }
void w64_thread_affinity_pref(int big, const char *role)
{ (void)big; (void)role; }
long w64_guest_sample_main_tid(void) { return (long)getpid(); }
int w64_guest_sample_tids(long *out, int cap)
{
    if (cap < 1)
        return 0;
    out[0] = (long)getpid();
    return 1;
}
const char *w64_hostfn_name(uint64_t va)
{
    /* HLE_SENTINEL(slot) = 0xE5E30000 + slot*8 (w64_gen.h) */
    uint64_t slot = (va - 0xE5E30000ull) / 8;
    switch (slot) {
    case 5: return "SetEvent";
    case 6: return "ResetEvent";
    case 7: return "ReleaseSemaphore";
    case 8: return "WaitForSingleObject";
    case 9: return "memcpy";
    default: return NULL;
    }
}
/* Fake cumulative JIT stats: values advance between baseline and
 * window so deltas are known. */
static _Atomic uint64_t g_jit_compiles, g_jit_compile_us;
void w64_jit_stats(uint64_t *compiled, uint64_t *cached)
{
    *compiled = 120000;
    *cached = 90000;
}
void w64_jit_lookup_stats(uint64_t *hit, uint64_t *miss, uint64_t *slow)
{
    *hit = 5000000;
    *miss = 400000;
    *slow = 30000;
}
void w64_jit_deep_stats(uint64_t out[9])
{
    memset(out, 0, 9 * sizeof *out);
    out[0] = 700000;  /* link hits */
    out[1] = 20000;   /* link miss */
    out[3] = 50000;   /* tail hops */
    out[6] = atomic_load_explicit(&g_jit_compiles,
                                  memory_order_relaxed);
    out[7] = atomic_load_explicit(&g_jit_compile_us,
                                  memory_order_relaxed);
    out[8] = 900000;  /* direct calls */
}

/* Mapa do peso fake providers (weak in hp_superlog.c): known
 * cumulative wait/memory/guest values so the waitmap/memcat
 * lines and the MAPA_DO_PESO block have exact expected fields. */
int hp_waitmap_snapshot(hp_waitmap_t *out)
{
    /* First call is the superlog thread's baseline snapshot:
     * zeros there, full cumulative values at the window dump, so
     * the asserted waitmap fields prove the window delta. */
    static _Atomic int calls;
    memset(out, 0, sizeof *out);
    if (atomic_fetch_add_explicit(&calls, 1,
                                  memory_order_relaxed) == 0)
        return 1;
    out->calls[HP_WM_OBJ] = 1500;
    out->sampled_n[HP_WM_OBJ] = 10;
    out->sampled_ns[HP_WM_OBJ] = 2000000; /* avg 200 us -> est 300 ms */
    out->calls[HP_WM_CONDVAR] = 30;
    out->calls[HP_WM_WOA] = 60;
    out->calls[HP_WM_SLEEP] = 150;
    out->sampled_n[HP_WM_SLEEP] = 3;
    out->sampled_ns[HP_WM_SLEEP] = 3000000; /* avg 1 ms -> est 150 ms */
    out->sleep_req_ms = 150;
    out->lock_valid = 1;
    out->lock_entries = 100000;
    out->lock_contended = 1000;
    out->lock_wait_ns = 45000000;  /* 45 ms */
    out->lock_futex_ns = 30000000; /* 30 ms */
    out->yield_paused = 3000;
    out->yield_yielded = 1000;
    out->yield_napped = 10;
    out->yield_futex_slept = 20;
    out->yield_futex_yielded = 500;
    return 1;
}
void hp_memmap_totals(hp_memmap_t *out)
{
    out->arena_bytes = 500ull << 20;
    out->vmem_bytes = 700ull << 20;
}
int hp_gs_map_snapshot(hp_gs_map_t *out)
{
    memset(out, 0, sizeof *out);
    out->valid = 1;
    out->windows = 1;
    out->frames = 150;
    out->dt_ms = 15000;
    out->period_ms = 1;
    out->samples = 10000;
    out->cat_pct[HP_GS2_GUEST] = 41.0;
    out->cat_pct[HP_GS2_WAIT] = 28.0;
    out->cat_pct[HP_GS2_RUNTIME] = 20.0;
    out->ntop = 1;
    out->top[0].addr = 0x1421b6a38ull;
    out->top[0].rva = 0x21b6a38ull;
    out->top[0].size = 151;
    out->top[0].n = 1000;
    out->top[0].pct = 10.0;
    out->top[0].pct_guest = 24.4;
    out->top[0].est_thread_ms = 1000;
    out->nhosttop = 1;
    snprintf(out->hosttop[0].sym, sizeof out->hosttop[0].sym,
             "sched_yield");
    snprintf(out->hosttop[0].mod, sizeof out->hosttop[0].mod,
             "libc.so");
    out->hosttop[0].cat = HP_GS2_LIBC_OTHER;
    out->hosttop[0].n = 2500;
    out->hosttop[0].pct = 25.0;
    out->hosttop[0].est_thread_ms = 2500;
    return 1;
}

#include "../runtime/src/hp_superlog.c"

static int log_contains(const char *needle)
{
    pthread_mutex_lock(&g_log_mu);
    int found = strstr(g_log, needle) != NULL;
    pthread_mutex_unlock(&g_log_mu);
    return found;
}

static void test_pure(void)
{
    /* COM bucket mapping, incl. subclass + trace kinds */
    assert(hp_sl_com_bucket(10) == HP_SL_COM_REG4);
    assert(hp_sl_com_bucket(11) == HP_SL_COM_REG8);
    assert(hp_sl_com_bucket(HP_SL_KIND(10, HP_SL_SUB_DRAW)) ==
           HP_SL_COM_DRAW);
    assert(hp_sl_com_bucket(HP_SL_KIND(11, HP_SL_SUB_DRAW)) ==
           HP_SL_COM_DRAW);
    assert(hp_sl_com_bucket(HP_SL_KIND(10, HP_SL_SUB_DISPATCH)) ==
           HP_SL_COM_DISPATCH);
    assert(hp_sl_com_bucket(HP_SL_KIND(11, HP_SL_SUB_MAP)) ==
           HP_SL_COM_MAP);
    assert(hp_sl_com_bucket(HP_SL_KIND(1, HP_SL_SUB_COPY)) ==
           HP_SL_COM_COPY);
    assert(hp_sl_com_bucket(40) == HP_SL_COM_MAP);   /* NK_TR_MAP */
    assert(hp_sl_com_bucket(43) == HP_SL_COM_DRAW);  /* NK_TR_DI */
    assert(hp_sl_com_bucket(5) == HP_SL_COM_PRESENT);
    assert(hp_sl_com_bucket(16) == HP_SL_COM_DESC);
    assert(hp_sl_com_bucket(1) == HP_SL_COM_GENERIC);
    assert(hp_sl_com_bucket(2) == HP_SL_COM_SPECIAL);
    /* base kind is preserved for existing switches */
    assert(HP_SL_KIND_BASE(HP_SL_KIND(11, HP_SL_SUB_MAP)) == 11);

    /* roles: registry facts win over comm */
    assert(hp_sl_role_of(1, 1, "dxvk-cs") == HP_SL_ROLE_MAIN);
    assert(hp_sl_role_of(0, 1, "g_1234") == HP_SL_ROLE_GUEST);
    assert(hp_sl_role_of(0, 0, "dxvk-submit") == HP_SL_ROLE_DXVK);
    assert(hp_sl_role_of(0, 0, "SDLAudioP2") == HP_SL_ROLE_AUDIO);
    assert(hp_sl_role_of(0, 0, "xaudio2-mixer") == HP_SL_ROLE_AUDIO);
    assert(hp_sl_role_of(0, 0, "RenderThread") == HP_SL_ROLE_HOST);
    assert(hp_sl_role_of(0, 0, NULL) == HP_SL_ROLE_HOST);

    /* delta validity */
    assert(hp_sl_delta(10, 25, 1) == 15);
    assert(hp_sl_delta(25, 10, 1) == -1);
    assert(hp_sl_delta(10, 25, 0) == -1);

    /* /proc parsers */
    const char *meminfo =
        "MemTotal:       16384000 kB\nMemFree: 100 kB\n"
        "MemAvailable:    4096000 kB\nSwapFree: 0 kB\n";
    int64_t kb = -1;
    assert(hp_sl_parse_kb_field(meminfo, "MemTotal", &kb) &&
           kb == 16384000);
    assert(hp_sl_parse_kb_field(meminfo, "MemAvailable", &kb) &&
           kb == 4096000);
    assert(!hp_sl_parse_kb_field(meminfo, "VmRSS", &kb));
    const char *status = "Name:\ttest\nVmRSS:\t 123456 kB\n"
                         "Threads:\t42\n";
    assert(hp_sl_parse_kb_field(status, "VmRSS", &kb) && kb == 123456);
    assert(hp_sl_parse_kb_field(status, "Threads", &kb) && kb == 42);

    /* stat priority/nice: fields 18/19 = tokens 15/16 after comm */
    const char *stat =
        "123 (g_abc) R 1 123 123 0 -1 4194304 100 0 0 0 50 20 "
        "0 0 20 -8 10 0 999 1000000 500";
    long prio = 0, nice_v = 0;
    assert(hp_sl_parse_stat_prio(stat, &prio, &nice_v));
    assert(prio == 20 && nice_v == -8);
    assert(!hp_sl_parse_stat_prio("garbage", &prio, &nice_v));

    uint64_t slices = 0;
    assert(hp_sl_parse_schedstat_slices("1000000 2000000 77", &slices) &&
           slices == 77);
    assert(!hp_sl_parse_schedstat_slices("1000000", &slices));
    /* mapa do peso pure helpers */
    assert(hp_sl_est_thread_ms(1000, 1.0) == 1000.0);
    assert(hp_sl_est_thread_ms(0, 1.0) == 0.0);
    assert(hp_sl_est_total_ms(1500, 10, 2000000) == 300.0);
    assert(hp_sl_est_total_ms(1500, 0, 0) == -1.0);
    assert(hp_sl_per_frame(300.0, 150) == 2.0);
    assert(hp_sl_per_frame(-1.0, 150) == -1.0);
    assert(hp_sl_per_frame(300.0, 0) == 0.0);
    assert(hp_sl_growth_mb(100, 250) == 150);
    assert(hp_sl_growth_mb(250, 100) == -150);
    assert(hp_sl_growth_mb(-1, 100) == -999999);
    assert(hp_sl_growth_mb(100, -1) == -999999);
    printf("pure ok\n");
}

void *sl_batch_thread(void *arg)
{
    (void)arg;
    for (int i = 0; i < 2048; i++)
        hp_sl_boundary_note(HP_SL_B_HLE_FAST, 7, 0);
    return NULL;
}

/* 10117: batch proof in a fresh process (argv[1] == "batch").
 * hp_sl_batch_on() caches HP_SL_BATCH on first use for the whole
 * process, so an in-process setenv after the exact phase never
 * switched the path: the 10106 proof ran the per-call atomics and
 * passed by accident. The child execs this same binary with
 * HP_SL_BATCH unset (default = opt-in OFF, per-call atomics), so
 * the batch only runs when HP_SL_BATCH=1 is set before exec. */
static int run_batch_child(const char *self)
{
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        unsetenv("HP_SL_BATCH");
        setenv("HP_SL_BATCH", "1", 1);
        char *argv2[3] = { (char *)self, (char *)"batch", NULL };
        execv(self, argv2);
        _exit(127);
    }
    int st = 0;
    assert(waitpid(pid, &st, 0) == pid);
    assert(WIFEXITED(st) && WEXITSTATUS(st) == 0);
    return 0;
}

static int sl_batch_child_main(void)
{
    /* Fresh process, HP_SL_BATCH=1 set by the parent before exec. */
    setenv("HP_SUPERLOG", "1", 1);
    assert(hp_sl_batch_on() == 1);
    pthread_t th;
    extern void *sl_batch_thread(void *);
    assert(pthread_create(&th, NULL, sl_batch_thread, NULL) == 0);
    assert(pthread_join(th, NULL) == 0);
    /* 2048 notes = two 1024 flushes; must land exactly in the
     * global boundary + slot counters through the batch body. */
    assert(atomic_load_explicit(&g_hp_sl_boundary[HP_SL_B_HLE_FAST],
                                memory_order_relaxed) == 2048);
    assert(atomic_load_explicit(&g_hp_sl_hle_slot[7],
                                memory_order_relaxed) == 2048);
    printf("test_superlog batch child PASS\n");
    return 0;
}

int main(int argc, char **argv)
{
    if (argc > 1 && strcmp(argv[1], "batch") == 0)
        return sl_batch_child_main();
    test_pure();

    setenv("HP_SUPERLOG", "1", 1);
    /* 10117: exact-count phase pinned to the per-call atomics
     * (HP_SL_BATCH=0) so it cannot depend on the env default; the
     * batch path is proven in run_batch_child() below. */
    setenv("HP_SL_BATCH", "0", 1);
    setenv("HP_APP_VERSION", "1.0.31-aot.1/10103", 1);
    setenv("SE64_JIT_TSO", "4", 1);
    atomic_store_explicit(&g_jit_compiles, 1000, memory_order_relaxed);
    atomic_store_explicit(&g_jit_compile_us, 500000,
                          memory_order_relaxed);
    hp_superlog_start();
    assert(g_hp_superlog_enabled == 1);
    usleep(100000); /* header + baseline */

    /* Feed one window of producer counters. */
    for (int i = 0; i < 1000; i++)
        hp_sl_boundary_note(HP_SL_B_HLE_FAST, 5,
                            i == 0 ? hp_sl_now_ns() : 0);
    for (int i = 0; i < 100; i++)
        hp_sl_boundary_note(HP_SL_B_HLE_SLOW, 8, 0);
    for (int i = 0; i < 10; i++)
        hp_sl_boundary_note(HP_SL_B_HLE_SLOW, 5, 0); /* slow SetEvent */
    for (int i = 0; i < 2000; i++)
        hp_sl_boundary_note(HP_SL_B_COM_FAST, -1, 0);
    for (int i = 0; i < 50; i++)
        hp_sl_boundary_note(HP_SL_B_SLOW, -1, 0);
    for (int i = 0; i < 1000; i++)
        hp_sl_event_fast_note(HP_SL_EV_SET);
    hp_sl_fast_mem_note(2ull << 20);
    for (int i = 0; i < 300; i++)
        hp_sl_com_note(HP_SL_KIND(10, HP_SL_SUB_DRAW));
    for (int i = 0; i < 20; i++)
        hp_sl_com_note(HP_SL_KIND(10, HP_SL_SUB_DISPATCH));
    for (int i = 0; i < 40; i++)
        hp_sl_com_note(HP_SL_KIND(11, HP_SL_SUB_MAP));
    for (int i = 0; i < 500; i++)
        hp_sl_com_note(10); /* plain reg4 */
    atomic_fetch_add_explicit(&g_jit_compiles, 25, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_jit_compile_us, 125000,
                              memory_order_relaxed);

    /* Close the 150-present window. */
    atomic_store_explicit(&g_presents, 150, memory_order_relaxed);
    for (int i = 0; i < 200 && !log_contains("[superlog] session ");
         i++)
        usleep(10000);
    assert(log_contains("[superlog] header app=1.0.31-aot.1/10103"));
    assert(log_contains("[superlog] header2 tso_req=4"));
    assert(log_contains("[superlog] win=1 presents=0..150 frames=150"));
    assert(log_contains("[superlog] boundary total=3160 hle_fast=1000 "
                        "hle_slow=110 com_fast=2000 slow=50"));
    assert(log_contains("[superlog] hletop01 name=SetEvent n=1010"));
    assert(log_contains("[superlog] eventfast set fast=1000 slow=10"));
    assert(log_contains("[superlog] com total=860 draw=300 "
                        "dispatch=20 map=40"));
    assert(log_contains("draw_per_frame=2.0"));
    assert(log_contains("[superlog] jit compiles=25"));
    assert(log_contains("[superlog] mem rss_mb="));
    assert(log_contains("d3d_res_live_mb=300"));
    assert(log_contains("[superlog] thermal status=2"));
    assert(log_contains("[superlog] role main n=1"));
    assert(log_contains("[superlog] session windows=1 frames=150"));
    /* mapa do peso: per-frame/est fields + waitmap/memcat + block */
    assert(log_contains("per_frame hle_fast=7 hle_slow=1"));
    assert(log_contains("[superlog] com_per_frame draw=2.0"));
    assert(log_contains("[superlog] memcat arena_mb=500 "
                        "vmem_mb=700 d3d_live_mb=300"));
    assert(log_contains("[superlog] waitmap lock_valid=1 "
                        "lock_entries=100000 lock_contended=1000 "
                        "lock_wait_ms=45.0"));
    assert(log_contains("obj calls=1500 per_frame=10.00 "
                        "est_wait_ms=300.0"));
    assert(log_contains("[MAPA_DO_PESO_INICIO]"));
    assert(log_contains("mapa fronteira_top_sessao1 SetEvent"));
    assert(log_contains("mapa espera_lock janela entries=100000"));
    assert(log_contains("mapa espera_janela obj(evento/sem/mutex/"
                        "multi) calls=1500"));
    assert(log_contains("mapa guest_ultima_janela frames=150"));
    assert(log_contains("guest=41.0"));
    assert(log_contains("mapa guest_top1 0x1421b6a38 size=151"));
    assert(log_contains("est_ms_por_frame=6.667 rva=0x21b6a38"));
    assert(log_contains("est_thread_ms=1000"));
    assert(log_contains("mapa host_top1 sched_yield"));
    assert(log_contains("mapa memoria_crescimento_sessao_"
                        "desde_1a_janela"));
    assert(log_contains("[MAPA_DO_PESO_FIM]"));
    /* 10117: batch flush proof in a fresh exec'd process
     * (HP_SL_BATCH=1 before exec; 2048 notes must land exactly). */
    run_batch_child(argv[0]);
    printf("test_superlog PASS\n");
    return 0; /* atexit prints [superlog] session-final */
}
