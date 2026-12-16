/*
 * hp_wave9.h - wave9 items 6+7: adaptive spacing of OUR non-critical
 * telemetry, and fixed diagnostic ring buffers.
 *
 * Item 6 (HP_TELEM_ADAPT=0 disables, default on): during dt spikes
 * (present thread, gfx/hp_d3d11.cpp) or thermal pressure (main process,
 * runtime/src/hp_wave9.c fed by android_main.c nativeThermalEvent),
 * secondary telemetry emission/collection is spaced out with hysteresis
 * and a hard cap, then returns to normal outside the peak. Counters are
 * never dropped: buckets/totals keep accumulating while emission is
 * deferred, and the deferred counts are printed on the next line.
 *
 * This header is pure logic (time is injected by the caller) so the
 * harness in tools/test_wave9.c can prove the state machines on host.
 * It is included from C (runtime) and C++ (DXVK plugin); the two sides
 * are separate .so files with separate instances, sharing only the env
 * flag names. No guest state, no swapchain/resolution, no crash path:
 * w64_log itself and the mali_crash_log.txt sink are never spaced,
 * queued or skipped -- only the specific telemetry call sites that opt
 * in here emit less often.
 *
 * Item 7 (HP_DIAG_RING=0 disables, default on): fixed-capacity rings
 * for the diagnostic dt window and pending spike records. No allocation
 * after init, overwrite-oldest with a cumulative overwritten counter
 * (never silent), mutex-guarded so producers/consumers on different
 * threads are safe.
 */
#pragma once
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Env kill-switch: default ON, "<name>=0" (or empty) is OFF. Callers
 * cache the result at first use (existing HP_* pattern in this tree):
 * getenv is not safe against a concurrent setenv, so this must not be
 * called per frame. */
static inline int hp_w9_env_on(const char *name)
{
    const char *e = getenv(name);
    return !(e && (!*e || atoi(e) == 0));
}

/* ---- item 6a: thermal spacing state (main process) -------------------
 * Android thermal status: 0 none, 1 light, 2 moderate, 3 severe,
 * 4 critical, 5 emergency, 6 shutdown. Level rises immediately with
 * status (heat protection is not delayed) and falls only one step per
 * HP_W9_THERMAL_GOOD_MS of sustained status <= light: that asymmetry
 * is the hysteresis, so a status flapping around moderate does not
 * flap the telemetry period. Multiplier is capped at 8x. */
#define HP_W9_THERMAL_GOOD_MS 10000ull
#define HP_W9_TELEM_MULT_CAP 8

typedef struct {
    int level;              /* 0..3 -> multiplier 1,2,4,8 */
    int status;             /* last status seen, -1 = none yet */
    uint64_t good_since_ms; /* when status last became <= light, 0 = not good */
    uint64_t transitions;   /* level changes, cumulative */
} hp_w9_thermal_t;

static inline int hp_w9_thermal_target_level(int status)
{
    if (status <= 1) return 0;
    if (status == 2) return 1;
    if (status == 3) return 2;
    return 3;
}

static inline void hp_w9_thermal_state_note(hp_w9_thermal_t *t, int status, uint64_t now_ms)
{
    if (status < 0 || status > 6) return; /* unknown: keep last known state */
    t->status = status;
    int target = hp_w9_thermal_target_level(status);
    if (target > t->level) {
        t->level = target;
        t->transitions++;
        t->good_since_ms = 0;
    } else if (status <= 1) {
        if (!t->good_since_ms) t->good_since_ms = now_ms ? now_ms : 1;
    } else {
        /* Still warm (moderate+): any good streak is broken, level holds. */
        t->good_since_ms = 0;
    }
}

/* Current multiplier, applying earned step-downs. Mutates t: callers
 * serialize (hp_wave9.c holds a mutex). */
static inline int hp_w9_thermal_state_mult(hp_w9_thermal_t *t, uint64_t now_ms)
{
    while (t->level > 0 && t->good_since_ms &&
           now_ms >= t->good_since_ms + HP_W9_THERMAL_GOOD_MS) {
        t->level--;
        t->transitions++;
        /* Next step needs its own full good interval. */
        t->good_since_ms += HP_W9_THERMAL_GOOD_MS;
        if (t->level == 0) t->good_since_ms = 0;
    }
    int mult = 1 << t->level;
    return mult > HP_W9_TELEM_MULT_CAP ? HP_W9_TELEM_MULT_CAP : mult;
}

