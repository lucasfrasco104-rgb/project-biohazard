/*
 * hp_wave10.h - wave10 items 6+7: dynamic batch sizing for OUR auxiliary
 * background workers, and gradual expiry of cold entries in OUR secondary
 * disposable caches.
 *
 * Item 6 (HP_BATCH_ADAPT=0 disables, default on): the only auxiliary
 * worker in this tree with a real, splittable batch is the boot prefetch
 * thread (android/native/prefetch.c), which issued posix_fadvise(WILLNEED)
 * hints in fixed 16 MiB chunks. The chunk size now adapts: it halves
 * immediately under frame pressure or slow chunk latency, and doubles
 * only after a streak of fast chunks with no frame pressure (hysteresis
 * band in between: hold). Bounds 1..32 MiB, start = the old 16 MiB.
 * Total bytes advised never change -- only the per-syscall slice -- so
 * no work is dropped, reordered or deferred past the existing budgets.
 * Frame pressure comes from the actual/target frame durations already
 * reported to ADPF (runtime/src/native_call.c feeds hp_w10_frame_note;
 * ADPF reporting itself is unchanged). Before the first present (the
 * usual prefetch window) pressure is "unknown" and chunk latency alone
 * drives adaptation; unknown/stale signals fail open to holding the
 * current size, which starts at the pre-wave10 default.
 *
 * Item 7 (HP_COLD_EXPIRE=0 disables, default on): the only secondary
 * cache of ours that holds heap memory and is disposable is the D3D11
 * trace buffer-contents map (g_mem in gfx/hp_d3d11.cpp, populated only
 * when HP_D3DTRACE classification ran; entries were never erased, so
 * copies accumulated for the whole session and stale resource pointers
 * lingered). Cold entries (untouched for HP_W10_COLD_AGE_FRAMES
 * presents) are now erased in bounded steps (scan/erase/byte caps per
 * sweep), only when the map is actually large and only with frame
 * slack, never during a dt peak. Erasing only loses a trace hash
 * (printed as "?") until the next Map/UpdateSubresource repopulates
 * the entry; the game never reads this map. JIT/DXVK/Mesa caches,
 * guest memory and save data are never touched (see report for the
 * evidence table of rejected candidates: g_kinds/g_kfast are static
 * BSS, expiring them frees nothing and g_kinds removal would break
 * open-addressing probe chains).
 *
 * Pure logic only (time/frame injected by callers) so
 * tools/test_wave10.c can prove the state machines on host. Included
 * from C (runtime, prefetch) and C++ (DXVK plugin); the two sides are
 * separate .so files with separate instances, sharing only env flag
 * names. Nothing here touches resolution/swapchain/SurfaceView,
 * re7.exe, VRAM, gplAsyncCache, minSwapchainLatency, ADPF reporting,
 * the MP4/AMediaCodec path or mali_crash_log.txt.
 */
#pragma once
#include <stdint.h>
#include <stdlib.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Env kill-switch: default ON, "<name>=0" (or empty) is OFF. Callers
 * cache/snapshot the result at first use (existing HP_* pattern):
 * getenv is not safe against a concurrent setenv. */
static inline int hp_w10_env_on(const char *name)
{
    const char *e = getenv(name);
    return !(e && (!*e || atoi(e) == 0));
}

/* ---- item 6: adaptive batch (chunk) size ----------------------------- */
#define HP_W10_BATCH_MIN_BYTES   (1ull << 20)   /* 1 MiB floor */
#define HP_W10_BATCH_MAX_BYTES   (32ull << 20)  /* 32 MiB ceiling */
#define HP_W10_BATCH_DFLT_BYTES  (16ull << 20)  /* = old fixed PF_CHUNK */
/* Chunk latency, normalised per MiB so sizes are comparable:
 * slow > 500 us/MiB (16 MiB chunk > 8 ms: storage/FUSE contention),
 * fast < 125 us/MiB (16 MiB chunk < 2 ms). Between: hysteresis hold. */
