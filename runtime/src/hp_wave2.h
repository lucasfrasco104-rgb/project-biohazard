/*
 * hp_wave2.h - pure decision logic for wave2 items 6 and 8.
 *
 * Item 6 (dynamic worker priority): a small state machine fed by the
 * existing ~2 s phase signal (presents + paused, same feed the JIT
 * precompile duty-cycle already gets from cache_save_thread; no new
 * polling thread). It decides WHEN guest worker threads are demoted
 * (nice raised) so game-main / present-submit keep CPU headroom under
 * sustained slow frames, and when they are restored exactly. The
 * machine itself touches no threads: k32_sync.c owns the registry and
 * the setpriority() calls, so this header is host-testable as-is
 * (tools/test_wave2.c).
 *
 * DEFAULT CHANGED (0.5.22 phone log): demotion is OFF by default.
 * That log showed 25 RE Engine workers demoted (slow_frame,
 * demoted_total_ms=44080) while fps fell 20 -> 5.6-8.1 with
 * cpu_other=80.2%: game-main spin/waits synchronously on those
 * workers at frame end, so raising their nice is a priority
 * inversion, not headroom. The default mode is therefore
 * protect-only (registry + base-nice restore + protected
 * game-main/present-submit, no demotion); HP_DYNPRIO=1 re-enables
 * demotion for bisect only, HP_DYNPRIO=0 disables the registry
 * entirely (pre-wave2 behaviour). See hp_dynp_parse_mode().
 *
 * Item 8 (idle polling): slice/backoff arithmetic for waits that used
 * to re-check unchanged state on a fixed short timer.
 *
 * Nothing here knows about resolution, swapchain, DXVK config or the
 * game binary.
 */
#ifndef HP_WAVE2_H
#define HP_WAVE2_H

#include <stdint.h>

/* ---------------------------------------------------------- item 6 -- */
/* Engage only in real gameplay: before this many presents the game is
 * still in menu/loading, where slow presents are the loading itself
 * and demoting the workers doing that loading would slow it down. */
#define HP_DYNP_MIN_PRESENTS   1800ull
#define HP_DYNP_SLOW_FPS_X10   200   /* < 20.0 fps: slow frame regime   */
#define HP_DYNP_FAST_FPS_X10   230   /* >= 23.0 fps: recovered (hyst.)  */
#define HP_DYNP_SLOW_MS        3000  /* slow must sustain this long     */
#define HP_DYNP_FAST_MS        2000  /* recovery must sustain this long */
/* fps is measured over the interval ENDING at a sample, so the first
 * slow/fast sample already proves that interval was slow/fast: credit
 * it to the sustain timer instead of starting the timer at the sample
 * (which silently added one whole feed period, ~2 s, to both the
 * engage and the release delay). Credit is capped at the nominal feed
 * period so a stalled feed cannot manufacture a long sustain out of
 * one averaged sample. */
#define HP_DYNP_SAMPLE_CREDIT_MS 2000
#define HP_DYNP_MAX_DEMOTE_MS  12000 /* anti-starvation: relief after   */
#define HP_DYNP_RELIEF_MS      4000  /* relief window at base priority  */
#define HP_DYNP_NICE_CAP       12    /* never demote past this nice     */
#define HP_DYNP_DELTA_DEFAULT  5

/* HP_DYNPRIO mode. Unset/empty = PROTECT (demote OFF, the default
 * since the 0.5.22 log); explicit non-zero = DEMOTE (bisect only,
 * the old behaviour); explicit 0 / non-numeric = OFF (no registry,
 * exact pre-wave2 SetThreadPriority-only behaviour). */
