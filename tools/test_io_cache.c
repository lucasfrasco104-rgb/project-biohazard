/*
 * test_io_cache.c - host unit test for runtime/src/io_cache.c.
 *
 * Build & run (from repo root, binary/data stay out of the tree):
 *   gcc -O1 -g -Wall -Wextra -pthread -Iruntime/src \
 *       tools/test_io_cache.c runtime/src/io_cache.c -o /tmp/test_io_cache
 *   /tmp/test_io_cache
 *
 * Covers: save fill/hit/EOF, generation drop (fill racing a write),
 * dedup, invalidation by basename, per-file cap, LRU eviction under a
 * small budget (via env, set before first cache use in a child mode),
 * pak block hit/miss across block boundaries, EOF clamp, admission
 * policy, pak invalidation, and a threaded read/invalidate stress that
 * must never return torn data. Review-blocker coverage:
 *   1. writable-mmap mutation invalidation (Flush/Unmap semantics via
 *      hp_io_cache_invalidate_mutation, the call k32_file.c makes),
 *   2. delete invalidation by known dev/ino after unlink + generation
 *      bump/drop-all when stat fails on a .pak path,
 *   3. kill-switches / small budget (child modes: saveoff, pakoff,
 *      smallbudget) gating the original slice/read paths,
 *   4. per-handle sequential lock (independent handles, concurrent
 *      same-handle readers get disjoint chunks),
 *   5. full-set dedup scan + partial-tail valid_len growth (child mode
 *      paksmall: HP_PAK_CACHE_MB=1 => one set, hole before existing),
 *   + fill/fill-dropped/fill-skipped log rate limiting (lograte mode).
 *
 * Child modes (env must be set before exec):
 *   HP_SAVE_MEMCACHE_MB=1   ./test_io_cache lru
 *   HP_PAK_CACHE_MB=1       ./test_io_cache paksmall
 *   HP_SAVE_MEMCACHE=0      ./test_io_cache saveoff
 *   HP_PAK_CACHE=0          ./test_io_cache pakoff
 *   HP_SAVE_MEMCACHE_MB=1   ./test_io_cache smallbudget
 *                           ./test_io_cache lograte
 */
#define _GNU_SOURCE
#include "io_cache.h"

#include <assert.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

static long g_log_fill, g_log_dropped, g_log_skipped;
void w64_log(const char *fmt, ...)
{
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (strstr(buf, "memcache fill ")) g_log_fill++;
    if (strstr(buf, "memcache fill-dropped")) g_log_dropped++;
    if (strstr(buf, "memcache fill-skipped")) g_log_skipped++;
    fprintf(stderr, "%s\n", buf);
}

static void fill_pattern(uint8_t *b, size_t n, uint8_t seed)
{
    for (size_t i = 0; i < n; i++) b[i] = (uint8_t)(seed + i * 31u);
}

static void test_save_basic(void)
{
    const char *key = "/tmp/steam_saves/data000.bin";
    uint8_t data[6000], out[6000];
    uint32_t got = 0;
    fill_pattern(data, sizeof data, 7);

    assert(!hp_savecache_get(key, 0, out, 100, &got));          /* miss */
    uint64_t gen = hp_savecache_generation();
    hp_savecache_fill(key, data, sizeof data, gen);
    assert(hp_savecache_get(key, 0, out, sizeof out, &got));
    assert(got == sizeof data && !memcmp(out, data, sizeof data));
    assert(hp_savecache_get(key, 5990, out, 100, &got));        /* EOF short */
    assert(got == 10 && !memcmp(out, data + 5990, 10));
    assert(hp_savecache_get(key, 99999, out, 100, &got));       /* past EOF */
    assert(got == 0);

    /* Dedup: a second fill with different bytes must not replace. */
    uint8_t other[6000];
    fill_pattern(other, sizeof other, 99);
    hp_savecache_fill(key, other, sizeof other, hp_savecache_generation());
    assert(hp_savecache_get(key, 0, out, sizeof out, &got));
    assert(!memcmp(out, data, sizeof data));

    /* Generation: fill that started before a write is dropped. */
    const char *key2 = "/tmp/steam_saves/data00-1.bin";
    uint64_t stale_gen = hp_savecache_generation();
    hp_savecache_invalidate(key2, "test-write-begin");
    hp_savecache_fill(key2, data, 100, stale_gen);
    assert(!hp_savecache_get(key2, 0, out, 100, &got));

    /* Invalidate by basename through a different directory. */
    hp_savecache_invalidate("/elsewhere/data000.bin", "test-basename");
    assert(!hp_savecache_get(key, 0, out, 100, &got));

    /* Per-file cap: 17 MiB never lands. */
    size_t big_len = 17u << 20;
    uint8_t *big = malloc(big_len);
    assert(big);
    memset(big, 1, big_len);
    hp_savecache_fill(key, big, big_len, hp_savecache_generation());
    assert(!hp_savecache_get(key, 0, out, 100, &got));
    free(big);
    puts("save basic ok");
}

