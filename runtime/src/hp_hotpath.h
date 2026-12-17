/*
 * hp_hotpath.h - hotpaths round (2026-12-17): PeekMessage/GetMessage
 * pump timer-scan fast path. Pure decision logic, no globals, so
 * tools/test_hotpath.c can drive it under ASan+UBSan.
 *
 * Evidence: pump_ui_if_owner() (user32.c) runs on EVERY PeekMessage /
 * GetMessage / MsgWait iteration on the UI thread and unconditionally
 * took g_qmu, read w64_now_ns() and scanned all 32 WM_TIMER slots --
 * even when no timer has ever been set (the common case: RE Engine
 * drives its own frame loop, SetTimer is a bring-up/Unity-ism). That
 * is a mutex lock/unlock pair (contended by q_post from input/audio
 * threads), a clock read and a 32-entry scan per message poll, for a
 * table that is empty.
 *
 * Fix shape: user32.c keeps an _Atomic count of live timers, updated
 * under g_qmu by SetTimer/KillTimer (the table's existing guard).
 * The pump skips lock+clock+scan only when the count reads exactly 0.
 * The host input pump callback still runs unconditionally, so input
 * latency is unchanged. Race: a SetTimer in flight on another thread
 * may land after the count read; that pump skips and the next pump
 * generates the WM_TIMER -- the same class of delay as a SetTimer
 * landing just after the old scan, bounded by the next message poll.
 * A stale positive count (KillTimer in flight) only costs one scan
 * that finds nothing. A negative count (bookkeeping bug) never skips:
 * the authoritative scan under the lock decides.
 *
 * Kill-switch HP_PUMP_TIMER_FAST=0 restores the unconditional scan
 * exactly. Telemetry counters (pump calls / skipped-empty) only run
 * under HP_HOTPATH_STAT=1 so the default path pays one relaxed atomic
 * load and two predictable branches, nothing else.
 *
 * This header never touches resolution, swapchain, ResizeBuffers,
 * the game executable, or JIT codegen.
 */
#ifndef HP_HOTPATH_H
#define HP_HOTPATH_H

/* 1 = pump may skip the timer lock+clock+scan entirely. */
static inline int hp_hp_pump_skip(int fast_on, int timers_used)
{
    return fast_on && timers_used == 0;
}

/* Live-timer count after SetTimer: replacing the same (hwnd,id) slot
 * (was_used=1) keeps the count; a fresh slot adds one. */
static inline int hp_hp_timer_count_after_set(int n, int was_used)
{
    return was_used ? n : n + 1;
}

/* Live-timer count after KillTimer cleared `killed` slots. Floored at
 * zero so a bookkeeping slip can never make the count negative (and
 * hp_hp_pump_skip already refuses to skip on negative). */
static inline int hp_hp_timer_count_after_kill(int n, int killed)
{
    n -= killed;
    return n < 0 ? 0 : n;
}

#endif /* HP_HOTPATH_H */
