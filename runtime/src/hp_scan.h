/*
 * hp_scan.h - read-only guest-memory scanner for cheat-profile
 * discovery (Cheats & Mods tab, "scanner" toggle).
 *
 * WHY: there is no verified memory profile for this build (see
 * hp_cheats.h), so cheats write nothing. The honest path to a
 * profile is evidence from the owner's own session: mark a
 * snapshot in game, take damage / spend ammo, mark again (values
 * that DECREASED survive), heal / reload, mark again (values that
 * INCREASED survive). A short candidate list then gets confirmed
 * in a second session before anything becomes a profile entry.
 *
 * This header is the pure, host-testable logic: which 4-byte values
 * are plausible health/ammo candidates and how a candidate survives
 * a decreased/increased filter step. hp_scan.c does the maps /
 * resident-page walk, the disk-backed candidate file and the log.
 *
 * HARD RULES (by construction, not by promise):
 *  - READ-ONLY: guest memory is only ever read (via /proc/self/mem
 *    in hp_scan.c); nothing here or there writes guest memory, and
 *    hp_cheats writes stay off (profile=unverified) regardless.
 *  - No offset is invented: candidates are found by value change,
 *    never by a guessed address.
 *  - Default OFF (HP_CHEAT_SCAN), HP_CHEATS=0 kill-switch wins,
 *    zero cost while off (no thread, no file, no scan).
 *  - The plausibility windows below are scanner heuristics only
 *    (what a health/ammo value could look like), not game facts.
 */
#pragma once
#include <stdint.h>
#include <string.h>

/* Candidate kinds: the same 4 bytes read as float or as int. A
 * candidate can carry both kinds until a filter step kills one. */
enum {
    HP_SCAN_KIND_F32 = 1u << 0, /* health-like float */
    HP_SCAN_KIND_I32 = 1u << 1  /* ammo-like int */
};

/* Plausibility windows for the FIRST mark (value before any
 * damage/spend, so strictly positive). Generous on purpose: a
 * health float above 3000 or a magazine above 300 would be missed,
 * and the log says so; tighter windows would risk missing the real
 * value to save disk. NaN/Inf/negative/zero never qualify. */
#define HP_SCAN_F32_MIN 5.0f
#define HP_SCAN_F32_MAX 3000.0f
#define HP_SCAN_I32_MIN 1
#define HP_SCAN_I32_MAX 300

/* Later marks may legitimately reach zero (empty magazine, near
 * death), so the sanity window there includes 0 but keeps the
 * same ceilings: a value that jumped to 1e9 is not health/ammo. */
#define HP_SCAN_F32_SANE_MAX 3000.0f
#define HP_SCAN_I32_SANE_MAX 300

static inline float hp_scan_as_f32(uint32_t raw)
{
    float f;
    memcpy(&f, &raw, 4);
    return f;
}

static inline int32_t hp_scan_as_i32(uint32_t raw)
{
    int32_t v;
    memcpy(&v, &raw, 4);
    return v;
}

/* Kind mask a raw value qualifies for at the first mark; 0 = not a
 * candidate. Note a small int like 12 also reads as a denormal
 * float (~1.7e-44), far below HP_SCAN_F32_MIN, and a health float
 * like 1000.0 reads as a huge int: the two kinds rarely collide,
 * which is what makes the dual-track filter work. */
static inline uint32_t hp_scan_plausible(uint32_t raw)
{
    uint32_t mask = 0;
    float f = hp_scan_as_f32(raw);
    if (f >= HP_SCAN_F32_MIN && f <= HP_SCAN_F32_MAX)
        mask |= HP_SCAN_KIND_F32;
    int32_t v = hp_scan_as_i32(raw);
    if (v >= HP_SCAN_I32_MIN && v <= HP_SCAN_I32_MAX)
        mask |= HP_SCAN_KIND_I32;
    return mask;
}

/* Filter directions for marks 2..N. */
enum {
    HP_SCAN_DECREASED = 0, /* after damage / spending ammo */
    HP_SCAN_INCREASED = 1  /* after healing / reloading */
};

/* Mark numbering: 1 = snapshot, 2 = decreased, 3 = increased,
 * 4 = decreased again, ... Alternating lets the owner repeat the
 * damage/heal cycle to shrink a stubborn list. Returns the
 * direction for a mark >= 2. */
static inline int hp_scan_direction_for_mark(int mark)
{
    return (mark % 2 == 0) ? HP_SCAN_DECREASED : HP_SCAN_INCREASED;
}