static void test_save_lru(void)
{
    /* Budget for this process is set by main() via env before first use:
     * HP_SAVE_MEMCACHE_MB=1 in "lru" child mode. Here we only run when
     * that mode is active; slot count (4) also bounds entries. */
    uint8_t data[400 * 1024], out[16];
    uint32_t got = 0;
    fill_pattern(data, sizeof data, 3);
    char key[128];
    for (int i = 0; i < 4; i++) {
        snprintf(key, sizeof key, "/tmp/steam_saves/data10%d.bin", i);
        hp_savecache_fill(key, data, sizeof data, hp_savecache_generation());
    }
    /* 4 x 400 KiB > 1 MiB budget: oldest entries must have been evicted,
     * the newest must be present. */
    assert(hp_savecache_get("/tmp/steam_saves/data103.bin", 0, out, 16, &got));
    assert(!hp_savecache_get("/tmp/steam_saves/data100.bin", 0, out, 16, &got));
    puts("save lru ok");
}

/* Eviction with a hole before the occupied slots (lru child mode,
 * HP_SAVE_MEMCACHE_MB=1): invalidate the slot-0 entry, then fill a
 * file that only fits after evicting the LRU entry. The old scan
 * stopped at the first free slot, never computed an LRU victim, and
 * dropped the fill as "no slot" even though B/C/D were evictable --
 * the save then re-crossed FUSE on every read until some unrelated
 * fill happened to land. */
static void test_save_evict_after_invalidate(void)
{
    /* Start from an empty cache regardless of earlier tests. */
    char key[128];
    for (int i = 0; i < 4; i++) {
        snprintf(key, sizeof key, "/tmp/steam_saves/data10%d.bin", i);
        hp_savecache_invalidate(key, "test-evict-reset");
    }
    static uint8_t small[100 * 1024], big[400 * 1024], out[16];
    uint32_t got = 0;
    fill_pattern(small, sizeof small, 3);
    fill_pattern(big, sizeof big, 9);
    /* A=100 KiB (slot 0), B=400, C=400, D=100: 1000 KiB of 1 MiB. */
    hp_savecache_fill("/tmp/steam_saves/data200.bin", small, sizeof small,
                      hp_savecache_generation());
    hp_savecache_fill("/tmp/steam_saves/data201.bin", big, sizeof big,
                      hp_savecache_generation());
    hp_savecache_fill("/tmp/steam_saves/data202.bin", big, sizeof big,
                      hp_savecache_generation());
    hp_savecache_fill("/tmp/steam_saves/data203.bin", small, sizeof small,
                      hp_savecache_generation());
    /* Punch the hole at slot 0; 900 KiB remain cached. */
    hp_savecache_invalidate("/tmp/steam_saves/data200.bin", "test-hole");
    /* E=400 KiB needs one eviction (900+400 > 1024): LRU victim is B
     * (oldest tick; no get() touched B/C/D since their fills). */
    hp_savecache_fill("/tmp/steam_saves/data204.bin", big, sizeof big,
                      hp_savecache_generation());
    assert(hp_savecache_get("/tmp/steam_saves/data204.bin", 0, out, 16,
                            &got));
    assert(got == 16 && !memcmp(out, big, 16));
    assert(!hp_savecache_get("/tmp/steam_saves/data201.bin", 0, out, 16,
                             &got));
    assert(hp_savecache_get("/tmp/steam_saves/data202.bin", 0, out, 16,
                            &got));
    assert(hp_savecache_get("/tmp/steam_saves/data203.bin", 0, out, 16,
                            &got));
    puts("save evict-after-invalidate ok");
}

static int make_pak(char *path, size_t cap, size_t size, uint8_t seed)
{
    snprintf(path, cap, "/tmp/io_cache_test_%d.pak", (int)getpid());
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    assert(fd >= 0);
    uint8_t *buf = malloc(size);
    assert(buf);
    fill_pattern(buf, size, seed);
    assert(write(fd, buf, size) == (ssize_t)size);
    free(buf);
    return fd;
}

