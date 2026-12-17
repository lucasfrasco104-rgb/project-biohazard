/*
 * io_cache.c - save memcache + .pak block LRU. See io_cache.h.
 *
 * Memory budget on the target phone (8 GB RAM, VRAM cap 1800 MB, game heap
 * already multi-GB): save cache <= 32 MiB by default (real use ~5.5 MiB for
 * data000.bin + data00-1.bin), pak cache <= 64 MiB by default, hard-capped
 * at 128 MiB via env clamp. Both allocate lazily; an unused cache costs
 * only its slot table. This is heap the page cache would otherwise hold
 * anyway, traded for not re-crossing FUSE on repeated reads; whether that
 * trade wins on device is unproven until the [io-cache]/[steam] summary
 * lines exist in a real runtime.log. No FPS claim is made here.
 *
 * Locking: one mutex per cache, never held across disk I/O or w64_log.
 * Fills read into a private buffer first, then insert under the lock with
 * a generation check + dedup, so concurrent readers/writers cannot
 * resurrect stale data or double-insert.
 */
#define _GNU_SOURCE
#include "io_cache.h"

#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

/* Provided by runtime/src/core.c. Declared here instead of including w64.h
 * so this file stays self-contained and host-testable (like prefetch.c). */
void w64_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/* ------------------------------------------------------------------ config */
typedef struct {
    int save_enabled;
    uint64_t save_budget;      /* bytes, total */
    uint64_t save_per_file;    /* bytes, per file */
    int pak_enabled;
    uint64_t pak_budget;       /* bytes */
    uint64_t pak_admit;        /* max read size that may fill, 0 = all */
} io_cfg_t;

#define SAVE_SLOTS 4
#define SAVE_PER_FILE_CAP (16ull << 20)
#define PAK_BLOCK (256ull << 10)
#define PAK_WAYS 4

static io_cfg_t g_cfg;
static pthread_once_t g_cfg_once = PTHREAD_ONCE_INIT;

static uint64_t env_mb(const char *name, uint64_t dflt, uint64_t hi)
{
    const char *v = getenv(name);
    if (!v || !*v) return dflt << 20;
    char *end = NULL;
    long mb = strtol(v, &end, 10);
    if (end == v || mb < 0) return dflt << 20;
    if ((uint64_t)mb > hi) mb = (long)hi;
    return (uint64_t)mb << 20;
}

static int env_off(const char *name)
{
    const char *v = getenv(name);
    return v && *v && atoi(v) == 0;
}

static void io_cfg_init(void)
{
    int master_off = env_off("HP_IO_CACHE");
    g_cfg.save_budget = env_mb("HP_SAVE_MEMCACHE_MB", 32, 64);
    g_cfg.save_per_file = SAVE_PER_FILE_CAP;
    g_cfg.save_enabled = !master_off && !env_off("HP_SAVE_MEMCACHE") &&
                         g_cfg.save_budget > 0;
    g_cfg.pak_budget = env_mb("HP_PAK_CACHE_MB", 64, 128);
    const char *admit = getenv("HP_PAK_CACHE_ADMIT_KB");
    long admit_kb = admit && *admit ? strtol(admit, NULL, 10) : 1024;
    if (admit_kb < 0) admit_kb = 1024;
    if (admit_kb > 16384) admit_kb = 16384;
    g_cfg.pak_admit = (uint64_t)admit_kb << 10;
    g_cfg.pak_enabled = !master_off && !env_off("HP_PAK_CACHE") &&
                        g_cfg.pak_budget >= PAK_BLOCK * PAK_WAYS;
    w64_log("[io-cache] save_memcache=%s budget=%llu MiB per_file=%llu MiB slots=%d "
            "pak_cache=%s budget=%llu MiB block=%llu KiB ways=%d admit<=%llu KiB%s",
            g_cfg.save_enabled ? "on" : "off",
            (unsigned long long)(g_cfg.save_budget >> 20),
            (unsigned long long)(g_cfg.save_per_file >> 20), SAVE_SLOTS,
            g_cfg.pak_enabled ? "on" : "off",
            (unsigned long long)(g_cfg.pak_budget >> 20),
            (unsigned long long)(PAK_BLOCK >> 10), PAK_WAYS,
            (unsigned long long)(g_cfg.pak_admit >> 10),
            g_cfg.pak_admit == 0 ? " (admit all)" : "");
}

static const io_cfg_t *io_cfg(void)
{
    pthread_once(&g_cfg_once, io_cfg_init);
    return &g_cfg;
}

