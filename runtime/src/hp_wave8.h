/*
 * hp_wave8.h - wave8 items 6-7 pure decision logic (no w64.h, no globals).
 *
 * Item 6 (worker queue depth / spacing): the only non-urgent internal
 * work queue of ours that issues back-to-back bulk work is the boot
 * prefetch list (android/native/prefetch.c): up to 512 files advised in
 * 16 MiB posix_fadvise(WILLNEED) chunks with no spacing, feeding the
 * kernel/FUSE readahead queue as fast as the loop runs. The pacing
 * decision below bounds the burst (bytes advised between yields) and
 * the total added delay; past the delay cap it fails open (no more
 * sleeps, every hint still issued, nothing dropped).
 *
 * Item 7 (release large temporary buffers after non-interactive
 * states): the MF shim's shared 640x360 black NV12 frame (345600 B) is
 * allocated once and retained for the whole session even after the
 * cutscene reader is gone. The release decision below only fires when
 * no source reader is alive AND no live sample/buffer can still Lock()
 * the frame; the frame is re-created on demand by the next Lock(), so
 * releasing it can never hand the guest a dangling pointer.
 *
 * Kill switches (each item separately): HP_W8_PF_PACE=0,
 * HP_W8_MF_RELEASE=0. Pure functions so tools/test_wave8.c can cover
 * the boundaries under ASan/UBSan without the runtime.
 */
#ifndef HP_WAVE8_H
#define HP_WAVE8_H

#include <stdint.h>
#include <stdlib.h>

/* Parse an HP_ flag value: NULL/empty/unparseable -> dflt; "0" -> 0. */
static inline int hp_w8_flag_on(const char *v, int dflt)
{
    if (!v || !*v) return dflt;
    char *end = NULL;
    long n = strtol(v, &end, 10);
    if (end == v) return dflt;
    return n != 0;
}

/* Parse a clamped unsigned env value; NULL/empty/unparseable -> dflt. */
static inline uint64_t hp_w8_env_u64(const char *v, uint64_t dflt,
                                     uint64_t lo, uint64_t hi)
{
    if (!v || !*v) return dflt;
    char *end = NULL;
    long long n = strtoll(v, &end, 10);
    if (end == v || n < 0) return dflt;
    if ((uint64_t)n < lo) return lo;
    if ((uint64_t)n > hi) return hi;
    return (uint64_t)n;
}

/* ---- item 6: prefetch burst pacing ---- */

typedef struct {
    int enabled;
    uint64_t burst_bytes;    /* advised bytes allowed between yields */
    uint32_t sleep_ms;       /* spacing sleep per yield */
    uint64_t max_delay_ms;   /* total added-delay cap; then fail open */
    uint64_t since_yield;    /* bytes advised since last yield */
    uint64_t delayed_ms;     /* total spacing sleep so far */
    uint64_t yields;         /* yields performed */
    int capped;              /* delay cap reached: no more sleeps */
} hp_w8_pace_t;

/* Record `bytes` just advised. Returns sleep_ms to sleep now (0 = keep
 * going). Never drops work: the caller always advises every chunk; this
 * only decides whether to space the next burst. Fail-open: disabled,
 * zero burst/sleep, or delay cap reached all return 0 forever after. */
static inline uint32_t hp_w8_pace_note(hp_w8_pace_t *p, uint64_t bytes)
{
    if (!p || !p->enabled || p->capped) return 0;
    if (p->burst_bytes == 0 || p->sleep_ms == 0) return 0;
    p->since_yield += bytes;
    if (p->since_yield < p->burst_bytes) return 0;
    p->since_yield = 0;
    if (p->delayed_ms + p->sleep_ms > p->max_delay_ms) {
        p->capped = 1; /* fail open: remaining hints go unspaced */
        return 0;
    }
    p->delayed_ms += p->sleep_ms;
    p->yields++;
    return p->sleep_ms;
}

/* ---- item 7: MF black-frame release ---- */

/* Release only when the buffer exists, the feature is on, no MF source
 * reader is alive (cutscene/menu video over) and no live sample/buffer
 * object can still Lock() the shared frame. Fail-closed: any nonzero
 * counter blocks the release, including negative values (counter
 * corruption/underflow is doubt, not "nobody is using it"). */
static inline int hp_w8_mf_release_ok(int enabled, int frame_allocated,
                                      int active_readers, int black_users)
{
    if (!enabled || !frame_allocated) return 0;
    if (active_readers != 0 || black_users != 0) return 0;
    return 1;
}

#endif /* HP_WAVE8_H */