#define HP_SCAN_MAX_MARKS 6

/* Does one kind survive a filter step? prev/cur are raw 4-byte
 * values. Float steps need a real move (relative epsilon) so
 * rounding noise / a value wobbling in the last bits does not keep
 * a candidate alive; int steps need a move of at least 1 (ammo is
 * spent one round at a time, so 1 is the honest minimum). The
 * current value must stay inside the sanity window. */
static inline int hp_scan_kind_survives(uint32_t kind, int direction,
                                        uint32_t prev_raw,
                                        uint32_t cur_raw)
{
    if (kind == HP_SCAN_KIND_F32) {
        float p = hp_scan_as_f32(prev_raw);
        float c = hp_scan_as_f32(cur_raw);
        if (!(c >= 0.0f && c <= HP_SCAN_F32_SANE_MAX)) return 0;
        float eps = p * 0.001f;
        if (eps < 0.01f) eps = 0.01f;
        return direction == HP_SCAN_DECREASED ? (c < p - eps)
                                              : (c > p + eps);
    }
    if (kind == HP_SCAN_KIND_I32) {
        int32_t p = hp_scan_as_i32(prev_raw);
        int32_t c = hp_scan_as_i32(cur_raw);
        if (c < 0 || c > HP_SCAN_I32_SANE_MAX) return 0;
        return direction == HP_SCAN_DECREASED ? (c < p) : (c > p);
    }
    return 0;
}

/* Narrow a candidate's kind mask through one filter step.
 * Returns the surviving mask; 0 = candidate eliminated. */
static inline uint32_t hp_scan_filter(uint32_t mask, int direction,
                                      uint32_t prev_raw,
                                      uint32_t cur_raw)
{
    uint32_t out = 0;
    if ((mask & HP_SCAN_KIND_F32) &&
        hp_scan_kind_survives(HP_SCAN_KIND_F32, direction,
                              prev_raw, cur_raw))
        out |= HP_SCAN_KIND_F32;
    if ((mask & HP_SCAN_KIND_I32) &&
        hp_scan_kind_survives(HP_SCAN_KIND_I32, direction,
                              prev_raw, cur_raw))
        out |= HP_SCAN_KIND_I32;
    return out;
}

/* One candidate record in the disk-backed candidate file
 * (hp_scan.c). 24 bytes, addr-sorted, streamed -- never held whole
 * in RAM: at the hard cap this file is ~288 MiB on disk while RAM
 * use stays in the hundreds of KiB (see hp_scan.c). */
typedef struct {
    uint64_t addr;      /* guest VA (== host VA, identity mapped) */
    uint32_t v_init;    /* raw value at mark 1 */
    uint32_t v_prev;    /* raw value at the previous mark */
    uint16_t region;    /* index into the region table (hp_scan.c) */
    uint8_t kind_mask;  /* HP_SCAN_KIND_* still alive */
    uint8_t pad;
    uint32_t reserved;
} hp_scan_candidate_t;

/* Hard caps. Exceeding any of them aborts the scan loudly in the
 * log instead of eating the phone's RAM/disk (RSS is already
 * ~3.3 GB + swap in game). */
#define HP_SCAN_MAX_CANDIDATES 12000000ull /* x24 B = ~288 MiB file */
#define HP_SCAN_MAX_REGIONS 16384
#define HP_SCAN_MAX_RESIDENT_BYTES (2560ull << 20) /* 2.5 GiB scan */
#define HP_SCAN_MIN_FREE_BYTES (640ull << 20)      /* candidates + filter .tmp, ~288 MiB each */
#define HP_SCAN_MAX_SECONDS 180

/* Scanner state shared with the Quick Menu (via JNI). */
enum {
    HP_SCAN_OFF = 0,   /* toggle off / kill-switch: zero cost */
    HP_SCAN_READY = 1, /* armed, waiting for the next mark */
    HP_SCAN_BUSY = 2,  /* a mark is scanning/filtering */
    HP_SCAN_DONE = 3,  /* max marks reached; candidates logged */
    HP_SCAN_ERROR = 4  /* aborted (cap/disk/io); reason in log */
};

/* hp_scan.c */
void hp_scan_init(void);        /* boot: env gate, arm or stay off */
int hp_scan_mark(void);         /* Quick Menu tap; returns state */
int hp_scan_state(void);        /* HP_SCAN_* */
int hp_scan_marks_done(void);   /* marks completed so far */
uint64_t hp_scan_candidates(void); /* candidates after last mark */