static const char *base_name(const char *p)
{
    const char *b = p ? strrchr(p, '/') : NULL;
    return b ? b + 1 : (p ? p : "");
}

/* Log rate limit shared by the chatty save lines (hit, invalidated,
 * fill, fill-dropped, fill-skipped): first 64 of each kind, then 1 in
 * 256. A chunked writer/reader loop can never flood runtime.log. */
static int log_rate_ok(uint64_t *ctr)
{
    uint64_t lc = __atomic_add_fetch(ctr, 1, __ATOMIC_RELAXED);
    return lc <= 64 || (lc % 256) == 0;
}
static uint64_t g_log_hit, g_log_inv, g_log_fill, g_log_dropped, g_log_skipped;

/* ------------------------------------------------------------- save cache */
typedef struct {
    char *key;
    uint8_t *data;
    size_t len;
    uint64_t tick;
} save_slot_t;

static pthread_mutex_t g_save_mu = PTHREAD_MUTEX_INITIALIZER;
static save_slot_t g_save[SAVE_SLOTS];
static uint64_t g_save_gen;        /* bumped by every invalidation */
static uint64_t g_save_tick;
static uint64_t g_save_bytes;      /* sum of slot lens */
static struct {
    uint64_t hits, misses, fills, dropped_gen, dedup, evictions,
             invalidations, bytes_saved;
} g_save_st;

int hp_savecache_enabled(void)
{
    return io_cfg()->save_enabled;
}

int hp_savecache_should_fill(uint64_t len)
{
    const io_cfg_t *cfg = io_cfg();
    return cfg->save_enabled && len <= cfg->save_per_file &&
           len <= cfg->save_budget;
}

uint64_t hp_savecache_generation(void)
{
    (void)io_cfg();
    pthread_mutex_lock(&g_save_mu);
    uint64_t g = g_save_gen;
    pthread_mutex_unlock(&g_save_mu);
    return g;
}

int hp_savecache_get(const char *key, uint64_t off, void *dst,
                     uint32_t want, uint32_t *got)
{
    if (got) *got = 0;
    if (!key || !dst || !io_cfg()->save_enabled) return 0;
    uint32_t n = 0;
    size_t entry_len = 0;
    uint64_t saved_total;
    pthread_mutex_lock(&g_save_mu);
    for (int i = 0; i < SAVE_SLOTS; i++) {
        if (g_save[i].key && !strcmp(g_save[i].key, key)) {
            entry_len = g_save[i].len;
            if (off < entry_len) {
                uint64_t avail = entry_len - off;
                n = (uint32_t)(avail < want ? avail : want);
                memcpy(dst, g_save[i].data + off, n);
            }
            g_save[i].tick = ++g_save_tick;
            g_save_st.hits++;
            g_save_st.bytes_saved += n;
            saved_total = g_save_st.bytes_saved;
            pthread_mutex_unlock(&g_save_mu);
            if (got) *got = n;
            if (log_rate_ok(&g_log_hit))
            w64_log("[steam] memcache hit %s off=%llu want=%u got=%u entry=%zu B "
                    "bytes_saved_total=%llu",
                    base_name(key), (unsigned long long)off, want, n,
                    entry_len, (unsigned long long)saved_total);
            return 1;
        }
    }
    g_save_st.misses++;
    pthread_mutex_unlock(&g_save_mu);
    return 0;
}