#define HP_W10_BATCH_SLOW_US_PER_MIB 500ull
#define HP_W10_BATCH_FAST_US_PER_MIB 125ull
#define HP_W10_BATCH_GROW_STREAK 3  /* consecutive fast chunks to grow */

typedef struct {
    uint64_t cur;         /* current batch size in bytes */
    uint64_t min, max;
    int good_streak;      /* consecutive fast, pressure-free chunks */
    uint64_t samples, shrinks, grows;
    uint64_t min_seen, max_seen;
} hp_w10_batch_t;

static inline void hp_w10_batch_init(hp_w10_batch_t *b, uint64_t min_b,
                                     uint64_t max_b, uint64_t dflt_b)
{
    if (min_b == 0) min_b = HP_W10_BATCH_MIN_BYTES;
    if (max_b < min_b) max_b = min_b;
    if (dflt_b < min_b) dflt_b = min_b;
    if (dflt_b > max_b) dflt_b = max_b;
    b->cur = dflt_b;
    b->min = min_b;
    b->max = max_b;
    b->good_streak = 0;
    b->samples = b->shrinks = b->grows = 0;
    b->min_seen = b->max_seen = dflt_b;
}

/* Observe one completed batch slice and return the size for the next.
 * pressure: 1 = frame pressure, 0 = frame slack, -1 = unknown/neutral.
 * Shrink is immediate (halve, floored); grow is slow (double, capped,
 * only after HP_W10_BATCH_GROW_STREAK fast pressure-free slices).
 * Invalid observations (no bytes) hold the current size: fail-open. */
static inline uint64_t hp_w10_batch_observe(hp_w10_batch_t *b,
                                            uint64_t bytes_done,
                                            uint64_t latency_us,
                                            int pressure)
{
    if (!b || b->cur == 0) return HP_W10_BATCH_DFLT_BYTES;
    if (bytes_done == 0) return b->cur;
    b->samples++;
    if (latency_us > 10000000ull) latency_us = 10000000ull; /* cap 10 s */
    uint64_t us_per_mib = (latency_us << 20) / bytes_done;
    if (pressure == 1 || us_per_mib > HP_W10_BATCH_SLOW_US_PER_MIB) {
        uint64_t next = b->cur / 2;
        if (next < b->min) next = b->min;
        if (next != b->cur) { b->cur = next; b->shrinks++; }
        b->good_streak = 0;
    } else if (us_per_mib < HP_W10_BATCH_FAST_US_PER_MIB) {
        if (++b->good_streak >= HP_W10_BATCH_GROW_STREAK) {
            uint64_t next = b->cur * 2;
            if (next > b->max) next = b->max;
            if (next != b->cur) { b->cur = next; b->grows++; }
            b->good_streak = 0;
        }
    }
    /* Neutral latency band: hold size and streak (hysteresis). */
    if (b->cur < b->min_seen) b->min_seen = b->cur;
    if (b->cur > b->max_seen) b->max_seen = b->cur;
    return b->cur;
}

/* ---- frame pressure signal (fed from the ADPF report path) ----------- */
#define HP_W10_FRAME_PRESSURE_PERMILLE 1250u /* actual > 1.25x target */
#define HP_W10_FRAME_SLACK_PERMILLE     900u /* actual < 0.90x target */
#define HP_W10_FRAME_STALE_MS          2000ull

typedef struct {
    uint32_t ema_permille; /* EMA of actual*1000/target, 0 = no sample */
    uint64_t last_ms;      /* monotonic ms of last accepted note */
    uint64_t notes;
} hp_w10_frame_t;

/* Accept one present's actual/target durations. Out-of-range samples
 * (pause/resume spikes, bogus targets) are ignored, keeping the last
 * known state; staleness then decays the signal to unknown. */
static inline void hp_w10_frame_state_note(hp_w10_frame_t *s,
                                           int64_t actual_ns,
                                           int64_t target_ns,
                                           uint64_t now_ms)
{
    if (!s || actual_ns < 1000000LL || actual_ns > 250000000LL ||
        target_ns < 4000000LL || target_ns > 100000000LL)
        return;
    uint32_t ratio = (uint32_t)((actual_ns * 1000LL) / target_ns);
    if (s->ema_permille == 0)
        s->ema_permille = ratio;
    else
        s->ema_permille = (s->ema_permille * 15u + ratio) / 16u;
    s->last_ms = now_ms;
    s->notes++;
}

