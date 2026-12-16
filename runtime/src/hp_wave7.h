/*
 * hp_wave7.h - wave7 items 4, 5, 6 (local experiment, off d0bca4c).
 *
 * Item 4 (input poll consolidation): XInputGetState took g_mu, rescanned
 * the 16-button hold latch and copied the pad on EVERY poll, even repeated
 * polls inside one presented frame with no state change in between.
 * hp_w7_input_cache_t is a per-pad snapshot keyed by (present count,
 * generation). The generation is bumped by w64_xinput_set on any real
 * change, so a set between two polls invalidates the snapshot: no added
 * latency, identical buttons/packet semantics. The hold-latch expiry only
 * depends on the present count, so same-present hits return exactly what
 * hold() would. With no presents yet (present==0, host/loading) the key
 * falls back to a 1 ms time window, still generation-invalidated.
 * Keyboard (g_keys plain array, no lock/syscall) and the DirectInput stub
 * (no poll path) need no cache; caching them would only add latency.
 * Kill-switch HP_INPUT_POLL_CACHE=0 restores the previous path exactly.
 *
 * Item 5 (per-thread format buffer + cached getenv): w64_log always ran
 * vsnprintf into a 2 KiB stack buffer, strlen twice, and getenv(
 * "W64_LOGFILE") on every call while unset. Now a non-empty
 * W64_LOGFILE path is cached once seen (a negative lookup/fopen is
 * never cached, so runtime.log opens as soon as it can, exactly like
 * before), the format buffer is __thread (stack fallback on
 * re-entry), strlen runs once. There is deliberately NO env switch
 * that disables/skips w64_log: every call always reaches all sinks
 * (logcat, stderr -> mali_crash_log.txt, W64_LOGFILE -> runtime.log),
 * so diagnostics can never be silently erased. Call-site args of plain
 * w64_log are still evaluated by the caller; W64_LOG_IF /
 * W64_LOG_EVERY (w64.h) skip argument evaluation entirely when the
 * condition/rate says no. Kill-switch HP_LOG_EARLYOUT=0 only restores
 * the previous stack-buffer/getenv-per-call body; it never skips a sink.
 *
 * Item 6 (adaptive aux-worker concurrency): our own auxiliary workers
 * (prefetch fadvise chunks, cache-save pipeline/JIT sync, memreport
 * smaps scan) could all run at once during frame spikes, disputing CPU/
 * memory bandwidth with the game. This is a COUNT limit, distinct from
 * wave2 guest-thread priority, wave5 aux backpressure and the JIT sweep's
 * own backpressure (none recreated): normal cap 4, first spike cap 2,
 * consecutive/sustained spikes cap 1, hysteresis on exit, acquire waits
 * at most max_wait_ms then fails open (work is never dropped or parked
 * indefinitely). Guest threads and audio mixer/pump are never gated.
 * Kill-switch HP_AUX_CONC=0 makes acquire/release no-ops.
 *
 * Pure decision logic + caller-owned state (no globals here) so
 * tools/test_wave7.c can drive it under ASan+UBSan. The single shared
 * gate instance and the extern wrappers live in core.c.
 */
#ifndef HP_WAVE7_H
#define HP_WAVE7_H

#if !defined(_GNU_SOURCE) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* Existing D3D-side present counter; weak so a build without the D3D side
 * reads as "no presents" (fail-open) instead of failing to link. Same
 * pattern as hp_wave6.h; the weak definitions live in xinput.c/user32.c. */
__attribute__((weak)) unsigned long hp_present_count(void);
static inline unsigned long hp_w7_presents(void)
{
    return hp_present_count ? hp_present_count() : 0ul;
}
static inline int64_t hp_w7_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}
static inline int hp_w7_env_on(const char *name)
{
    const char *e = getenv(name);
    return !(e && e[0] == '0' && e[1] == '\0');
}

/* ---------------- item 4: input poll snapshot ---------------- */
typedef struct {
    uint32_t packet;
    uint16_t buttons;            /* post-hold() reported buttons */
    uint8_t lt, rt;
    int16_t lx, ly, rx, ry;
    int connected;
} hp_w7_pad_snap_t;

