/*
 * hp_mf_capture.h - pure helpers for the ASF/WMV cutscene capture
 * (Media Foundation shim in re2_compat.c).
 *
 * Why: Android cannot decode the game's ASF/WMV (VC-1/WMA) FMVs, so
 * an unconverted cutscene plays as the grey/shim fallback. The MP4
 * override path already identifies each anonymous stream by
 * FNV-1a64 of its first 64 KiB and plays
 * <userdir>/videos_mp4/<hash16>.mp4 when present. Capture is the
 * missing half: when the MP4 is absent, the user's own stream
 * (extracted by the game from the user's own .pak) is written
 * chunk-by-chunk to <userdir>/videos_wmv/<hash16>.wmv so the
 * launcher can convert it locally to MP4. Nothing is downloaded,
 * nothing is distributed; the file never leaves the device.
 *
 * This header is dependency-free (no Android, no w64) so the exact
 * decision/hash logic is host-testable: tools/test_cutscene_capture.c.
 */
#ifndef HP_MF_CAPTURE_H
#define HP_MF_CAPTURE_H

#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* Identity hash covers exactly the first 64 KiB (same window the
 * MP4 override has always used; changing it would orphan every
 * already-converted <hash16>.mp4 and videos_mp4_faltantes.txt). */
#define HP_MF_HASH_BYTES 65536u
/* Hard cap for one captured stream (override MP4s use the same
 * 512 MiB cap). Known RE7 FMVs are 61-119 MiB. */
#define HP_MF_CAPTURE_CAP_BYTES (512ull << 20)
#define HP_MF_FNV1A64_INIT 14695981039346656037ull

static inline uint64_t hp_mf_fnv1a64_update(uint64_t h, const uint8_t *p, size_t n)
{
    for (size_t i = 0; i < n; i++) { h ^= p[i]; h *= 1099511628211ull; }
    return h;
}

/* ASF header GUID 30 26 B2 75 8E 66 CF 11 A6 D9 00 AA 00 62 CE 6C. */
static inline int hp_mf_is_asf_guid(const uint8_t hdr[16])
{
    static const uint8_t asf_guid[16] = {
        0x30, 0x26, 0xb2, 0x75, 0x8e, 0x66, 0xcf, 0x11,
        0xa6, 0xd9, 0x00, 0xaa, 0x00, 0x62, 0xce, 0x6c
    };
    return memcmp(hdr, asf_guid, 16) == 0;
}

/* "<hash16>.<ext>" -- hex digits only, generated internally, so the
 * name can never contain a path separator or traversal. Returns 0
 * on success, -1 if the buffer is too small. */
static inline int hp_mf_hash_name(uint64_t hash, const char *ext,
                                  char *out, size_t out_sz)
{
    int n = snprintf(out, out_sz, "%016llx.%s",
                     (unsigned long long)hash, ext);
    return (n > 0 && (size_t)n < out_sz) ? 0 : -1;
}

enum hp_mf_capture_decision {
    HP_MF_CAPTURE_YES = 0,        /* write the stream to videos_wmv/ */
    HP_MF_CAPTURE_SKIP_DISABLED,  /* HP_MF_CAPTURE_WMV=0 */
    HP_MF_CAPTURE_SKIP_MP4,       /* valid MP4 override already exists */
    HP_MF_CAPTURE_SKIP_ALREADY,   /* <hash16>.wmv already captured */
    HP_MF_CAPTURE_SKIP_TOO_BIG,   /* stream_size over the 512 MiB cap */
    HP_MF_CAPTURE_SKIP_NO_SPACE   /* free space cannot hold the stream */
};

/* Decision taken once the 64 KiB hash is known (before that the
 * stream is already being written to a .part file; a skip deletes
 * the .part and the shim path is exactly the pre-capture one).
 * stream_size 0 = unknown (IStream could not report it): the cap
 * is then enforced while writing, and free space only needs a
 * sane floor. free_bytes UINT64_MAX = unknown: do not block. */
static inline enum hp_mf_capture_decision hp_mf_capture_decide(
    int disabled, int mp4_exists, int wmv_exists,
    uint64_t stream_size, uint64_t free_bytes)
{
    if (disabled) return HP_MF_CAPTURE_SKIP_DISABLED;
    if (mp4_exists) return HP_MF_CAPTURE_SKIP_MP4;
    if (wmv_exists) return HP_MF_CAPTURE_SKIP_ALREADY;
    if (stream_size > HP_MF_CAPTURE_CAP_BYTES)
        return HP_MF_CAPTURE_SKIP_TOO_BIG;
    if (free_bytes != UINT64_MAX) {
        /* Keep a margin so capture can never fill the device to
         * the last byte (saves/cache still need room). */
        uint64_t need = (stream_size ? stream_size
                                     : (128ull << 20)) + (64ull << 20);
        if (free_bytes < need) return HP_MF_CAPTURE_SKIP_NO_SPACE;
    }
    return HP_MF_CAPTURE_YES;
}

/* A capture is only renamed into place when it is provably the
 * whole stream: more than the hash window, within the cap, and
 * byte-exact against the reported size when the guest reported
 * one. Anything else is deleted and the shim keeps playing. */
static inline int hp_mf_capture_complete(uint64_t captured,
                                         uint64_t stream_size)
{
    if (captured <= HP_MF_HASH_BYTES) return 0;
    if (captured > HP_MF_CAPTURE_CAP_BYTES) return 0;
    if (stream_size && captured != stream_size) return 0;
    return 1;
}

#endif /* HP_MF_CAPTURE_H */