/* ---- item 6b: dt-spike deferral of the [stutter] summary -------------
 * Evaluated once per completed 150-frame chunk on the present thread.
 * Enter deferral when the chunk's worst dt >= 80 ms; stay deferred
 * while chunk worst dt is in the 45..80 ms hysteresis band; emit as
 * soon as a chunk is good (< 45 ms). Hard caps, whichever hits first:
 * 600 frames or 10 s of window age -- so a collapse (150f already
 * taking > 10 s) emits immediately and never defers at all, and a
 * deferred summary is at most ~10 s late. Buckets/gp/cp/sp counters
 * accumulate across the whole extended window; nothing is reset until
 * emission. */
#define HP_W9_DEFER_ENTER_MS 80.0f
#define HP_W9_DEFER_EXIT_MS 45.0f
#define HP_W9_DEFER_MAX_FRAMES 600u
#define HP_W9_DEFER_MAX_MS 10000ull

typedef struct {
    int deferring;
    unsigned defer_chunks;    /* chunks deferred in the current window */
    uint64_t window_start_ms; /* set by hp_w9_defer_window_begin */
    uint64_t deferred_total;  /* cumulative deferred chunks (session) */
    uint64_t emitted_total;   /* cumulative emitted windows (session) */
} hp_w9_defer_t;

static inline void hp_w9_defer_window_begin(hp_w9_defer_t *d, uint64_t now_ms)
{
    d->deferring = 0;
    d->defer_chunks = 0;
    d->window_start_ms = now_ms;
}

/* Returns 1 = emit now, 0 = defer this chunk. */
static inline int hp_w9_defer_decide(hp_w9_defer_t *d, float chunk_max_ms,
                                     unsigned window_frames, uint64_t now_ms)
{
    uint64_t age_ms = now_ms >= d->window_start_ms ? now_ms - d->window_start_ms : 0;
    int capped = window_frames >= HP_W9_DEFER_MAX_FRAMES || age_ms >= HP_W9_DEFER_MAX_MS;
    if (!d->deferring) {
        if (chunk_max_ms >= HP_W9_DEFER_ENTER_MS && !capped) {
            d->deferring = 1;
            d->defer_chunks = 1;
            d->deferred_total++;
            return 0;
        }
        d->emitted_total++;
        return 1;
    }
    if (capped || chunk_max_ms < HP_W9_DEFER_EXIT_MS) {
        d->deferring = 0;
        d->emitted_total++;
        return 1;
    }
    d->defer_chunks++;
    d->deferred_total++;
    return 0;
}

/* Percentile index matching the pre-wave9 fixed indices at n=150
 * (p50 -> 75, p95 -> 142, p99 -> 148) and scaling with window size. */
static inline unsigned hp_w9_percentile_idx(unsigned n, unsigned pct)
{
    if (!n) return 0;
    unsigned idx = (unsigned)(((uint64_t)pct * n) / 100u);
    return idx >= n ? n - 1 : idx;
}

/* ---- rate limiter for wave9's own telemetry lines -------------------- */
typedef struct {
    uint64_t last_ms;
    uint64_t suppressed; /* lines held back since the last emitted one */
    int emitted_once;
} hp_w9_ratelimit_t;

/* Returns 1 when a line may be emitted now; *suppressed_out (if given)
 * receives how many were held back since the previous emission, so the
 * count is reported instead of lost. */
static inline int hp_w9_ratelimit_allow(hp_w9_ratelimit_t *r, uint64_t now_ms,
                                        uint64_t interval_ms, uint64_t *suppressed_out)
{
    if (r->emitted_once && now_ms >= r->last_ms && now_ms - r->last_ms < interval_ms) {
        r->suppressed++;
        return 0;
    }
    if (suppressed_out) *suppressed_out = r->suppressed;
    r->suppressed = 0;
    r->last_ms = now_ms;
    r->emitted_once = 1;
    return 1;
}

/* ---- item 7: fixed diagnostic rings ---------------------------------- */
/* dt window ring: exactly one maximum deferred window (600 frames). */
#define HP_W9_DT_RING_CAP 600u
typedef struct {
    pthread_mutex_t mu;
    float v[HP_W9_DT_RING_CAP];
    unsigned head;        /* next write slot */
    unsigned count;       /* valid entries, <= CAP */
    uint64_t total;       /* pushes, cumulative */
    uint64_t overwritten; /* entries lost to overwrite-oldest, cumulative */
} hp_w9_dt_ring_t;

