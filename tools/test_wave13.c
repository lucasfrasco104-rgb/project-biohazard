/*
 * test_wave13.c - host harness for wave13 items 3 (metadata cache)
 * and 6 (NEON medium copy/fill). Build:
 *   cc -O1 -g -fsanitize=address,undefined -pthread \
 *      -o /tmp/test_wave13 tools/test_wave13.c && /tmp/test_wave13
 * On x86_64 hosts the copy helpers take the libc fallback (same
 * semantics); the NEON code is syntax-checked for aarch64 separately
 * (see NEW_OPT_WAVE13_REPORT.md). Cache tests use a temp dir and
 * external (non-invalidating) rewrites to prove TTL/invalidation.
 */
#define _GNU_SOURCE
#define HP_W13_CACHE_IMPL 1
#include "../runtime/src/hp_wave13.h"
#include <assert.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>

static int failures;
#define CHECK(cond, ...) do { \
    if (!(cond)) { printf("FAIL %s:%d: ", __FILE__, __LINE__); \
                   printf(__VA_ARGS__); printf("\n"); failures++; } \
} while (0)

static void write_file(const char *path, const char *data)
{
    FILE *f = fopen(path, "wb");
    assert(f);
    fwrite(data, 1, strlen(data), f);
    fclose(f);
}

/* ---------------- item 3: stat cache ---------------- */
static char g_dir[256];

static void test_stat_cache(void)
{
    char p[512], q[512];
    snprintf(p, sizeof p, "%s/a.txt", g_dir);
    snprintf(q, sizeof q, "%s/missing.txt", g_dir);
    struct stat st;
    hp_w13_cache_stats_t s0, s1;

    setenv("HP_DIRCACHE", "1", 1);
    setenv("HP_DIRCACHE_TTL_MS", "2000", 1);
    hp_w13_flags_reset();

    /* positive entry: external rewrite is invisible until invalidation */
    write_file(p, "abc");
    hp_w13_invalidate_path(p);
    CHECK(hp_w13_stat(p, &st) == 0 && st.st_size == 3, "first stat size 3");
    hp_w13_cache_get_stats(&s0);
    write_file(p, "123456789");               /* external, no invalidation */
    CHECK(hp_w13_stat(p, &st) == 0 && st.st_size == 3,
          "cached stat still size 3 within TTL (got %lld)", (long long)st.st_size);
    hp_w13_cache_get_stats(&s1);
    CHECK(s1.hits > s0.hits, "hit counter advanced");
    hp_w13_invalidate_path(p);
    CHECK(hp_w13_stat(p, &st) == 0 && st.st_size == 9,
          "after invalidate size 9 (got %lld)", (long long)st.st_size);

    /* negative entry: external creation invisible until invalidation */
    hp_w13_invalidate_path(q);
    CHECK(hp_w13_stat(q, &st) != 0 && errno == ENOENT, "missing -> ENOENT");
    write_file(q, "x");
    CHECK(hp_w13_stat(q, &st) != 0 && errno == ENOENT,
          "cached negative within TTL");
    hp_w13_invalidate_path(q);
    CHECK(hp_w13_stat(q, &st) == 0 && st.st_size == 1,
          "after invalidate the created file is visible");

    /* TTL expiry: never serve older than TTL */
    setenv("HP_DIRCACHE_TTL_MS", "40", 1);
    hp_w13_flags_reset();
    hp_w13_invalidate_path(p);
    CHECK(hp_w13_stat(p, &st) == 0 && st.st_size == 9, "ttl stat size 9");
    write_file(p, "z");
    usleep(90000);
    CHECK(hp_w13_stat(p, &st) == 0 && st.st_size == 1,
          "after TTL expiry fresh size 1 (got %lld)", (long long)st.st_size);

    /* kill-switch: HP_DIRCACHE=0 is always fresh */
    setenv("HP_DIRCACHE", "0", 1);
    setenv("HP_DIRCACHE_TTL_MS", "2000", 1);
    hp_w13_flags_reset();
    CHECK(hp_w13_stat(p, &st) == 0 && st.st_size == 1, "disabled stat size 1");
    write_file(p, "12345");
    CHECK(hp_w13_stat(p, &st) == 0 && st.st_size == 5,
          "disabled cache sees rewrite immediately");
    setenv("HP_DIRCACHE", "1", 1);
    hp_w13_flags_reset();

    /* stat vs lstat are separate entries (symlink) */
    char lnk[512];
    snprintf(lnk, sizeof lnk, "%s/link.txt", g_dir);
    unlink(lnk);
    CHECK(symlink(p, lnk) == 0, "symlink created");
    hp_w13_invalidate_path(lnk);
    CHECK(hp_w13_lstat(lnk, &st) == 0 && S_ISLNK(st.st_mode), "lstat sees link");
    CHECK(hp_w13_stat(lnk, &st) == 0 && S_ISREG(st.st_mode) && st.st_size == 5,
          "stat follows link");
    CHECK(hp_w13_lstat(lnk, &st) == 0 && S_ISLNK(st.st_mode),
          "cached lstat still link (not clobbered by stat)");

    /* prefix invalidation: dropping a dir drops entries under it */
    char sub[512], deep[600];
    snprintf(sub, sizeof sub, "%s/sub", g_dir);
    snprintf(deep, sizeof deep, "%s/sub/deep.txt", g_dir);
    mkdir(sub, 0777);
    write_file(deep, "aa");
    hp_w13_invalidate_path(deep);
    CHECK(hp_w13_stat(deep, &st) == 0 && st.st_size == 2, "deep size 2");
    write_file(deep, "aaaaaa");
    CHECK(hp_w13_stat(deep, &st) == 0 && st.st_size == 2, "deep cached");
    hp_w13_invalidate_path(sub);
    CHECK(hp_w13_stat(deep, &st) == 0 && st.st_size == 6,
          "parent-dir invalidation drops children");
}

