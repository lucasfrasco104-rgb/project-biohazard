/*
 * hp_wave4.h - wave4 pure decision logic (no I/O, no globals): scratch
 * slot sizing, frame-pressure hysteresis and load-transition detection.
 * Kept header-only/pure so tools/test_wave4.c can exercise it under
 * ASan+UBSan without the runtime. The stateful parts live in hp_wave4.c.
 */
#pragma once
#include <stddef.h>
#include <stdint.h>

/* ---- item 4: per-thread scratch slots ----
 * 4 slots/thread, each grows 512 -> 4096 max; anything larger (or a 5th
 * simultaneous borrow) falls back to plain malloc, exactly the old path.
 * Worst-case retained memory is therefore 4*4096 = 16 KiB per thread that
 * ever borrowed, freed by the pthread-key destructor at thread exit. */
#define HP_SCRATCH_SLOTS 4
#define HP_SCRATCH_MIN_CAP 512u
#define HP_SCRATCH_MAX_CAP 4096u

/* Capacity a slot should grow to for `need` bytes, or 0 = use malloc. */
static inline size_t hp_scratch_want_cap(size_t cur_cap, size_t need)
{
    if (need > HP_SCRATCH_MAX_CAP) return 0;
    if (cur_cap >= need) return cur_cap;
    size_t cap = cur_cap ? cur_cap : HP_SCRATCH_MIN_CAP;
    while (cap < need) cap *= 2;
    return cap > HP_SCRATCH_MAX_CAP ? HP_SCRATCH_MAX_CAP : cap;
}

/* First free slot index from an in-use bitmask, or -1 (malloc fallback). */
static inline int hp_scratch_pick_slot(unsigned inuse_mask)
{
    for (int i = 0; i < HP_SCRATCH_SLOTS; i++)
        if (!(inuse_mask & (1u << i))) return i;
    return -1;
}

/* ---- item 6: frame-pressure hysteresis ----
 * Fed presents-delta over the existing 2 s cache-save tick, so
 * fps = delta/2. Enter pressure after 2 consecutive samples below
 * 20 fps, leave after 2 consecutive at/above 25 fps; the 20-25 band
 * holds the current state (no flapping). delta==0 (loading stall),
 * paused, or no present yet is "unknown": it never enters pressure and
 * never leaves it, it only resets the streaks. */
#define HP_PRESSURE_LOW_DELTA 40u   /* <20 fps over a 2 s tick */
#define HP_PRESSURE_HIGH_DELTA 50u  /* >=25 fps over a 2 s tick */
#define HP_PRESSURE_STREAK 2

typedef struct { int on; int low_streak; int high_streak; } hp_pressure_t;

/* Returns 1 if the on/off state flipped this sample. */
static inline int hp_pressure_update(hp_pressure_t *s, uint64_t presents_delta,
                                     int paused, uint64_t presents_total)
{
    if (paused || presents_total == 0 || presents_delta == 0) {
        s->low_streak = 0;
        s->high_streak = 0;
        return 0;
    }
    if (presents_delta < HP_PRESSURE_LOW_DELTA) {
        s->high_streak = 0;
        if (!s->on && ++s->low_streak >= HP_PRESSURE_STREAK) {
            s->on = 1; s->low_streak = 0; return 1;
        }
    } else if (presents_delta >= HP_PRESSURE_HIGH_DELTA) {
        s->low_streak = 0;
        if (s->on && ++s->high_streak >= HP_PRESSURE_STREAK) {
            s->on = 0; s->high_streak = 0; return 1;
        }
    } else {
        s->low_streak = 0;
        s->high_streak = 0;
    }
    return 0;
}

/* ---- item 7: load/area transition detection ----
 * A transition is presents resuming after >=2 ticks (4 s) of zero
 * presents while foregrounded and after the first present ever: that is
 * a load/area change (or a >=4 s hitch, where the staged cleanup is
 * equally harmless), never normal gameplay/menu/cutscene, where
 * presents keep flowing. Pausing resets the stall so backgrounding is
 * not mistaken for a load on resume. */
#define HP_TRANSITION_STALL_TICKS 2
#define HP_CLEANUP_STEPS_PER_TICK 4
#define HP_CLEANUP_BUDGET 64

typedef struct { int stall_ticks; } hp_transition_t;

/* Returns 1 exactly on the tick presents resume after a long stall. */
static inline int hp_transition_update(hp_transition_t *s, uint64_t presents_delta,
                                       int paused, uint64_t presents_total)
{
    if (paused || presents_total == 0) { s->stall_ticks = 0; return 0; }
    if (presents_delta == 0) { s->stall_ticks++; return 0; }
    int event = s->stall_ticks >= HP_TRANSITION_STALL_TICKS;
    s->stall_ticks = 0;
    return event;
}

/* Bounded staged-cleanup step for one tick: never more than the per-tick
 * cap, never more than the remaining budget, never below the pool floor. */
static inline int hp_cleanup_step(int budget_left, int pooled, int floor_keep)
{
    int excess = pooled - floor_keep;
    if (budget_left <= 0 || excess <= 0) return 0;
    int n = excess < HP_CLEANUP_STEPS_PER_TICK ? excess : HP_CLEANUP_STEPS_PER_TICK;
    return n < budget_left ? n : budget_left;
}
