/*
 * test_cheat_scan.c - host harness for the read-only cheat scanner:
 * hp_scan.h pure logic (plausibility windows, decreased/increased
 * filter, kind narrowing) plus a full hp_scan.c session against
 * synthetic memory in this process (plant health float + ammo int,
 * mark snapshot -> drop both -> mark -> raise both -> mark, and
 * verify the planted addresses survive in the candidate file).
 * The scanner reads this process through /proc/self/mem exactly as
 * on the phone; guest-memory writes are impossible by construction
 * (only pread) and the planted values are checked unchanged by the
 * scan itself between marks.
 * Build:
 *   cc -O1 -g -fsanitize=address,undefined -Wall \
 *      -Iruntime/include -Iruntime/src \
 *      -o /tmp/test_cheat_scan tools/test_cheat_scan.c -lpthread \
 *      && /tmp/test_cheat_scan
 */
#define _GNU_SOURCE
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

/* --- stubs for the w64 runtime surface hp_scan.c uses --- */
#include "w64.h"
char w64_userdir[1024];
w64_module_t g_mods[W64_MAX_MODULES];
int g_nmods;
uint64_t w64_image_base, w64_image_size, w64_entry;
void w64_log(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    printf("\n");
    fflush(stdout);
}
void w64_thread_affinity_pref(int big_pref, const char *role)
{
    (void)big_pref; (void)role;
}
w64_module_t *w64_module_by_va(uint64_t va)
{
    for (int i = 0; i < g_nmods; i++)
        if (g_mods[i].mapped && va >= g_mods[i].base &&
            va < g_mods[i].base + g_mods[i].size)
            return &g_mods[i];
    return NULL;
}

#include "../runtime/src/hp_scan.c"

static int failures;
#define CHECK(cond, ...) do { \
    if (!(cond)) { printf("FAIL %s:%d: ", __FILE__, __LINE__); \
                   printf(__VA_ARGS__); printf("\n"); failures++; } \
} while (0)

static uint32_t raw_f(float f) { uint32_t r; memcpy(&r, &f, 4); return r; }
static uint32_t raw_i(int32_t v) { uint32_t r; memcpy(&r, &v, 4); return r; }

