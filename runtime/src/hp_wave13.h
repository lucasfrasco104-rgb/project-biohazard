/*
 * hp_wave13.h - wave13 items 3 and 6 only.
 *
 * Item 3 (short invalidatable metadata cache): repeated guest metadata
 * probes (GetFileAttributesW/A/Ex, the per-entry stat inside
 * FindFirstFile/FindNextFile and NtQueryDirectoryFile, and the
 * lstat()s w64_host_path() itself does in ci_resolve() plus the
 * game_overlay probe on EVERY path translation) each become a FUSE
 * round-trip on Android external storage. This header caches, for a
 * short TTL (default 250 ms, HP_DIRCACHE_TTL_MS, clamped 0..2000):
 *   - stat()/lstat() results, positive AND negative (ENOENT/ENOTDIR
 *     only; other errors are never cached), keyed by exact host path;
 *   - directory listings (entry names + their stat) for
 *     FindFirstFile/FindNextFile snapshots.
 * Our own mutations invalidate: create/truncate/write/delete/rename/
 * mkdir/rmdir/copy/replace/temp-file in k32_file.c and the Steam
 * RemoteStorage save write/delete in steam.c call
 * hp_w13_invalidate_path(), which drops the path's stat entries, any
 * entries under it, its parent listing and its own listing. A
 * generation counter stops a stat that was in flight across an
 * invalidation from re-inserting the pre-mutation result.
 * Existence is therefore never served older than the TTL, and never
 * across one of our own writes. Only metadata is cached, never file
 * contents (save data included). Deliberately NOT cached (fresh
 * stat/access kept): open_file() disposition checks, CreateDirectoryW
 * existence, MoveFile/CopyFile destination checks, Steam
 * FileExists/GetFileSize/GetFileTimestamp (save metadata the game
 * acts on), fstat() on open handles. HP_DIRCACHE=0 disables both
 * caches and restores the exact old syscalls.
 *
 * The cache state lives in ONE translation unit: define
 * HP_W13_CACHE_IMPL before including (k32_file.c, and the host
 * harness). Other TUs only see hp_w13_invalidate_path()'s declaration.
 *
 * Item 6 (aligned NEON medium copies/fills): the guest memcpy/memset/
 * memmove HLE fast path (w64_jit.c, ~40% of active CPU together with
 * the other CRT fast paths per the existing comment there) inlines
 * only <=16 B and calls libc for everything else; ucrt.c's dispatch
 * versions always call libc. For MEDIUM sizes (17..4096 B) the
 * helpers below inline NEON 64 B/iteration (4x uint8x16) with an
 * overlapping tail block, avoiding the PLT call and libc's size/
 * alignment dispatch. Small (<=16 B, already inlined by callers) and
 * large (>4096 B, libc's prefetch/streaming tuning wins) keep the
 * libc path. Unaligned vld1q/vst1q: AArch64 NEON does not fault on
 * unaligned access to normal cacheable memory. Overlap: memcpy
 * semantics are UB on overlap, but a guest that overlaps gets
 * memmove semantics here instead of corruption; memmove takes the
 * NEON path only when the ranges are disjoint or |dst-src| >= 64
 * (the block/tail argument is in hp_w13_memmove), otherwise libc
 * memmove. HP_NEON_COPY=0 restores plain libc everywhere. Whether
 * this beats bionic's ifunc memcpy at these sizes on A76/A55 is
 * UNPROVEN until measured on the phone; the range is bounded and
 * the kill-switch is exact.
 *
 * Nothing here touches resolution/ResizeBuffers/swapchain/SurfaceView,
 * re7.exe, VRAM, gplAsyncCache, minSwapchainLatency, ADPF, the
 * MP4/AMediaCodec path or mali_crash_log.txt.
 */
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>
#include "hp_boundary.h" /* 10104: small (<=16 B) inline copy/fill */

/* C only (uses C11 _Atomic); included by C TUs. */

/* Drop cached metadata for a host path (and its parent listing).
 * Defined in the HP_W13_CACHE_IMPL TU (k32_file.c). Safe to call
 * with NULL/empty; no-op when HP_DIRCACHE=0. */
void hp_w13_invalidate_path(const char *host_path);

