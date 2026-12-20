/*
 * test_wave6.c - host harness for hp_wave6.h (wave6 item 5: audio
 * lookahead backpressure). Synthetic present/queue traces only; no audio
 * device, no guest. Build/run:
 *   cc -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined \
 *      -o /tmp/test_wave6 tools/test_wave6.c && /tmp/test_wave6
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../runtime/src/hp_wave6.h"

static unsigned long g_presents_stub;
unsigned long hp_present_count(void) { return g_presents_stub; }

static int g_fail;
#define CHECK(cond, ...) do { \
    if (!(cond)) { printf("FAIL %s:%d: ", __FILE__, __LINE__); \
                   printf(__VA_ARGS__); printf("\n"); g_fail++; } \
} while (0)

/* Defaults from xaudio2.c: target 5120 (106 ms), LOW_Q 2048 (42 ms). */
#define TARGET 5120
#define LOWQ   2048
#define QUEUED 4000

/* Step the gate every 2 ms (the mixer sleep) while presents advance one
 * frame every frame_ms (0 = frozen). Returns activations seen. */
static int run_trace(hp_w6_bp_t *s, int64_t *now, unsigned long *presents,
                     int duration_ms, int frame_ms, int queued,
                     int target, int low, int *last_eff)
{
    int activations = 0, was = 0;
    int64_t next_frame = *now + (frame_ms > 0 ? frame_ms : duration_ms + 1);
    for (int t = 0; t < duration_ms; t += 2) {
        *now += 2;
        if (frame_ms > 0 && *now >= next_frame) {
            (*presents)++;
            next_frame += frame_ms;
        }
        int eff = -1;
        int active = hp_w6_bp_decide(s, *now, *presents, queued,
                                     target, low, &eff);
        CHECK(eff >= 0 && eff <= target, "eff %d out of [0,%d]", eff, target);
        if (!active)
            CHECK(eff == target, "inactive but eff %d != target %d", eff, target);
        if (active && !was) activations++;
        was = active;
        if (last_eff) *last_eff = eff;
    }
    return activations;
}