void hp_savecache_fill(const char *key, const uint8_t *data, size_t len,
                       uint64_t gen_at_read_start)
{
    const io_cfg_t *cfg = io_cfg();
    if (!key || !cfg->save_enabled) return;
    if (len > cfg->save_per_file || len > cfg->save_budget) {
        if (log_rate_ok(&g_log_skipped))
            w64_log("[steam] memcache fill-skipped %s len=%zu over cap "
                    "(per_file=%llu budget=%llu)",
                    base_name(key), len,
                    (unsigned long long)cfg->save_per_file,
                    (unsigned long long)cfg->save_budget);
        return;
    }
    /* Copy outside the lock; the insert below is the only critical part. */
    uint8_t *copy = malloc(len ? len : 1);
    char *kcopy = strdup(key);
    if (!copy || !kcopy) { free(copy); free(kcopy); return; }
    if (len) memcpy(copy, data, len);

    const char *drop = NULL;
    int evicted = 0;
    pthread_mutex_lock(&g_save_mu);
    if (gen_at_read_start != g_save_gen) {
        g_save_st.dropped_gen++;
        drop = "generation moved (write/delete raced the fill)";
    } else {
        for (int i = 0; i < SAVE_SLOTS; i++) {
            if (g_save[i].key && !strcmp(g_save[i].key, key)) {
                g_save_st.dedup++;
                g_save[i].tick = ++g_save_tick;
                drop = "dedup (already cached)";
                break;
            }
        }
    }
    if (!drop) {
        /* Evict LRU entries until the new one fits budget + slot count. */
        for (;;) {
            /* Scan ALL slots: stopping at the first free slot left
             * lru=-1 when the hole sat before every occupied slot
             * (e.g. slot 0 invalidated), so a fill that only needed
             * one eviction to fit the budget was dropped as "no
             * slot" -- and the LRU victim was only the oldest among
             * the slots before the hole, not the true LRU. */
            int free_slot = -1, lru = -1;
            for (int i = 0; i < SAVE_SLOTS; i++) {
                if (!g_save[i].key) {
                    if (free_slot < 0) free_slot = i;
                } else if (lru < 0 || g_save[i].tick < g_save[lru].tick) {
                    lru = i;
                }
            }
            if (free_slot >= 0 && g_save_bytes + len <= cfg->save_budget) {
                g_save[free_slot].key = kcopy;
                g_save[free_slot].data = copy;
                g_save[free_slot].len = len;
                g_save[free_slot].tick = ++g_save_tick;
                g_save_bytes += len;
                g_save_st.fills++;
                copy = NULL;
                kcopy = NULL;
                break;
            }
            if (lru < 0) { drop = "no slot"; break; }
            free(g_save[lru].key);
            free(g_save[lru].data);
            g_save_bytes -= g_save[lru].len;
            memset(&g_save[lru], 0, sizeof g_save[lru]);
            g_save_st.evictions++;
            evicted++;
        }
    }
    uint64_t gen = g_save_gen, cached = g_save_bytes;
    pthread_mutex_unlock(&g_save_mu);
    if (drop) {
        if (log_rate_ok(&g_log_dropped))
            w64_log("[steam] memcache fill-dropped %s len=%zu reason=%s gen=%llu",
                    base_name(key), len, drop, (unsigned long long)gen);
        free(copy);
        free(kcopy);
    } else if (log_rate_ok(&g_log_fill)) {
        w64_log("[steam] memcache fill %s len=%zu evicted=%d cached_total=%llu B gen=%llu",
                base_name(key), len, evicted,
                (unsigned long long)cached, (unsigned long long)gen);
    }
}

void hp_savecache_invalidate(const char *key, const char *why)
{
    if (!key) return;
    int enabled = io_cfg()->save_enabled;
    int existed = 0;
    pthread_mutex_lock(&g_save_mu);
    g_save_gen++;
    for (int i = 0; i < SAVE_SLOTS; i++) {
        if (g_save[i].key &&
            (!strcmp(g_save[i].key, key) ||
             !strcmp(base_name(g_save[i].key), base_name(key)))) {
            free(g_save[i].key);
            free(g_save[i].data);
            g_save_bytes -= g_save[i].len;
            memset(&g_save[i], 0, sizeof g_save[i]);
            existed = 1;
        }
    }
    g_save_st.invalidations++;
    uint64_t gen = g_save_gen, saved = g_save_st.bytes_saved;
    pthread_mutex_unlock(&g_save_mu);
    /* Rate-limited like the other save lines: steam save writes (2 lines
     * per save) stay visible, a chunked Win32 write cannot flood. */
    if (enabled && log_rate_ok(&g_log_inv))
        w64_log("[steam] memcache invalidated %s why=%s existed=%d gen=%llu "
                "bytes_saved_total=%llu",
                base_name(key), why ? why : "?", existed,
                (unsigned long long)gen, (unsigned long long)saved);
}

void hp_savecache_invalidate_path_if_save(const char *path, const char *why)
{
    if (!path) return;
    const char *b = base_name(path);
    size_t bl = strlen(b);
    int looks_save = strstr(path, "/steam_saves/") != NULL ||
        (!strncasecmp(b, "data", 4) && bl > 4 &&
         !strcasecmp(b + bl - 4, ".bin")) ||
        !strncasecmp(b, "win64_save", 10);
    if (looks_save) hp_savecache_invalidate(path, why);
}

/* -------------------------------------------------------------- pak cache */
typedef struct {
    uint64_t dev, ino, block;
    uint32_t valid_len;
    uint64_t tick;
    uint8_t *data;      /* PAK_BLOCK bytes once allocated, kept on evict */
    int valid;
} pak_slot_t;