static void test_pak_basic(void)
{
    char path[128];
    size_t size = 700 * 1024 + 123;         /* 2 full blocks + tail */
    int fd = make_pak(path, sizeof path, size, 11);
    struct stat st;
    assert(fstat(fd, &st) == 0);
    uint64_t dev = (uint64_t)st.st_dev, ino = (uint64_t)st.st_ino;
    uint8_t *expect = malloc(size), *out = malloc(size);
    assert(expect && out);
    fill_pattern(expect, size, 11);

    /* Cross-block read, then repeat (second must hit and match). */
    for (int round = 0; round < 2; round++) {
        ssize_t n = hp_pakcache_read(fd, dev, ino, size, out, 600 * 1024,
                                     100 * 1024);
        assert(n == 600 * 1024);
        assert(!memcmp(out, expect + 100 * 1024, 600 * 1024));
    }
    /* Tail block partial + EOF clamp via bypass path. */
    ssize_t n = hp_pakcache_read(fd, dev, ino, size, out, 4096, size - 100);
    assert(n == 100 && !memcmp(out, expect + size - 100, 100));
    n = hp_pakcache_read(fd, dev, ino, size, out, 4096, size + 10);
    assert(n == 0);
    /* Small random reads inside cached blocks. */
    for (uint64_t off = 0; off + 64 <= size; off += 65536) {
        n = hp_pakcache_read(fd, dev, ino, size, out, 64, off);
        assert(n == 64 && !memcmp(out, expect + off, 64));
    }
    /* Invalidate: next read refills from disk and still matches. */
    hp_pakcache_invalidate_file(dev, ino, "test");
    n = hp_pakcache_read(fd, dev, ino, size, out, 600 * 1024, 100 * 1024);
    assert(n == 600 * 1024 && !memcmp(out, expect + 100 * 1024, 600 * 1024));

    assert(hp_pakcache_is_pak_path("/game/re_chunk_000.pak"));
    assert(hp_pakcache_is_pak_path("/game/RE_CHUNK.PAK"));
    assert(!hp_pakcache_is_pak_path("/game/re7.exe"));
    assert(!hp_pakcache_is_pak_path("/game/pak"));
    free(expect);
    free(out);
    close(fd);
    unlink(path);
    puts("pak basic ok");
}

/* Blocker 1+2: writable mmap mutation and delete-by-known-identity. */
static void test_mutation_invalidate(void)
{
    char path[128];
    size_t size = 300 * 1024;
    int fd = make_pak(path, sizeof path, size, 11);
    struct stat st;
    assert(fstat(fd, &st) == 0);
    uint64_t dev = (uint64_t)st.st_dev, ino = (uint64_t)st.st_ino;
    uint8_t out[4096], expect[4096];

    assert(hp_pakcache_read(fd, dev, ino, size, out, sizeof out, 0) ==
           (ssize_t)sizeof out);

    /* Writable mmap: rewrite through the mapping, then the FlushView
     * invalidation must make the next cached read see the new bytes. */
    uint8_t *map = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED,
                        fd, 0);
    assert(map != MAP_FAILED);
    fill_pattern(map, size, 77);
    assert(msync(map, size, MS_SYNC) == 0);
    hp_io_cache_invalidate_mutation(path, dev, ino, 1, 1,
                                    "FlushViewOfFile-write");
    fill_pattern(expect, sizeof expect, 77);
    assert(hp_pakcache_read(fd, dev, ino, size, out, sizeof out, 0) ==
           (ssize_t)sizeof out);
    assert(!memcmp(out, expect, sizeof out));

    /* Write again, unmap, UnmapView invalidation: same requirement. */
    fill_pattern(map, size, 78);
    assert(munmap(map, size) == 0);
    hp_io_cache_invalidate_mutation(path, dev, ino, 1, 1,
                                    "UnmapViewOfFile-write-done");
    fill_pattern(expect, sizeof expect, 78);
    assert(hp_pakcache_read(fd, dev, ino, size, out, sizeof out, 0) ==
           (ssize_t)sizeof out);
    assert(!memcmp(out, expect, sizeof out));

    /* Save side of a writable mmap: entry must be evicted. */
    const char *save_key = "/tmp/steam_saves/data000.bin";
    uint8_t sdata[1024];
    fill_pattern(sdata, sizeof sdata, 5);
    hp_savecache_fill(save_key, sdata, sizeof sdata,
                      hp_savecache_generation());
    uint32_t got = 0;
    assert(hp_savecache_get(save_key, 0, out, 16, &got));
    hp_io_cache_invalidate_mutation(save_key, dev, ino, 1, 0,
                                    "UnmapViewOfFile-write-done");
    assert(!hp_savecache_get(save_key, 0, out, 16, &got));

    /* Delete: capture identity, unlink, invalidate by known dev/ino
     * AFTER unlink (stat(path) now fails). A later write through the
     * still-open fd must be what a refill reads, not the stale block. */
    uint64_t cdev = 0, cino = 0;
    assert(hp_io_cache_capture_id(path, &cdev, &cino));
    assert(cdev == dev && cino == ino);
    hp_pakcache_stats_t before, after;
    hp_pakcache_get_stats(&before);
    assert(unlink(path) == 0);
    assert(!hp_io_cache_capture_id(path, &cdev, &cino));   /* stat fails */
    hp_io_cache_invalidate_mutation(path, dev, ino, 1, 1,
                                    "DeleteFileW-done");
    hp_pakcache_get_stats(&after);
    assert(after.generation > before.generation);
    fill_pattern(expect, sizeof expect, 99);
    assert(pwrite(fd, expect, sizeof expect, 0) == (ssize_t)sizeof expect);
    assert(hp_pakcache_read(fd, dev, ino, size, out, sizeof out, 0) ==
           (ssize_t)sizeof out);
    assert(!memcmp(out, expect, sizeof out));
    close(fd);

    /* Unknown identity: path-only invalidation of an already-gone .pak
     * must still bump the generation and drop all pak blocks. */
    hp_pakcache_get_stats(&before);
    assert(before.cached_blocks > 0);
    char gone[128];
    snprintf(gone, sizeof gone, "/tmp/io_cache_gone_%d.pak", (int)getpid());
    hp_io_cache_invalidate_path(gone, "DeleteFileW-done");
    hp_pakcache_get_stats(&after);
    assert(after.generation > before.generation);
    assert(after.cached_blocks == 0);
    puts("mutation invalidate ok");
}

