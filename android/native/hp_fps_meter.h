#pragma once
#include <stdint.h>
#include <string.h>

/* Sliding-window FPS meter for the HUD / Quick Menu (1.0.0).
 *
 * Why: the old counter divided presents by "time since the last
 * poll at least 400 ms ago", an unbounded window. After any gap
 * with no polling (HUD off, menu closed, loading, pause) the
 * first reading averaged minutes of history, and a single
 * loading spike (the owner's log shows 0.9-1.6 s frames while
 * the typical frame is 33.3 ms, p50) dragged the shown number
 * far below the frame rate actually being perceived, long after
 * recovery. The count itself was honest; the window was not.
 *
 * This meter keeps timestamped present-count samples and rates
 * only the last ~1 s: short enough to track recovery, long
 * enough to not jitter frame to frame. It never inflates: it is
 * still presents / elapsed time, spikes inside the window still
 * count. A polling gap over 2 s resets the window instead of
 * averaging across it. Pure C, host-testable
 * (tools/TestFpsMeter.c). Measurement/display only: present,
 * pacer and swapchain are untouched. */

#define HP_FPS_METER_SAMPLES 32
#define HP_FPS_METER_WINDOW_MS 1100
#define HP_FPS_METER_MIN_SPAN_MS 300
#define HP_FPS_METER_GAP_MS 2000

typedef struct {
    uint64_t ms[HP_FPS_METER_SAMPLES];
    unsigned long n[HP_FPS_METER_SAMPLES];
    int head;   /* next write index */
    int count;  /* valid samples, <= HP_FPS_METER_SAMPLES */
    int fps10;  /* last computed value, tenths */
} hp_fps_meter_t;

/* Feed one sample (monotonic ms, cumulative present count) and
 * return FPS in tenths over the sliding window, or the last
 * value while the window is still filling, or 0 right after a
 * reset (no honest rate yet). */
static inline int hp_fps_meter_sample(hp_fps_meter_t *m,
                                      uint64_t now_ms,
                                      unsigned long presents)
{
    if (m->count > 0) {
        int last = (m->head + HP_FPS_METER_SAMPLES - 1)
                 % HP_FPS_METER_SAMPLES;
        if (now_ms < m->ms[last]
                || now_ms - m->ms[last] > HP_FPS_METER_GAP_MS
                || presents < m->n[last]) {
            /* Clock/count went backwards or nobody polled for a
             * while: averaging across the gap would lie. */
            memset(m, 0, sizeof(*m));
        }
    }
    m->ms[m->head] = now_ms;
    m->n[m->head] = presents;
    m->head = (m->head + 1) % HP_FPS_METER_SAMPLES;
    if (m->count < HP_FPS_METER_SAMPLES) m->count++;

    /* Oldest sample still inside the window. */
    uint64_t oldest_ms = now_ms;
    unsigned long oldest_n = presents;
    for (int i = 0; i < m->count; i++) {
        int idx = (m->head + HP_FPS_METER_SAMPLES - 1 - i)
                % HP_FPS_METER_SAMPLES;
        if (now_ms - m->ms[idx] > HP_FPS_METER_WINDOW_MS) break;
        oldest_ms = m->ms[idx];
        oldest_n = m->n[idx];
    }
    uint64_t span = now_ms - oldest_ms;
    if (span >= HP_FPS_METER_MIN_SPAN_MS) {
        unsigned long dn = presents - oldest_n;
        m->fps10 = (int)((dn * 10000ull + span / 2) / span);
    }
    return m->fps10;
}
