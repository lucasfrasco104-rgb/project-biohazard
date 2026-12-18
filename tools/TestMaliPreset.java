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
                String.class, String.class, boolean.class, boolean.class);
        Method matchesBalanced = cls.getDeclaredMethod("matchesBalanced",
                String.class, String.class, String.class, String.class,
                int.class, String.class, String.class);
        Method effective = cls.getDeclaredMethod("effectiveProfile",
                boolean.class, boolean.class);
        Method next = cls.getDeclaredMethod("nextProfile",
                String.class, String.class);
        matchesMali.setAccessible(true);
        matchesBalanced.setAccessible(true);
        effective.setAccessible(true);
        next.setAccessible(true);

        // The winning combination the one-tap preset writes:
        // low / 540 (=960 wide) / full (=960x432 on 2400x1080) /
        // interlaced on / DXVK 3.2.1 (6.0.4 definitive; 2.6.9 is
        // the fallback) / gpl_async (GPL forced off natively on
        // Mali) / TBDR on / 30 FPS / 3 shader threads /
        // VRAM 1800 / HUD on / res-idx fix on.
        Object[] mali = { "low", "540", "full", "on", "3.2.1",
                "gpl_async", true, 30, "3", "1800", true, true };
        check("exact Mali combo matches",
                matchesMali.invoke(null, mali), true);

        // Every single manual divergence breaks the match, so the
        // hero label falls to Custom instead of claiming Mali.
        String[] names = { "gfx", "res", "aspect", "interlaced",
                "dxvk", "async", "tbdr", "fps", "shader", "vram",
                "hud", "resIdx" };
        Object[] diverged = { "balanced", "720", "16_9", "auto",
                "1.9.2", "off", false, 60, "4", "2048", false, false };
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
                null, null, false, false), false);

        // Balanced subset, exactly as its apply path writes it.
        check("exact Balanced combo matches",
                matchesBalanced.invoke(null, "balanced", "720", "auto",
                        "2.6.9", 48, "2", "2048"), true);
        check("Balanced with VRAM 1800 does not match",
                matchesBalanced.invoke(null, "balanced", "720", "auto",
                        "2.6.9", 48, "2", "1800"), false);
        check("Mali combo is not Balanced",
                matchesBalanced.invoke(null, "low", "540", "on",
                        "2.6.9", 30, "2", "1800"), false);
        check("nulls do not match Balanced",
                matchesBalanced.invoke(null, null, null, null, null,
                        0, null, null), false);

        // Effective label: only a real match may claim a profile;
        // fresh-install defaults (neither match) read as Custom.
        check("effective Mali", effective.invoke(null, true, false),
                "mali_g99");
        check("effective Balanced",
                effective.invoke(null, false, true), "balanced");
        check("effective neither is Custom",
                effective.invoke(null, false, false), "custom");
        check("effective double match prefers Mali",
                effective.invoke(null, true, true), "mali_g99");

        // Tap cycle from the effective profile: diverged (Custom)
        // applies Mali in one tap.
        check("next from Mali", next.invoke(null, "mali_g99",
                "mali_g99"), "balanced");
        check("next from Balanced", next.invoke(null, "balanced",
                "balanced"), "custom");
        check("next from Balanced values + Custom label is Mali",
                next.invoke(null, "balanced", "custom"), "mali_g99");
        check("next from Custom applies Mali",
                next.invoke(null, "custom", "mali_g99"), "mali_g99");
        check("next from unknown applies Mali",
                next.invoke(null, null, null), "mali_g99");

        // Constants the preset writes (guards against silent drift
        // of the validated values).
        check("VRAM_MB is 1800", field(cls, "VRAM_MB"), "1800");
        check("RES is 540 (960 wide)", field(cls, "RES"), "540");
        check("FPS is 30", field(cls, "FPS"), 30);
        check("DXVK_VER is 3.2.1", field(cls, "DXVK_VER"), "3.2.1");
        check("SHADER_THREADS is 3", field(cls, "SHADER_THREADS"), "3");
        check("INTERLACED is on", field(cls, "INTERLACED"), "on");
        check("TBDR_SAFE is true", field(cls, "TBDR_SAFE"), true);
        check("FPS_HUD is true", field(cls, "FPS_HUD"), true);
        check("B_VRAM_MB stays 2048", field(cls, "B_VRAM_MB"), "2048");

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