static void test_listing_cache(void)
{
    char d[512], p[600];
    snprintf(d, sizeof d, "%s/listdir", g_dir);
    mkdir(d, 0777);
    snprintf(p, sizeof p, "%s/one.pak", d); write_file(p, "1111");
    snprintf(p, sizeof p, "%s/two.pak", d); write_file(p, "22");
    hp_w13_invalidate_path(d);

    int n = -1;
    hp_w13_dirent_t *snap = hp_w13_list_snapshot(d, &n);
    CHECK(snap != NULL, "snapshot returned");
    CHECK(n == 4, "snapshot has . .. one two (got %d)", n);   /* . and .. included, like readdir */
    int seen_one = 0;
    for (int i = 0; snap && i < n; i++)
        if (!strcmp(snap[i].name, "one.pak"))
            seen_one = snap[i].has_stat && snap[i].st.st_size == 4;
    CHECK(seen_one, "snapshot entry stat size 4");
    free(snap);

    /* external creation: cached listing within TTL, then invalidation
     * via the created file's path drops the parent listing */
    snprintf(p, sizeof p, "%s/three.pak", d); write_file(p, "3");
    snap = hp_w13_list_snapshot(d, &n);
    CHECK(snap && n == 4, "cached listing still 4 within TTL (got %d)", n);
    free(snap);
    hp_w13_invalidate_path(p);
    snap = hp_w13_list_snapshot(d, &n);
    CHECK(snap && n == 5, "after invalidate listing has 5 (got %d)", n);
    free(snap);

    /* missing dir -> NULL (caller streams and fails the old way) */
    snprintf(p, sizeof p, "%s/no-such-dir", g_dir);
    snap = hp_w13_list_snapshot(p, &n);
    CHECK(snap == NULL, "missing dir snapshot NULL");

    /* oversized dir -> NULL fallback, never a truncated listing */
    char big[512];
    snprintf(big, sizeof big, "%s/bigdir", g_dir);
    mkdir(big, 0777);
    for (int i = 0; i < HP_W13_LIST_MAX + 20; i++) {
        snprintf(p, sizeof p, "%s/f%03d", big, i);
        int fd = open(p, O_WRONLY | O_CREAT, 0666);
        if (fd >= 0) close(fd);
    }
    hp_w13_invalidate_path(big);
    snap = hp_w13_list_snapshot(big, &n);
    CHECK(snap == NULL, "oversized dir snapshot NULL (streaming fallback)");
}

/* memshed: shed drops every cached entry + listing allocation,
 * returns real heap bytes freed, next lookups are fresh. */