enum hp_dynp_mode {
    HP_DYNP_MODE_OFF = 0,     /* no registry, no protection marking    */
    HP_DYNP_MODE_PROTECT,     /* registry/restore/protect, NO demotion */
    HP_DYNP_MODE_DEMOTE       /* old demoting behaviour (bisect)       */
};
static inline int hp_dynp_parse_mode(const char *e)
{
    if (!e || !*e) return HP_DYNP_MODE_PROTECT;
    const char *p = e;
    int neg = 0, any_digit = 0;
    long v = 0;
    while (*p == ' ' || *p == '\t') p++;
    if (*p == '-' || *p == '+') { neg = (*p == '-'); p++; }
    for (; *p >= '0' && *p <= '9'; p++) {
        any_digit = 1;
        if (v < 1000000) v = v * 10 + (*p - '0');
    }
    if (!any_digit) return HP_DYNP_MODE_OFF;   /* atoi()==0, as before */
    if (neg) v = -v;
    return v != 0 ? HP_DYNP_MODE_DEMOTE : HP_DYNP_MODE_OFF;
}

enum hp_dynp_action {
    HP_DYNP_NONE = 0,     /* keep current applied priorities          */
    HP_DYNP_DEMOTE,       /* apply demoted nice to eligible workers   */
    HP_DYNP_RESTORE       /* restore every worker to its base nice    */
};
enum hp_dynp_reason {
    HP_DYNP_R_NONE = 0,
    HP_DYNP_R_SLOW_FRAME,   /* sustained slow fps -> demote           */
    HP_DYNP_R_RELIEF_END,   /* relief over, still slow -> demote      */
    HP_DYNP_R_RELIEF,       /* demote ceiling hit -> relief restore   */
    HP_DYNP_R_FPS_RECOVERED,
    HP_DYNP_R_PAUSED,       /* backgrounded / paused -> restore       */
    HP_DYNP_R_PREGAME,      /* before MIN_PRESENTS -> restore/never   */
    HP_DYNP_R_RESET         /* present counter went backwards         */
};
enum hp_dynp_state {
    HP_DYNP_OFF = 0,      /* base priorities applied                  */
    HP_DYNP_DEMOTED,      /* demoted priorities applied               */
    HP_DYNP_RELIEF        /* restored, relief window running          */
};

typedef struct {
    int      state;          /* enum hp_dynp_state                    */
    int      have_sample;
    uint64_t last_presents;
    uint64_t last_ms;
    uint64_t slow_since_ms;  /* 0 = not currently slow                */
    uint64_t fast_since_ms;  /* 0 = not currently fast                */
    uint64_t demoted_since_ms;
    uint64_t relief_until_ms;
    uint32_t fps_x10;        /* last computed fps * 10 (telemetry)    */
    uint64_t demotes, reliefs, restores;
    uint64_t demoted_total_ms;
} hp_dynp_t;

static inline void hp_dynp_init(hp_dynp_t *m)
{
    m->state = HP_DYNP_OFF;
    m->have_sample = 0;
    m->last_presents = 0;
    m->last_ms = 0;
    m->slow_since_ms = 0;
    m->fast_since_ms = 0;
    m->demoted_since_ms = 0;
    m->relief_until_ms = 0;
    m->fps_x10 = 0;
    m->demotes = m->reliefs = m->restores = 0;
    m->demoted_total_ms = 0;
}

/* Nice value to apply to one worker while demoted, or -1000 when the
 * worker is protected: a base nice < 0 means the game explicitly asked
 * for above-normal/highest/time-critical (audio/render critical path)
 * and wave2 never overrides that. Base >= 0 (normal/below/idle) is
 * demoted by delta, capped so CFS still gives the worker a real share
 * (nice 12 ~= 1/8 the weight of nice 0; never near nice 19). */
#define HP_DYNP_PROTECTED (-1000)
static inline int hp_dynp_target_nice(int base_nice, int delta)
{
    if (base_nice < 0) return HP_DYNP_PROTECTED;
    if (delta < 1) delta = 1;
    if (delta > 8) delta = 8;
    int t = base_nice + delta;
    if (t > HP_DYNP_NICE_CAP) t = HP_DYNP_NICE_CAP;
    if (t < base_nice) t = base_nice;   /* already past cap: unchanged */
    return t;
}

