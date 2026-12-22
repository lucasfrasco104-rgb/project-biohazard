/*
 * test_lock_core.c - offline unit test for the lock-contention work in
 * runtime/src/core.c: handle free-list (HP_LOCK_HANDLE_FAST) and
 * lock-free single-write logging (HP_LOCK_LOG_FAST). Includes the real
 * translation unit with minimal host stubs.
 *
 * Build & run (from repo root):
 *   gcc -g -fsanitize=address,undefined -Iruntime/src -Iruntime/include \
 *       tools/test_lock_core.c -o /tmp/test_lock_core -lpthread -lm
 *   /tmp/test_lock_core
 *   HP_LOCK_HANDLE_FAST=0 HP_LOCK_LOG_FAST=0 /tmp/test_lock_core
 * (same correctness assertions; only the scan-max expectation differs).
 */
#define _GNU_SOURCE
#include <assert.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "w64.h"

/* ---- host stubs for core.c's externs ---- */
uint64_t es3_eh_image_base;
w64_module_t g_mods[W64_MAX_MODULES];
int g_nmods;
const w64_modspec_t w64_modspecs[1] = { { 0 } };
const int w64_nmodspecs = 0;
char w64_gamedir[1024] = ".";
char w64_userdir[1024] = "./user";
void w64_fonts_init(void) {}
void w64_live_dump(void) {}
void w64_memreport_start(void) {}
int w64_module_attach(w64_module_t *m) { (void)m; return 0; }
w64_module_t *w64_module_by_va(uint64_t va) { (void)va; return NULL; }
w64_module_t *w64_module_find(const char *name) { (void)name; return NULL; }
w64_module_t *w64_module_by_base(uint64_t base) { (void)base; return NULL; }
uint64_t w64_module_export(w64_module_t *m, const char *name) { (void)m; (void)name; return 0; }
int w64_modules_init(const char *gamedir) { (void)gamedir; return 0; }
void w64_modules_thread_attach(CPU *c) { (void)c; }
int w64_native_code(uint64_t va) { (void)va; return 0; }
void w64_native_call(CPU *c, uint64_t fn) { (void)c; (void)fn; }
int w64_reported_cpus(void) { return 8; }
void w64_spin_stats(uint64_t out[6]) { memset(out, 0, 6 * sizeof *out); }
void hp_guest_sample_start(void) {}
void hp_guest_sample_unblock_self(void) {}
void hp_superlog_start(void) {}
void hp_cheats_init(void) {}
void hp_scan_init(void) {}
int hp_w9_telem_mult(void) { return 1; }
uint64_t w64_tls_array_new(void) { return (uint64_t)(uintptr_t)calloc(1, 4096); }
void w64_tls_array_free(uint64_t arr) { free((void *)(uintptr_t)arr); }

#include "../runtime/src/core.c"

/* ---- handle table ---- */
static void test_handles(void)
{
    enum { N = 5000 };
    static uint64_t hs[N];
    static int objs[N];
    for (int i = 0; i < N; i++) {
        hs[i] = w64_handle_new(H_FILE, &objs[i]);
        assert(hs[i] != 0);
        assert(w64_handle_get(hs[i], H_FILE) == &objs[i]);
        assert(w64_handle_type(hs[i]) == H_FILE);
    }
    /* all distinct */
    for (int i = 0; i < N; i++)
        for (int j = i + 1; j < N; j++)
            assert(hs[i] != hs[j]);
    /* close half, double-close them, realloc: no slot handed out twice */
    for (int i = 0; i < N; i += 2) {
        w64_handle_close(hs[i]);
        w64_handle_close(hs[i]); /* double close must not corrupt the free list */
        assert(w64_handle_get(hs[i], H_FILE) == NULL);
    }
    static uint64_t hs2[N / 2];
    for (int i = 0; i < N / 2; i++) {
        hs2[i] = w64_handle_new(H_EVENT, &objs[i]);
        assert(hs2[i] != 0);
        for (int j = 0; j < i; j++) assert(hs2[i] != hs2[j]);
        for (int j = 1; j < N; j += 2) assert(hs2[i] != hs[j]); /* still-live slots */
    }
    for (int i = 1; i < N; i += 2) w64_handle_close(hs[i]);
    for (int i = 0; i < N / 2; i++) w64_handle_close(hs2[i]);
    uint64_t st[4];
    w64_lock_stats(st);
    int fast = lock_handle_fast();
    if (fast) assert(st[3] == 1);       /* O(1) allocation */
    else assert(st[3] > 1000);          /* old scan really was linear */
    printf("handles: OK (fast=%d hnew=%llu hscan_max=%llu)\n", fast,
           (unsigned long long)st[2], (unsigned long long)st[3]);
}

/* ---- concurrent logging: lines must not interleave ---- */
#define LOG_THREADS 8
#define LOG_LINES 500
static void *log_worker(void *arg)
{
    long id = (long)(uintptr_t)arg;
    for (int i = 0; i < LOG_LINES; i++)
        w64_log("[lock-test] thread=%ld seq=%d payload=aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", id, i);
    return NULL;
}
static void test_log(void)
{
    char path[] = "/tmp/lock_test_runtime.log";
    unlink(path);
    setenv("W64_LOGFILE", path, 1);
    pthread_t th[LOG_THREADS];
    for (long i = 0; i < LOG_THREADS; i++)
        assert(pthread_create(&th[i], NULL, log_worker, (void *)(uintptr_t)i) == 0);
    for (int i = 0; i < LOG_THREADS; i++) pthread_join(th[i], NULL);
    FILE *f = fopen(path, "r");
    assert(f);
    char line[512];
    int lines = 0;
    while (fgets(line, sizeof line, f)) {
        lines++;
        /* exactly one marker per line, line ends with newline */
        assert(strstr(line, "[lock-test]") != NULL);
        assert(strstr(strstr(line, "[lock-test]") + 1, "[lock-test]") == NULL);
        size_t len = strlen(line);
        assert(len > 0 && line[len - 1] == '\n');
        long id; int seq;
        assert(sscanf(strstr(line, "thread="), "thread=%ld seq=%d", &id, &seq) == 2);
        assert(id >= 0 && id < LOG_THREADS && seq >= 0 && seq < LOG_LINES);
    }
    fclose(f);
    assert(lines == LOG_THREADS * LOG_LINES);
    uint64_t st[4];
    w64_lock_stats(st);
    assert(st[0] >= (uint64_t)lines);
    printf("log: OK (fast=%d lines=%d log_lines=%llu log_bytes=%llu)\n",
           lock_log_fast(), lines,
           (unsigned long long)st[0], (unsigned long long)st[1]);
    unlink(path);
}

int main(void)
{
    test_handles();
    test_log();
    printf("test_lock_core: OK\n");
    return 0;
}
