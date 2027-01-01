/*
 * hp_audio_prio.h - item5: placement/priority of OUR audio threads
 * (XAudio2 mixer in xaudio2.c, WASAPI pump in wasapi.c).
 *
 * Audit that motivated this (0.5.22 log: 142 underruns concentrated in
 * the fps collapse, submit_ovf=0 -- the guest producer was starved,
 * the submit queue never filled):
 *  - The mixer already asked for nice -16, but the setpriority()
 *    result was never checked or logged, so the log cannot prove the
 *    priority actually took on the phone. If the process may only
 *    reach a shallower nice (RLIMIT_NICE / ROM policy), -16 fails
 *    with EPERM and the mixer silently keeps whatever it inherited.
 *  - Neither thread set affinity: both inherit the mask of whichever
 *    guest thread first created the engine/client. Created from
 *    game-main that is the pref=big mask {A76,A76,escape A55}, i.e.
 *    the mixer (and the guest Wwise callbacks it runs) compete
 *    directly with game-main/present-submit on the two big cores;
 *    created from a worker it is the full mask. Nondeterministic.
 *  - The WASAPI pump had no priority request at all.
 *
 * Fix shape (no lock/buffer changes):
 *  - Affinity: w64_thread_affinity_pref(0, role) -- little cluster +
 *    one escape big core, intersected with the process mask, exactly
 *    the placement profiler/memreport/cache-save already use. Audio
 *    work is a 256-frame quantum every 5.33 ms (mixer) / one 10 ms
 *    period (pump); at nice -16 it preempts normal work on a little
 *    core and the escape core prevents trapping if the little cluster
 *    saturates. This takes audio off the pref=big mask: it no
 *    longer deterministically shares BOTH A76s with game-main/
 *    present -- but the escape core is still one A76, so audio
 *    can land there when the little cluster saturates; it does
 *    not "free the A76 pair" outright.
 *    Note: placement runs before w64_audio_sink_open() (same point
 *    where the mixer always set its priority), so an SDL/AAudio
 *    thread spawned by that open inherits the little+escape mask and
 *    the audio nice instead of the creator guest thread's mask.
 *  - Priority: verified ladder. Try the target nice, then step +4
 *    toward -4, stopping at the first success; never request a nice
 *    >= the current one (priority is only ever raised, never
 *    lowered, and a total failure leaves the thread untouched).
 *    Before/after nice are returned for the start log, so the next
 *    phone log proves what actually took.
 *
 * Kill-switches (via debug.re7recomp.env, read once at thread start):
 *  - HP_AUDIO_PRIO=0     exact legacy priority behaviour (mixer:
 *                        unchecked setpriority(-16); pump: none).
 *                        HP_AUDIO_PRIO=1/unset: target -16.
 *                        HP_AUDIO_PRIO=-19..-1: explicit target (A/B).
 *  - HP_AUDIO_AFFINITY=0 no affinity call (inherited mask, legacy).
 *                        HP_AFFINITY=0 also disables, as before.
 *  Both off = previous behaviour plus extra log fields only.
 *
 * Pure parse/ladder logic + a thin apply wrapper so
 * tools/test_audio_prio.c can drive it on the host.
 */
#ifndef HP_AUDIO_PRIO_H
#define HP_AUDIO_PRIO_H

#if !defined(_GNU_SOURCE) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#include <errno.h>
#include <stdlib.h>
#include <sys/resource.h>

/* core.c; declared here too so this header is includable standalone
 * (host test stubs it). Same signature as w64.h. */
void w64_thread_affinity_pref(int big_pref, const char *role);

#define HP_AUDIO_PRIO_DEFAULT (-16) /* THREAD_PRIORITY_AUDIO class */
#define HP_AUDIO_PRIO_MIN     (-19) /* THREAD_PRIORITY_URGENT_AUDIO */
#define HP_AUDIO_PRIO_STEP    4
#define HP_AUDIO_PRIO_FLOOR   (-4)  /* shallowest ladder retry */
/* Sentinel "current nice unknown" (getpriority failed): above every
 * real nice, so the ladder still tries; visible as 20 in logs. */
#define HP_AUDIO_NICE_UNKNOWN 20

