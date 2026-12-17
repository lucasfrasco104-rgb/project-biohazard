/*
 * hp_drs_shadow.h - DRS gated round (2026-12-17): SHADOW-ONLY dynamic
 * resolution controller. Pure decision logic, no globals, so
 * tools/test_drs_shadow.c can drive it under ASan+UBSan.
 *
 * ABSOLUTE RULE (Eai): never touch ResizeBuffers / swapchain /
 * resolution / SurfaceView without his explicit order for that part.
 * DRS by definition changes render resolution dynamically, so this
 * header NEVER applies anything: it only computes what a future DRS
 * *would* have done (would-be scale step + reason), fed from the
 * existing [spike-prof] 150-frame window aggregates in
 * gfx/hp_d3d11.cpp, and logs it under HP_DRS_SHADOW=1 (default OFF).
 * No surface, swapchain, config, guest or DXVK state is read or
 * written here. A future real DRS needs Eai's explicit order and its
 * own separate opt-in (proposed HP_DRS_ENABLE, default 0); the shadow
 * env must never silently become the real switch.
 *
 * Why shadow first: pres% already exists ([spike-prof] share pres=),
 * but nothing records whether a DRS controller would have helped or
 * just oscillated, nor whether slow windows are GPU/presentation-bound
 * (lower resolution could help) vs CPU/IO-bound (it could not). The
 * shadow log answers that from a normal phone session before anyone
 * asks Eai to authorize touching resolution.
 *
 * Controller shape (conservative on purpose):
 *  - Steps are hypothetical scale % of the CURRENT render size:
 *    100 / 85 / 70 / 55 (floor). Nothing is resized to these.
 *  - Down one step only after 2 consecutive overload windows
 *    (avg dt > 115% of the fps-cap target, pace share < 5% so the
 *    pacer is not masking slack) that are presentation-bound
 *    (pres share >= 40%).
 *  - CPU-bound overload (cpu share >= 50%, pres < 40%) never steps
 *    down: fewer pixels do not fix guest CPU / IO stalls.
 *  - Gate-bound windows (gate share >= 20%: paused / no-surface wait)
 *    hold and reset streaks; they are not render load.
 *  - Up one step only after 4 consecutive headroom windows
 *    (pace share >= 15%, i.e. proven slack at the cap, or avg dt
 *    <= 92% of target uncapped-ish), plus a 2-window cooldown after
 *    any change, so alternating load cannot bounce the step.
 *  - Invalid input (no/odd cap, zero dt) holds and resets streaks.
 *
 * Shares are permille of window dt (cpu/pres/gate/pace partition dt in
 * the aggregator, so they sum to ~1000). Integer math only.
 */
#ifndef HP_DRS_SHADOW_H
#define HP_DRS_SHADOW_H

#include <stdint.h>

#define HP_DRS_STEP_COUNT 4
#define HP_DRS_DOWN_WINDOWS 2
#define HP_DRS_UP_WINDOWS 4
#define HP_DRS_COOLDOWN_WINDOWS 2

enum hp_drs_reason {
    HP_DRS_HOLD_OK = 0,     /* inside budget, nothing to do        */
    HP_DRS_DOWN_GPU,        /* stepped down: sustained pres-bound  */
    HP_DRS_UP_HEADROOM,     /* stepped up: sustained slack         */
    HP_DRS_HOLD_CPU,        /* overload but CPU-bound: DRS useless */
    HP_DRS_HOLD_GATE,       /* gate wait dominates: not render load*/
    HP_DRS_HOLD_FLOOR,      /* overload at the lowest step         */
    HP_DRS_HOLD_COOLDOWN,   /* change suppressed by cooldown       */
    HP_DRS_HOLD_STREAK,     /* overload/headroom, streak building  */
    HP_DRS_HOLD_INVALID     /* no usable cap/dt this window        */
};

typedef struct {
    int step;          /* 0..HP_DRS_STEP_COUNT-1, 0 = 100% (current) */
    int down_streak;
    int up_streak;
    int cooldown;      /* windows left where changes are suppressed  */
    uint32_t changes;  /* total would-be changes (oscillation meter) */
} hp_drs_shadow_t;