/* Memshed: drop every cached stat/listing entry and free the listing
 * heap allocations. Returns real heap bytes freed (the stat table is
 * static BSS -- clearing it frees no RSS and is not counted).
 * Defined in the HP_W13_CACHE_IMPL TU (k32_file.c). Safe when the
 * cache is off/empty: returns 0. Bumps the generation so an in-flight
 * stat/listing cannot re-insert pre-shed metadata. */
unsigned long hp_dircache_shed(void);

/* Test/flag plumbing: forget cached getenv() results. */
static inline void hp_w13_flags_reset(void);

/* ------------------------------------------------------------------ */
/* Item 6: NEON medium copy/fill                                       */
/* ------------------------------------------------------------------ */
#define HP_W13_NEON_MIN 17u
#define HP_W13_NEON_MAX 4096u

static _Atomic int hp_w13_neon_flag = -1;   /* -1 unknown, 0 off, 1 on */
static __attribute__((noinline, cold)) int hp_w13_neon_init(void)
{
    const char *e = getenv("HP_NEON_COPY");
    int v = (!e || atoi(e) != 0) ? 1 : 0;
    atomic_store_explicit(&hp_w13_neon_flag, v, memory_order_relaxed);
    return v;
}
static inline int hp_w13_neon_enabled(void)
{
    int v = atomic_load_explicit(&hp_w13_neon_flag, memory_order_relaxed);
    if (__builtin_expect(v < 0, 0))
        v = hp_w13_neon_init();
    return v;
}

#if defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
#define HP_W13_HAVE_NEON 1
/* 64 B block: all four loads complete before any store, so a block
 * whose dst overlaps its own src by >= 64 B distance (or not at all)
 * reads only original bytes. */
static inline void hp_w13_copy64(uint8_t *d, const uint8_t *s)
{
    uint8x16_t a = vld1q_u8(s),      b = vld1q_u8(s + 16);
    uint8x16_t c = vld1q_u8(s + 32), e = vld1q_u8(s + 48);
    vst1q_u8(d, a);      vst1q_u8(d + 16, b);
    vst1q_u8(d + 32, c); vst1q_u8(d + 48, e);
}
static inline void hp_w13_fill64(uint8_t *d, uint8x16_t v)
{
    vst1q_u8(d, v);      vst1q_u8(d + 16, v);
    vst1q_u8(d + 32, v); vst1q_u8(d + 48, v);
}
/* Forward copy, 17..4096 B. Caller guarantees disjoint ranges or
 * dst <= src with |dst-src| >= 64 when overlapping, which makes both
 * the block loop (stores end at dst+i, next load starts at src+i,
 * dst+i <= src+i) and the overlapping tail block at n-64 (prior
 * stores end at dst+i <= src-64+i < src+n-64... i<n) read original
 * bytes. For 17..63 B 16 B blocks cover the whole range and a final
 * overlapping 16 B block at n-16 fills the tail (with the caller's
 * guarantee: disjoint, dst+16 <= src, or overlap with dist >= 64,
 * every load still reads original bytes). */
static inline void hp_w13_copy_fwd(uint8_t *d, const uint8_t *s, size_t n)
{
    if (n < 64) {
        size_t i = 0;
        for (; i + 16 <= n; i += 16)
            vst1q_u8(d + i, vld1q_u8(s + i));
        if (i < n)
            vst1q_u8(d + n - 16, vld1q_u8(s + n - 16));
        return;
    }
    size_t i = 0;
    for (; i + 64 <= n; i += 64) hp_w13_copy64(d + i, s + i);
    if (i < n) hp_w13_copy64(d + n - 64, s + n - 64);
}
/* Backward copy for dst > src (same distance guarantee): blocks from
 * the end, final block at 0; stores of earlier (higher) blocks start
 * at dst+64 > src+64, so src[0..64) is still original when read. */
static inline void hp_w13_copy_bwd(uint8_t *d, const uint8_t *s, size_t n)
{
    if (n < 64) {
        size_t i = n;
        while (i >= 16) {
            i -= 16;
            vst1q_u8(d + i, vld1q_u8(s + i));
        }
        if (i)
            vst1q_u8(d, vld1q_u8(s));
        return;
    }
    size_t i = n;
    while (i >= 64) { i -= 64; hp_w13_copy64(d + i, s + i); }
    if (i) hp_w13_copy64(d, s);
}
#else
#define HP_W13_HAVE_NEON 0
#endif

