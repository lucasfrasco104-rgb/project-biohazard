/*
 * aux_gate.h - backpressure for OUR auxiliary background work (wave5
 * items 3 + 6).
 *
 * Two independent signals can briefly hold non-immediate auxiliary work
 * that we own (prefetch WILLNEED hints, periodic JIT/DXVK cache saves):
 *
 *  3. Frame spike: the DXGI present rate (hp_present_count) collapses
 *     below HP_AUX_SPIKE_FPS (default 12 fps, exit at +6 fps hysteresis).
 *     No presents yet (boot) or an unknown rate never holds anything.
 *  6. Thermal headroom: PowerManager.getThermalHeadroom() (API 30+,
 *     device is API 36) forwarded from Java reaches >= 0.85 (exit at
 *     0.75 hysteresis). Stale data (>90 s without an update) fails open.
 *
 * Hard bounds, by construction:
 *  - Every hold is capped by the caller's max_hold_ms (deferral ceiling);
 *    when the ceiling expires the work proceeds anyway. Nothing here can
 *    starve a consumer or block it indefinitely.
 *  - Only auxiliary threads that explicitly call hp_aux_gate_wait() are
 *    ever held. Guest threads, the render/present path and the MF
 *    AMediaCodec decode (synchronous, guest-driven ReadSample in
 *    runtime/src/re2_compat.c) never call this and are never held, so a
 *    cutscene being displayed cannot be delayed by this gate.
 *  - No resolution/swapchain/FPS-cap change: the existing opt-in thermal
 *    cap policy (ThermalPolicy, A2) is untouched; this only defers our
 *    own background chores.
 *  - Kill-switches: HP_AUX_SPIKE_GATE=0 (item 3), HP_THERMAL_AUX_GATE=0
 *    (item 6). Telemetry is rate-limited [auxgate] lines in runtime.log.
 */
#ifndef HP_AUX_GATE_H
#define HP_AUX_GATE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Feed the latest thermal headroom (milli-units, 850 = 0.85; <0 =
 * unavailable, clears the thermal hold - fail open). Called from the
 * JNI thermal bridge (status events + periodic Java poll). Cheap:
 * atomics + a short mutex for hysteresis state. */
void hp_aux_note_thermal_headroom(int headroom_milli);

/* Hold the calling auxiliary thread while a spike and/or thermal hold
 * is active, at most max_hold_ms in total, re-checking every slice.
 * Returns the milliseconds actually held (0 = proceeded immediately).
 * `what` is a short static label for telemetry ("prefetch",
 * "cache-save"). Safe to call from any of our background threads;
 * never call from a guest/render/decode thread. */
uint64_t hp_aux_gate_wait(const char *what, uint64_t max_hold_ms);

#ifdef __cplusplus
}
#endif

#endif /* HP_AUX_GATE_H */