/* Blocker 5 (default budget): partial tail block grows valid_len. */
static void test_pak_growth(void)
{
    char path[128];
    size_t small = 100 * 1024, big = 200 * 1024;
    int fd = make_pak(path, sizeof path, small, 11);
    struct stat st;
    assert(fstat(fd, &st) == 0);
    uint64_t dev = (uint64_t)st.st_dev, ino = (uint64_t)st.st_ino;
    uint8_t out[4096], expect[4096];

    /* Fill the partial tail block (valid_len = 100 KiB). */
    assert(hp_pakcache_read(fd, dev, ino, small, out, sizeof out,
                            90 * 1024) == (ssize_t)sizeof out);
    /* Grow the file to 200 KiB with the same pattern continuing. */
    uint8_t *tail = malloc(big - small);
    assert(tail);
    for (size_t i = 0; i < big - small; i++)
        tail[i] = (uint8_t)(11 + (small + i) * 31u);
    assert(pwrite(fd, tail, big - small, (off_t)small) ==
           (ssize_t)(big - small));
    free(tail);

    hp_pakcache_stats_t before, after;
    hp_pakcache_get_stats(&before);
    /* Read in the grown region through the larger size: must update
     * the existing entry's valid_len, not insert a duplicate. */
    assert(hp_pakcache_read(fd, dev, ino, big, out, sizeof out,
                            150 * 1024) == (ssize_t)sizeof out);
    for (size_t i = 0; i < sizeof expect; i++)
        expect[i] = (uint8_t)(11 + (150 * 1024 + i) * 31u);
    assert(!memcmp(out, expect, sizeof out));
    hp_pakcache_get_stats(&after);
    assert(after.updates == before.updates + 1);
    assert(after.cached_blocks == before.cached_blocks);

    /* External mutation without invalidation: the grown region must
     * now HIT (serve cached pattern), proving valid_len really grew.
     * A refill would return the mutated bytes instead. */
    fill_pattern(expect, sizeof expect, 55);
    assert(pwrite(fd, expect, sizeof expect, 150 * 1024) ==
           (ssize_t)sizeof expect);
    assert(hp_pakcache_read(fd, dev, ino, big, out, sizeof out,
                            150 * 1024) == (ssize_t)sizeof out);
    for (size_t i = 0; i < sizeof expect; i++)
        expect[i] = (uint8_t)(11 + (150 * 1024 + i) * 31u);
    assert(!memcmp(out, expect, sizeof out));
    hp_pakcache_invalidate_file(dev, ino, "test-growth-done");
    close(fd);
    unlink(path);
    puts("pak growth ok");
}