/* Parse HP_AUDIO_PRIO. Returns 0 = off (legacy), else target nice. */
static inline int hp_audio_prio_parse(const char *e)
{
    if (!e || !*e)
        return HP_AUDIO_PRIO_DEFAULT;
    char *end = NULL;
    long v = strtol(e, &end, 10);
    if (end == e || *end != '\0')
        return HP_AUDIO_PRIO_DEFAULT; /* garbage: known behaviour */
    if (v == 0)
        return 0;
    if (v > 0)
        return HP_AUDIO_PRIO_DEFAULT; /* "1" = on with default target */
    if (v < HP_AUDIO_PRIO_MIN)
        v = HP_AUDIO_PRIO_MIN;
    return (int)v;
}

/* Parse HP_AUDIO_AFFINITY (same shape as HP_AUDIO_LOOKAHEAD_BP). */
static inline int hp_audio_affinity_parse(const char *e)
{
    return !(e && e[0] == '0' && e[1] == '\0');
}

static inline int hp_audio_prio_target_from_env(void)
{
    return hp_audio_prio_parse(getenv("HP_AUDIO_PRIO"));
}

static inline int hp_audio_affinity_from_env(void)
{
    return hp_audio_affinity_parse(getenv("HP_AUDIO_AFFINITY"));
}
/* HP_XA_MIXER_NICE (opt-in, default 0 = off): explicit nice target for
 * the XAudio2 mixer only, for A/B of the audio priority vs game-main.
 * Log 10117: mixer at -16, above game-main (-12) and workers (-8), on
 * the same cpuset 0xc0. Launcher button exports -6 (below both; Zeze:
 * -8 would only tie with the guest-workers). Negative value clamped to
 * [HP_AUDIO_PRIO_MIN, -1]; anything else = off (use HP_AUDIO_PRIO).
 * HP_AUDIO_PRIO=0 (legacy priority, off) always wins. */
static inline int hp_audio_mixer_nice_override(const char *e)
{
    if (!e || *e != '-')
        return 0;
    char *end = NULL;
    long v = strtol(e, &end, 10);
    if (end == e || *end != '\0' || v >= 0)
        return 0;
    if (v < HP_AUDIO_PRIO_MIN)
        v = HP_AUDIO_PRIO_MIN;
    return (int)v;
}
static inline int hp_audio_mixer_target_from_env(void)
{
    int base = hp_audio_prio_target_from_env();
    if (base == 0)
        return 0; /* HP_AUDIO_PRIO=0: legacy, off */
    int ov = hp_audio_mixer_nice_override(getenv("HP_XA_MIXER_NICE"));
    return ov != 0 ? ov : base;
}

/*
 * Ladder of nice values to try for target: target, target+4, ...
 * while the previous step is still below HP_AUDIO_PRIO_FLOOR.
 * Strictly increasing, all negative. Returns count (0 if target>=0).
 * e.g. -16 -> {-16,-12,-8,-4}; -19 -> {-19,-15,-11,-7,-3};
 *      -8 -> {-8,-4}; -2 -> {-2}.
 */
static inline int hp_audio_prio_ladder(int target, int *out, int cap)
{
    if (target >= 0 || !out || cap <= 0)
        return 0;
    if (target < HP_AUDIO_PRIO_MIN)
        target = HP_AUDIO_PRIO_MIN;
    int n = 0;
    int v = target;
    for (;;) {
        if (n >= cap)
            break;
        out[n++] = v;
        if (v >= HP_AUDIO_PRIO_FLOOR)
            break;
        v += HP_AUDIO_PRIO_STEP;
        if (v >= 0)
            break; /* never retry at normal-or-worse priority */
    }
    return n;
}

static inline int hp_audio_nice_now(void)
{
    errno = 0;
    int v = getpriority(PRIO_PROCESS, 0);
    if (v == -1 && errno != 0)
        return HP_AUDIO_NICE_UNKNOWN;
    return v;
}

typedef struct {
    int before;   /* nice before placement (20 = unknown) */
    int after;    /* nice after placement */
    int target;   /* requested target, 0 = legacy/off */
    int applied;  /* ladder step that succeeded, 0 = none/legacy */
    int err;      /* errno of the last failed attempt, 0 = none */
} hp_audio_prio_result_t;