static inline void hp_w9_dt_ring_init(hp_w9_dt_ring_t *r)
{
    memset(r, 0, sizeof *r);
    pthread_mutex_init(&r->mu, NULL);
}

static inline void hp_w9_dt_ring_push(hp_w9_dt_ring_t *r, float dt_ms)
{
    pthread_mutex_lock(&r->mu);
    r->v[r->head] = dt_ms;
    r->head = (r->head + 1u) % HP_W9_DT_RING_CAP;
    if (r->count < HP_W9_DT_RING_CAP) r->count++;
    else r->overwritten++;
    r->total++;
    pthread_mutex_unlock(&r->mu);
}

/* Copy oldest -> newest into out (at most cap entries; if the ring
 * holds more than cap, the newest cap entries). Returns entries copied. */
static inline unsigned hp_w9_dt_ring_snapshot(hp_w9_dt_ring_t *r, float *out, unsigned cap)
{
    pthread_mutex_lock(&r->mu);
    unsigned n = r->count < cap ? r->count : cap;
    unsigned start = (r->head + HP_W9_DT_RING_CAP - n) % HP_W9_DT_RING_CAP;
    for (unsigned i = 0; i < n; i++)
        out[i] = r->v[(start + i) % HP_W9_DT_RING_CAP];
    pthread_mutex_unlock(&r->mu);
    return n;
}

/* Empty the ring for the next window; total/overwritten stay cumulative
 * so a caller can diff them across windows. */
static inline void hp_w9_dt_ring_clear(hp_w9_dt_ring_t *r)
{
    pthread_mutex_lock(&r->mu);
    r->head = 0;
    r->count = 0;
    pthread_mutex_unlock(&r->mu);
}

/* Pending spike records: bounded retention while a summary is deferred.
 * 64 records is far beyond one 10 s deferral cap at dt >= 250 ms
 * (at most ~40 such frames), so overwrite should not happen in the
 * intended use; if it does, it is counted and reported, never silent. */
#define HP_W9_SPIKE_RING_CAP 64u
typedef struct {
    uint64_t frame;
    float dt_ms;
    float pres_ms;
    unsigned sync;
    uint32_t gp_n, cp_n, sp_n;
    uint64_t gp_us, cp_us, sp_us;
} hp_w9_spike_t;

typedef struct {
    pthread_mutex_t mu;
    hp_w9_spike_t v[HP_W9_SPIKE_RING_CAP];
    unsigned head;
    unsigned count;
    uint64_t total;
    uint64_t overwritten;
} hp_w9_spike_ring_t;

static inline void hp_w9_spike_ring_init(hp_w9_spike_ring_t *r)
{
    memset(r, 0, sizeof *r);
    pthread_mutex_init(&r->mu, NULL);
}

static inline void hp_w9_spike_ring_push(hp_w9_spike_ring_t *r, const hp_w9_spike_t *s)
{
    pthread_mutex_lock(&r->mu);
    r->v[r->head] = *s;
    r->head = (r->head + 1u) % HP_W9_SPIKE_RING_CAP;
    if (r->count < HP_W9_SPIKE_RING_CAP) r->count++;
    else r->overwritten++;
    r->total++;
    pthread_mutex_unlock(&r->mu);
}

/* Drain oldest -> newest into out and empty the ring.
 * Returns records copied; *overwritten_out gets the cumulative count. */
static inline unsigned hp_w9_spike_ring_drain(hp_w9_spike_ring_t *r, hp_w9_spike_t *out,
                                              unsigned cap, uint64_t *overwritten_out)
{
    pthread_mutex_lock(&r->mu);
    unsigned n = r->count < cap ? r->count : cap;
    unsigned start = (r->head + HP_W9_SPIKE_RING_CAP - n) % HP_W9_SPIKE_RING_CAP;
    for (unsigned i = 0; i < n; i++)
        out[i] = r->v[(start + i) % HP_W9_SPIKE_RING_CAP];
    if (overwritten_out) *overwritten_out = r->overwritten;
    r->head = 0;
    r->count = 0;
    pthread_mutex_unlock(&r->mu);
    return n;
}

#ifdef __cplusplus
} /* extern "C" */
#endif