static inline int hp_w13_range_overlap(uintptr_t d, uintptr_t s, size_t n)
{
    /* Wrap (guest pointer within n of UINTPTR_MAX) counts as overlap:
     * the caller then takes the libc path instead of a NEON copy
     * whose range arithmetic wrapped. */
    if (s + n < s || d + n < d) return 1;
    return d < s + n && s < d + n;
}

/* Returns 1 when the NEON path ran (telemetry), 0 for libc. */
static inline int hp_w13_memmove_ex(void *dst, const void *src, size_t n)
{
    /* 10104: <=16 B inline (load-all-first, exact memmove even on
     * overlap); not NEON, so HP_NEON_COPY=0 does not disable it. */
    if (hp_bnd_memmove_small(dst, src, n)) return 0;
#if HP_W13_HAVE_NEON
    if (n >= HP_W13_NEON_MIN && n <= HP_W13_NEON_MAX && hp_w13_neon_enabled()) {
        uintptr_t d = (uintptr_t)dst, s = (uintptr_t)src;
        if (d == s) return 1;
        if (!hp_w13_range_overlap(d, s, n)) {
            hp_w13_copy_fwd((uint8_t *)dst, (const uint8_t *)src, n);
            return 1;
        }
        uintptr_t dist = d > s ? d - s : s - d;
        if (dist >= 64) {
            if (d < s) hp_w13_copy_fwd((uint8_t *)dst, (const uint8_t *)src, n);
            else       hp_w13_copy_bwd((uint8_t *)dst, (const uint8_t *)src, n);
            return 1;
        }
        /* close overlap: libc memmove */
    }
#endif
    memmove(dst, src, n);
    return 0;
}
static inline void *hp_w13_memmove(void *dst, const void *src, size_t n)
{
    hp_w13_memmove_ex(dst, src, n);
    return dst;
}
/* memcpy with memmove semantics on overlap (guest safety; libc
 * memcpy would be UB there). Non-overlap is the fast path. */
static inline int hp_w13_memcpy_ex(void *dst, const void *src, size_t n)
{
    if (hp_bnd_memcpy_small(dst, src, n)) return 0;
#if HP_W13_HAVE_NEON
    if (n >= HP_W13_NEON_MIN && n <= HP_W13_NEON_MAX && hp_w13_neon_enabled() &&
        !hp_w13_range_overlap((uintptr_t)dst, (uintptr_t)src, n)) {
        hp_w13_copy_fwd((uint8_t *)dst, (const uint8_t *)src, n);
        return 1;
    }
#endif
    if (hp_w13_range_overlap((uintptr_t)dst, (uintptr_t)src, n) && dst != src)
        return hp_w13_memmove_ex(dst, src, n);
    memcpy(dst, src, n);
    return 0;
}
static inline void *hp_w13_memcpy(void *dst, const void *src, size_t n)
{
    hp_w13_memcpy_ex(dst, src, n);
    return dst;
}
static inline int hp_w13_memset_ex(void *dst, int v, size_t n)
{
    if (hp_bnd_memset_small(dst, v, n)) return 0;
#if HP_W13_HAVE_NEON
    if (n >= HP_W13_NEON_MIN && n <= HP_W13_NEON_MAX && hp_w13_neon_enabled()) {
        uint8_t *d = (uint8_t *)dst;
        uint8x16_t pat = vdupq_n_u8((uint8_t)v);
        if (n < 64) {
            size_t i = 0;
            for (; i + 16 <= n; i += 16) vst1q_u8(d + i, pat);
            if (i < n) vst1q_u8(d + n - 16, pat);
            return 1;
        }
        size_t i = 0;
        for (; i + 64 <= n; i += 64) hp_w13_fill64(d + i, pat);
        if (i < n) hp_w13_fill64(d + n - 64, pat);
        return 1;
    }
#endif
    memset(dst, v, n);
    return 0;
}
static inline void *hp_w13_memset(void *dst, int v, size_t n)
{
    hp_w13_memset_ex(dst, v, n);
    return dst;
}

