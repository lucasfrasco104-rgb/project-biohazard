/*
 * hp_wave6.h - wave6 item 5: audio lookahead backpressure during frame spikes.
 *
 * What is held, and what is not:
 *  - The XAudio2 mixer (xaudio2.c) tops the SDL sink up to target_q
 *    (~106 ms at the defaults) in bursts of 256-frame quanta, firing the
 *    guest processing-pass callbacks on every quantum; those callbacks are
 *    what wake the guest audio thread (Wwise) to decode/submit PCM ahead.
 *    The WASAPI pump (wasapi.c) likewise moves one period to the sink and
 *    signals the client event, which is what makes the guest refill/decode
 *    the next period. Both are OUR lookahead: work done while the sink
 *    already holds tens of ms of finished audio.
 *  - During a frame spike (present age / fps from hp_present_count(), the
 *    existing D3D-side counter) this gate only lowers the effective queue
 *    target to max(low_watermark, target/2). Mixing/pumping then resumes
 *    as soon as the sink drains to that watermark and proceeds at real
 *    time; decode needed for current playback is never held, and the
 *    watermark is >= the mixer's existing LOW_Q starved threshold, so the
 *    sink still holds >= ~42 ms (defaults) when work resumes. The work is
 *    deferred out of the spike, not dropped.
 *  - Media Foundation / AMediaCodec decode (re2_compat.c) has no separable
 *    lookahead of ours to hold: mf_vid_decode_next() runs synchronously
 *    inside the guest's ReadSample call and decodes the one frame the
 *    guest asked for. It is deliberately untouched.
 *
 * Safety shape: hysteresis on entry/exit, a short cap on continuous
 * activation with a cooldown after it (fail-open even if the present
 * signal sticks), presents==0 (no frame yet / loading) is fail-open, and
 * HP_AUDIO_LOOKAHEAD_BP=0 restores the exact previous targets.
 *
 * Pure decision logic (no locks, no allocation) so tools/test_wave6.c can
 * drive it with synthetic present/queue traces under ASan+UBSan. One state
 * per audio thread; not thread-safe by design.
 */
#ifndef HP_WAVE6_H
#define HP_WAVE6_H

#if !defined(_GNU_SOURCE) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L /* clock_gettime under -std=c11 */
#endif
#include <stdint.h>
#include <stdlib.h>
#include <time.h>

/* Existing D3D-side present counter (gfx/hp_d3d11.cpp; weak 0-returning
 * definitions in xinput.c/user32.c when no D3D side is linked). Declared
 * weak here so a build without any definition reads as "no presents"
 * (fail-open) instead of failing to link. */
__attribute__((weak)) unsigned long hp_present_count(void);

static inline unsigned long hp_w6_presents(void)
{
    return hp_present_count ? hp_present_count() : 0ul;
}

static inline int64_t hp_w6_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* Kill-switch: HP_AUDIO_LOOKAHEAD_BP=0 restores the previous behaviour. */
static inline int hp_w6_enabled_from_env(void)
{
    const char *e = getenv("HP_AUDIO_LOOKAHEAD_BP");
    return !(e && e[0] == '0' && e[1] == '\0');
}

/* Spike entry/exit (hysteresis): a present age >= 60 ms (a hitch well past
 * the 33 ms of a 30 fps cap) or a sustained < 18 fps over a 250 ms window
 * enters; exit needs age < 40 ms AND >= 24 fps. A steady 30/48/60 fps cap
 * therefore never enters. */
#define HP_W6_AGE_ENTER_MS   60
#define HP_W6_AGE_EXIT_MS    40
#define HP_W6_FPS_ENTER      18
#define HP_W6_FPS_EXIT       24
#define HP_W6_WINDOW_MS      250
/* Fail-open bound: at most 400 ms of lowered target at a stretch, then
 * 400 ms at the normal target even if the spike persists. */
#define HP_W6_MAX_ACTIVE_MS  400
#define HP_W6_COOLDOWN_MS    400

