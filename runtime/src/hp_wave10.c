/*
 * hp_wave10.c - wave10 item 6, main-process side: frame-pressure signal
 * for adaptive worker batch sizing (see hp_wave10.h).
 *
 * Fed from host_adpf_report_frame (runtime/src/native_call.c) with the
 * exact actual/target durations ADPF receives; ADPF session handling and
 * reporting are unchanged, and the note is taken even when RE2_ADPF=0
 * disables the ADPF session itself. Read by the prefetch worker
 * (android/native/prefetch.c) to size its fadvise chunks.
 *
 * Writer is the present thread, reader is the prefetch thread. State is
 * two atomics; a lost EMA update under a (theoretical) second present
 * thread is benign -- this is a pressure hint, never correctness state.
 * No allocation, no logging on this path.
 */
#define _GNU_SOURCE
#include "hp_wave10.h"

#include <stdatomic.h>
#include <time.h>

static _Atomic uint32_t g_w10_ema_permille;
static _Atomic uint64_t g_w10_last_ms;
static _Atomic uint64_t g_w10_notes;

static uint64_t w10_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)ts.tv_nsec / 1000000ull;
}

void hp_w10_frame_note(int64_t actual_ns, int64_t target_ns)
{
    hp_w10_frame_t s;
    s.ema_permille = atomic_load_explicit(&g_w10_ema_permille, memory_order_relaxed);
    s.last_ms = atomic_load_explicit(&g_w10_last_ms, memory_order_relaxed);
    s.notes = atomic_load_explicit(&g_w10_notes, memory_order_relaxed);
    uint64_t before = s.notes;
    hp_w10_frame_state_note(&s, actual_ns, target_ns, w10_now_ms());
    if (s.notes == before) return; /* rejected sample: keep last state */
    atomic_store_explicit(&g_w10_ema_permille, s.ema_permille, memory_order_relaxed);
    atomic_store_explicit(&g_w10_last_ms, s.last_ms, memory_order_relaxed);
    atomic_store_explicit(&g_w10_notes, s.notes, memory_order_relaxed);
}

int hp_w10_frame_pressure(void)
{
    hp_w10_frame_t s;
    s.ema_permille = atomic_load_explicit(&g_w10_ema_permille, memory_order_relaxed);
    s.last_ms = atomic_load_explicit(&g_w10_last_ms, memory_order_relaxed);
    s.notes = atomic_load_explicit(&g_w10_notes, memory_order_relaxed);
    return hp_w10_frame_state_pressure(&s, w10_now_ms());
}