static void test_memshed_shed(void)
{
    char d[512], p[600];
    snprintf(d, sizeof d, "%s/listdir", g_dir);
    snprintf(p, sizeof p, "%s/one.pak", d);
    struct stat st;
    setenv("HP_DIRCACHE", "1", 1);
    setenv("HP_DIRCACHE_TTL_MS", "2000", 1);
    hp_w13_flags_reset();
    int n = -1;
    hp_w13_dirent_t *snap = hp_w13_list_snapshot(d, &n);
    CHECK(snap && n == 5, "pre-shed listing cached (got %d)", n);
    free(snap);
    CHECK(hp_w13_stat(p, &st) == 0 && st.st_size == 4, "pre-shed stat cached");
    write_file(p, "1234567");            /* external, no invalidation */
    unsigned long freed = hp_dircache_shed();
    CHECK(freed > 0, "shed freed listing heap bytes (got %lu)", freed);
    CHECK(hp_w13_stat(p, &st) == 0 && st.st_size == 7,
          "post-shed stat fresh size 7 (got %lld)", (long long)st.st_size);
    snap = hp_w13_list_snapshot(d, &n);
    CHECK(snap && n == 5, "post-shed listing rebuilt (got %d)", n);
    free(snap);
    CHECK(hp_dircache_shed() > 0, "second shed frees rebuilt listing");
    CHECK(hp_dircache_shed() == 0, "third shed: nothing left, honest 0");
}

static void *hammer(void *arg)
{
    char p[512];
    snprintf(p, sizeof p, "%s/a.txt", g_dir);
    struct stat st;
    for (int i = 0; i < 2000; i++) {
        if (hp_w13_stat(p, &st) != 0) *(int *)arg = 1;
        if (i % 97 == 0) hp_w13_invalidate_path(p);
        if (i % 131 == 0) {
            int n;
            hp_w13_dirent_t *snap = hp_w13_list_snapshot(g_dir, &n);
            free(snap);
        }
    }
    return NULL;
}
static void test_threads(void)
{
    pthread_t th[8];
    int bad[8] = { 0 };
    for (int i = 0; i < 8; i++) pthread_create(&th[i], NULL, hammer, &bad[i]);
    for (int i = 0; i < 8; i++) pthread_join(th[i], NULL);
    for (int i = 0; i < 8; i++) CHECK(!bad[i], "thread %d always saw existing file", i);
}

/* ---------------- item 6: copy/fill ---------------- */
#define BUFSZ 16384
static uint8_t src_buf[BUFSZ], dst_buf[BUFSZ], ref_buf[BUFSZ];