int main(void)
{
    /* 1. Kill-switch: spike conditions never lower the target. */
    {
        hp_w6_bp_t s; hp_w6_bp_init(&s, 0);
        int64_t now = 0; unsigned long p = 100;
        run_trace(&s, &now, &p, 1000, 16, QUEUED, TARGET, LOWQ, NULL);
        int act = run_trace(&s, &now, &p, 1000, 0, QUEUED, TARGET, LOWQ, NULL);
        CHECK(act == 0 && s.episodes == 0 && s.suppressed == 0,
              "disabled gate activated (act=%d ep=%lu)", act, s.episodes);
    }

    /* 2. Steady 60 fps and steady 30 fps caps never enter. */
    for (int frame_ms = 16; frame_ms <= 33; frame_ms += 17) {
        hp_w6_bp_t s; hp_w6_bp_init(&s, 1);
        int64_t now = 0; unsigned long p = 1;
        int eff = -1;
        int act = run_trace(&s, &now, &p, 3000, frame_ms, QUEUED,
                            TARGET, LOWQ, &eff);
        CHECK(act == 0 && s.episodes == 0,
              "%d ms/frame entered spike (ep=%lu)", frame_ms, s.episodes);
        CHECK(eff == TARGET, "%d ms/frame eff %d != target", frame_ms, eff);
    }

    /* 3. Single hitch: inactive before 60 ms of present age, active after,
     * eff = max(LOW_Q, target/2) = 2560, suppressed checks counted, and
     * recovery to 60 fps exits (after the fps window rolls). */
    {
        hp_w6_bp_t s; hp_w6_bp_init(&s, 1);
        int64_t now = 0; unsigned long p = 1;
        run_trace(&s, &now, &p, 1000, 16, QUEUED, TARGET, LOWQ, NULL);
        int eff = -1;
        int act = run_trace(&s, &now, &p, 50, 0, QUEUED, TARGET, LOWQ, &eff);
        CHECK(act == 0, "hitch activated before 60 ms age");
        act = run_trace(&s, &now, &p, 200, 0, QUEUED, TARGET, LOWQ, &eff);
        CHECK(act >= 1 && eff == TARGET / 2,
              "hitch eff %d, want %d", eff, TARGET / 2);
        CHECK(s.suppressed > 0, "no suppressed checks counted");
        run_trace(&s, &now, &p, 1500, 16, QUEUED, TARGET, LOWQ, &eff);
        CHECK(eff == TARGET && !s.spike,
              "did not exit after recovery (eff=%d spike=%d)", eff, s.spike);
        unsigned long supp = s.suppressed;
        run_trace(&s, &now, &p, 1000, 16, QUEUED, TARGET, LOWQ, &eff);
        CHECK(s.suppressed == supp, "suppressed grew after recovery");
    }

    /* 4. Queue below the lowered target: gate may be active but suppresses
     * nothing (mixing/pumping for current playback proceeds at once). */
    {
        hp_w6_bp_t s; hp_w6_bp_init(&s, 1);
        int64_t now = 0; unsigned long p = 1;
        run_trace(&s, &now, &p, 1000, 16, QUEUED, TARGET, LOWQ, NULL);
        int eff = -1;
        run_trace(&s, &now, &p, 300, 0, TARGET / 2 - 256, TARGET, LOWQ, &eff);
        CHECK(eff == TARGET / 2, "eff %d, want %d", eff, TARGET / 2);
        CHECK(s.suppressed == 0,
              "suppressed %lu with queue below watermark", s.suppressed);
    }

    /* 5. Sustained collapse (frozen presents): cap expires (fail-open),
     * cooldown holds the normal target, then it may re-activate. */
    {
        hp_w6_bp_t s; hp_w6_bp_init(&s, 1);
        int64_t now = 0; unsigned long p = 1;
        run_trace(&s, &now, &p, 1000, 16, QUEUED, TARGET, LOWQ, NULL);
        int eff = -1;
        run_trace(&s, &now, &p, 2000, 0, QUEUED, TARGET, LOWQ, &eff);
        CHECK(s.cap_expiries >= 1, "cap never expired in 2 s freeze");
        CHECK(s.episodes >= 2, "no re-activation after cooldown (ep=%lu)",
              s.episodes);
    }

    /* 6. presents==0 (boot/loading) is fail-open however long it lasts. */
    {
        hp_w6_bp_t s; hp_w6_bp_init(&s, 1);
        int64_t now = 0; unsigned long p = 0;
        int eff = -1;
        int act = run_trace(&s, &now, &p, 2000, 0, QUEUED, TARGET, LOWQ, &eff);
        CHECK(act == 0 && eff == TARGET, "presents==0 held audio work");
    }

    /* 7. Low watermark floors the lowered target (q_mult=2 shape:
     * target 2560, LOW_Q 2048 -> eff 2048, never below LOW_Q). */
    {
        hp_w6_bp_t s; hp_w6_bp_init(&s, 1);
        int64_t now = 0; unsigned long p = 1;
        run_trace(&s, &now, &p, 1000, 16, 2400, 2560, LOWQ, NULL);
        int eff = -1;
        run_trace(&s, &now, &p, 300, 0, 2400, 2560, LOWQ, &eff);
        CHECK(eff == LOWQ, "eff %d, want LOW_Q %d", eff, LOWQ);
    }

    /* 8. Sustained ~15 fps enters via the fps window; ~20 fps does not
     * enter on its own (hysteresis band), and 20 fps does not exit an
     * entered spike, while 30 fps does. */
    {
        hp_w6_bp_t s; hp_w6_bp_init(&s, 1);
        int64_t now = 0; unsigned long p = 1;
        run_trace(&s, &now, &p, 2000, 50, QUEUED, TARGET, LOWQ, NULL);
        CHECK(s.episodes == 0, "20 fps entered spike (ep=%lu)", s.episodes);
        run_trace(&s, &now, &p, 2000, 66, QUEUED, TARGET, LOWQ, NULL);
        CHECK(s.spike && s.episodes >= 1, "15 fps did not enter spike");
        run_trace(&s, &now, &p, 1500, 50, QUEUED, TARGET, LOWQ, NULL);
        CHECK(s.spike, "20 fps exited spike (hysteresis broken)");
        int eff = -1;
        run_trace(&s, &now, &p, 2000, 33, QUEUED, TARGET, LOWQ, &eff);
        CHECK(!s.spike && eff == TARGET, "30 fps did not exit spike");
    }

    /* 9. Env kill-switch parsing. */
    {
        setenv("HP_AUDIO_LOOKAHEAD_BP", "0", 1);
        CHECK(hp_w6_enabled_from_env() == 0, "HP_AUDIO_LOOKAHEAD_BP=0 not off");
        setenv("HP_AUDIO_LOOKAHEAD_BP", "1", 1);
        CHECK(hp_w6_enabled_from_env() == 1, "HP_AUDIO_LOOKAHEAD_BP=1 not on");
        unsetenv("HP_AUDIO_LOOKAHEAD_BP");
        CHECK(hp_w6_enabled_from_env() == 1, "unset env not on (default)");
    }

    /* 10. Present-count wrapper reads the (stubbed) counter. */
    {
        g_presents_stub = 4242;
        CHECK(hp_w6_presents() == 4242, "hp_w6_presents wrapper broken");
    }

    /* 11. Sustained collapse (~8 fps, the 1.0.25 underrun band):
     * wave6 lowering applies at first, but after fps<12 for 1 s
     * the full target is kept (collapse bypass) for as long as
     * the collapse lasts. */
    {
        unsetenv("HP_AUDIO_BP_COLLAPSE");
        hp_w6_bp_t s; hp_w6_bp_init(&s, 1);
        int64_t now = 0; unsigned long p = 1;
        run_trace(&s, &now, &p, 1000, 33, QUEUED, TARGET, LOWQ, NULL);
        int lowered_early = 0, lowered_late = 0;
        int64_t next_frame = now + 125;
        int64_t t0 = now;
        for (int t = 0; t < 5000; t += 2) {
            now += 2;
            if (now >= next_frame) { p++; next_frame += 125; }
            int eff = -1;
            hp_w6_bp_decide(&s, now, p, QUEUED, TARGET, LOWQ, &eff);
            if (eff < TARGET && now - t0 < 1500) lowered_early = 1;
            if (eff < TARGET && now - t0 >= 4000) lowered_late = 1;
        }
        CHECK(lowered_early, "8 fps never lowered before collapse timer");
        CHECK(!lowered_late, "still lowering after sustained collapse");
        CHECK(s.collapse_bypasses > 0, "no collapse bypasses counted");
        /* Recovery to 30 fps clears the collapse timer. */
        int eff = -1;
        run_trace(&s, &now, &p, 2000, 33, QUEUED, TARGET, LOWQ, &eff);
        CHECK(s.collapse_since_ms < 0 && eff == TARGET,
              "collapse timer not cleared on recovery");
    }

    /* 12. Transient dip below 12 fps (< 1 s) keeps exact wave6
     * lowering; the collapse exception never engages. */
    {
        unsetenv("HP_AUDIO_BP_COLLAPSE");
        hp_w6_bp_t s; hp_w6_bp_init(&s, 1);
        int64_t now = 0; unsigned long p = 1;
        run_trace(&s, &now, &p, 1000, 33, QUEUED, TARGET, LOWQ, NULL);
        int eff = -1;
        run_trace(&s, &now, &p, 700, 125, QUEUED, TARGET, LOWQ, &eff);
        CHECK(s.episodes >= 1, "transient dip did not lower");
        CHECK(s.collapse_bypasses == 0,
              "collapse bypass on transient dip (%lu)",
              s.collapse_bypasses);
    }

    /* 13. HP_AUDIO_BP_COLLAPSE=0 restores exact wave6: sustained
     * 8 fps keeps cycling lowered/cooldown forever. */
    {
        setenv("HP_AUDIO_BP_COLLAPSE", "0", 1);
        CHECK(hp_w6_collapse_enabled_from_env() == 0,
              "HP_AUDIO_BP_COLLAPSE=0 not off");
        hp_w6_bp_t s; hp_w6_bp_init(&s, 1);
        unsetenv("HP_AUDIO_BP_COLLAPSE");
        CHECK(hp_w6_collapse_enabled_from_env() == 1,
              "unset collapse env not on (default)");
        int64_t now = 0; unsigned long p = 1;
        run_trace(&s, &now, &p, 1000, 33, QUEUED, TARGET, LOWQ, NULL);
        int lowered_late = 0;
        int64_t next_frame = now + 125;
        int64_t t0 = now;
        for (int t = 0; t < 5000; t += 2) {
            now += 2;
            if (now >= next_frame) { p++; next_frame += 125; }
            int eff = -1;
            hp_w6_bp_decide(&s, now, p, QUEUED, TARGET, LOWQ, &eff);
            if (eff < TARGET && now - t0 >= 4000) lowered_late = 1;
        }
        CHECK(lowered_late, "collapse=0 did not restore wave6 lowering");
        CHECK(s.collapse_bypasses == 0,
              "collapse bypasses with kill-switch off");
    }

    if (g_fail) {
        printf("test_wave6: %d FAILURE(S)\n", g_fail);
        return 1;
    }
    printf("test_wave6: all checks passed\n");
    return 0;
}