/* Blocker 5 (paksmall child, 1 set): a hole before the existing entry
 * must not produce a duplicate; the scan finds and updates it. */
static void test_pak_small_dedup(void)
{
    char path_a[128], path_b[128];
    snprintf(path_a, sizeof path_a, "/tmp/io_cache_a_%d.pak", (int)getpid());
    snprintf(path_b, sizeof path_b, "/tmp/io_cache_b_%d.pak", (int)getpid());
    size_t small = 100 * 1024, big = 200 * 1024;
    uint8_t *buf = malloc(big);
    assert(buf);
    fill_pattern(buf, big, 11);
    int fda = open(path_a, O_RDWR | O_CREAT | O_TRUNC, 0600);
    int fdb = open(path_b, O_RDWR | O_CREAT | O_TRUNC, 0600);
    assert(fda >= 0 && fdb >= 0);
    assert(write(fda, buf, 4096) == 4096);
    assert(write(fdb, buf, (ssize_t)small) == (ssize_t)small);
    struct stat sta, stb;
    assert(fstat(fda, &sta) == 0 && fstat(fdb, &stb) == 0);
    uint8_t out[4096];

    /* Way 0 = file A block, way 1 = file B partial block (one set). */
    assert(hp_pakcache_read(fda, sta.st_dev, sta.st_ino, 4096, out,
                            sizeof out, 0) == (ssize_t)sizeof out);
    assert(hp_pakcache_read(fdb, stb.st_dev, stb.st_ino, small, out,
                            sizeof out, 0) == (ssize_t)sizeof out);
    /* Punch a hole in way 0, before B's entry in way 1. */
    hp_pakcache_invalidate_file(sta.st_dev, sta.st_ino, "test-hole");
    /* Grow B and read the grown region: old code stopped at the hole
     * and inserted a duplicate; fixed code updates B's entry. */
    assert(pwrite(fdb, buf + small, big - small, (off_t)small) ==
           (ssize_t)(big - small));
    hp_pakcache_stats_t before, after;
    hp_pakcache_get_stats(&before);
    assert(before.cached_blocks == 1);
    assert(hp_pakcache_read(fdb, stb.st_dev, stb.st_ino, big, out,
                            sizeof out, 150 * 1024) ==
           (ssize_t)sizeof out);
    hp_pakcache_get_stats(&after);
    assert(after.updates == before.updates + 1);
    assert(after.fills == before.fills);          /* no duplicate fill */
    assert(after.cached_blocks == 1);
    free(buf);
    close(fda); close(fdb);
    unlink(path_a); unlink(path_b);
    puts("pak small dedup ok");
}

/* Blocker 4: per-handle sequential lock. */
static int g_seq_fd;
static uint64_t g_seq_dev, g_seq_ino, g_seq_size;
static pthread_mutex_t g_seq_mu = PTHREAD_MUTEX_INITIALIZER;
static _Atomic int g_seq_seen[400];

static void *seq_reader(void *arg)
{
    (void)arg;
    uint8_t out[4096];
    for (int i = 0; i < 100; i++) {
        ssize_t n = hp_pakcache_read_sequential(
            g_seq_fd, g_seq_dev, g_seq_ino, g_seq_size, out, sizeof out,
            &g_seq_mu);
        assert(n == (ssize_t)sizeof out);
        unsigned idx;
        memcpy(&idx, out, sizeof idx);
        assert(idx < 400);
        for (size_t k = sizeof idx; k < sizeof out; k++)
            assert(out[k] == (uint8_t)idx);
        atomic_fetch_add(&g_seq_seen[idx], 1);
    }
    return NULL;
}