static pthread_mutex_t g_pak_mu = PTHREAD_MUTEX_INITIALIZER;
static pak_slot_t *g_pak;          /* nsets * PAK_WAYS */
static uint64_t g_pak_nsets;
static uint64_t g_pak_gen;
static uint64_t g_pak_tick;
static struct {
    uint64_t reads, hit_blocks, miss_blocks, fills, updates, dropped_gen,
             dedup, evictions, invalidations, bypass, bytes_saved, mmap_bypass;
} g_pak_st;
/* Memshed dynamic cap in bytes; 0 = no cap (configured budget rules).
 * Guarded by g_pak_mu. Set by hp_io_cache_shed(), cleared by
 * hp_io_cache_shed_restore() when pressure recovers. */
static uint64_t g_pak_cap;

int hp_pakcache_is_pak_path(const char *path)
{
    if (!path) return 0;
    size_t l = strlen(path);
    return l > 4 && !strcasecmp(path + l - 4, ".pak");
}

int hp_pakcache_enabled(void)
{
    return io_cfg()->pak_enabled;
}

uint64_t hp_pakcache_generation(void)
{
    (void)io_cfg();
    pthread_mutex_lock(&g_pak_mu);
    uint64_t g = g_pak_gen;
    pthread_mutex_unlock(&g_pak_mu);
    return g;
}

/* Caller holds g_pak_mu. Allocates the slot table on first use. */
static int pak_ensure_locked(const io_cfg_t *cfg)
{
    if (g_pak) return 1;
    uint64_t nblocks = cfg->pak_budget / PAK_BLOCK;
    g_pak_nsets = nblocks / PAK_WAYS;
    if (!g_pak_nsets) return 0;
    g_pak = calloc((size_t)(g_pak_nsets * PAK_WAYS), sizeof *g_pak);
    return g_pak != NULL;
}

static uint64_t pak_hash(uint64_t dev, uint64_t ino, uint64_t block)
{
    uint64_t h = dev * 0x9E3779B97F4A7C15ull ^ ino * 0xC2B2AE3D27D4EB4Full ^
                 block * 0x165667B19E3779F9ull;
    h ^= h >> 29;
    h *= 0xBF58476D1CE4E5B9ull;
    h ^= h >> 32;
    return h;
}

/* pread until len bytes, EOF, or error. Returns bytes read or -1 (errno
 * set) when nothing could be read. */
static ssize_t pread_full(int fd, void *dst, size_t len, uint64_t off)
{
    size_t done = 0;
    while (done < len) {
        ssize_t n = pread(fd, (uint8_t *)dst + done, len - done,
                          (off_t)(off + done));
        if (n < 0) {
            if (errno == EINTR) continue;
            return done ? (ssize_t)done : -1;
        }
        if (n == 0) break;      /* EOF */
        done += (size_t)n;
    }
    return (ssize_t)done;
}

/* Caller holds g_pak_mu. */
static uint64_t pak_valid_blocks_locked(void)
{
    uint64_t n = 0;
    if (g_pak) {
        uint64_t total = g_pak_nsets * PAK_WAYS;
        for (uint64_t i = 0; i < total; i++) if (g_pak[i].valid) n++;
    }
    return n;
}