typedef struct {
    volatile uint32_t seq;       /* seqlock: odd = fill in progress */
    uint32_t gen;                /* generation the snapshot belongs to */
    unsigned long present;       /* present count at fill (0 = none) */
    int64_t fill_ms;
    int valid;
    hp_w7_pad_snap_t snap;
} hp_w7_input_cache_t;

#define HP_W7_INPUT_WINDOW_MS 1  /* fallback window when present==0 */

/* Hit iff snapshot exists, generation unchanged (no set since fill), and
 * either same presented frame, or (no presents) inside the 1 ms window.
 * A present advance always misses: hold-latch expiry is present-driven. */
static inline int hp_w7_input_hit(const hp_w7_input_cache_t *c, uint32_t gen,
                                  unsigned long present, int64_t now_ms)
{
    if (!c->valid || c->gen != gen) return 0;
    if (present != 0 || c->present != 0) return present == c->present;
    return now_ms - c->fill_ms >= 0 && now_ms - c->fill_ms < HP_W7_INPUT_WINDOW_MS;
}
/* Fill is serialised by the caller's pad mutex; readers validate seq. */
static inline void hp_w7_input_fill(hp_w7_input_cache_t *c, uint32_t gen,
                                    unsigned long present, int64_t now_ms,
                                    const hp_w7_pad_snap_t *snap)
{
    __atomic_add_fetch(&c->seq, 1, __ATOMIC_ACQ_REL);   /* odd */
    c->snap = *snap; c->gen = gen; c->present = present;
    c->fill_ms = now_ms; c->valid = 1;
    __atomic_add_fetch(&c->seq, 1, __ATOMIC_RELEASE);   /* even */
}
/* Lock-free read: returns 1 and copies out on a validated hit. Bounded
 * retries; on contention returns 0 and the caller takes the mutex path. */
static inline int hp_w7_input_read(const hp_w7_input_cache_t *c, uint32_t gen,
                                   unsigned long present, int64_t now_ms,
                                   hp_w7_pad_snap_t *out)
{
    for (int tries = 0; tries < 4; tries++) {
        uint32_t s0 = __atomic_load_n(&c->seq, __ATOMIC_ACQUIRE);
        if (s0 & 1u) continue;
        hp_w7_input_cache_t tmp = *c;
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (__atomic_load_n(&c->seq, __ATOMIC_ACQUIRE) != s0) continue;
        if (!hp_w7_input_hit(&tmp, gen, present, now_ms)) return 0;
        *out = tmp.snap;
        return 1;
    }
    return 0;
}

/* ---------------- item 5: log rate limiter ---------------- */
/* No skip-format decision exists: w64_log always formats and always
 * writes every sink (see header). Only the W64_LOG_EVERY rate limiter
 * lives here: fire on calls 0, n, 2n, ... (n>=1). */
static inline int hp_w7_log_every_fire(uint64_t call_index, uint64_t n)
{
    return n <= 1 || (call_index % n) == 0;
}

/* ---------------- item 6: adaptive aux concurrency ---------------- */
#define HP_W7_CONC_CAP_NORMAL   4
#define HP_W7_CONC_CAP_SPIKE    2
#define HP_W7_CONC_CAP_HARD     1
#define HP_W7_AGE_ENTER_MS      60   /* present age = hitch past 30 fps */
#define HP_W7_AGE_EXIT_MS       40
#define HP_W7_FPS_ENTER         18
#define HP_W7_FPS_EXIT          24
#define HP_W7_WINDOW_MS         250
#define HP_W7_PAUSED_AGE_MS     2000 /* stall this long = paused/loading */
#define HP_W7_CONSEC_WINDOW_MS  5000
#define HP_W7_SUSTAINED_MS      500

typedef struct {
    /* spike detector */
    unsigned long last_present;
    int64_t last_change_ms;
    unsigned long win_present;
    int64_t win_ms;
    int in_spike;
    int64_t spike_since_ms;
    int64_t last_entry_ms;
    int entries_in_window;
    int cap;
    /* gate */
    pthread_mutex_t mu;
    pthread_cond_t cv;
    int active;
    uint64_t acquires, waits, bypasses, cap_transitions;
} hp_w7_conc_t;

static inline void hp_w7_conc_init(hp_w7_conc_t *g)
{
    memset(g, 0, sizeof *g);
    pthread_mutex_init(&g->mu, NULL);
    pthread_cond_init(&g->cv, NULL);
    g->cap = HP_W7_CONC_CAP_NORMAL;
    g->last_entry_ms = -HP_W7_CONSEC_WINDOW_MS - 1;
}