static void fill_pattern(uint8_t *b, size_t n, unsigned seed)
{
    for (size_t i = 0; i < n; i++) b[i] = (uint8_t)(i * 31 + seed);
}
static void test_copies(void)
{
    static const size_t sizes[] = {
        0, 1, 2, 3, 4, 7, 8, 15, 16, 17, 18, 31, 32, 33, 47, 48, 63, 64, 65,
        96, 127, 128, 129, 191, 192, 255, 256, 257, 511, 512, 1000, 1024,
        2048, 4095, 4096, 4097, 8192
    };
    for (unsigned si = 0; si < sizeof sizes / sizeof sizes[0]; si++) {
        size_t n = sizes[si];
        for (int doff = 0; doff < 16; doff += 5) {
            for (int soff = 0; soff < 16; soff += 7) {
                fill_pattern(src_buf, BUFSZ, 3);
                memset(dst_buf, 0xA5, BUFSZ);
                memset(ref_buf, 0xA5, BUFSZ);
                hp_w13_memcpy(dst_buf + 64 + doff, src_buf + 64 + soff, n);
                memcpy(ref_buf + 64 + doff, src_buf + 64 + soff, n);
                CHECK(!memcmp(dst_buf, ref_buf, BUFSZ),
                      "memcpy n=%zu doff=%d soff=%d (canaries included)", n, doff, soff);

                memset(dst_buf, 0xA5, BUFSZ);
                memset(ref_buf, 0xA5, BUFSZ);
                hp_w13_memset(dst_buf + 64 + doff, 0x3C, n);
                memset(ref_buf + 64 + doff, 0x3C, n);
                CHECK(!memcmp(dst_buf, ref_buf, BUFSZ),
                      "memset n=%zu doff=%d", n, doff);
            }
        }
    }
    /* dense size sweep across the NEON range boundaries */
    for (size_t n = 0; n <= 600; n++) {
        fill_pattern(src_buf, BUFSZ, 9);
        memset(dst_buf, 0x5A, BUFSZ);
        memset(ref_buf, 0x5A, BUFSZ);
        hp_w13_memcpy(dst_buf + 100, src_buf + 37, n);
        memcpy(ref_buf + 100, src_buf + 37, n);
        if (memcmp(dst_buf, ref_buf, BUFSZ)) {
            CHECK(0, "memcpy dense sweep n=%zu", n);
            break;
        }
    }
    /* overlap: memmove and memcpy (memmove semantics) vs libc memmove */
    static const size_t osizes[] = { 17, 32, 63, 64, 65, 100, 128, 256, 1000, 4096 };
    for (unsigned si = 0; si < sizeof osizes / sizeof osizes[0]; si++) {
        size_t n = osizes[si];
        for (int shift = -160; shift <= 160; shift += 8) {
            if (!shift) continue;
            fill_pattern(dst_buf, BUFSZ, 5);
            memcpy(ref_buf, dst_buf, BUFSZ);
            uint8_t *base = dst_buf + 4096, *rbase = ref_buf + 4096;
            hp_w13_memmove(base + shift, base, n);
            memmove(rbase + shift, rbase, n);
            CHECK(!memcmp(dst_buf, ref_buf, BUFSZ),
                  "memmove overlap n=%zu shift=%d", n, shift);

            fill_pattern(dst_buf, BUFSZ, 5);
            memcpy(ref_buf, dst_buf, BUFSZ);
            hp_w13_memcpy(base + shift, base, n);
            memmove(rbase + shift, rbase, n);
            CHECK(!memcmp(dst_buf, ref_buf, BUFSZ),
                  "memcpy overlap n=%zu shift=%d", n, shift);
        }
    }
    /* kill-switch keeps semantics */
    setenv("HP_NEON_COPY", "0", 1);
    hp_w13_flags_reset();
    fill_pattern(src_buf, BUFSZ, 1);
    memset(dst_buf, 0, BUFSZ);
    hp_w13_memcpy(dst_buf + 3, src_buf + 5, 1000);
    CHECK(!memcmp(dst_buf + 3, src_buf + 5, 1000), "HP_NEON_COPY=0 memcpy");
    hp_w13_memset(dst_buf, 0x77, 1000);
    for (int i = 0; i < 1000; i++) if (dst_buf[i] != 0x77) { CHECK(0, "HP_NEON_COPY=0 memset"); break; }
    unsetenv("HP_NEON_COPY");
    hp_w13_flags_reset();

    /* range-overlap wrap: pointer within n of UINTPTR_MAX counts as
     * overlap (libc path), never a wrapped NEON range. */
    CHECK(hp_w13_range_overlap((uintptr_t)-16, 0x1000, 64) == 1, "overlap wrap dst");
    CHECK(hp_w13_range_overlap(0x1000, (uintptr_t)-16, 64) == 1, "overlap wrap src");
    CHECK(hp_w13_range_overlap(0x1000, 0x2000, 64) == 0, "disjoint");
    CHECK(hp_w13_range_overlap(0x1000, 0x1020, 64) == 1, "overlap normal");
}

int main(void)
{
    char tmpl[] = "/tmp/wave13-test-XXXXXX";
    char *d = mkdtemp(tmpl);
    assert(d);
    snprintf(g_dir, sizeof g_dir, "%s", d);

    test_stat_cache();
    test_listing_cache();
    test_memshed_shed();
    test_threads();
    test_copies();

    hp_w13_cache_stats_t st;
    hp_w13_cache_get_stats(&st);
    printf("cache stats: hit %llu miss %llu list-hit %llu list-miss %llu inval %llu\n",
           (unsigned long long)st.hits, (unsigned long long)st.misses,
           (unsigned long long)st.list_hits, (unsigned long long)st.list_misses,
           (unsigned long long)st.invalidations);
    if (failures) { printf("%d FAILURES\n", failures); return 1; }
    printf("ALL WAVE13 TESTS PASSED\n");
    return 0;
}
