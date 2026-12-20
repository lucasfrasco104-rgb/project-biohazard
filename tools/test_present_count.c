/* Host test for hp_present_count.h (pure C): only a real,
 * successful Present/Present1 counts as a presented frame.
 * DXGI_PRESENT_TEST probes and failed/occluded presents must not
 * advance the counter the HUD FPS meter divides by time, or the
 * shown FPS inflates.
 * Run: gcc -std=c11 -Wall -Wextra -Werror \
 *        -fsanitize=address,undefined \
 *        -o /tmp/test_present_count tools/test_present_count.c
 *      /tmp/test_present_count */
#include <stdio.h>
#include "../runtime/src/hp_present_count.h"
#include "../android/native/hp_fps_meter.h"

/* Real DXGI values, spelled out like the header does. */
#define T_PRESENT_TEST        0x00000001u /* DXGI_PRESENT_TEST */
#define T_PRESENT_DO_NOT_WAIT 0x00000008u /* DXGI_PRESENT_DO_NOT_WAIT */
#define T_PRESENT_TEARING     0x00000200u /* DXGI_PRESENT_ALLOW_TEARING */
#define T_S_OK                0
#define T_OCCLUDED            ((int32_t)0x087A0001) /* DXGI_STATUS_OCCLUDED */
#define T_E_FAIL              ((int32_t)0x80004005) /* E_FAIL */
#define T_DEVICE_REMOVED      ((int32_t)0x887A0005) /* DXGI_ERROR_DEVICE_REMOVED */
#define T_STILL_DRAWING       ((int32_t)0x887A000A) /* DXGI_ERROR_WAS_STILL_DRAWING */

static int failures;
static void check(const char *name, long actual, long expected)
{
    int ok = actual == expected;
    printf("%s %s (got %ld, want %ld)\n", ok ? "PASS" : "FAIL",
           name, actual, expected);
    if (!ok) failures++;
}

int main(void)
{
    hp_present_counter_t c = { 0, 0, 0, 0 };

    /* Normal present counts. */
    check("normal present is real",
          hp_present_counter_note(&c, 0, T_S_OK), HP_PRESENT_REAL);
    check("real count after 1 present", (long)c.real, 1);

    /* TEST probe returning S_OK (visible) presents nothing. */
    check("TEST probe S_OK ignored",
          hp_present_counter_note(&c, T_PRESENT_TEST, T_S_OK),
          HP_PRESENT_IGNORED_TEST);
    check("real count unchanged by TEST", (long)c.real, 1);
    check("test tally", (long)c.test, 1);

    /* TEST probe returning OCCLUDED (the normal occluded answer)
     * is still a probe, tallied as test, not occluded. */
    check("TEST probe OCCLUDED ignored as test",
          hp_present_counter_note(&c, T_PRESENT_TEST, T_OCCLUDED),
          HP_PRESENT_IGNORED_TEST);
    check("real count unchanged by TEST/OCCLUDED", (long)c.real, 1);
    check("occluded tally still 0", (long)c.occluded, 0);

    /* Real present attempt that came back occluded: DXVK skipped
     * it (no surface), no frame reached the screen. */
    check("occluded present ignored",
          hp_present_counter_note(&c, 0, T_OCCLUDED),
          HP_PRESENT_IGNORED_OCCLUDED);
    check("real count unchanged by occluded", (long)c.real, 1);
    check("occluded tally", (long)c.occluded, 1);

    /* Hard failures do not count. */
    check("E_FAIL present ignored",
          hp_present_counter_note(&c, 0, T_E_FAIL),
          HP_PRESENT_IGNORED_FAILED);
    check("device-removed present ignored",
          hp_present_counter_note(&c, 0, T_DEVICE_REMOVED),
          HP_PRESENT_IGNORED_FAILED);
    /* DO_NOT_WAIT still-drawing: frame not presented, game
     * retries; the retry is what counts, not this attempt. */
    check("still-drawing present ignored",
          hp_present_counter_note(&c, T_PRESENT_DO_NOT_WAIT,
                                  T_STILL_DRAWING),
          HP_PRESENT_IGNORED_FAILED);
    check("real count unchanged by failures", (long)c.real, 1);
    check("failed tally", (long)c.failed, 3);

    /* Other flag bits do not turn a real present into a probe. */
    check("tearing present is real",
          hp_present_counter_note(&c, T_PRESENT_TEARING, T_S_OK),
          HP_PRESENT_REAL);
    check("real count after tearing present", (long)c.real, 2);
    /* TEST combined with other bits is still a probe. */
    check("TEST|tearing probe ignored",
          hp_present_counter_note(&c, T_PRESENT_TEST | T_PRESENT_TEARING,
                                  T_S_OK),
          HP_PRESENT_IGNORED_TEST);
    check("real count unchanged by TEST|tearing", (long)c.real, 2);

    /* End to end with the HUD meter: 30 real presents in 1 s plus
     * 30 TEST probes and 10 occluded attempts interleaved must
     * read 30.0 fps, not 70.0. This is the inflation the old
     * unconditional counter would have shown. */
    hp_present_counter_t g = { 0, 0, 0, 0 };
    hp_fps_meter_t m = { 0 };
    hp_fps_meter_sample(&m, 0, g.real);
    for (int i = 0; i < 30; i++) {
        hp_present_counter_note(&g, 0, T_S_OK);            /* frame */
        hp_present_counter_note(&g, T_PRESENT_TEST, T_S_OK); /* probe */
        if (i % 3 == 0)
            hp_present_counter_note(&g, 0, T_OCCLUDED);    /* skipped */
    }
    check("mixed stream real count", (long)g.real, 30);
    check("mixed stream test tally", (long)g.test, 30);
    check("mixed stream occluded tally", (long)g.occluded, 10);
    check("HUD reads honest 30.0 fps despite probes",
          hp_fps_meter_sample(&m, 1000, g.real), 300);

    /* Boot gate shape: probes/failures before the first real
     * frame leave the counter at 0 ("no frame yet"), so boot
     * stage / boot marker / aux-gate boot state do not trip on a
     * probe. */
    hp_present_counter_t b = { 0, 0, 0, 0 };
    hp_present_counter_note(&b, T_PRESENT_TEST, T_OCCLUDED);
    hp_present_counter_note(&b, 0, T_OCCLUDED);
    hp_present_counter_note(&b, 0, T_E_FAIL);
    check("counter stays 0 before first real frame", (long)b.real, 0);
    hp_present_counter_note(&b, 0, T_S_OK);
    check("first real frame makes it 1", (long)b.real, 1);

    if (failures) {
        printf("%d FAILURES\n", failures);
        return 1;
    }
    printf("ALL OK\n");
    return 0;
}