ssize_t hp_pakcache_read(int fd, uint64_t dev, uint64_t ino,
                         uint64_t file_size, void *dst, size_t want,
                         uint64_t off)
{
    const io_cfg_t *cfg = io_cfg();
    if (!want) return 0;
    /* Disabled, unknown size, or a read reaching past the size seen at
     * open (EOF probe / file grew): plain pread, exact old semantics. */
    if (!cfg->pak_enabled || !file_size || off >= file_size ||
        (uint64_t)want > file_size - off) {
        pthread_mutex_lock(&g_pak_mu);
        g_pak_st.bypass++;
        pthread_mutex_unlock(&g_pak_mu);
        return pread_full(fd, dst, want, off);
    }
    int admit = cfg->pak_admit == 0 || want <= cfg->pak_admit;
    size_t done = 0;
    int summary_due = 0;
    pthread_mutex_lock(&g_pak_mu);
    g_pak_st.reads++;
    summary_due = (g_pak_st.reads % 2048) == 0;
    int table_ok = pak_ensure_locked(cfg);
    pthread_mutex_unlock(&g_pak_mu);
    if (!table_ok) return pread_full(fd, dst, want, off);

    while (done < want) {
        uint64_t pos = off + done;
        uint64_t block = pos / PAK_BLOCK;
        uint64_t block_off = pos % PAK_BLOCK;
        size_t seg = (size_t)(PAK_BLOCK - block_off);
        if (seg > want - done) seg = want - done;
        uint64_t set = pak_hash(dev, ino, block) % g_pak_nsets;
        pak_slot_t *ways = &g_pak[set * PAK_WAYS];

        uint64_t gen_snapshot;
        pthread_mutex_lock(&g_pak_mu);
        gen_snapshot = g_pak_gen;
        int hit = 0;
        for (int i = 0; i < PAK_WAYS; i++) {
            if (ways[i].valid && ways[i].dev == dev && ways[i].ino == ino &&
                ways[i].block == block &&
                block_off + seg <= ways[i].valid_len) {
                memcpy((uint8_t *)dst + done, ways[i].data + block_off, seg);
                ways[i].tick = ++g_pak_tick;
                g_pak_st.hit_blocks++;
                g_pak_st.bytes_saved += seg;
                hit = 1;
                break;
            }
        }
        if (!hit) g_pak_st.miss_blocks++;
        pthread_mutex_unlock(&g_pak_mu);
        if (hit) { done += seg; continue; }

        if (!admit) {
            /* Streaming read: serve from disk, keep the cache intact. */
            ssize_t n = pread_full(fd, (uint8_t *)dst + done, seg, pos);
            if (n < 0) return done ? (ssize_t)done : -1;
            done += (size_t)n;
            if ((size_t)n < seg) break;    /* EOF */
            continue;
        }

        /* Fill: read the whole block outside the lock (light demand
         * prefetch of the rest of the block), then insert with dedup +
         * generation check. The buffer is adopted by the slot. */
        uint64_t block_start = block * PAK_BLOCK;
        uint64_t expect = file_size - block_start;
        if (expect > PAK_BLOCK) expect = PAK_BLOCK;
        uint8_t *buf = malloc(PAK_BLOCK);
        if (!buf) {
            ssize_t n = pread_full(fd, (uint8_t *)dst + done, seg, pos);
            if (n < 0) return done ? (ssize_t)done : -1;
            done += (size_t)n;
            if ((size_t)n < seg) break;
            continue;
        }
        ssize_t got = pread_full(fd, buf, (size_t)expect, block_start);
        if (got < 0) {
            int e = errno;
            free(buf);
            if (done) return (ssize_t)done;
            errno = e;
            return -1;
        }
        if ((uint64_t)got <= block_off) { free(buf); break; }   /* EOF */
        size_t avail = (size_t)((uint64_t)got - block_off);
        size_t copy = seg < avail ? seg : avail;
        memcpy((uint8_t *)dst + done, buf + block_off, copy);
        done += copy;

        /* Insert even a partial tail block (got < expect at EOF):
         * valid_len records exactly how much is real, and the hit check
         * never serves past it. If the file later grows, a fill through
         * a handle with the larger size finds this entry in the dedup
         * scan and grows valid_len in place (update below). */
        {
            uint8_t *evicted_buf = NULL;
            pthread_mutex_lock(&g_pak_mu);
            if (gen_snapshot != g_pak_gen) {
                g_pak_st.dropped_gen++;
            } else {
                /* Pass 1: scan ALL ways for an existing entry before
                 * choosing a slot. Stopping at the first invalid way
                 * (the old code) inserted a duplicate when a hole sat
                 * before the existing entry, leaving a stale shadow. */
                int existing = -1;
                for (int i = 0; i < PAK_WAYS; i++) {
                    if (ways[i].valid && ways[i].dev == dev &&
                        ways[i].ino == ino && ways[i].block == block) {
                        existing = i;
                        break;
                    }
                }
                if (existing >= 0) {
                    ways[existing].tick = ++g_pak_tick;
                    if ((uint64_t)got > ways[existing].valid_len) {
                        /* File grew past the cached tail: adopt the
                         * fresh, longer block instead of dropping it. */
                        evicted_buf = ways[existing].data;
                        ways[existing].data = buf;
                        ways[existing].valid_len = (uint32_t)got;
                        g_pak_st.updates++;
                        buf = NULL;
                    } else {
                        g_pak_st.dedup++;
                    }
                } else if (g_pak_cap &&
                           /* Memshed cap: count valid blocks (table is
                            * <=512 slots, fills are 256 KiB preads, and
                            * this scan runs only under pressure). Over
                            * cap: serve the read, cache nothing. An
                            * invalid slot in this set may still be
                            * reused below when under cap. */
                           pak_valid_blocks_locked() * PAK_BLOCK >= g_pak_cap) {
                    g_pak_st.dropped_gen++;   /* dropped: pressure cap */
                } else {
                    /* Pass 2: first invalid way, else LRU way. */
                    int slot = -1, lru = 0;
                    for (int i = 0; i < PAK_WAYS; i++) {
                        if (!ways[i].valid) { slot = i; break; }
                        if (ways[i].tick < ways[lru].tick) lru = i;
                    }
                    if (slot == -1) {
                        slot = lru;
                        g_pak_st.evictions++;
                    }
                    evicted_buf = ways[slot].data;
                    ways[slot].dev = dev;
                    ways[slot].ino = ino;
                    ways[slot].block = block;
                    ways[slot].valid_len = (uint32_t)got;
                    ways[slot].tick = ++g_pak_tick;
                    ways[slot].data = buf;
                    ways[slot].valid = 1;
                    g_pak_st.fills++;
                    buf = NULL;
                }
            }
            pthread_mutex_unlock(&g_pak_mu);
            free(evicted_buf);
        }
        free(buf);      /* NULL when adopted */
        if (copy < seg) break;          /* EOF inside the block */
    }
    if (summary_due) hp_io_cache_log_summary("periodic-2048-reads");
    return (ssize_t)done;
}