static inline int hp_dynp_restore(hp_dynp_t *m, uint64_t now_ms,
                                  int reason, int *reason_out)
{
    if (m->state == HP_DYNP_DEMOTED && now_ms > m->demoted_since_ms)
        m->demoted_total_ms += now_ms - m->demoted_since_ms;
    m->state = HP_DYNP_OFF;
    m->slow_since_ms = 0;
    m->fast_since_ms = 0;
    m->restores++;
    if (reason_out) *reason_out = reason;
    return HP_DYNP_RESTORE;
}

/* Feed one phase sample. Returns the action the caller must apply
 * (exactly once per transition; NONE otherwise). Samples are expected
 * ~2 s apart but any cadence works: all thresholds are time-based. */
static inline int hp_dynp_note(hp_dynp_t *m, uint64_t now_ms,
                               uint64_t presents, int paused,
                               int *reason_out)
{
    if (reason_out) *reason_out = HP_DYNP_R_NONE;
    if (!m->have_sample) {
        m->have_sample = 1;
        m->last_presents = presents;
        m->last_ms = now_ms;
        return HP_DYNP_NONE;
    }
    if (presents < m->last_presents) {          /* counter reset */
        m->last_presents = presents;
        m->last_ms = now_ms;
        m->fps_x10 = 0;
        if (m->state != HP_DYNP_OFF)
            return hp_dynp_restore(m, now_ms, HP_DYNP_R_RESET, reason_out);
        m->slow_since_ms = 0;
        m->fast_since_ms = 0;
        return HP_DYNP_NONE;
    }
    uint64_t dt = now_ms > m->last_ms ? now_ms - m->last_ms : 0;
    uint64_t dp = presents - m->last_presents;
    m->last_presents = presents;
    m->last_ms = now_ms;
    if (dt == 0) return HP_DYNP_NONE;
    m->fps_x10 = (uint32_t)((dp * 10000ull + dt / 2) / dt);

    if (paused || presents < HP_DYNP_MIN_PRESENTS) {
        if (m->state != HP_DYNP_OFF)
            return hp_dynp_restore(m, now_ms,
                                   paused ? HP_DYNP_R_PAUSED
                                          : HP_DYNP_R_PREGAME,
                                   reason_out);
        m->slow_since_ms = 0;
        m->fast_since_ms = 0;
        return HP_DYNP_NONE;
    }

    int slow = m->fps_x10 < HP_DYNP_SLOW_FPS_X10;
    int fast = m->fps_x10 >= HP_DYNP_FAST_FPS_X10;
    uint64_t credit = dt < HP_DYNP_SAMPLE_CREDIT_MS
                          ? dt : HP_DYNP_SAMPLE_CREDIT_MS;
    uint64_t since = now_ms > credit ? now_ms - credit : 1;
    if (slow) { if (!m->slow_since_ms) m->slow_since_ms = since; }
    else m->slow_since_ms = 0;
    if (fast) { if (!m->fast_since_ms) m->fast_since_ms = since; }
    else m->fast_since_ms = 0;

    switch (m->state) {
    case HP_DYNP_OFF:
        if (slow && m->slow_since_ms &&
            now_ms - m->slow_since_ms >= HP_DYNP_SLOW_MS) {
            m->state = HP_DYNP_DEMOTED;
            m->demoted_since_ms = now_ms;
            m->demotes++;
            if (reason_out) *reason_out = HP_DYNP_R_SLOW_FRAME;
            return HP_DYNP_DEMOTE;
        }
        return HP_DYNP_NONE;
    case HP_DYNP_DEMOTED:
        if (fast && m->fast_since_ms &&
            now_ms - m->fast_since_ms >= HP_DYNP_FAST_MS)
            return hp_dynp_restore(m, now_ms, HP_DYNP_R_FPS_RECOVERED,
                                   reason_out);
        if (now_ms - m->demoted_since_ms >= HP_DYNP_MAX_DEMOTE_MS) {
            /* Anti-starvation relief: workers get their base priority
             * back for a bounded window even if frames stay slow, so
             * loading/streaming work the main thread waits on can
             * always make progress at full rate periodically. */
            m->demoted_total_ms += now_ms - m->demoted_since_ms;
            m->state = HP_DYNP_RELIEF;
            m->relief_until_ms = now_ms + HP_DYNP_RELIEF_MS;
            m->reliefs++;
            if (reason_out) *reason_out = HP_DYNP_R_RELIEF;
            return HP_DYNP_RESTORE;
        }
        return HP_DYNP_NONE;
    case HP_DYNP_RELIEF:
        if (fast && m->fast_since_ms &&
            now_ms - m->fast_since_ms >= HP_DYNP_FAST_MS) {
            m->state = HP_DYNP_OFF;   /* already restored: no action */
            m->slow_since_ms = 0;
            m->fast_since_ms = 0;
            return HP_DYNP_NONE;
        }
        if (now_ms >= m->relief_until_ms) {
            if (slow) {
                m->state = HP_DYNP_DEMOTED;
                m->demoted_since_ms = now_ms;
                m->demotes++;
                if (reason_out) *reason_out = HP_DYNP_R_RELIEF_END;
                return HP_DYNP_DEMOTE;
            }
            m->state = HP_DYNP_OFF;   /* hysteresis band: stay restored */
            return HP_DYNP_NONE;
        }
        return HP_DYNP_NONE;
    }
    return HP_DYNP_NONE;
}

