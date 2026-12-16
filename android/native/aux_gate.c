/*
 * aux_gate.c - see aux_gate.h (wave5 items 3 + 6).
 *
 * Spike signal: hp_present_count() sampled by whoever evaluates the
 * gate. A rate is only computed over windows of >=400 ms; between
 * windows the last computed rate stands. Presents == 0 (boot, before
 * the first frame) or no rate yet means "unknown" and never holds -
 * prefetch during driver/DXVK load must not be deferred by the very
 * absence of frames it is trying to speed up. A stalled present count
 * after frames have flowed (loading screen, collapse) reads as ~0 fps
 * and does hold, bounded by the caller's ceiling.
 *
 * Thermal signal: headroom milli-units pushed from Java. Enter at
 * HP_THERMAL_AUX_HEADROOM_MILLI (default 850), exit 100 milli below
 * the entry point. If Java stops feeding (activity gone, API < 30,
 * NaN), the hold fails open after HP_THERMAL_AUX_STALE_MS (default
 * 90 s; the Java poll runs every 15 s).
 */
#define _GNU_SOURCE
#include "aux_gate.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* Provided by runtime/src/native_call.c (present counter) and
 * runtime/src/core.c (logger). Declared here, not redefined; the
 * signatures must match those translation units exactly. */
unsigned long hp_present_count(void);
void w64_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

#define AUX_SLICE_MS 50ull
#define AUX_FPS_WINDOW_MS 400ull
#define AUX_TRANSITION_LOG_MIN_MS 5000ull
#define AUX_SUMMARY_LOG_MIN_MS 30000ull

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_once_t g_once = PTHREAD_ONCE_INIT;

static int g_spike_enabled = 1;
static int g_thermal_enabled = 1;
static int g_spike_enter_fps = 12;    /* HP_AUX_SPIKE_FPS */
static int g_thermal_enter_milli = 850; /* HP_THERMAL_AUX_HEADROOM_MILLI */
static uint64_t g_thermal_stale_ms = 90000; /* HP_THERMAL_AUX_STALE_MS */

/* Spike state (under g_mu). */
static unsigned long g_sample_presents;
static uint64_t g_sample_ms;
static int g_fps = -1; /* last computed rate, -1 = unknown */
static int g_spike_active;

/* Thermal state (under g_mu). */
static int g_headroom_milli = -1;
static uint64_t g_headroom_ms; /* when last noted */
static int g_thermal_active;

/* Telemetry (atomics; logs rate-limited under g_mu). */
static uint64_t g_total_holds;
static uint64_t g_total_held_ms;
static uint64_t g_last_transition_log_ms;
static uint64_t g_last_summary_log_ms;

static uint64_t aux_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)ts.tv_nsec / 1000000ull;
}

static int aux_env_int(const char *name, int dflt, int lo, int hi)
{
    const char *v = getenv(name);
    if (!v || !*v) return dflt;
    char *end = NULL;
    long n = strtol(v, &end, 10);
    if (end == v) return dflt;
    if (n < lo) n = lo;
    if (n > hi) n = hi;
    return (int)n;
}

static void aux_init(void)
{
    g_spike_enabled = aux_env_int("HP_AUX_SPIKE_GATE", 1, 0, 1);
    g_thermal_enabled = aux_env_int("HP_THERMAL_AUX_GATE", 1, 0, 1);
    g_spike_enter_fps = aux_env_int("HP_AUX_SPIKE_FPS", 12, 1, 60);
    g_thermal_enter_milli =
        aux_env_int("HP_THERMAL_AUX_HEADROOM_MILLI", 850, 100, 2000);
    g_thermal_stale_ms =
        (uint64_t)aux_env_int("HP_THERMAL_AUX_STALE_MS", 90000, 0, 3600000);
    if (!g_spike_enabled || !g_thermal_enabled)
        w64_log("[auxgate] spike_gate=%s thermal_gate=%s (env kill-switch)",
                g_spike_enabled ? "on" : "off",
                g_thermal_enabled ? "on" : "off");
}

void hp_aux_note_thermal_headroom(int headroom_milli)
{
    pthread_once(&g_once, aux_init);
    uint64_t now = aux_now_ms();
    pthread_mutex_lock(&g_mu);
    if (headroom_milli < 0) {
        /* Unavailable: fail open, never hold on missing data. */
        g_headroom_milli = -1;
        g_thermal_active = 0;
    } else {
        g_headroom_milli = headroom_milli;
        g_headroom_ms = now;
        if (g_thermal_enabled && !g_thermal_active &&
            headroom_milli >= g_thermal_enter_milli)
            g_thermal_active = 1;
        else if (g_thermal_active &&
                 headroom_milli <= g_thermal_enter_milli - 100)
            g_thermal_active = 0;
    }
    pthread_mutex_unlock(&g_mu);
}