ssize_t hp_pakcache_read_sequential(int fd, uint64_t dev, uint64_t ino,
                                    uint64_t file_size, void *dst,
                                    size_t want, pthread_mutex_t *seq_mu)
{
    /* Per-handle lock (owned by the caller's fobj_t): position, cached
     * read and position advance are atomic for THIS handle, exactly
     * what read() guaranteed, without serializing other handles/files
     * behind one global lock during I/O. */
    if (seq_mu) pthread_mutex_lock(seq_mu);
    off_t off = lseek(fd, 0, SEEK_CUR);
    ssize_t n;
    if (off < 0) {
        n = read(fd, dst, want);
    } else {
        n = hp_pakcache_read(fd, dev, ino, file_size, dst, want,
                             (uint64_t)off);
        if (n > 0) lseek(fd, off + n, SEEK_SET);
    }
    int saved_errno = errno;
    if (seq_mu) pthread_mutex_unlock(seq_mu);
    errno = saved_errno;
    return n;
}

void hp_pakcache_invalidate_file(uint64_t dev, uint64_t ino, const char *why)
{
    (void)io_cfg();
    int cleared = 0;
    pthread_mutex_lock(&g_pak_mu);
    g_pak_gen++;
    if (g_pak) {
        uint64_t total = g_pak_nsets * PAK_WAYS;
        for (uint64_t i = 0; i < total; i++) {
            if (g_pak[i].valid && g_pak[i].dev == dev && g_pak[i].ino == ino) {
                g_pak[i].valid = 0;
                cleared++;
            }
        }
    }
    g_pak_st.invalidations++;
    uint64_t gen = g_pak_gen;
    pthread_mutex_unlock(&g_pak_mu);
    if (cleared)
        w64_log("[io-cache] pak invalidated ino=%llu blocks=%d why=%s gen=%llu",
                (unsigned long long)ino, cleared, why ? why : "?",
                (unsigned long long)gen);
}

void hp_pakcache_invalidate_unknown(const char *why)
{
    (void)io_cfg();
    int cleared = 0;
    pthread_mutex_lock(&g_pak_mu);
    g_pak_gen++;
    if (g_pak) {
        uint64_t total = g_pak_nsets * PAK_WAYS;
        for (uint64_t i = 0; i < total; i++) {
            if (g_pak[i].valid) { g_pak[i].valid = 0; cleared++; }
        }
    }
    g_pak_st.invalidations++;
    uint64_t gen = g_pak_gen;
    pthread_mutex_unlock(&g_pak_mu);
    if (cleared)
        w64_log("[io-cache] pak invalidated UNKNOWN-id blocks=%d why=%s gen=%llu "
                "(stat failed; dropped all pak blocks)",
                cleared, why ? why : "?", (unsigned long long)gen);
}

int hp_io_cache_capture_id(const char *path, uint64_t *dev, uint64_t *ino)
{
    struct stat st;
    if (!path || stat(path, &st) != 0) return 0;
    if (dev) *dev = (uint64_t)st.st_dev;
    if (ino) *ino = (uint64_t)st.st_ino;
    return 1;
}

void hp_io_cache_invalidate_mutation(const char *path, uint64_t dev,
                                     uint64_t ino, int have_id,
                                     int pak_relevant, const char *why)
{
    if (pak_relevant) {
        if (have_id) hp_pakcache_invalidate_file(dev, ino, why);
        else hp_pakcache_invalidate_unknown(why);
    }
    if (path) hp_savecache_invalidate_path_if_save(path, why);
}