static inline void hp_w13_flags_reset(void)
{
    atomic_store_explicit(&hp_w13_neon_flag, -1, memory_order_relaxed);
#ifdef HP_W13_CACHE_IMPL
    extern void hp_w13_cache_flags_reset(void);
    hp_w13_cache_flags_reset();
#endif
}


/* ------------------------------------------------------------------ */
/* Item 3: metadata cache implementation (single TU)                   */
/* ------------------------------------------------------------------ */
#ifdef HP_W13_CACHE_IMPL
#include <dirent.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define HP_W13_PATH_MAX 512     /* longer host paths bypass the cache */
#define HP_W13_STAT_CAP 256     /* stat/lstat entries, LRU-evicted */
#define HP_W13_LIST_DIRS 8      /* cached directory listings */
#define HP_W13_LIST_MAX 256     /* entries per listing; bigger dirs bypass */
#define HP_W13_TTL_DEFAULT_MS 250
#define HP_W13_TTL_MAX_MS 2000

typedef struct {
    char name[256];
    struct stat st;
    int has_stat;               /* 0: stat failed at listing time */
} hp_w13_dirent_t;

typedef struct {
    uint64_t hits, misses, list_hits, list_misses, invalidations;
} hp_w13_cache_stats_t;

static pthread_mutex_t hp_w13_mu = PTHREAD_MUTEX_INITIALIZER;
static _Atomic int hp_w13_cache_flag = -1;
static _Atomic int hp_w13_ttl_ms = -1;
static uint64_t hp_w13_gen;                 /* bumped on invalidation */
static uint64_t hp_w13_seq;                 /* LRU clock, under mu */
static hp_w13_cache_stats_t hp_w13_stats;   /* under mu */
static void (*hp_w13_logger)(const char *);
static int64_t hp_w13_last_log_ns;
static uint64_t hp_w13_lookups_at_log;

void hp_w13_cache_flags_reset(void)
{
    atomic_store_explicit(&hp_w13_cache_flag, -1, memory_order_relaxed);
    atomic_store_explicit(&hp_w13_ttl_ms, -1, memory_order_relaxed);
}
static int hp_w13_cache_enabled(void)
{
    int v = atomic_load_explicit(&hp_w13_cache_flag, memory_order_relaxed);
    if (v < 0) {
        const char *e = getenv("HP_DIRCACHE");
        v = (!e || atoi(e) != 0) ? 1 : 0;
        atomic_store_explicit(&hp_w13_cache_flag, v, memory_order_relaxed);
    }
    return v;
}
static int64_t hp_w13_ttl_ns(void)
{
    int v = atomic_load_explicit(&hp_w13_ttl_ms, memory_order_relaxed);
    if (v < 0) {
        const char *e = getenv("HP_DIRCACHE_TTL_MS");
        v = e ? atoi(e) : HP_W13_TTL_DEFAULT_MS;
        if (v < 0) v = 0;
        if (v > HP_W13_TTL_MAX_MS) v = HP_W13_TTL_MAX_MS;
        atomic_store_explicit(&hp_w13_ttl_ms, v, memory_order_relaxed);
    }
    return (int64_t)v * 1000000ll;
}
static int64_t hp_w13_now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000ll + ts.tv_nsec;
}
static void __attribute__((unused)) hp_w13_cache_set_logger(void (*fn)(const char *)) { hp_w13_logger = fn; }
static void hp_w13_cache_get_stats(hp_w13_cache_stats_t *out)
{
    pthread_mutex_lock(&hp_w13_mu);
    *out = hp_w13_stats;
    pthread_mutex_unlock(&hp_w13_mu);
}
/* Rate-limited telemetry: at most one line per 10 s, only after at
 * least 1024 fresh lookups. Called with mu held; logger must not
 * re-enter the cache (w64_log does not). */
