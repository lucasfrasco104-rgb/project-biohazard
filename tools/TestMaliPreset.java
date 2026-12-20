import java.lang.reflect.Field;
import java.lang.reflect.Method;

/**
 * Host test for MaliPreset (pure Java, no Android).
 * Run: javac -d /tmp/malipreset android/app/src/main/java/ch/plum/re7recomp/MaliPreset.java tools/TestMaliPreset.java
 *      java -cp /tmp/malipreset TestMaliPreset
 * Reflection because MaliPreset is package-private.
 */
public class TestMaliPreset {
    private static int failures = 0;

    private static void check(String name, Object actual, Object expected) {
        boolean ok = expected == null ? actual == null : expected.equals(actual);
        System.out.println((ok ? "PASS " : "FAIL ") + name
                + (ok ? "" : " expected=<" + expected + "> actual=<" + actual + ">"));
        if (!ok) failures++;
    }

    public static void main(String[] args) throws Exception {
        Class<?> cls = Class.forName("ch.plum.re7recomp.MaliPreset");
        Method matchesMali = cls.getDeclaredMethod("matchesMali",
                String.class, String.class, String.class, String.class,
                String.class, String.class, boolean.class, int.class,
                String.class, String.class, boolean.class, boolean.class,
                boolean.class, int.class, String.class);
        Method matchesLow = cls.getDeclaredMethod("matchesLow",
                String.class, String.class, String.class, String.class,
                String.class, String.class, boolean.class, int.class,
                String.class, String.class, boolean.class, boolean.class,
                boolean.class, int.class, String.class);
        Method matchesHigh = cls.getDeclaredMethod("matchesHigh",
                String.class, String.class, String.class, String.class,
                String.class, String.class, boolean.class, int.class,
                String.class, String.class, boolean.class, boolean.class,
                boolean.class, int.class, String.class);
        Method effective = cls.getDeclaredMethod("effectiveProfile",
                boolean.class, boolean.class, boolean.class);
        Method next = cls.getDeclaredMethod("nextProfile",
                String.class, String.class);
        matchesMali.setAccessible(true);
        matchesLow.setAccessible(true);
        matchesHigh.setAccessible(true);
        effective.setAccessible(true);
        next.setAccessible(true);

        // The winning combination the one-tap preset writes:
        // low / 540 (=960 wide) / full (=960x432 on 2400x1080) /
        // interlaced on / DXVK 3.2.1 (6.0.4 definitive; 2.6.9 is
        // the fallback) / gpl_async (GPL forced off natively on
        // Mali) / TBDR on / 30 FPS / 3 shader threads /
        // VRAM 1800 / HUD on / res-idx fix on / thermal OFF /
        // frame queue 1 / driver Auto (FristOneRR on Mali).
        Object[] mali = { "low", "540", "full", "on", "3.2.1",
                "gpl_async", true, 30, "3", "1800", true, true,
                false, 1, "auto" };
        check("exact Mali combo matches",
                matchesMali.invoke(null, mali), true);

        // Every single manual divergence breaks the match, so the
        // hero label falls to Custom instead of claiming Mali.
        String[] names = { "gfx", "res", "aspect", "interlaced",
                "dxvk", "async", "tbdr", "fps", "shader", "vram",
                "hud", "resIdx", "thermal", "frameQueue", "driver" };
        Object[] diverged = { "balanced", "720", "16_9", "auto",
                "1.9.2", "off", false, 60, "4", "2048", false, false,
                true, 2, "system" };
        for (int i = 0; i < mali.length; i++) {
            Object[] copy = mali.clone();
            copy[i] = diverged[i];
            check("Mali diverged " + names[i] + " does not match",
                    matchesMali.invoke(null, copy), false);
        }
        // The 0.5.22 config_snapshot case specifically: VRAM 2048.
        Object[] vram2048 = mali.clone();
        vram2048[9] = "2048";
        check("VRAM 2048 is not the Mali preset",
                matchesMali.invoke(null, vram2048), false);
        // Null prefs never match (and never NPE).
        check("nulls do not match Mali", matchesMali.invoke(null,
                null, null, null, null, null, null, false, 0,
                null, null, false, false, false, 0, null), false);

        // Transitions into mid (review defect): leftovers from the
        // low level (thermal on) or high level (frame queue 2), or
        // a manual driver, must NOT read as the tested mid preset;
        // the mid apply path now writes thermal=false/fq=1/Auto.
        Object[] fromLow = mali.clone(); fromLow[12] = true;
        check("low->mid leftover thermal on is not mid",
                matchesMali.invoke(null, fromLow), false);
        Object[] fromHigh = mali.clone(); fromHigh[13] = 2;
        check("high->mid leftover fq2 is not mid",
                matchesMali.invoke(null, fromHigh), false);
        Object[] manualDrv = mali.clone();
        manualDrv[14] = "bundled:panvk-faux123-rc17";
        check("manual driver is not mid",
                matchesMali.invoke(null, manualDrv), false);

        // Low-end level, exactly as its apply path writes it:
        // proven base + shader 2 / HUD off / thermal on / fq 1.
        Object[] low = { "low", "540", "full", "on", "3.2.1",
                "gpl_async", true, 30, "2", "1800", false, true,
                true, 1, "auto" };
        check("exact low combo matches",
                matchesLow.invoke(null, low), true);
        check("mid combo is not low",
                matchesLow.invoke(null, "low", "540", "full", "on",
                        "3.2.1", "gpl_async", true, 30, "3", "1800",
                        true, true, false, 1, "auto"), false);
        check("low with thermal off does not match",
                matchesLow.invoke(null, "low", "540", "full", "on",
                        "3.2.1", "gpl_async", true, 30, "2", "1800",
                        false, true, false, 1, "auto"), false);
        check("nulls do not match low",
                matchesLow.invoke(null, null, null, null, null, null,
                        null, false, 0, null, null, false, false,
                        false, 0, null), false);
        Object[] lowDrv = low.clone(); lowDrv[14] = "turnip";
        check("manual driver is not low",
                matchesLow.invoke(null, lowDrv), false);

        // High-end level: balanced / 720 / full / auto / 3.2.1 /
        // gpl_async / TBDR on / 48 / shader 3 / VRAM 3072 / HUD
        // on / res-idx on / thermal off / frame queue 2.
        Object[] high = { "balanced", "720", "full", "auto",
                "3.2.1", "gpl_async", true, 48, "3", "3072", true,
                true, false, 2, "auto" };
        check("exact high combo matches",
                matchesHigh.invoke(null, high), true);
        check("high with VRAM 2048 does not match",
                matchesHigh.invoke(null, "balanced", "720", "full",
                        "auto", "3.2.1", "gpl_async", true, 48, "3",
                        "2048", true, true, false, 2, "auto"), false);
        check("old balanced combo is not high",
                matchesHigh.invoke(null, "balanced", "720", "full",
                        "auto", "2.6.9", "gpl_async", true, 48, "2",
                        "2048", true, true, false, 1, "auto"), false);
        Object[] highDrv = high.clone(); highDrv[14] = "custom:x";
        check("manual driver is not high",
                matchesHigh.invoke(null, highDrv), false);

        // Effective label: only a real match may claim a profile;
        // fresh-install defaults (no match) read as Custom.
        check("effective low", effective.invoke(null, true, false,
                false), "mali_low");
        check("effective mid", effective.invoke(null, false, true,
                false), "mali_g99");
        check("effective high", effective.invoke(null, false, false,
                true), "mali_high");
        check("effective none is Custom",
                effective.invoke(null, false, false, false), "custom");
        check("effective double match prefers mid",
                effective.invoke(null, true, true, true), "mali_g99");

        // Tap cycle: low -> mid -> high -> custom -> low; diverged
        // (Custom values, other label) applies mid in one tap.
        check("next from low", next.invoke(null, "mali_low",
                "mali_low"), "mali_g99");
        check("next from mid", next.invoke(null, "mali_g99",
                "mali_g99"), "mali_high");
        check("next from high", next.invoke(null, "mali_high",
                "mali_high"), "custom");
        check("next from custom step is low",
                next.invoke(null, "custom", "custom"), "mali_low");
        check("next from diverged applies mid",
                next.invoke(null, "custom", "mali_g99"), "mali_g99");
        check("next from legacy balanced label applies mid",
                next.invoke(null, "custom", "balanced"), "mali_g99");
        check("next from unknown applies mid",
                next.invoke(null, null, null), "mali_g99");
        // Regression (1.0.1 button trap): the custom step keeps
        // the high values, so effective stays mali_high with the
        // stored label custom; the next tap must move to low,
        // not return custom forever.
        check("next from high values + custom label is low",
                next.invoke(null, "mali_high", "custom"), "mali_low");

        // Full tap-cycle simulation, mirroring Launcher: applying
        // low/mid/high sets stored+effective to that profile; the
        // custom step only sets the stored label and leaves the
        // effective (high) values untouched. Two full turns must
        // visit low -> mid -> high -> custom -> low -> ...
        String simEffective = "mali_low";
        String simStored = "mali_low";
        String[] cycle = { "mali_g99", "mali_high", "custom",
                "mali_low", "mali_g99", "mali_high", "custom",
                "mali_low" };
        for (int i = 0; i < cycle.length; i++) {
            String tapped = (String) next.invoke(null,
                    simEffective, simStored);
            check("cycle tap " + (i + 1) + " from effective="
                    + simEffective + " stored=" + simStored,
                    tapped, cycle[i]);
            simStored = tapped;
            if (!"custom".equals(tapped)) simEffective = tapped;
        }

        // Constants the presets write (guards against silent drift
        // of the validated mid values).
        check("VRAM_MB is 1800", field(cls, "VRAM_MB"), "1800");
        check("RES is 540 (960 wide)", field(cls, "RES"), "540");
        check("FPS is 30", field(cls, "FPS"), 30);
        check("DXVK_VER is 3.2.1", field(cls, "DXVK_VER"), "3.2.1");
        check("SHADER_THREADS is 3", field(cls, "SHADER_THREADS"), "3");
        check("INTERLACED is on", field(cls, "INTERLACED"), "on");
        check("TBDR_SAFE is true", field(cls, "TBDR_SAFE"), true);
        check("FPS_HUD is true", field(cls, "FPS_HUD"), true);
        check("L_SHADER_THREADS is 2", field(cls, "L_SHADER_THREADS"), "2");
        check("L_THERMAL is true", field(cls, "L_THERMAL"), true);
        check("H_RES is 720", field(cls, "H_RES"), "720");
        check("H_FPS is 48", field(cls, "H_FPS"), 48);
        check("H_VRAM_MB is 3072", field(cls, "H_VRAM_MB"), "3072");
        check("THERMAL is false", field(cls, "THERMAL"), false);
        check("FRAME_QUEUE is 1", field(cls, "FRAME_QUEUE"), 1);
        check("DRIVER is auto", field(cls, "DRIVER"), "auto");
        check("L_DRIVER is auto", field(cls, "L_DRIVER"), "auto");
        check("H_DRIVER is auto", field(cls, "H_DRIVER"), "auto");

        // A/B test preset CPU4+VRAM1500: constants + match logic.
        // Defaults must NOT drift: VRAM_MB stays 1800 (above).
        check("TEST_CPU_CORES is 4", field(cls, "TEST_CPU_CORES"), "4");
        check("TEST_VRAM_MB is 1500", field(cls, "TEST_VRAM_MB"), "1500");
        Method matchesTest = cls.getDeclaredMethod(
                "matchesTestPreset", String.class, String.class);
        matchesTest.setAccessible(true);
        check("test preset exact match",
                matchesTest.invoke(null, "4", "1500"), true);
        check("test preset cpu 6 no match",
                matchesTest.invoke(null, "6", "1500"), false);
        check("test preset vram 1800 no match",
                matchesTest.invoke(null, "4", "1800"), false);
        check("test preset auto/1800 (proven) no match",
                matchesTest.invoke(null, "auto", "1800"), false);
        check("test preset nulls no match",
                matchesTest.invoke(null, null, null), false);

        if (failures > 0) {
            System.out.println(failures + " FAILURES");
            System.exit(1);
        }
        System.out.println("ALL OK");
    }

    private static Object field(Class<?> cls, String name)
            throws Exception {
        Field f = cls.getDeclaredField(name);
        f.setAccessible(true);
        return f.get(null);
    }
}