/* Which nice values apply() will request, in order. allow_lower=0
 * (HP_AUDIO_PRIO ladder): only steps strictly better than `before`,
 * priority is raised, never lowered. allow_lower=1 (exact override,
 * HP_XA_MIXER_NICE): one request for target itself, even when
 * target >= before. The mixer inherits nice -8 and the ladder for -6
 * is {-6,-2}, both >= -8 and skipped, so without this the -6 button
 * would silently leave the mixer at -8 (Zeze, review 16:35). Returns
 * count. Pure, so the host test can drive before=-8 -> -6. */
static inline int hp_audio_prio_steps_for(int target, int before,
                                          int allow_lower, int *out, int cap)
{
    if (target >= 0 || cap <= 0)
        return 0;
    if (target < HP_AUDIO_PRIO_MIN)
        target = HP_AUDIO_PRIO_MIN;
    if (allow_lower) {
        out[0] = target;
        return 1;
    }
    int steps[8];
    int n = hp_audio_prio_ladder(target, steps, 8);
    int k = 0;
    for (int i = 0; i < n && k < cap; i++) {
        if (steps[i] >= before)
            continue; /* already at/better than this step */
        out[k++] = steps[i];
    }
    return k;
}
static inline hp_audio_prio_result_t hp_audio_prio_apply_mode(int target,
                                                              int allow_lower)
{
    hp_audio_prio_result_t r;
    r.before = hp_audio_nice_now();
    r.after = r.before;
    r.target = target;
    r.applied = 0;
    r.err = 0;
    if (target >= 0)
        return r;
    int steps[8];
    int n = hp_audio_prio_steps_for(target, r.before, allow_lower, steps, 8);
    for (int i = 0; i < n; i++) {
        errno = 0;
        if (setpriority(PRIO_PROCESS, 0, steps[i]) == 0) {
            r.applied = steps[i];
            r.err = 0;
            break;
        }
        r.err = errno;
    }
    r.after = hp_audio_nice_now();
    return r;
}
/* Raise own priority toward target via the ladder. Only ever
 * requests nice < current; total failure changes nothing. */
static inline hp_audio_prio_result_t hp_audio_prio_apply(int target)
{
    return hp_audio_prio_apply_mode(target, 0);
}
/* Exact override: one setpriority(target), lowering allowed (increasing
 * the nice value is always permitted). Used only for HP_XA_MIXER_NICE. */
static inline hp_audio_prio_result_t hp_audio_prio_apply_exact(int target)
{
    return hp_audio_prio_apply_mode(target, 1);
}

/*
 * Place one of our audio threads: little+escape affinity (unless
 * affinity_on=0), then priority. target=0 reproduces the exact
 * legacy priority behaviour of the caller: legacy_apply=1 does the
 * old unchecked setpriority(legacy_nice) (mixer), legacy_apply=0
 * does nothing (pump). Before/after nice are read either way so the
 * A/B log proves what the legacy path actually achieved.
 */
static inline hp_audio_prio_result_t hp_audio_thread_place_exact(
    const char *role, int target, int affinity_on,
    int legacy_nice, int legacy_apply);
static inline hp_audio_prio_result_t hp_audio_thread_place(
    const char *role, int target, int affinity_on,
    int legacy_nice, int legacy_apply)
{
    if (affinity_on)
        w64_thread_affinity_pref(0, role);
    if (target != 0)
        return hp_audio_prio_apply(target);
    hp_audio_prio_result_t r;
    r.before = hp_audio_nice_now();
    r.target = 0;
    r.applied = 0;
    r.err = 0;
    if (legacy_apply)
        (void)setpriority(PRIO_PROCESS, 0, legacy_nice);
    r.after = hp_audio_nice_now();
    return r;
}
/* Same placement as hp_audio_thread_place, but target is applied
 * exactly (may lower priority), for HP_XA_MIXER_NICE. */
static inline hp_audio_prio_result_t hp_audio_thread_place_exact(
    const char *role, int target, int affinity_on,
    int legacy_nice, int legacy_apply)
{
    if (affinity_on)
        w64_thread_affinity_pref(0, role);
    if (target != 0)
        return hp_audio_prio_apply_exact(target);
    return hp_audio_thread_place(role, 0, 0, legacy_nice, legacy_apply);
}

#endif /* HP_AUDIO_PRIO_H */