static void test_sequential_per_handle(void)
{
    char path[128];
    size_t size = 1024 * 1024;
    int fd0 = make_pak(path, sizeof path, size, 11);
    close(fd0);
    int fd1 = open(path, O_RDONLY);
    int fd2 = open(path, O_RDONLY);
    assert(fd1 >= 0 && fd2 >= 0);
    struct stat st;
    assert(fstat(fd1, &st) == 0);
    pthread_mutex_t m1 = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_t m2 = PTHREAD_MUTEX_INITIALIZER;
    uint8_t out[4096], expect[4096];
    /* Independent handles keep independent positions. */
    for (int round = 0; round < 2; round++) {
        for (size_t i = 0; i < sizeof expect; i++)
            expect[i] = (uint8_t)(11 + (round * 4096 + i) * 31u);
        assert(hp_pakcache_read_sequential(fd1, st.st_dev, st.st_ino,
                                           size, out, sizeof out, &m1) ==
               (ssize_t)sizeof out);
        assert(!memcmp(out, expect, sizeof out));
        assert(hp_pakcache_read_sequential(fd2, st.st_dev, st.st_ino,
                                           size, out, sizeof out, &m2) ==
               (ssize_t)sizeof out);
        assert(!memcmp(out, expect, sizeof out));
    }
    close(fd1); close(fd2);
    unlink(path);

    /* Concurrent readers of ONE handle: disjoint chunks, each exactly
     * once, position-ordered by the per-handle mutex. */
    snprintf(path, sizeof path, "/tmp/io_cache_seq_%d.pak", (int)getpid());
    g_seq_size = 400u * 4096u;
    g_seq_fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    assert(g_seq_fd >= 0);
    uint8_t chunk[4096];
    for (unsigned i = 0; i < 400; i++) {
        memset(chunk, (int)i, sizeof chunk);
        memcpy(chunk, &i, sizeof i);
        assert(write(g_seq_fd, chunk, sizeof chunk) ==
               (ssize_t)sizeof chunk);
    }
    assert(fstat(g_seq_fd, &st) == 0);
    g_seq_dev = (uint64_t)st.st_dev;
    g_seq_ino = (uint64_t)st.st_ino;
    assert(lseek(g_seq_fd, 0, SEEK_SET) == 0);
    pthread_t th[4];
    for (int i = 0; i < 4; i++) pthread_create(&th[i], NULL, seq_reader, NULL);
    for (int i = 0; i < 4; i++) pthread_join(th[i], NULL);
    for (int i = 0; i < 400; i++) assert(g_seq_seen[i] == 1);
    close(g_seq_fd);
    unlink(path);
    puts("sequential per-handle ok");
}

/* Threaded stress: readers must always see one whole generation of the
 * save (all-A or all-B), never a torn mix, while a writer invalidates
 * and refills. Pak readers must always match the file pattern while
 * another thread invalidates blocks. */
static const char *g_key = "/tmp/steam_saves/data000.bin";
static _Atomic int g_stop;

static void *save_reader(void *arg)
{
    (void)arg;
    uint8_t out[4096];
    while (!g_stop) {
        uint32_t got = 0;
        if (hp_savecache_get(g_key, 0, out, sizeof out, &got) && got == sizeof out) {
            for (size_t i = 1; i < sizeof out; i++)
                assert(out[i] == out[0]);
        }
    }
    return NULL;
}

static void *save_writer(void *arg)
{
    (void)arg;
    uint8_t a[4096], b[4096];
    memset(a, 0xA5, sizeof a);
    memset(b, 0x5A, sizeof b);
    for (int i = 0; i < 2000 && !g_stop; i++) {
        hp_savecache_invalidate(g_key, "stress-write-begin");
        hp_savecache_fill(g_key, (i & 1) ? a : b, sizeof a,
                          hp_savecache_generation());
        hp_savecache_invalidate(g_key, "stress-write-done");
        hp_savecache_fill(g_key, (i & 1) ? b : a, sizeof a,
                          hp_savecache_generation());
    }
    return NULL;
}

static int g_pak_fd;
static uint64_t g_pak_dev, g_pak_ino, g_pak_size;

static void *pak_reader(void *arg)
{
    long id = (long)arg;
    uint8_t out[8192], expect[8192];
    for (int i = 0; i < 3000; i++) {
        uint64_t off = ((uint64_t)(i * 37 + id * 101) * 4096) %
                       (g_pak_size - sizeof out);
        ssize_t n = hp_pakcache_read(g_pak_fd, g_pak_dev, g_pak_ino,
                                     g_pak_size, out, sizeof out, off);
        assert(n == (ssize_t)sizeof out);
        for (size_t k = 0; k < sizeof expect; k++)
            expect[k] = (uint8_t)(11 + (off + k) * 31u);
        assert(!memcmp(out, expect, sizeof out));
    }
    return NULL;
}

static void *pak_invalidator(void *arg)
{
    (void)arg;
    for (int i = 0; i < 200; i++)
        hp_pakcache_invalidate_file(g_pak_dev, g_pak_ino, "stress");
    return NULL;
}