static void test_pure(void)
{
    /* Plausibility: health float and ammo int, no cross-talk. */
    CHECK(hp_scan_plausible(raw_f(1000.0f)) == HP_SCAN_KIND_F32,
          "1000.0f is f32-only");
    CHECK(hp_scan_plausible(raw_f(87.5f)) == HP_SCAN_KIND_F32,
          "87.5f is f32-only");
    CHECK(hp_scan_plausible(raw_i(12)) == HP_SCAN_KIND_I32,
          "12 is i32-only");
    CHECK(hp_scan_plausible(raw_i(300)) == HP_SCAN_KIND_I32,
          "300 is i32 (ceiling inclusive)");
    CHECK(hp_scan_plausible(raw_i(301)) == 0, "301 too big for ammo");
    CHECK(hp_scan_plausible(raw_i(0)) == 0, "zero not a first mark");
    CHECK(hp_scan_plausible(raw_i(-5)) == 0, "negative rejected");
    CHECK(hp_scan_plausible(raw_f(0.0f)) == 0, "0.0f rejected");
    CHECK(hp_scan_plausible(raw_f(4.9f)) == 0, "below f32 floor");
    CHECK(hp_scan_plausible(raw_f(3000.0f)) == HP_SCAN_KIND_F32,
          "3000.0f ceiling inclusive");
    CHECK(hp_scan_plausible(raw_f(3000.1f)) == 0, "above f32 ceiling");
    CHECK(hp_scan_plausible(0x7FC00000u) == 0, "NaN rejected");
    CHECK(hp_scan_plausible(0x7F800000u) == 0, "Inf rejected");
    CHECK(hp_scan_plausible(0xDEADBEEFu) == 0, "pointer-like rejected");

    /* Directions alternate from mark 2. */
    CHECK(hp_scan_direction_for_mark(2) == HP_SCAN_DECREASED, "mark2 dec");
    CHECK(hp_scan_direction_for_mark(3) == HP_SCAN_INCREASED, "mark3 inc");
    CHECK(hp_scan_direction_for_mark(4) == HP_SCAN_DECREASED, "mark4 dec");
    CHECK(hp_scan_direction_for_mark(5) == HP_SCAN_INCREASED, "mark5 inc");

    /* Float filter: real moves only, sanity window incl. zero. */
    CHECK(hp_scan_filter(HP_SCAN_KIND_F32, HP_SCAN_DECREASED,
                         raw_f(1000.0f), raw_f(850.0f)) == HP_SCAN_KIND_F32,
          "damage drop survives decreased");
    CHECK(hp_scan_filter(HP_SCAN_KIND_F32, HP_SCAN_DECREASED,
                         raw_f(1000.0f), raw_f(1000.0f)) == 0,
          "unchanged dies on decreased");
    CHECK(hp_scan_filter(HP_SCAN_KIND_F32, HP_SCAN_DECREASED,
                         raw_f(1000.0f), raw_f(999.9f)) == 0,
          "sub-epsilon wobble dies");
    CHECK(hp_scan_filter(HP_SCAN_KIND_F32, HP_SCAN_INCREASED,
                         raw_f(850.0f), raw_f(1000.0f)) == HP_SCAN_KIND_F32,
          "heal survives increased");
    CHECK(hp_scan_filter(HP_SCAN_KIND_F32, HP_SCAN_INCREASED,
                         raw_f(850.0f), raw_f(800.0f)) == 0,
          "further drop dies on increased");
    CHECK(hp_scan_filter(HP_SCAN_KIND_F32, HP_SCAN_DECREASED,
                         raw_f(50.0f), raw_f(0.0f)) == HP_SCAN_KIND_F32,
          "drop to zero allowed");
    CHECK(hp_scan_filter(HP_SCAN_KIND_F32, HP_SCAN_DECREASED,
                         raw_f(50.0f), raw_f(-1.0f)) == 0,
          "negative current rejected");
    CHECK(hp_scan_filter(HP_SCAN_KIND_F32, HP_SCAN_INCREASED,
                         raw_f(50.0f), raw_f(1.0e9f)) == 0,
          "insane jump rejected");

    /* Int filter: one round is a real move. */
    CHECK(hp_scan_filter(HP_SCAN_KIND_I32, HP_SCAN_DECREASED,
                         raw_i(12), raw_i(11)) == HP_SCAN_KIND_I32,
          "one round spent survives");
    CHECK(hp_scan_filter(HP_SCAN_KIND_I32, HP_SCAN_DECREASED,
                         raw_i(12), raw_i(12)) == 0,
          "unchanged ammo dies");
    CHECK(hp_scan_filter(HP_SCAN_KIND_I32, HP_SCAN_INCREASED,
                         raw_i(3), raw_i(12)) == HP_SCAN_KIND_I32,
          "reload survives increased");
    CHECK(hp_scan_filter(HP_SCAN_KIND_I32, HP_SCAN_DECREASED,
                         raw_i(3), raw_i(0)) == HP_SCAN_KIND_I32,
          "empty magazine allowed");
    CHECK(hp_scan_filter(HP_SCAN_KIND_I32, HP_SCAN_INCREASED,
                         raw_i(3), raw_i(9999)) == 0,
          "insane ammo rejected");

    /* Dual-kind narrowing: only the moving kind stays. */
    uint32_t both = HP_SCAN_KIND_F32 | HP_SCAN_KIND_I32;
    CHECK(hp_scan_filter(both, HP_SCAN_DECREASED,
                         raw_f(500.0f), raw_f(400.0f)) == HP_SCAN_KIND_F32,
          "dual narrows to f32");
    CHECK(hp_scan_filter(both, HP_SCAN_DECREASED,
                         raw_i(20), raw_i(10)) == HP_SCAN_KIND_I32,
          "dual narrows to i32");

    /* Record layout is the on-disk contract. */
    CHECK(sizeof(hp_scan_candidate_t) == 24, "candidate record 24 B");
}

static int wait_ready(int timeout_s)
{
    for (int i = 0; i < timeout_s * 20; i++) {
        int s = hp_scan_state();
        if (s == HP_SCAN_READY || s == HP_SCAN_DONE) return s;
        if (s == HP_SCAN_ERROR) return s;
        usleep(50000);
    }
    return hp_scan_state();
}

static int file_contains(const char *path, uint64_t addr, uint32_t v_init)
{
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    hp_scan_candidate_t c;
    int found = 0;
    while (fread(&c, sizeof c, 1, f) == 1)
        if (c.addr == addr && c.v_init == v_init) { found = 1; break; }
    fclose(f);
    return found;
}