/* 1 = pressure, 0 = slack, -1 = unknown/neutral/stale (fail-open). */
static inline int hp_w10_frame_state_pressure(const hp_w10_frame_t *s,
                                              uint64_t now_ms)
{
    if (!s || s->ema_permille == 0 || s->last_ms == 0) return -1;
    if (now_ms < s->last_ms || now_ms - s->last_ms > HP_W10_FRAME_STALE_MS)
        return -1;
    if (s->ema_permille > HP_W10_FRAME_PRESSURE_PERMILLE) return 1;
    if (s->ema_permille < HP_W10_FRAME_SLACK_PERMILLE) return 0;
    return -1;
}

/* Main-process wrappers (runtime/src/hp_wave10.c, globbed into libmain).
 * hp_w10_frame_note is called from host_adpf_report_frame with the same
 * values ADPF receives; hp_w10_frame_pressure is read by the prefetch
 * worker. The DXVK plugin side does not link these. */
void hp_w10_frame_note(int64_t actual_ns, int64_t target_ns);
int hp_w10_frame_pressure(void);

/* ---- item 7: gradual cold-entry expiry ------------------------------- */
#define HP_W10_COLD_AGE_FRAMES    1800ull /* untouched ~60 s at 30 fps */
#define HP_W10_COLD_MIN_ENTRIES   64u     /* below this: not worth it */
#define HP_W10_COLD_MIN_BYTES     (8ull << 20) /* ...unless copies big */
#define HP_W10_COLD_SCAN_CAP      256u    /* entries examined per sweep */
#define HP_W10_COLD_ERASE_CAP     8u      /* entries erased per sweep */
#define HP_W10_COLD_BYTE_CAP      (2ull << 20) /* copy bytes per sweep */
#define HP_W10_COLD_SWEEP_FRAMES  300ull  /* sweep cadence in presents */

/* Whether a sweep may run at all: only with proven frame slack
 * (slack == 1) and a map large enough to matter. Anything else
 * (pressure, unknown, small map) fails open to "keep everything". */
static inline int hp_w10_cold_sweep_allowed(int slack, uint64_t entries,
                                            uint64_t copy_bytes)
{
    if (slack != 1) return 0;
    return entries >= HP_W10_COLD_MIN_ENTRIES ||
           copy_bytes > HP_W10_COLD_MIN_BYTES;
}

static inline int hp_w10_cold_entry_expired(uint64_t now_frame,
                                            uint64_t touch_frame)
{
    if (now_frame < touch_frame) return 0; /* clock went backwards: keep */
    return now_frame - touch_frame >= HP_W10_COLD_AGE_FRAMES;
}

/* Per-sweep budget: bounded steps so expiry never becomes a peak. */
typedef struct {
    uint32_t scanned, erased;
    uint64_t bytes;
} hp_w10_cold_budget_t;

static inline int hp_w10_cold_budget_scan(hp_w10_cold_budget_t *bd)
{
    if (!bd || bd->scanned >= HP_W10_COLD_SCAN_CAP) return 0;
    bd->scanned++;
    return 1;
}

/* Reserve one erase of `bytes` copy bytes; 0 = budget exhausted.
 * A single entry larger than the byte cap may still go if nothing was
 * erased yet this sweep (otherwise it could never expire), but then it
 * is the only erase of the sweep. */
static inline int hp_w10_cold_budget_erase(hp_w10_cold_budget_t *bd,
                                           uint64_t bytes)
{
    if (!bd || bd->erased >= HP_W10_COLD_ERASE_CAP) return 0;
    if (bd->erased > 0 && bd->bytes + bytes > HP_W10_COLD_BYTE_CAP)
        return 0;
    bd->erased++;
    bd->bytes += bytes;
    return 1;
}

#ifdef __cplusplus
}
#endif
