/* Host test for hp_fps_meter.h (pure C).
 * Run: gcc -std=c11 -Wall -Wextra -o /tmp/test_fps_meter tools/TestFpsMeter.c
 *      /tmp/test_fps_meter */
#include <stdio.h>
#include "../android/native/hp_fps_meter.h"

static int failures;
static void check(const char *name, int actual, int expected)
{
    int ok = actual == expected;
    printf("%s %s (got %d, want %d)\n", ok ? "PASS" : "FAIL",
           name, actual, expected);
    if (!ok) failures++;
}

int main(void)
{
    hp_fps_meter_t m = { 0 };

    /* Steady 30 fps, HUD polling every 500 ms. */
    check("first sample no rate yet",
          hp_fps_meter_sample(&m, 0, 0), 0);
    check("500 ms at 30 fps",
          hp_fps_meter_sample(&m, 500, 15), 300);
    check("1 s at 30 fps",
          hp_fps_meter_sample(&m, 1000, 30), 300);
    check("still 30 fps",
          hp_fps_meter_sample(&m, 1500, 45), 300);

    /* One 1.6 s loading spike (owner log pattern), then back to
     * 33.3 ms frames: the window must show the dip while the
     * spike is inside it and recover ~1 s after, not drag it. */
    hp_fps_meter_sample(&m, 2000, 45);   /* HUD keeps polling */
    hp_fps_meter_sample(&m, 2500, 45);   /* frame still loading */
    hp_fps_meter_sample(&m, 3000, 45);
    check("spike inside window dips honestly",
          hp_fps_meter_sample(&m, 3100, 46), 9); /* 1 frame in the
              last ~1.1 s window: ~0.9 fps, shown, not hidden */
    hp_fps_meter_sample(&m, 3600, 61);   /* +15 frames, 500 ms */
    check("recovering as spike leaves window",
          hp_fps_meter_sample(&m, 4100, 76), 282);
    check("back to 30 fps once spike is out",
          hp_fps_meter_sample(&m, 4600, 91), 300);

    /* Polling gap (HUD off / pause): no averaging across it. */
    check("gap over 2 s resets",
          hp_fps_meter_sample(&m, 10000, 500), 0);
    check("fresh window after gap",
          hp_fps_meter_sample(&m, 10500, 515), 300);

    /* Heavy area, steady 12 fps. */
    hp_fps_meter_t h = { 0 };
    hp_fps_meter_sample(&h, 0, 0);
    hp_fps_meter_sample(&h, 500, 6);
    check("steady 12 fps",
          hp_fps_meter_sample(&h, 1000, 12), 120);

    /* Frequent polls (Quick Menu 100 ms) same result. */
    hp_fps_meter_t q = { 0 };
    int v = 0;
    for (int i = 0; i <= 20; i++)
        v = hp_fps_meter_sample(&q, (uint64_t)i * 100,
                                (unsigned long)(i * 3));
    check("100 ms polls at 30 fps", v, 300);

    /* Count going backwards (backend reload) resets. */
    check("count backwards resets",
          hp_fps_meter_sample(&q, 2100, 5), 0);

    if (failures) {
        printf("%d FAILURES\n", failures);
        return 1;
    }
    printf("ALL OK\n");
    return 0;
}