static void hp_w13_maybe_log_locked(int64_t now)
{
    if (!hp_w13_logger) return;
    uint64_t lookups = hp_w13_stats.hits + hp_w13_stats.misses;
    if (lookups - hp_w13_lookups_at_log < 1024) return;
    if (hp_w13_last_log_ns && now - hp_w13_last_log_ns < 10000000000ll) return;
    hp_w13_last_log_ns = now;
    hp_w13_lookups_at_log = lookups;
    char buf[224];
    snprintf(buf, sizeof buf,
             "[wave13 dircache] stat hit %llu miss %llu list hit %llu miss %llu inval %llu ttl %lldms",
             (unsigned long long)hp_w13_stats.hits,
             (unsigned long long)hp_w13_stats.misses,
             (unsigned long long)hp_w13_stats.list_hits,
             (unsigned long long)hp_w13_stats.list_misses,
             (unsigned long long)hp_w13_stats.invalidations,
             (long long)(hp_w13_ttl_ns() / 1000000ll));
    hp_w13_logger(buf);
}

/* ---- stat/lstat entries ---- */
typedef struct {
    char path[HP_W13_PATH_MAX];
    struct stat st;
    int64_t expire_ns;
    uint64_t last_use;
    int err;                    /* 0 = exists, else cached errno */
    int kind;                   /* 0 = stat, 1 = lstat */
    int valid;                  /* 0 empty, 1 live, 2 tombstone (probe chain) */
} hp_w13_stat_ent_t;
static hp_w13_stat_ent_t hp_w13_stat_tab[HP_W13_STAT_CAP];

static uint64_t hp_w13_hash(const char *s, int kind)
{
    uint64_t h = 1469598103934665603ull ^ (uint64_t)(kind + 1);
    for (; *s; s++) { h ^= (uint8_t)*s; h *= 1099511628211ull; }
    return h;
}
/* mu held. Returns slot index or -1. */
static int hp_w13_stat_find_locked(const char *path, int kind, int64_t now)
{
    size_t start = (size_t)(hp_w13_hash(path, kind) & (HP_W13_STAT_CAP - 1));
    for (size_t k = 0; k < HP_W13_STAT_CAP; k++) {
        hp_w13_stat_ent_t *e = &hp_w13_stat_tab[(start + k) & (HP_W13_STAT_CAP - 1)];
        if (e->valid == 0) return -1;
        if (e->valid == 1 && e->kind == kind && !strcmp(e->path, path)) {
            if (now >= e->expire_ns) { e->valid = 2; return -1; }
            return (int)((start + k) & (HP_W13_STAT_CAP - 1));
        }
    }
    return -1;
}
/* mu held. */
static void hp_w13_stat_insert_locked(const char *path, int kind, int err,
                                      const struct stat *st, int64_t expire_ns)
{
    size_t start = (size_t)(hp_w13_hash(path, kind) & (HP_W13_STAT_CAP - 1));
    int slot = -1, tomb = -1, lru = 0;
    uint64_t lru_use = UINT64_MAX;
    for (size_t k = 0; k < HP_W13_STAT_CAP; k++) {
        size_t i = (start + k) & (HP_W13_STAT_CAP - 1);
        hp_w13_stat_ent_t *e = &hp_w13_stat_tab[i];
        if (e->valid == 1 && e->kind == kind && !strcmp(e->path, path)) { slot = (int)i; break; }
        if (e->valid == 0) { slot = tomb >= 0 ? tomb : (int)i; break; }
        if (e->valid == 2 && tomb < 0) tomb = (int)i;
        if (e->valid == 1 && e->last_use < lru_use) { lru_use = e->last_use; lru = (int)i; }
    }
    if (slot < 0) slot = tomb >= 0 ? tomb : lru;  /* full: reuse tombstone, else evict LRU */
    hp_w13_stat_ent_t *e = &hp_w13_stat_tab[slot];
    snprintf(e->path, sizeof e->path, "%s", path);
    if (st) e->st = *st;
    e->err = err;
    e->kind = kind;
    e->expire_ns = expire_ns;
    e->last_use = ++hp_w13_seq;
    e->valid = 1;
}
static int hp_w13_stat_common(const char *path, struct stat *out, int kind)
{
    if (!path || !*path || strlen(path) >= HP_W13_PATH_MAX ||
        !hp_w13_cache_enabled() || hp_w13_ttl_ns() <= 0)
        return kind ? lstat(path, out) : stat(path, out);
    int64_t now = hp_w13_now_ns();
    pthread_mutex_lock(&hp_w13_mu);
    int idx = hp_w13_stat_find_locked(path, kind, now);
    if (idx >= 0) {
        hp_w13_stat_ent_t *e = &hp_w13_stat_tab[idx];
        e->last_use = ++hp_w13_seq;
        hp_w13_stats.hits++;
        int err = e->err;
        if (!err && out) *out = e->st;
        hp_w13_maybe_log_locked(now);
        pthread_mutex_unlock(&hp_w13_mu);
        if (err) { errno = err; return -1; }
        return 0;
    }
    hp_w13_stats.misses++;
    uint64_t gen = hp_w13_gen;
    pthread_mutex_unlock(&hp_w13_mu);

    struct stat st;
    int r = kind ? lstat(path, &st) : stat(path, &st);
    int err = r ? errno : 0;
    /* Cache positives and clean negatives only. */
    if (!err || err == ENOENT || err == ENOTDIR) {
        pthread_mutex_lock(&hp_w13_mu);
        if (gen == hp_w13_gen)  /* no invalidation raced the syscall */
            hp_w13_stat_insert_locked(path, kind, err, err ? NULL : &st,
                                      hp_w13_now_ns() + hp_w13_ttl_ns());
        pthread_mutex_unlock(&hp_w13_mu);
    }
    if (!r && out) *out = st;
    if (r) errno = err;
    return r;
}
static int hp_w13_stat(const char *path, struct stat *out)
{
    return hp_w13_stat_common(path, out, 0);
}
static int hp_w13_lstat(const char *path, struct stat *out)
{
    return hp_w13_stat_common(path, out, 1);
}