static inline void hp_drs_shadow_init(hp_drs_shadow_t *s)
{
    s->step = 0;
    s->down_streak = 0;
    s->up_streak = 0;
    s->cooldown = 0;
    s->changes = 0;
}

/* Hypothetical scale % for a step; clamped, never applied anywhere. */
static inline int hp_drs_step_pct(int step)
{
    static const int pct[HP_DRS_STEP_COUNT] = { 100, 85, 70, 55 };
    if (step < 0) step = 0;
    if (step >= HP_DRS_STEP_COUNT) step = HP_DRS_STEP_COUNT - 1;
    return pct[step];
}

static inline const char *hp_drs_reason_str(int reason)
{
    switch (reason) {
    case HP_DRS_DOWN_GPU:      return "down_gpu";
    case HP_DRS_UP_HEADROOM:   return "up_headroom";
    case HP_DRS_HOLD_CPU:      return "hold_cpu";
    case HP_DRS_HOLD_GATE:     return "hold_gate";
    case HP_DRS_HOLD_FLOOR:    return "hold_floor";
    case HP_DRS_HOLD_COOLDOWN: return "hold_cooldown";
    case HP_DRS_HOLD_STREAK:   return "hold_streak";
    case HP_DRS_HOLD_INVALID:  return "hold_invalid";
    default:                   return "hold_ok";
    }
}

/* Feed one aggregator window. Returns enum hp_drs_reason; the caller
 * logs s->step / hp_drs_step_pct(s->step) as would-be values only. */
static inline int hp_drs_shadow_feed(hp_drs_shadow_t *s, int cap_fps,
                                     uint64_t avg_dt_us,
                                     int pres_permille, int cpu_permille,
                                     int pace_permille, int gate_permille)
{
    if (cap_fps < 10 || cap_fps > 240 || avg_dt_us == 0) {
        s->down_streak = 0;
        s->up_streak = 0;
        return HP_DRS_HOLD_INVALID;
    }
    if (gate_permille >= 200) {
        s->down_streak = 0;
        s->up_streak = 0;
        return HP_DRS_HOLD_GATE;
    }
    uint64_t target_us = 1000000ull / (uint64_t)cap_fps;
    int overload = avg_dt_us * 100ull > target_us * 115ull &&
                   pace_permille < 50;
    int headroom = pace_permille >= 150 ||
                   avg_dt_us * 100ull <= target_us * 92ull;

    if (overload) {
        s->up_streak = 0;
        if (pres_permille < 400 && cpu_permille >= 500) {
            s->down_streak = 0;
            return HP_DRS_HOLD_CPU;
        }
        if (pres_permille < 400) {
            /* Over target but neither pres- nor cpu-dominated (io /
             * pipe / susp overlap territory): not evidence that fewer
             * pixels help, so hold without building a down streak. */
            s->down_streak = 0;
            return HP_DRS_HOLD_OK;
        }
        if (s->step >= HP_DRS_STEP_COUNT - 1) {
            s->down_streak = 0;
            return HP_DRS_HOLD_FLOOR;
        }
        if (s->cooldown > 0) {
            s->cooldown--;
            return HP_DRS_HOLD_COOLDOWN;
        }
        if (++s->down_streak >= HP_DRS_DOWN_WINDOWS) {
            s->step++;
            s->changes++;
            s->down_streak = 0;
            s->cooldown = HP_DRS_COOLDOWN_WINDOWS;
            return HP_DRS_DOWN_GPU;
        }
        return HP_DRS_HOLD_STREAK;
    }
    s->down_streak = 0;
    if (headroom && s->step > 0) {
        if (s->cooldown > 0) {
            s->cooldown--;
            return HP_DRS_HOLD_COOLDOWN;
        }
        if (++s->up_streak >= HP_DRS_UP_WINDOWS) {
            s->step--;
            s->changes++;
            s->up_streak = 0;
            s->cooldown = HP_DRS_COOLDOWN_WINDOWS;
            return HP_DRS_UP_HEADROOM;
        }
        return HP_DRS_HOLD_STREAK;
    }
    s->up_streak = 0;
    if (s->cooldown > 0) s->cooldown--;
    return HP_DRS_HOLD_OK;
}

#endif /* HP_DRS_SHADOW_H */