static void test_stress(void)
{
    pthread_t th[8];
    g_stop = 0;
    for (int i = 0; i < 4; i++) pthread_create(&th[i], NULL, save_reader, NULL);
    pthread_create(&th[4], NULL, save_writer, NULL);
    pthread_join(th[4], NULL);
    g_stop = 1;
    for (int i = 0; i < 4; i++) pthread_join(th[i], NULL);

    char path[128];
    g_pak_size = 2u << 20;
    g_pak_fd = make_pak(path, sizeof path, g_pak_size, 11);
    struct stat st;
    assert(fstat(g_pak_fd, &st) == 0);
    g_pak_dev = (uint64_t)st.st_dev;
    g_pak_ino = (uint64_t)st.st_ino;
    for (long i = 0; i < 4; i++)
        pthread_create(&th[i], NULL, pak_reader, (void *)i);
    pthread_create(&th[4], NULL, pak_invalidator, NULL);
    for (int i = 0; i < 5; i++) pthread_join(th[i], NULL);
    close(g_pak_fd);
    unlink(path);
    puts("stress ok");
}

/* Log rate limiting: 300 of each chatty save line must collapse to
 * first-64 + 1/256 (<= 70 lines), never 300. */
static void test_log_rate(void)
{
    uint8_t data[256];
    fill_pattern(data, sizeof data, 3);
    char key[128];
    for (int i = 0; i < 300; i++) {
        snprintf(key, sizeof key, "/tmp/steam_saves/data%03d.bin", i);
        hp_savecache_fill(key, data, sizeof data,
                          hp_savecache_generation());
    }
    assert(g_log_fill > 0 && g_log_fill <= 70);
    uint64_t stale = hp_savecache_generation();
    hp_savecache_invalidate("/tmp/steam_saves/data000.bin", "lograte");
    for (int i = 0; i < 300; i++) {
        snprintf(key, sizeof key, "/tmp/steam_saves/data%03d.bin", i);
        hp_savecache_fill(key, data, sizeof data, stale);
    }
    assert(g_log_dropped > 0 && g_log_dropped <= 70);
    size_t big_len = 17u << 20;
    uint8_t *big = malloc(big_len);
    assert(big);
    for (int i = 0; i < 300; i++)
        hp_savecache_fill("/tmp/steam_saves/data000.bin", big, big_len,
                          hp_savecache_generation());
    free(big);
    assert(g_log_skipped > 0 && g_log_skipped <= 70);
    printf("log rate ok fill=%ld dropped=%ld skipped=%ld\n",
           g_log_fill, g_log_dropped, g_log_skipped);
}

/* Memshed: HP_PAK_CACHE_MB=4 child mode. Fill >25% of budget, shed to
 * 25% (real bytes, LRU), cap blocks regrowth while reads stay correct,
 * restore lets it grow again; save memcache drops whole and a stale
 * fill cannot resurrect it. */
static void test_memshed_shed(void)
{
    char path[128];
    size_t size = 8u << 20;                 /* 32 blocks */
    int fd = make_pak(path, sizeof path, size, 11);
    struct stat st;
    assert(fstat(fd, &st) == 0);
    uint64_t dev = (uint64_t)st.st_dev, ino = (uint64_t)st.st_ino;
    uint8_t out[64], expect[64];
    hp_pakcache_stats_t ps;
    for (uint64_t blk = 0; blk < 16; blk++) {
        uint64_t off = blk * (256u << 10);
        assert(hp_pakcache_read(fd, dev, ino, size, out, 64, off) == 64);
        fill_pattern(expect, 64, 11);       /* pattern is offset-based below */
        (void)expect;
    }
    hp_pakcache_get_stats(&ps);
    assert(ps.cached_blocks >= 12);         /* ~16 blocks = 4 MiB budget */
    /* Save side: fill then shed. */
    uint8_t data[6000], sout[16];
    uint32_t got = 0;
    fill_pattern(data, sizeof data, 7);
    hp_savecache_fill("/tmp/steam_saves/data000.bin", data, sizeof data,
                      hp_savecache_generation());
    assert(hp_savecache_get("/tmp/steam_saves/data000.bin", 0, sout, 16, &got));
    uint64_t gen_before = hp_savecache_generation();

    unsigned long freed = hp_io_cache_shed(25);   /* target 1 MiB = 4 blocks */
    assert(freed >= 8ul * (256ul << 10));         /* real LRU bytes + save */
    hp_pakcache_get_stats(&ps);
    assert(ps.cached_blocks <= 4);
    assert(!hp_savecache_get("/tmp/steam_saves/data000.bin", 0, sout, 16, &got));
    hp_savecache_fill("/tmp/steam_saves/data000.bin", data, sizeof data, gen_before);
    assert(!hp_savecache_get("/tmp/steam_saves/data000.bin", 0, sout, 16, &got));

    /* Cap: reading uncached blocks serves correct data, caches nothing
     * past the cap. Verify bytes against a plain pread. */
    for (uint64_t blk = 16; blk < 24; blk++) {
        uint64_t off = blk * (256u << 10) + 123;
        assert(hp_pakcache_read(fd, dev, ino, size, out, 64, off) == 64);
        assert(pread(fd, expect, 64, (off_t)off) == 64);
        assert(!memcmp(out, expect, 64));
    }
    hp_pakcache_get_stats(&ps);
    assert(ps.cached_blocks <= 4);

    /* Restore: fills land again. */
    hp_io_cache_shed_restore();
    for (uint64_t blk = 16; blk < 24; blk++) {
        uint64_t off = blk * (256u << 10);
        assert(hp_pakcache_read(fd, dev, ino, size, out, 64, off) == 64);
    }
    hp_pakcache_get_stats(&ps);
    assert(ps.cached_blocks > 4);
    close(fd);
    unlink(path);
    puts("memshed shed ok");
}