typedef struct {
    int enabled;
    int init;
    int spike;
    int was_active;
    unsigned long last_present;
    int64_t last_change_ms;
    int64_t win_start_ms;
    unsigned long win_present;
    int fps;                 /* last completed window, -1 = none yet */
    int64_t active_since_ms;
    int64_t cooldown_until_ms;
    /* Telemetry (cumulative; callers log them rate-limited). */
    unsigned long episodes;      /* activations of the lowered target */
    unsigned long suppressed;    /* checks held that old target would pass */
    unsigned long cap_expiries;  /* fail-open cap hits */
} hp_w6_bp_t;

static inline void hp_w6_bp_init(hp_w6_bp_t *s, int enabled)
{
    s->enabled = enabled;
    s->init = 0;
    s->spike = 0;
    s->was_active = 0;
    s->last_present = 0;
    s->last_change_ms = 0;
    s->win_start_ms = 0;
    s->win_present = 0;
    s->fps = -1;
    s->active_since_ms = 0;
    s->cooldown_until_ms = 0;
    s->episodes = 0;
    s->suppressed = 0;
    s->cap_expiries = 0;
}

/*
 * Decide the effective queue target for one mixer/pump check.
 *   now_ms, presents: monotonic time and hp_present_count() sample
 *   queued, target, low: sink queue depth, normal target, low watermark
 *                        (all frames, same units)
 * Writes *eff_target (== target whenever the gate is inactive, so callers
 * keep their exact previous comparison) and returns 1 while the lowered
 * target is in force.
 */
static inline int hp_w6_bp_decide(hp_w6_bp_t *s, int64_t now_ms,
                                  unsigned long presents, int queued,
                                  int target, int low, int *eff_target)
{
    *eff_target = target;
    if (!s->enabled || target <= 0)
        return 0;
    if (!s->init) {
        s->init = 1;
        s->last_present = presents;
        s->last_change_ms = now_ms;
        s->win_start_ms = now_ms;
        s->win_present = presents;
    }
    if (presents != s->last_present) {
        s->last_present = presents;
        s->last_change_ms = now_ms;
    }
    if (now_ms - s->win_start_ms >= HP_W6_WINDOW_MS) {
        int64_t dt = now_ms - s->win_start_ms;
        unsigned long dn = presents >= s->win_present
                               ? presents - s->win_present : 0ul;
        s->fps = dt > 0 ? (int)(dn * 1000ul / (unsigned long)dt) : -1;
        s->win_start_ms = now_ms;
        s->win_present = presents;
    }
    if (presents == 0) {
        /* No frame presented yet (boot/loading): never hold audio work. */
        s->spike = 0;
        s->was_active = 0;
        return 0;
    }

    int64_t age = now_ms - s->last_change_ms;
    if (age < 0) age = 0;
    if (!s->spike) {
        if (age >= HP_W6_AGE_ENTER_MS ||
            (s->fps >= 0 && s->fps < HP_W6_FPS_ENTER))
            s->spike = 1;
    } else if (age < HP_W6_AGE_EXIT_MS &&
               (s->fps < 0 || s->fps >= HP_W6_FPS_EXIT)) {
        s->spike = 0;
    }

    int active = s->spike && now_ms >= s->cooldown_until_ms;
    if (active && !s->was_active) {
        s->active_since_ms = now_ms;
        s->episodes++;
    }
    if (active && now_ms - s->active_since_ms >= HP_W6_MAX_ACTIVE_MS) {
        active = 0;
        s->cooldown_until_ms = now_ms + HP_W6_COOLDOWN_MS;
        s->cap_expiries++;
    }
    s->was_active = active;
    if (!active)
        return 0;

    int eff = target / 2;
    if (eff < low) eff = low;
    if (eff > target) eff = target;
    if (eff < 0) eff = 0;
    *eff_target = eff;
    if (queued >= eff && queued < target)
        s->suppressed++;
    return 1;
}

#endif /* HP_WAVE6_H */
