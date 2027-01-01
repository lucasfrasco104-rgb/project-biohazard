/*
 * test_audio_prio.c - host harness for hp_audio_prio.h (item5: audio
 * thread placement/priority). Pure parse/ladder checks plus the apply
 * wrapper against the test process itself (assertions hold whether
 * the host permits lowering nice or not: priority is only ever
 * raised, never lowered, and legacy mode changes nothing it should
 * not). Build/run:
 *   cc -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined \
 *      -o /tmp/test_audio_prio tools/test_audio_prio.c && /tmp/test_audio_prio
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>

#include "../runtime/src/hp_audio_prio.h"

/* Affinity stub: records placement instead of touching the mask. */
static int g_aff_calls, g_aff_big;
static char g_aff_role[32];
void w64_thread_affinity_pref(int big_pref, const char *role)
{
    g_aff_calls++;
    g_aff_big = big_pref;
    snprintf(g_aff_role, sizeof g_aff_role, "%s", role ? role : "?");
}

static int g_fail;
#define CHECK(cond, ...) do { \
    if (!(cond)) { printf("FAIL %s:%d: ", __FILE__, __LINE__); \
                   printf(__VA_ARGS__); printf("\n"); g_fail++; } \
} while (0)

static void check_ladder(int target, const int *want, int want_n)
{
    int out[8];
    int n = hp_audio_prio_ladder(target, out, 8);
    CHECK(n == want_n, "ladder(%d) n=%d want %d", target, n, want_n);
    for (int i = 0; i < n && i < want_n; i++)
        CHECK(out[i] == want[i], "ladder(%d)[%d]=%d want %d",
              target, i, out[i], want[i]);
    for (int i = 0; i < n; i++) {
        CHECK(out[i] < 0, "ladder(%d)[%d]=%d not negative", target, i, out[i]);
        if (i > 0)
            CHECK(out[i] > out[i - 1], "ladder(%d) not increasing", target);
    }
}