void hp_io_cache_invalidate_path(const char *path, const char *why)
{
    if (!path) return;
    uint64_t dev = 0, ino = 0;
    int have_id = hp_io_cache_capture_id(path, &dev, &ino);
    /* have_id=0 + .pak path => invalidate_unknown: generation bump and
     * full drop even though stat failed (already deleted/renamed). */
    hp_io_cache_invalidate_mutation(path, dev, ino, have_id,
                                    hp_pakcache_is_pak_path(path), why);
}

void hp_pakcache_get_stats(hp_pakcache_stats_t *out)
{
    if (!out) return;
    (void)io_cfg();
    pthread_mutex_lock(&g_pak_mu);
    out->reads = g_pak_st.reads;
    out->hit_blocks = g_pak_st.hit_blocks;
    out->miss_blocks = g_pak_st.miss_blocks;
    out->fills = g_pak_st.fills;
    out->updates = g_pak_st.updates;
    out->dedup = g_pak_st.dedup;
    out->dropped_gen = g_pak_st.dropped_gen;
    out->evictions = g_pak_st.evictions;
    out->invalidations = g_pak_st.invalidations;
    out->bypass = g_pak_st.bypass;
    out->mmap_bypass = g_pak_st.mmap_bypass;
    out->bytes_saved = g_pak_st.bytes_saved;
    out->generation = g_pak_gen;
    out->cached_blocks = 0;
    if (g_pak) {
        uint64_t total = g_pak_nsets * PAK_WAYS;
        for (uint64_t i = 0; i < total; i++)
            if (g_pak[i].valid) out->cached_blocks++;
    }
    pthread_mutex_unlock(&g_pak_mu);
}

void hp_pakcache_note_mmap_bypass(const char *path, uint64_t len)
{
    int enabled = io_cfg()->pak_enabled;
    pthread_mutex_lock(&g_pak_mu);
    uint64_t n = ++g_pak_st.mmap_bypass;
    pthread_mutex_unlock(&g_pak_mu);
    if (enabled && (n <= 8 || (n % 256) == 0))
        w64_log("[io-cache] pak mmap bypass #%llu %s len=%llu (MapViewOfFile "
                "does not go through the pak block cache)",
                (unsigned long long)n, base_name(path),
                (unsigned long long)len);
}

/* ---------------------------------------------------------------- memshed */
unsigned long hp_io_cache_shed(unsigned pct_of_budget)
{
    const io_cfg_t *cfg = io_cfg();
    if (pct_of_budget > 100) pct_of_budget = 100;
    unsigned long freed = 0;

    /* Save memcache: drop whole (recreatable from disk), bump the
     * generation so an in-flight fill cannot resurrect it. */
    pthread_mutex_lock(&g_save_mu);
    g_save_gen++;
    for (int i = 0; i < SAVE_SLOTS; i++) {
        if (g_save[i].key) {
            freed += (unsigned long)(g_save[i].len + strlen(g_save[i].key) + 1);
            free(g_save[i].key);
            free(g_save[i].data);
            memset(&g_save[i], 0, sizeof g_save[i]);
        }
    }
    g_save_bytes = 0;
    pthread_mutex_unlock(&g_save_mu);

    /* Pak LRU: free retained buffers of invalid slots (invalidation
     * kept them allocated), then LRU valid blocks down to the target.
     * Frees under g_pak_mu: a concurrent hit copies under the same
     * mutex, an in-flight fill owns its private buffer until insert
     * (and the cap below then refuses regrowth). No guest memory. */
    uint64_t target = cfg->pak_budget * pct_of_budget / 100;
    uint64_t pak_freed = 0, blocks_before = 0, blocks_after = 0;
    pthread_mutex_lock(&g_pak_mu);
    if (cfg->pak_enabled)
        g_pak_cap = target ? target : PAK_BLOCK;  /* never fully off here */
    if (g_pak) {
        uint64_t total = g_pak_nsets * PAK_WAYS;
        blocks_before = pak_valid_blocks_locked();
        for (uint64_t i = 0; i < total; i++) {
            if (!g_pak[i].valid && g_pak[i].data) {
                free(g_pak[i].data);
                g_pak[i].data = NULL;
                pak_freed += PAK_BLOCK;
            }
        }
        while (pak_valid_blocks_locked() * PAK_BLOCK > target) {
            uint64_t lru = total;
            for (uint64_t i = 0; i < total; i++)
                if (g_pak[i].valid &&
                    (lru == total || g_pak[i].tick < g_pak[lru].tick))
                    lru = i;
            if (lru == total) break;
            free(g_pak[lru].data);
            g_pak[lru].data = NULL;
            g_pak[lru].valid = 0;
            pak_freed += PAK_BLOCK;
            g_pak_st.evictions++;
        }
        blocks_after = pak_valid_blocks_locked();
    }
    uint64_t cap_now = g_pak_cap;
    pthread_mutex_unlock(&g_pak_mu);
    freed += (unsigned long)pak_freed;
    w64_log("[io-cache] memshed shed pct=%u save_enabled=%d pak_enabled=%d "
            "pak_blocks %llu->%llu cap=%llu MiB freed=%lu bytes%s",
            pct_of_budget, cfg->save_enabled, cfg->pak_enabled,
            (unsigned long long)blocks_before,
            (unsigned long long)blocks_after,
            (unsigned long long)(cap_now >> 20), freed,
            cfg->pak_enabled ? "" : " (pak off by default, not re-enabled)");
    return freed;
}