static inline const char *hp_dynp_reason_str(int reason)
{
    switch (reason) {
    case HP_DYNP_R_SLOW_FRAME:    return "slow_frame";
    case HP_DYNP_R_RELIEF_END:    return "relief_end";
    case HP_DYNP_R_RELIEF:        return "relief";
    case HP_DYNP_R_FPS_RECOVERED: return "fps_recovered";
    case HP_DYNP_R_PAUSED:        return "paused";
    case HP_DYNP_R_PREGAME:       return "pregame";
    case HP_DYNP_R_RESET:         return "reset";
    default:                      return "none";
    }
}

/* ---------------------------------------------------------- item 8 -- */
/* Exponential backoff for a repeated check that keeps finding no
 * state change: double the sleep slice up to a cap; any observed
 * change resets to the minimum. Pure arithmetic, caller sleeps. */
static inline uint32_t hp_poll_next_ms(uint32_t cur_ms, int changed,
                                       uint32_t min_ms, uint32_t max_ms)
{
    if (changed || cur_ms < min_ms) return min_ms;
    uint32_t next = cur_ms * 2u;
    if (next < cur_ms || next > max_ms) next = max_ms;
    return next;
}

/* Wait slice for a message-queue wait (GetMessage / MsgWait with no
 * handles): wake on broadcast (post/quit/timer-set all broadcast), so
 * the slice only has to cover (a) the caller's own deadline, (b) the
 * next WM_TIMER due time, which only the waiting UI thread generates,
 * and (c) a host input pump that only produces messages when called.
 * With none of those pending, a long heartbeat slice is enough; the
 * old fixed 5 ms UI slice woke ~200x/s to find an empty queue.
 *   remaining_ms: caller deadline, UINT32_MAX = infinite
 *   timer_due_in_ms: ms until next WM_TIMER, UINT32_MAX = no timer
 *   pump_ms: required pump cadence, 0 = no host pump
 * Returns a slice in [1, cap_ms], never past the deadline/timer. */
static inline uint32_t hp_idle_slice_ms(uint32_t remaining_ms,
                                        uint32_t timer_due_in_ms,
                                        uint32_t pump_ms,
                                        uint32_t cap_ms)
{
    uint32_t slice = cap_ms;
    if (remaining_ms < slice) slice = remaining_ms;
    if (timer_due_in_ms < slice) slice = timer_due_in_ms;
    if (pump_ms && pump_ms < slice) slice = pump_ms;
    if (slice < 1) slice = 1;
    return slice;
}

#endif /* HP_WAVE2_H */