int main(void)
{
    /* 1. HP_AUDIO_PRIO parsing. */
    CHECK(hp_audio_prio_parse(NULL) == -16, "unset != -16");
    CHECK(hp_audio_prio_parse("") == -16, "empty != -16");
    CHECK(hp_audio_prio_parse("0") == 0, "\"0\" != off");
    CHECK(hp_audio_prio_parse("1") == -16, "\"1\" != -16");
    CHECK(hp_audio_prio_parse("5") == -16, "positive != -16");
    CHECK(hp_audio_prio_parse("-8") == -8, "\"-8\" != -8");
    CHECK(hp_audio_prio_parse("-19") == -19, "\"-19\" != -19");
    CHECK(hp_audio_prio_parse("-99") == -19, "\"-99\" not clamped to -19");
    CHECK(hp_audio_prio_parse("-1") == -1, "\"-1\" != -1");
    CHECK(hp_audio_prio_parse("abc") == -16, "garbage != -16");
    CHECK(hp_audio_prio_parse("-8x") == -16, "trailing garbage != -16");
    CHECK(hp_audio_prio_parse("0x") == -16, "\"0x\" must not read as off");

    /* 2. HP_AUDIO_AFFINITY parsing. */
    CHECK(hp_audio_affinity_parse(NULL) == 1, "aff unset != on");
    CHECK(hp_audio_affinity_parse("") == 1, "aff empty != on");
    CHECK(hp_audio_affinity_parse("0") == 0, "aff \"0\" != off");
    CHECK(hp_audio_affinity_parse("1") == 1, "aff \"1\" != on");

    /* 3. Env wrappers. */
    setenv("HP_AUDIO_PRIO", "0", 1);
    CHECK(hp_audio_prio_target_from_env() == 0, "env prio=0 not off");
    setenv("HP_AUDIO_PRIO", "-12", 1);
    CHECK(hp_audio_prio_target_from_env() == -12, "env prio=-12 wrong");
    unsetenv("HP_AUDIO_PRIO");
    CHECK(hp_audio_prio_target_from_env() == -16, "env prio unset wrong");
    setenv("HP_AUDIO_AFFINITY", "0", 1);
    CHECK(hp_audio_affinity_from_env() == 0, "env aff=0 not off");
    unsetenv("HP_AUDIO_AFFINITY");
    CHECK(hp_audio_affinity_from_env() == 1, "env aff unset wrong");

    /* 3b. HP_XA_MIXER_NICE override (mixer only; HP_AUDIO_PRIO=0 wins). */
    CHECK(hp_audio_mixer_nice_override(NULL) == 0, "xa unset != off");
    CHECK(hp_audio_mixer_nice_override("") == 0, "xa empty != off");
    CHECK(hp_audio_mixer_nice_override("0") == 0, "xa \"0\" != off");
    CHECK(hp_audio_mixer_nice_override("-8") == -8, "xa \"-8\" != -8");
    CHECK(hp_audio_mixer_nice_override("-99") == -19, "xa \"-99\" not clamped");
    CHECK(hp_audio_mixer_nice_override("8") == 0, "xa positive != off");
    CHECK(hp_audio_mixer_nice_override("-8x") == 0, "xa trailing garbage != off");
    CHECK(hp_audio_mixer_nice_override("-") == 0, "xa bare minus != off");
    unsetenv("HP_AUDIO_PRIO");
    unsetenv("HP_XA_MIXER_NICE");
    CHECK(hp_audio_mixer_target_from_env() == -16, "xa mix unset != -16");
    setenv("HP_XA_MIXER_NICE", "-8", 1);
    CHECK(hp_audio_mixer_target_from_env() == -8, "xa mix -8 wrong");
    CHECK(hp_audio_prio_target_from_env() == -16, "xa leaked into pump target");
    setenv("HP_AUDIO_PRIO", "0", 1);
    CHECK(hp_audio_mixer_target_from_env() == 0, "HP_AUDIO_PRIO=0 must win over xa");
    unsetenv("HP_AUDIO_PRIO");
    unsetenv("HP_XA_MIXER_NICE");
    /* 3c. Exact override steps (Zeze review 16:35): before=-8 with
     * target -6 must request -6 (the raise-only ladder requests
     * nothing there). */
    {
        int out[8];
        CHECK(hp_audio_prio_steps_for(-6, -8, 1, out, 8) == 1 && out[0] == -6,
              "exact steps(-6, before -8) must be {-6}");
        CHECK(hp_audio_prio_steps_for(-6, -16, 1, out, 8) == 1 && out[0] == -6,
              "exact steps(-6, before -16) must be {-6}");
        CHECK(hp_audio_prio_steps_for(-99, 0, 1, out, 8) == 1 && out[0] == -19,
              "exact steps clamp broken");
        CHECK(hp_audio_prio_steps_for(0, 0, 1, out, 8) == 0,
              "exact steps(0) must be empty");
        CHECK(hp_audio_prio_steps_for(-6, -8, 0, out, 8) == 0,
              "raise-only steps(-6, before -8) must be empty");
        CHECK(hp_audio_prio_steps_for(-16, 0, 0, out, 8) == 4 && out[0] == -16 && out[3] == -4,
              "raise-only steps(-16, before 0) broken");
    }
    /* 4. Ladders. */
    { static const int w[] = { -16, -12, -8, -4 }; check_ladder(-16, w, 4); }
    { static const int w[] = { -19, -15, -11, -7, -3 }; check_ladder(-19, w, 5); }
    { static const int w[] = { -8, -4 }; check_ladder(-8, w, 2); }
    { static const int w[] = { -4 }; check_ladder(-4, w, 1); }
    { static const int w[] = { -2 }; check_ladder(-2, w, 1); }
    { static const int w[] = { -1 }; check_ladder(-1, w, 1); }
    { static const int w[] = { -19, -15, -11, -7, -3 }; check_ladder(-99, w, 5); }
    check_ladder(0, NULL, 0);
    check_ladder(5, NULL, 0);
    /* Cap respected. */
    {
        int out[2];
        CHECK(hp_audio_prio_ladder(-16, out, 2) == 2 &&
              out[0] == -16 && out[1] == -12, "ladder cap broken");
    }

    /* 5. Apply: never lowers priority, never goes below target.
     * Host may or may not permit lowering nice; both outcomes pass.
     * Runs in a child-like sequence on this process: afterwards the
     * process may sit at a raised priority, which is fine for a
     * short-lived test binary. */
    {
        int before = hp_audio_nice_now();
        CHECK(before != HP_AUDIO_NICE_UNKNOWN, "getpriority failed on host");
        hp_audio_prio_result_t r = hp_audio_prio_apply(-16);
        CHECK(r.before == before, "apply before %d != %d", r.before, before);
        CHECK(r.after <= r.before, "apply lowered priority %d->%d",
              r.before, r.after);
        CHECK(r.after >= -16 || r.before < -16,
              "apply overshot target: %d->%d", r.before, r.after);
        if (r.applied != 0) {
            CHECK(r.after == r.applied, "after %d != applied %d",
                  r.after, r.applied);
            CHECK(r.err == 0, "err set on success");
        }
        /* Second apply at a shallower target must be a no-op:
         * already at/better than every ladder step it would try
         * only if the first apply reached <= -8; otherwise it may
         * still raise toward -8 but never lower. Either way the
         * invariant is after <= before. */
        hp_audio_prio_result_t r2 = hp_audio_prio_apply(-8);
        CHECK(r2.after <= r2.before, "second apply lowered priority");
        /* Off / non-negative target: exact no-op. */
        int now = hp_audio_nice_now();
        hp_audio_prio_result_t r3 = hp_audio_prio_apply(0);
        CHECK(r3.applied == 0 && hp_audio_nice_now() == now,
              "apply(0) changed nice");
    }

    /* 5b. Exact apply (Zeze review 16:35): HP_XA_MIXER_NICE must lower
     * priority from the inherited -8 to -6; the raise-only ladder
     * would skip both -6 and -2 and leave the thread at -8.
     * The pure step list proves the -8 -> -6 shape on any host; the
     * live part needs the host to be allowed to reach nice -8 (root or
     * RLIMIT_NICE), which is the case on the phone (it reaches -16),
     * and is skipped with a note otherwise. */
    {
        int out[8];
        int n = hp_audio_prio_steps_for(-6, -8, 1, out, 8);
        CHECK(n == 1 && out[0] == -6,
              "exact steps for -8 -> -6: n=%d out0=%d", n, out[0]);
        CHECK(hp_audio_prio_steps_for(-6, -8, 0, out, 8) == 0,
              "raise-only steps for -8 -> -6 must be empty");
        if (setpriority(PRIO_PROCESS, 0, -8) == 0) {
            hp_audio_prio_result_t r = hp_audio_prio_apply_exact(-6);
            CHECK(r.before == -8 && r.applied == -6 && r.err == 0 &&
                  r.after == -6,
                  "exact apply(-6) from -8: applied=%d err=%d after=%d",
                  r.applied, r.err, r.after);
            (void)setpriority(PRIO_PROCESS, 0, -8);
            g_aff_calls = 0;
            r = hp_audio_thread_place_exact("audio-mixer", -6, 0, -16, 1);
            CHECK(g_aff_calls == 0 && r.applied == -6 && r.after == -6,
                  "place_exact wrong: calls=%d applied=%d after=%d",
                  g_aff_calls, r.applied, r.after);
            r = hp_audio_thread_place_exact("audio-mixer", 0, 1, -16, 1);
            CHECK(g_aff_calls == 1 && strcmp(g_aff_role, "audio-mixer") == 0,
                  "place_exact legacy path wrong");
        } else {
            printf("test_audio_prio: note: host cannot reach nice -8, live -8 -> -6 check skipped\n");
            g_aff_calls = 0;
            hp_audio_prio_result_t r =
                hp_audio_thread_place_exact("audio-mixer", 0, 1, -16, 1);
            CHECK(g_aff_calls == 1 && strcmp(g_aff_role, "audio-mixer") == 0 &&
                  r.target == 0 && r.applied == 0,
                  "place_exact legacy path wrong");
        }
        (void)setpriority(PRIO_PROCESS, 0, 8);
    }
    /* 6. Placement gate: affinity on -> little pref with role;
     * affinity off -> no call. Legacy pump mode (target 0,
     * legacy_apply 0) touches neither priority nor (when off)
     * affinity. */
    {
        g_aff_calls = 0;
        int now = hp_audio_nice_now();
        hp_audio_prio_result_t r =
            hp_audio_thread_place("audio-pump", 0, 0, 0, 0);
        CHECK(g_aff_calls == 0, "affinity called while off");
        CHECK(r.target == 0 && r.applied == 0 && r.after == now,
              "legacy pump placement changed state");
        r = hp_audio_thread_place("audio-mixer", 0, 1, -16, 1);
        CHECK(g_aff_calls == 1 && g_aff_big == 0 &&
              strcmp(g_aff_role, "audio-mixer") == 0,
              "affinity placement wrong (calls=%d big=%d role=%s)",
              g_aff_calls, g_aff_big, g_aff_role);
        CHECK(r.after <= r.before, "legacy mixer lowered priority");
    }

    if (g_fail) {
        printf("test_audio_prio: %d FAILURE(S)\n", g_fail);
        return 1;
    }
    printf("test_audio_prio: all checks passed\n");
    return 0;
}
