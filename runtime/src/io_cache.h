/*
 * io_cache.h - in-process I/O caches for FUSE/emulated storage (exp/io-lru-cache-fuse).
 *
 * Two independent, thread-safe caches, both purely read-side:
 *
 *  1. Save memcache (steam.c RemoteStorage): whole-file copies of the small
 *     save files (data000.bin ~5.4 MiB, data00-1.bin ~57 KiB, slot files).
 *     A global generation counter makes fill-vs-write races safe: a fill
 *     only lands if no write/delete invalidated while the disk read was in
 *     flight, so a stale save can never be resurrected into the cache.
 *     Writes/deletes invalidate immediately (before AND after the disk
 *     operation, see steam.c) and never populate the cache.
 *
 *  2. .pak block LRU (k32_file.c ReadFile): 256 KiB blocks of read-only
 *     .pak files, set-associative (4 ways) LRU under a hard byte budget.
 *     A miss reads the whole block (light demand prefetch of the rest of
 *     the block) outside the lock, then inserts under the lock with a
 *     full-set dedup scan and a generation check, mirroring the save
 *     cache. A partial tail block whose file later grows is updated in
 *     place (valid_len grows) instead of being shadowed by a duplicate.
 *
 * Kill-switches / budgets (read once, lazily, on first use). Off means
 * off: callers check hp_savecache_enabled()/hp_pakcache_enabled() and
 * take the original code path (steam slice read / plain read()/pread),
 * with no whole-file read and no extra locking:
 *   HP_IO_CACHE=0            disable both caches
 *   HP_SAVE_MEMCACHE=0       disable the save memcache
 *   HP_SAVE_MEMCACHE_MB      total save budget MiB (default 32, clamp 0..64;
 *                            a file larger than the budget is slice-read,
 *                            never whole-read, see hp_savecache_should_fill)
 *   HP_PAK_CACHE=0           disable the pak block cache
 *   HP_PAK_CACHE_MB          pak budget MiB (default 64, clamp 0..128; 0 = off,
 *                            < 1 MiB of blocks also disables)
 *   HP_PAK_CACHE_ADMIT_KB    only fill blocks for reads <= this many KiB
 *                            (default 1024; 0 = admit every read). Large
 *                            streaming reads still consume hits but do not
 *                            evict the cache with one-pass data.
 *
 * This header deliberately does not include w64.h so io_cache.c stays
 * host-compilable and unit-testable on its own (like prefetch.c).
 */
#ifndef HP_IO_CACHE_H
#define HP_IO_CACHE_H

#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---------------- save memcache ---------------- */

/* 1 when the save memcache is enabled. steam.c checks this first and
 * falls back to the original slice read when it is 0. */
int hp_savecache_enabled(void);

/* 1 when a file of len bytes may be whole-read and filled (enabled and
 * within the per-file cap and the total budget). When 0, steam.c must
 * slice-read instead of reading the whole file for a fill that would
 * be dropped. */
int hp_savecache_should_fill(uint64_t len);

/* Snapshot the invalidation generation BEFORE reading the file from disk;
 * pass it to hp_savecache_fill() afterwards. */
uint64_t hp_savecache_generation(void);

/* 1 = hit (*got bytes copied to dst, possibly 0 at/after EOF), 0 = miss. */
int hp_savecache_get(const char *key, uint64_t off, void *dst,
                     uint32_t want, uint32_t *got);

/* Insert a whole file read from disk. No-op if the generation moved since
 * the read started (a write/delete raced us), if the file is over the
 * per-file cap (16 MiB) or the budget, or if an entry for key already
 * exists (dedup: the first fill wins). Copies data; caller keeps
 * ownership. Fill/fill-dropped/fill-skipped logs are rate-limited
 * (first 64, then 1 in 256). */
void hp_savecache_fill(const char *key, const uint8_t *data, size_t len,
                       uint64_t gen_at_read_start);

/* Bump the generation and evict any entry whose key matches exactly or by
 * basename (the same save can be reached through different host paths).
 * Call before and after every save write/delete. */
void hp_savecache_invalidate(const char *key, const char *why);

/* Win32-path variant for k32_file.c: invalidates only when the path looks
 * like a RemoteStorage save (under steam_saves/ or a data*.bin basename),
 * so ordinary WriteFile calls do not churn the generation. */
void hp_savecache_invalidate_path_if_save(const char *path, const char *why);

/* ---------------- .pak block LRU ---------------- */

int hp_pakcache_is_pak_path(const char *path);

/* 1 when the pak block cache is enabled. k32_file.c checks this first
 * and takes the original read()/pread path when it is 0 (no sequential
 * lock, no pread_full loop). */
int hp_pakcache_enabled(void);

/* Current pak invalidation generation (diagnostics/tests). */
uint64_t hp_pakcache_generation(void);

/* Serve a read of a read-only .pak file. Returns bytes read (>= 0, short
 * only at EOF) or -1 with errno set on a real I/O error. Falls back to a
 * plain pread loop when the cache is disabled or cannot allocate;
 * callers that must restore the exact original path gate on
 * hp_pakcache_enabled() before calling. */
