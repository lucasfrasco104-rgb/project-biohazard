/*
 * hp_wave9.c - wave9 item 6, main-process side: thermal-pressure spacing
 * for our secondary telemetry collectors (sampling profiler in core.c,
 * smaps/peek reports in memreport.c).
 *
 * The signal is the Android thermal status Java already delivers to
 * android_main.c nativeThermalEvent(); that [thermal] log line itself is
 * sparse and is NEVER spaced -- it is the correlation evidence. Only the
 * periodic collectors that opt in via hp_w9_telem_mult() slow down, with
 * hysteresis (hp_wave9.h) and an 8x cap, and their counters keep
 * accumulating while spaced. Crash diagnostics (w64_fatal, backtrace,
 * the mali_crash_log.txt sink) do not consult this at all.
 *
 * Kill-switch: HP_TELEM_ADAPT=0 -> multiplier is always 1 and every
 * collector keeps its pre-wave9 period exactly.
 */
#define _GNU_SOURCE
#include "w64.h"
#include "hp_wave9.h"
#include <pthread.h>
#include <time.h>

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static hp_w9_thermal_t g_thermal = { 0, -1, 0, 0 };
static hp_w9_ratelimit_t g_log_rl;
static int g_last_logged_mult = 1;

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)ts.tv_nsec / 1000000ull;
}

int hp_w9_telem_adapt_on(void)
{
    static int on = -1;
    if (on < 0) on = hp_w9_env_on("HP_TELEM_ADAPT");
    return on;
}

void hp_w9_thermal_note(int status)
{
    pthread_mutex_lock(&g_mu);
    hp_w9_thermal_state_note(&g_thermal, status, now_ms());
    pthread_mutex_unlock(&g_mu);
}

/* Last Android thermal status noted by Java (-1 = never noted).
 * Superlog window line only; never a guest/present path. */
int hp_w9_thermal_status(void)
{
    pthread_mutex_lock(&g_mu);
    int status = g_thermal.status;
    pthread_mutex_unlock(&g_mu);
    return status;
}

/* 1 = normal period; 2/4/8 = spaced under thermal pressure. Called by
 * the profiler/memreport threads only, never from a guest/present path. */
int hp_w9_telem_mult(void)
{
    if (!hp_w9_telem_adapt_on()) return 1;
    uint64_t now = now_ms();
    pthread_mutex_lock(&g_mu);
    int mult = hp_w9_thermal_state_mult(&g_thermal, now);
    int status = g_thermal.status;
    uint64_t suppressed = 0;
    int log_it = 0;
    if (mult != g_last_logged_mult &&
        hp_w9_ratelimit_allow(&g_log_rl, now, 30000ull, &suppressed)) {
        g_last_logged_mult = mult;
        log_it = 1;
    }
    pthread_mutex_unlock(&g_mu);
    if (log_it)
        w64_log("[wave9] telem spacing x%d thermal_status=%d suppressed=%llu (HP_TELEM_ADAPT=0 disables)",
                mult, status, (unsigned long long)suppressed);
    return mult;
}