/* ---- directory listings ---- */
typedef struct {
    char dir[HP_W13_PATH_MAX];
    hp_w13_dirent_t *ents;      /* malloc'd, count entries */
    int count;
    int64_t expire_ns;
    uint64_t last_use;
    int valid;
} hp_w13_list_slot_t;
static hp_w13_list_slot_t hp_w13_list_tab[HP_W13_LIST_DIRS];

/* Snapshot of dir's entries (names + stat), malloc'd, caller frees.
 * Returns NULL when the caller must fall back to streaming readdir:
 * cache off, dir too long, opendir failed, or more than
 * HP_W13_LIST_MAX entries / an over-long name. An empty directory
 * returns a non-NULL snapshot with *count_out == 0 (free it anyway).
 * The snapshot is a private copy: later invalidation or mutation
 * cannot disturb an in-progress FindFirst/FindNext enumeration. */
static hp_w13_dirent_t *hp_w13_list_snapshot(const char *dir, int *count_out)
{
    *count_out = 0;
    if (!dir || !*dir || strlen(dir) >= HP_W13_PATH_MAX ||
        !hp_w13_cache_enabled() || hp_w13_ttl_ns() <= 0)
        return NULL;
    int64_t now = hp_w13_now_ns();
    pthread_mutex_lock(&hp_w13_mu);
    for (int i = 0; i < HP_W13_LIST_DIRS; i++) {
        hp_w13_list_slot_t *s = &hp_w13_list_tab[i];
        if (!s->valid || strcmp(s->dir, dir)) continue;
        if (now >= s->expire_ns) { s->valid = 0; free(s->ents); s->ents = NULL; s->count = 0; break; }
        hp_w13_dirent_t *copy = malloc(sizeof *copy * (size_t)(s->count ? s->count : 1));
        if (!copy) { pthread_mutex_unlock(&hp_w13_mu); return NULL; }
        memcpy(copy, s->ents, sizeof *copy * (size_t)s->count);
        s->last_use = ++hp_w13_seq;
        hp_w13_stats.list_hits++;
        *count_out = s->count;
        pthread_mutex_unlock(&hp_w13_mu);
        return copy;
    }
    hp_w13_stats.list_misses++;
    uint64_t gen = hp_w13_gen;
    pthread_mutex_unlock(&hp_w13_mu);

    DIR *d = opendir(dir);
    if (!d) return NULL;
    hp_w13_dirent_t *ents = malloc(sizeof *ents * HP_W13_LIST_MAX);
    if (!ents) { closedir(d); return NULL; }
    int n = 0, overflow = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (n >= HP_W13_LIST_MAX || strlen(de->d_name) >= sizeof ents[0].name) {
            overflow = 1;
            break;
        }
        snprintf(ents[n].name, sizeof ents[n].name, "%s", de->d_name);
        char full[HP_W13_PATH_MAX + 256];
        snprintf(full, sizeof full, "%s/%s", dir, de->d_name);
        ents[n].has_stat = hp_w13_stat(full, &ents[n].st) == 0;
        n++;
    }
    closedir(d);
    if (overflow) { free(ents); return NULL; }

    pthread_mutex_lock(&hp_w13_mu);
    if (gen == hp_w13_gen) {
        int slot = -1, lru = 0;
        uint64_t lru_use = UINT64_MAX;
        for (int i = 0; i < HP_W13_LIST_DIRS; i++) {
            hp_w13_list_slot_t *s = &hp_w13_list_tab[i];
            if (s->valid && !strcmp(s->dir, dir)) { slot = i; break; }
            if (!s->valid) { slot = i; break; }
            if (s->last_use < lru_use) { lru_use = s->last_use; lru = i; }
        }
        if (slot < 0) slot = lru;
        hp_w13_list_slot_t *s = &hp_w13_list_tab[slot];
        hp_w13_dirent_t *keep = malloc(sizeof *keep * (size_t)(n ? n : 1));
        if (keep) {
            memcpy(keep, ents, sizeof *keep * (size_t)n);
            free(s->ents);
            snprintf(s->dir, sizeof s->dir, "%s", dir);
            s->ents = keep;
            s->count = n;
            s->expire_ns = hp_w13_now_ns() + hp_w13_ttl_ns();
            s->last_use = ++hp_w13_seq;
            s->valid = 1;
        }
    }
    pthread_mutex_unlock(&hp_w13_mu);
    *count_out = n;
    return ents;
}