static void test_session(void)
{
    /* Not /tmp: the scanner now rightly demands >=640 MiB free
     * (candidates + filter .tmp), and tmpfs here is 512 MiB. */
    char dir[] = "./hp_scan_test_XXXXXX";
    if (!mkdtemp(dir)) { CHECK(0, "mkdtemp"); return; }
    snprintf(w64_userdir, sizeof w64_userdir, "%s", dir);

    /* Synthetic guest-like region: anonymous RW, resident. Fill
     * with implausible bytes, plant health + ammo + decoys. */
    size_t sz = 4u << 20;
    uint8_t *mem = mmap(NULL, sz, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(mem != MAP_FAILED, "mmap synthetic region");
    if (mem == MAP_FAILED) return;
    memset(mem, 0xFF, sz); /* -1 / NaN: implausible everywhere */
    volatile float *health = (volatile float *)(mem + 0x10000);
    volatile int32_t *ammo = (volatile int32_t *)(mem + 0x20000);
    volatile float *decoy_f = (volatile float *)(mem + 0x30000);
    volatile int32_t *decoy_i = (volatile int32_t *)(mem + 0x40000);
    *health = 1000.0f;
    *ammo = 12;
    /* Hole-adjacent candidate (review item 1): reserve 256 KiB
     * PROT_NONE, map RW only from +0x24000, plant at +0x24004.
     * The filter reader window starts at +0x20000, inside the
     * hole, so the window pread fails; only the exact 4-byte
     * fallback can read this candidate. */
    uint8_t *reserve = mmap(NULL, 256u << 10, PROT_NONE,
                            MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(reserve != MAP_FAILED, "mmap reserve");
    volatile int32_t *ammo2 = NULL;
    if (reserve != MAP_FAILED) {
        void *rw = mmap(reserve + 0x24000, 0x4000,
                        PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
        CHECK(rw == reserve + 0x24000, "mmap hole-adjacent RW");
        memset(reserve + 0x24000, 0xFF, 0x4000);
        ammo2 = (volatile int32_t *)(reserve + 0x24004);
        *ammo2 = 9;
    }
    *decoy_f = 500.0f;  /* plausible but never moves */
    *decoy_i = 30;      /* plausible but never moves */

    setenv("HP_CHEAT_SCAN", "1", 1);
    unsetenv("HP_CHEATS");
    hp_scan_init();
    CHECK(hp_scan_state() == HP_SCAN_READY, "scanner armed");

    char cand[1300];
    snprintf(cand, sizeof cand, "%s/cheat_scan_candidates.bin", dir);

    CHECK(hp_scan_mark() == HP_SCAN_BUSY, "mark1 starts");
    CHECK(wait_ready(60) == HP_SCAN_READY, "mark1 completes");
    CHECK(hp_scan_marks_done() == 1, "one mark done");
    uint64_t n1 = hp_scan_candidates();
    printf("mark1 candidates=%llu\n", (unsigned long long)n1);
    CHECK(n1 > 0, "mark1 found candidates in this process");
    CHECK(file_contains(cand, (uint64_t)(uintptr_t)health, raw_f(1000.0f)),
          "planted health in snapshot");
    CHECK(file_contains(cand, (uint64_t)(uintptr_t)ammo, raw_i(12)),
          "planted ammo in snapshot");
    if (ammo2)
        CHECK(file_contains(cand, (uint64_t)(uintptr_t)ammo2, raw_i(9)),
              "hole-adjacent ammo in snapshot");
    /* Read-only proof: scan did not touch planted values. */
    CHECK(*health == 1000.0f && *ammo == 12, "scan wrote nothing");

    *health = 820.0f; /* damage */
    *ammo = 7;        /* spent rounds */
    if (ammo2) *ammo2 = 4;
    CHECK(hp_scan_mark() == HP_SCAN_BUSY, "mark2 starts");
    CHECK(wait_ready(60) == HP_SCAN_READY, "mark2 completes");
    uint64_t n2 = hp_scan_candidates();
    printf("mark2 candidates=%llu\n", (unsigned long long)n2);
    CHECK(n2 < n1, "decreased filter shrinks list");
    CHECK(file_contains(cand, (uint64_t)(uintptr_t)health, raw_f(1000.0f)),
          "health survives decreased");
    CHECK(file_contains(cand, (uint64_t)(uintptr_t)ammo, raw_i(12)),
          "ammo survives decreased");
    if (ammo2)
        CHECK(file_contains(cand, (uint64_t)(uintptr_t)ammo2, raw_i(9)),
              "hole-adjacent ammo survives decreased (exact-read fallback)");
    CHECK(!file_contains(cand, (uint64_t)(uintptr_t)decoy_f, raw_f(500.0f)),
          "static float decoy eliminated");
    CHECK(!file_contains(cand, (uint64_t)(uintptr_t)decoy_i, raw_i(30)),
          "static int decoy eliminated");

    *health = 1000.0f; /* heal */
    *ammo = 12;        /* reload */
    if (ammo2) *ammo2 = 9;
    CHECK(hp_scan_mark() == HP_SCAN_BUSY, "mark3 starts");
    int s = wait_ready(60);
    CHECK(s == HP_SCAN_READY || s == HP_SCAN_DONE, "mark3 completes");
    uint64_t n3 = hp_scan_candidates();
    printf("mark3 candidates=%llu\n", (unsigned long long)n3);
    CHECK(n3 <= n2, "increased filter does not grow list");
    CHECK(file_contains(cand, (uint64_t)(uintptr_t)health, raw_f(1000.0f)),
          "health survives increased");
    CHECK(file_contains(cand, (uint64_t)(uintptr_t)ammo, raw_i(12)),
          "ammo survives increased");
    if (ammo2)
        CHECK(file_contains(cand, (uint64_t)(uintptr_t)ammo2, raw_i(9)),
              "hole-adjacent ammo survives increased (exact-read fallback)");
    CHECK(*health == 1000.0f && *ammo == 12, "still nothing written");
    munmap(mem, sz);
    if (reserve != MAP_FAILED) munmap(reserve, 256u << 10);
    unlink(cand);
    char tmp[1300];
    snprintf(tmp, sizeof tmp, "%s/cheat_scan_candidates.tmp", dir);
    unlink(tmp);
    rmdir(dir);
}

int main(void)
{
    test_pure();
    test_session();
    if (failures) {
        printf("FAILURES: %d\n", failures);
        return 1;
    }
    printf("ALL OK\n");
    return 0;
}
