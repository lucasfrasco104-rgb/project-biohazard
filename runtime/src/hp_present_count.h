/*
 * hp_present_count.h - which Present/Present1 calls count as a
 * presented frame. Pure decision logic, no globals, so
 * tools/test_present_count.c can drive it on the host.
 *
 * Why: hp_native_present() (gfx/hp_d3d11.cpp) used to advance the
 * frame counter (g_frame, exported as hp_present_count()) on EVERY
 * Present call, including DXGI_PRESENT_TEST probes (which present
 * nothing; the game only asks "are you occluded?") and presents
 * that failed (hr != S_OK, including DXGI_STATUS_OCCLUDED, where
 * DXVK skipped the present because there is no surface). The HUD
 * FPS meter divides this counter by elapsed time, so any probe or
 * failed present inflated the shown FPS. Owner rule: the FPS
 * counter never inflates.
 *
 * A call counts as a real presented frame only when it is not a
 * TEST probe and it succeeded (hr == S_OK). DXGI_STATUS_OCCLUDED
 * is a success-severity HRESULT, but no frame reached the screen,
 * so it does NOT count; it is tallied separately, like TEST
 * probes and hard failures, so a phone log can prove whether
 * probes/failures ever distorted the number (the periodic [dxgi]
 * log line prints the ignored totals). The rest of
 * hp_native_present already treated hr != S_OK as "not presented"
 * (frame-latency waitable release, bad-present log), and the
 * pacer/median/stutter paths already excluded TEST; this header
 * makes the frame counter follow the same rule.
 *
 * Constants are spelled out instead of including DXGI headers so
 * the host test needs no Windows/DXVK headers; hp_d3d11.cpp
 * static_asserts them against the real DXGI values.
 */
#pragma once
#include <stdint.h>

#define HP_PRESENT_TEST_FLAG 0x00000001u /* DXGI_PRESENT_TEST */
#define HP_HR_S_OK 0                     /* S_OK */
#define HP_HR_DXGI_STATUS_OCCLUDED 0x087A0001u

typedef enum {
    HP_PRESENT_REAL = 0,        /* frame actually presented: count it */
    HP_PRESENT_IGNORED_TEST,    /* DXGI_PRESENT_TEST probe: no frame */
    HP_PRESENT_IGNORED_OCCLUDED,/* occluded, present skipped: no frame */
    HP_PRESENT_IGNORED_FAILED   /* hr != S_OK failure: no frame */
} hp_present_kind_t;

/* TEST wins over hr: a probe presents nothing whatever it returns
 * (S_OK when visible, DXGI_STATUS_OCCLUDED when occluded). */
static inline hp_present_kind_t hp_present_classify(uint32_t flags,
                                                    int32_t hr)
{
    if (flags & HP_PRESENT_TEST_FLAG)
        return HP_PRESENT_IGNORED_TEST;
    if (hr == HP_HR_S_OK)
        return HP_PRESENT_REAL;
    if ((uint32_t)hr == HP_HR_DXGI_STATUS_OCCLUDED)
        return HP_PRESENT_IGNORED_OCCLUDED;
    return HP_PRESENT_IGNORED_FAILED;
}

typedef struct {
    unsigned long real;     /* presented frames: the FPS/boot counter */
    unsigned long test;     /* ignored DXGI_PRESENT_TEST probes */
    unsigned long occluded; /* ignored DXGI_STATUS_OCCLUDED presents */
    unsigned long failed;   /* ignored hr != S_OK presents */
} hp_present_counter_t;

/* Tally one Present/Present1 outcome and return its kind. Only
 * HP_PRESENT_REAL advances the presented-frame count. */
static inline hp_present_kind_t
hp_present_counter_note(hp_present_counter_t *c, uint32_t flags, int32_t hr)
{
    hp_present_kind_t kind = hp_present_classify(flags, hr);
    switch (kind) {
    case HP_PRESENT_REAL:             c->real++;     break;
    case HP_PRESENT_IGNORED_TEST:     c->test++;     break;
    case HP_PRESENT_IGNORED_OCCLUDED: c->occluded++; break;
    case HP_PRESENT_IGNORED_FAILED:   c->failed++;   break;
    }
    return kind;
}