int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "memshed")) {
        assert(hp_pakcache_enabled() && hp_savecache_enabled());
        test_memshed_shed();
        puts("ALL OK (memshed)");
        return 0;
    }
    if (argc > 1 && !strcmp(argv[1], "paksmall")) {
        assert(hp_pakcache_enabled());
        test_pak_small_dedup();
        puts("ALL OK (paksmall)");
        return 0;
    }
    if (argc > 1 && !strcmp(argv[1], "saveoff")) {
        /* HP_SAVE_MEMCACHE=0: steam.c gates on enabled() and takes the
         * original slice read; nothing may be filled or served. */
        assert(!hp_savecache_enabled());
        assert(!hp_savecache_should_fill(100));
        uint8_t data[256], out[256];
        uint32_t got = 0;
        fill_pattern(data, sizeof data, 3);
        hp_savecache_fill("/tmp/steam_saves/data000.bin", data,
                          sizeof data, hp_savecache_generation());
        assert(!hp_savecache_get("/tmp/steam_saves/data000.bin", 0, out,
                                 sizeof out, &got));
        puts("ALL OK (saveoff)");
        return 0;
    }
    if (argc > 1 && !strcmp(argv[1], "pakoff")) {
        /* HP_PAK_CACHE=0: k32_file.c gates on enabled() and takes the
         * original read()/pread with no sequential lock. */
        assert(!hp_pakcache_enabled());
        test_pak_basic();   /* direct call still reads correctly */
        puts("ALL OK (pakoff)");
        return 0;
    }
    if (argc > 1 && !strcmp(argv[1], "smallbudget")) {
        /* HP_SAVE_MEMCACHE_MB=1: files over budget must slice-read. */
        assert(hp_savecache_enabled());
        assert(hp_savecache_should_fill(1u << 20));
        assert(!hp_savecache_should_fill((1u << 20) + 1));
        assert(!hp_savecache_should_fill(17u << 20));
        puts("ALL OK (smallbudget)");
        return 0;
    }
    if (argc > 1 && !strcmp(argv[1], "lograte")) {
        test_log_rate();
        puts("ALL OK (lograte)");
        return 0;
    }
    if (argc > 1 && !strcmp(argv[1], "lru")) {
        /* Env was set by the parent invocation before exec. */
        test_save_lru();
        test_save_evict_after_invalidate();
        hp_io_cache_log_summary("test-lru");
        return 0;
    }
    const char *off = getenv("HP_IO_CACHE");
    if (off && atoi(off) == 0) {
        uint8_t out[16];
        uint32_t got = 0;
        assert(!hp_savecache_get("/tmp/steam_saves/data000.bin", 0, out, 16, &got));
        /* Memshed with caches off (default suspect state): frees 0,
         * re-enables nothing, restore is a no-op. */
        assert(hp_io_cache_shed(25) == 0);
        hp_io_cache_shed_restore();
        assert(!hp_pakcache_enabled() && !hp_savecache_enabled());
        test_pak_basic();   /* pak reads must still work via plain pread */
        puts("ALL OK (caches disabled)");
        return 0;
    }
    test_save_basic();
    test_pak_basic();
    test_mutation_invalidate();
    test_pak_growth();
    test_sequential_per_handle();
    test_stress();
    hp_io_cache_log_summary("test");
    puts("ALL OK");
    return 0;
}