ssize_t hp_pakcache_read(int fd, uint64_t dev, uint64_t ino,
                         uint64_t file_size, void *dst, size_t want,
                         uint64_t off);

/* Sequential (no OVERLAPPED) pak read: position -> cached read -> advance
 * position, atomic under the CALLER's per-handle mutex seq_mu (one mutex
 * per open handle, owned by k32_file.c's fobj_t). Two handles never
 * serialize against each other; concurrent readers of the same handle
 * get disjoint, position-ordered chunks like read() gave them. */
ssize_t hp_pakcache_read_sequential(int fd, uint64_t dev, uint64_t ino,
                                    uint64_t file_size, void *dst,
                                    size_t want, pthread_mutex_t *seq_mu);

/* Drop every cached block of one file (write/truncate/delete/rename of a
 * .pak) and bump the pak generation so in-flight fills are discarded.
 * The generation bump happens even when no block was cached. */
void hp_pakcache_invalidate_file(uint64_t dev, uint64_t ino, const char *why);

/* A .pak was mutated but its dev/ino is unknown (stat failed, e.g. the
 * file was already unlinked): bump the generation and drop ALL cached
 * pak blocks. Over-invalidation is the safe direction; a stale block
 * surviving a delete is not. */
void hp_pakcache_invalidate_unknown(const char *why);

/* A .pak was memory-mapped: that path bypasses this cache entirely.
 * Logged (rate-limited, only when the cache is enabled) so a device log
 * proves whether ReadFile is even the path the game uses for pak data. */
void hp_pakcache_note_mmap_bypass(const char *path, uint64_t len);

/* ---------------- mutation invalidation (k32_file.c) ---------------- */

/* Capture dev/ino of path for a mutation that is about to make stat()
 * useless (unlink, rename-over, truncate). Returns 1 and fills
 * dev/ino on success, 0 when stat fails. Capture BEFORE mutating and
 * pass the identity to hp_io_cache_invalidate_mutation() both before
 * and after, so the after-call still invalidates the right blocks
 * even though the path no longer resolves to them. */
int hp_io_cache_capture_id(const char *path, uint64_t *dev, uint64_t *ino);

/* Invalidate both caches for a mutated file.
 *   path:         host path (save memcache matches by path/basename;
 *                 may be the pre- or post-rename name)
 *   dev/ino:      known identity from the open handle or a pre-mutation
 *                 hp_io_cache_capture_id(); have_id=0 when unknown
 *   pak_relevant: 1 when the file is/was a .pak (source or destination
 *                 name), so pak blocks must go. With have_id the blocks
 *                 of exactly that dev/ino are dropped; without it the
 *                 generation is bumped and all pak blocks are dropped.
 *                 0 = not a pak, pak cache untouched (no generation
 *                 churn for ordinary file writes). */
void hp_io_cache_invalidate_mutation(const char *path, uint64_t dev,
                                     uint64_t ino, int have_id,
                                     int pak_relevant, const char *why);

/* Path-only variant: captures the identity itself. When path is a .pak
 * but stat fails (already deleted/renamed away), still bumps the pak
 * generation and drops all pak blocks instead of silently doing
 * nothing. */
void hp_io_cache_invalidate_path(const char *path, const char *why);

/* Memshed (memory pressure): shrink the pak cache to pct_of_budget
 * percent of its configured budget (LRU blocks freed first, plus every
 * retained buffer of invalidated slots) and drop the whole save
 * memcache. A dynamic cap then blocks new pak fills from regrowing
 * past the shrunk budget until hp_io_cache_shed_restore(). Only our
 * own cached copies are freed; guest buffers and active reads are
 * never touched (hits copy under the same mutex the shed frees under).
 * When a cache is disabled (HP_IO_CACHE=0 default: black-screen
 * suspect, NOT re-enabled here) it frees 0 and stays disabled.
 * Returns real bytes freed. */
unsigned long hp_io_cache_shed(unsigned pct_of_budget);
void hp_io_cache_shed_restore(void);

/* Pak counters snapshot (diagnostics/unit tests). */
typedef struct {
    uint64_t reads, hit_blocks, miss_blocks, fills, updates, dedup,
             dropped_gen, evictions, invalidations, bypass, mmap_bypass,
             bytes_saved, cached_blocks, generation;
} hp_pakcache_stats_t;
void hp_pakcache_get_stats(hp_pakcache_stats_t *out);

/* One summary line per cache: hits/misses/fills/invalidations, bytes
 * served from RAM instead of storage, current occupancy. Called
 * periodically from the pak read path (every 2048 eligible reads) and on
 * Steam shutdown. Never per-read. Save hit/invalidated lines also carry
 * the cumulative bytes_saved, so a log cut short by a kill still shows it. */
void hp_io_cache_log_summary(const char *why);

#ifdef __cplusplus
}
#endif

#endif /* HP_IO_CACHE_H */