void hp_io_cache_shed_restore(void)
{
    pthread_mutex_lock(&g_pak_mu);
    uint64_t was = g_pak_cap;
    g_pak_cap = 0;
    pthread_mutex_unlock(&g_pak_mu);
    if (was)
        w64_log("[io-cache] memshed cap restored (was %llu MiB, configured budget rules again)",
                (unsigned long long)(was >> 20));
}

/* ----------------------------------------------------------------- summary */
void hp_io_cache_log_summary(const char *why)
{
    const io_cfg_t *cfg = io_cfg();
    pthread_mutex_lock(&g_save_mu);
    int entries = 0;
    for (int i = 0; i < SAVE_SLOTS; i++) if (g_save[i].key) entries++;
    typeof(g_save_st) ss = g_save_st;
    uint64_t sbytes = g_save_bytes;
    pthread_mutex_unlock(&g_save_mu);
    w64_log("[steam] memcache summary why=%s enabled=%d hits=%llu misses=%llu "
            "fills=%llu dropped_gen=%llu dedup=%llu evictions=%llu "
            "invalidations=%llu bytes_saved=%llu entries=%d cached=%llu B",
            why ? why : "?", cfg->save_enabled,
            (unsigned long long)ss.hits,
            (unsigned long long)ss.misses,
            (unsigned long long)ss.fills,
            (unsigned long long)ss.dropped_gen,
            (unsigned long long)ss.dedup,
            (unsigned long long)ss.evictions,
            (unsigned long long)ss.invalidations,
            (unsigned long long)ss.bytes_saved,
            entries, (unsigned long long)sbytes);

    pthread_mutex_lock(&g_pak_mu);
    uint64_t cached_blocks = 0;
    if (g_pak) {
        uint64_t total = g_pak_nsets * PAK_WAYS;
        for (uint64_t i = 0; i < total; i++) if (g_pak[i].valid) cached_blocks++;
    }
    typeof(g_pak_st) ps = g_pak_st;
    pthread_mutex_unlock(&g_pak_mu);
    uint64_t lookups = ps.hit_blocks + ps.miss_blocks;
    w64_log("[io-cache] pak summary why=%s enabled=%d reads=%llu "
            "hit_blocks=%llu miss_blocks=%llu hit_rate=%llu%% fills=%llu updates=%llu "
            "dropped_gen=%llu dedup=%llu evictions=%llu invalidations=%llu "
            "bypass=%llu mmap_bypass=%llu bytes_saved=%llu (%llu MiB) "
            "cached_blocks=%llu cached=%llu MiB budget=%llu MiB",
            why ? why : "?", cfg->pak_enabled,
            (unsigned long long)ps.reads,
            (unsigned long long)ps.hit_blocks,
            (unsigned long long)ps.miss_blocks,
            (unsigned long long)(lookups ? ps.hit_blocks * 100 / lookups : 0),
            (unsigned long long)ps.fills,
            (unsigned long long)ps.updates,
            (unsigned long long)ps.dropped_gen,
            (unsigned long long)ps.dedup,
            (unsigned long long)ps.evictions,
            (unsigned long long)ps.invalidations,
            (unsigned long long)ps.bypass,
            (unsigned long long)ps.mmap_bypass,
            (unsigned long long)ps.bytes_saved,
            (unsigned long long)(ps.bytes_saved >> 20),
            (unsigned long long)cached_blocks,
            (unsigned long long)((cached_blocks * PAK_BLOCK) >> 20),
            (unsigned long long)(cfg->pak_budget >> 20));
}