/* Evaluate both holds at `now`. Returns bitmask: 1 = spike, 2 = thermal.
 * Caller holds g_mu. Updates fps sampler, hysteresis and stale expiry. */
static int aux_evaluate_locked(uint64_t now)
{
    int mask = 0;

    if (g_spike_enabled) {
        unsigned long presents = hp_present_count();
        if (presents == 0) {
            /* Boot: no frame yet is not a spike. */
            g_sample_presents = 0;
            g_sample_ms = now;
            g_fps = -1;
            g_spike_active = 0;
        } else if (g_sample_ms == 0 || g_sample_presents == 0) {
            g_sample_presents = presents;
            g_sample_ms = now;
        } else if (now - g_sample_ms >= AUX_FPS_WINDOW_MS) {
            uint64_t dn = (uint64_t)(presents - g_sample_presents);
            uint64_t dt = now - g_sample_ms;
            g_fps = (int)((dn * 1000ull + dt / 2) / dt);
            g_sample_presents = presents;
            g_sample_ms = now;
            if (!g_spike_active && g_fps < g_spike_enter_fps)
                g_spike_active = 1;
            else if (g_spike_active && g_fps >= g_spike_enter_fps + 6)
                g_spike_active = 0;
        }
        if (g_spike_active) mask |= 1;
    }

    if (g_thermal_enabled && g_thermal_active) {
        if (g_headroom_milli < 0 ||
            (g_thermal_stale_ms > 0 &&
             now - g_headroom_ms > g_thermal_stale_ms)) {
            g_thermal_active = 0; /* stale/unavailable: fail open */
        } else {
            mask |= 2;
        }
    }
    return mask;
}

uint64_t hp_aux_gate_wait(const char *what, uint64_t max_hold_ms)
{
    if (!what) what = "aux";
    if (max_hold_ms == 0) return 0;
    pthread_once(&g_once, aux_init);
    if (!g_spike_enabled && !g_thermal_enabled) return 0;

    uint64_t start = aux_now_ms();
    uint64_t deadline = start + max_hold_ms;
    int reason = 0;

    for (;;) {
        uint64_t now = aux_now_ms();
        pthread_mutex_lock(&g_mu);
        int mask = aux_evaluate_locked(now);
        if (mask) reason = mask;
        int log_transition =
            mask && now - g_last_transition_log_ms >= AUX_TRANSITION_LOG_MIN_MS;
        if (log_transition) g_last_transition_log_ms = now;
        int fps = g_fps;
        int headroom = g_headroom_milli;
        pthread_mutex_unlock(&g_mu);

        if (!mask) break;
        if (log_transition)
            w64_log("[auxgate] %s held: reason=%s fps=%d headroom=%s%d.%02d "
                    "ceiling=%llu ms",
                    what,
                    mask == 3 ? "spike+thermal" : mask == 1 ? "spike" : "thermal",
                    fps, headroom < 0 ? "n/a " : "",
                    headroom < 0 ? 0 : headroom / 1000,
                    headroom < 0 ? 0 : (headroom % 1000) / 10,
                    (unsigned long long)max_hold_ms);
        if (now >= deadline) break; /* deferral ceiling: proceed anyway */
        uint64_t slice = deadline - now;
        if (slice > AUX_SLICE_MS) slice = AUX_SLICE_MS;
        struct timespec ts = { .tv_sec = (time_t)(slice / 1000),
                               .tv_nsec = (long)(slice % 1000) * 1000000L };
        nanosleep(&ts, NULL);
    }

    uint64_t held = aux_now_ms() - start;
    if (held == 0 || !reason) return held;
    __atomic_add_fetch(&g_total_holds, 1, __ATOMIC_RELAXED);
    uint64_t total = __atomic_add_fetch(&g_total_held_ms, held, __ATOMIC_RELAXED);
    if (held >= 500) {
        uint64_t now = aux_now_ms();
        pthread_mutex_lock(&g_mu);
        int log_summary =
            now - g_last_summary_log_ms >= AUX_SUMMARY_LOG_MIN_MS;
        if (log_summary) g_last_summary_log_ms = now;
        pthread_mutex_unlock(&g_mu);
        if (log_summary)
            w64_log("[auxgate] %s released after %llu ms (reason=%s) "
                    "total_holds=%llu total_held=%llu ms",
                    what, (unsigned long long)held,
                    reason == 3 ? "spike+thermal" : reason == 1 ? "spike" : "thermal",
                    (unsigned long long)__atomic_load_n(&g_total_holds, __ATOMIC_RELAXED),
                    (unsigned long long)total);
    }
    return held;
}