/* Pure cap update from a (presents, now) sample. Caller holds g->mu.
 * Returns the (possibly unchanged) cap. Fail-open: no presents yet, or a
 * stall so long it must be pause/loading, keeps/restores the normal cap. */
static inline int hp_w7_conc_sample(hp_w7_conc_t *g, unsigned long present, int64_t now_ms)
{
    if (present == 0) { g->in_spike = 0; g->cap = HP_W7_CONC_CAP_NORMAL; return g->cap; }
    if (present != g->last_present) { g->last_present = present; g->last_change_ms = now_ms; }
    if (g->win_ms == 0 || now_ms - g->win_ms >= HP_W7_WINDOW_MS) {
        g->win_present = present; g->win_ms = now_ms;
    }
    int64_t age = now_ms - g->last_change_ms;
    int64_t win = now_ms - g->win_ms;
    long fps = win > 0 ? (long)((present - g->win_present) * 1000ul / (unsigned long)win) : 999;
    if (age >= HP_W7_PAUSED_AGE_MS) {           /* paused/loading: fail open */
        g->in_spike = 0; g->entries_in_window = 0;
        if (g->cap != HP_W7_CONC_CAP_NORMAL) { g->cap = HP_W7_CONC_CAP_NORMAL; g->cap_transitions++; }
        return g->cap;
    }
    if (!g->in_spike) {
        if (age >= HP_W7_AGE_ENTER_MS || (win >= HP_W7_WINDOW_MS / 2 && fps < HP_W7_FPS_ENTER)) {
            g->in_spike = 1; g->spike_since_ms = now_ms;
            if (now_ms - g->last_entry_ms <= HP_W7_CONSEC_WINDOW_MS) g->entries_in_window++;
            else g->entries_in_window = 1;
            g->last_entry_ms = now_ms;
        }
    } else if (age < HP_W7_AGE_EXIT_MS && fps >= HP_W7_FPS_EXIT) {
        g->in_spike = 0;                        /* hysteresis exit */
    }
    int want = HP_W7_CONC_CAP_NORMAL;
    if (g->in_spike)
        want = (g->entries_in_window >= 2 || now_ms - g->spike_since_ms >= HP_W7_SUSTAINED_MS)
                   ? HP_W7_CONC_CAP_HARD : HP_W7_CONC_CAP_SPIKE;
    if (want != g->cap) { g->cap = want; g->cap_transitions++; }
    return g->cap;
}

/* Acquire one aux slot. Waits at most max_wait_ms for active<cap, then
 * fails open (proceeds, counted as bypass). Always paired with release.
 * Returns 1 if it waited/bypassed (telemetry), else 0. */
static inline int hp_w7_conc_acquire(hp_w7_conc_t *g, unsigned long present,
                                     int64_t now_ms, int max_wait_ms)
{
    pthread_mutex_lock(&g->mu);
    hp_w7_conc_sample(g, present, now_ms);
    g->acquires++;
    int waited = 0;
    if (g->active >= g->cap && max_wait_ms > 0) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec += max_wait_ms / 1000;
        ts.tv_nsec += (long)(max_wait_ms % 1000) * 1000000L;
        if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
        g->waits++; waited = 1;
        while (g->active >= g->cap) {
            if (pthread_cond_timedwait(&g->cv, &g->mu, &ts) != 0) break;
        }
        if (g->active >= g->cap) g->bypasses++;  /* fail open */
    } else if (g->active >= g->cap) {
        g->bypasses++; waited = 1;
    }
    g->active++;
    pthread_mutex_unlock(&g->mu);
    return waited;
}
static inline void hp_w7_conc_release(hp_w7_conc_t *g)
{
    pthread_mutex_lock(&g->mu);
    if (g->active > 0) g->active--;
    pthread_cond_broadcast(&g->cv);
    pthread_mutex_unlock(&g->mu);
}

/* Shared gate wrappers (core.c owns the instance). Declared here so
 * prefetch.c/android_main.c/memreport.c share one declaration. */
void hp_aux_conc_acquire(const char *what, int max_wait_ms);
void hp_aux_conc_release(const char *what);

#endif /* HP_WAVE7_H */