/* ---- invalidation ---- */
static int hp_w13_is_under(const char *path, const char *prefix, size_t plen)
{
    return !strncmp(path, prefix, plen) && path[plen] == '/';
}
void hp_w13_invalidate_path(const char *host_path)
{
    if (!host_path || !*host_path) return;
    /* Parent directory of host_path ("" -> "." handled by compare). */
    char parent[HP_W13_PATH_MAX];
    const char *slash = strrchr(host_path, '/');
    size_t plen = strlen(host_path);
    if (slash && slash != host_path)
        snprintf(parent, sizeof parent, "%.*s", (int)(slash - host_path), host_path);
    else if (slash)
        snprintf(parent, sizeof parent, "/");
    else
        snprintf(parent, sizeof parent, ".");

    pthread_mutex_lock(&hp_w13_mu);
    hp_w13_gen++;
    hp_w13_stats.invalidations++;
    for (int i = 0; i < HP_W13_STAT_CAP; i++) {
        hp_w13_stat_ent_t *e = &hp_w13_stat_tab[i];
        if (e->valid == 1 && (!strcmp(e->path, host_path) ||
                              hp_w13_is_under(e->path, host_path, plen)))
            e->valid = 2;       /* tombstone: keep probe chains intact */
    }
    for (int i = 0; i < HP_W13_LIST_DIRS; i++) {
        hp_w13_list_slot_t *s = &hp_w13_list_tab[i];
        if (s->valid && (!strcmp(s->dir, host_path) ||
                         !strcmp(s->dir, parent) ||
                         hp_w13_is_under(s->dir, host_path, plen))) {
            s->valid = 0;
            free(s->ents);
            s->ents = NULL;
            s->count = 0;
        }
    }
    pthread_mutex_unlock(&hp_w13_mu);
}

unsigned long hp_dircache_shed(void)
{
    unsigned long freed = 0;
    pthread_mutex_lock(&hp_w13_mu);
    hp_w13_gen++;
    for (int i = 0; i < HP_W13_STAT_CAP; i++)
        hp_w13_stat_tab[i].valid = 0;
    for (int i = 0; i < HP_W13_LIST_DIRS; i++) {
        hp_w13_list_slot_t *s = &hp_w13_list_tab[i];
        if (s->valid && s->ents)
            freed += (unsigned long)(sizeof(hp_w13_dirent_t) *
                                     (size_t)(s->count ? s->count : 1));
        s->valid = 0;
        free(s->ents);
        s->ents = NULL;
        s->count = 0;
    }
    pthread_mutex_unlock(&hp_w13_mu);
    return freed;
}
#endif /* HP_W13_CACHE_IMPL */
