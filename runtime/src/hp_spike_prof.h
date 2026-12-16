/*
 * hp_spike_prof.h - frame-spike profiler: shared producer API.
 *
 * Goal: attribute a long frame (dt between two Presents) to a bucket -
 * CPU/main-thread residual vs GPU/presentation wait vs file IO vs
 * Steam RemoteStorage vs Media Foundation decode vs pipeline compile
 * vs suspend waits - and correlate it with the last thermal / memory /
 * prefetch state, instead of guessing from dt alone.
 *
 * Wiring (important): on Android the aggregator lives in the DXVK
 * backend plugin (gfx/hp_d3d11.cpp, dlopen RTLD_LOCAL, hidden
 * visibility), so main-library code must NOT call it through a weak
 * undefined symbol - that binds to NULL at load time, before the
 * plugin exists (this is why the pre-existing weak hp_set_fps_cap /
 * hp_stutter_add_susp references never reach the plugin on Android).
 * Producers call the hp_spike_* wrappers in runtime/src/native_call.c,
 * which forward through the hp_dxvk_backend_t vtable (appended fields
 * in gfx/hp_dxvk_api.h) and cache/replay the state setters if they
 * fire before the backend is loaded. On the host build everything is
 * one binary and the wrappers resolve directly to hp_d3d11.cpp.
 *
 * Cost when on: producers do two CLOCK_MONOTONIC reads around the
 * measured call plus three relaxed atomic adds in the aggregator.
 * No allocation, no locks, no logging on the producer path; all log
 * lines are emitted from the Present thread, rate-limited.
 *
 * Kill-switch: HP_SPIKE_PROF=0 (default on). Producers check
 * hp_spike_prof_on() before taking timestamps, so off means zero
 * clock reads. HP_SPIKE_MS=<ms> sets the [spike] log threshold
 * (default 100, clamped 50..1000; the old fixed threshold was 250).
 * HP_STUTTER=0 still disables the [stutter] 150f summary on its own.
 *
 * This header only declares; it never touches resolution, swapchain,
 * ResizeBuffers or the game executable.
 */
#ifndef HP_SPIKE_PROF_H
#define HP_SPIKE_PROF_H

#include <stdint.h>
#include <stdlib.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Producer categories for hp_spike_add(). Values are part of the
 * backend vtable contract; append, never renumber. */
enum {
    HP_SPIKE_IO = 0,     /* kernel32 ReadFile/WriteFile (non-std fds) */
    HP_SPIKE_REMOTE = 1, /* ISteamRemoteStorage File{Read,Write}{,Async,AsyncComplete} */
    HP_SPIKE_MF = 2,     /* IMFSourceReader::ReadSample (decode/shim) */
    HP_SPIKE_NCAT = 3
};

/* Add one measured call: duration in microseconds, bytes moved
 * (0 when not applicable, e.g. MF). Safe from any thread. */
void hp_spike_add(int cat, uint64_t us, uint64_t bytes);

/* State setters (last value wins, timestamped in the aggregator so a
 * spike line can show how stale the state is). status follows
 * Android PowerManager thermal status 0..6; headroom_milli is
 * getThermalHeadroom()*1000 or -1; effective_cap is the fps cap in
 * force after any adaptive reduction. */
void hp_spike_set_thermal(int status, int headroom_milli, int effective_cap);
void hp_spike_set_memory(int trim_level, int low_memory);
void hp_spike_set_prefetch(int active);

#ifdef __cplusplus
}
#endif

/* Cached env check, one copy per translation unit (intentional: no
 * cross-library state needed, getenv once). Default ON. */
static inline int hp_spike_prof_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("HP_SPIKE_PROF");
        on = (!e || !*e || atoi(e) != 0) ? 1 : 0;
    }
    return on;
}

#endif /* HP_SPIKE_PROF_H */
