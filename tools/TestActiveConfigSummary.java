import java.lang.reflect.Method;

/**
 * Host test for ActiveConfigSummary.format (pure Java, no Android).
 * Run: javac -d /tmp/acs android/app/src/main/java/ch/plum/re7recomp/ActiveConfigSummary.java tools/TestActiveConfigSummary.java
 *      java -cp /tmp/acs TestActiveConfigSummary
 * Reflection because ActiveConfigSummary is package-private.
 */
public class TestActiveConfigSummary {
    private static int failures = 0;

    private static void check(String name, Object actual, Object expected) {
        boolean ok = expected == null ? actual == null : expected.equals(actual);
        System.out.println((ok ? "PASS " : "FAIL ") + name
                + (ok ? "" : " expected=<" + expected + "> actual=<" + actual + ">"));
        if (!ok) failures++;
    }

    public static void main(String[] args) throws Exception {
        Class<?> cls = Class.forName("ch.plum.re7recomp.ActiveConfigSummary");
        Method format = cls.getDeclaredMethod("format", String[][].class);
        format.setAccessible(true);

        check("null groups", format.invoke(null, (Object) null), "");
        check("empty groups",
                format.invoke(null, (Object) new String[][] { }),
                "");
        check("single entry",
                format.invoke(null, (Object) new String[][] { { "Graphics: Low" } }),
                "Graphics: Low");
        check("group join + line break",
                format.invoke(null, (Object) new String[][] {
                        { "Graphics: Low", "Resolution: 540p" },
                        { "DXVK: 2.6.9", "VRAM Budget: 1800 MB" } }),
                "Graphics: Low  ·  Resolution: 540p\nDXVK: 2.6.9  ·  VRAM Budget: 1800 MB");
        check("null/blank entries dropped, no holes",
                format.invoke(null, (Object) new String[][] {
                        { "A: 1", null, "  ", "B: 2" },
                        null,
                        { null, "" },
                        { "C: 3" } }),
                "A: 1  ·  B: 2\nC: 3");
        check("entries trimmed",
                format.invoke(null, (Object) new String[][] { { "  A: 1  " } }),
                "A: 1");
        // Mirrors Launcher.updateActiveConfigSummary grouping: every
        // captioned option (26) appears, incl. turbo/perfLog/gpuProf/
        // jitCompat/resIdxFix/language (reviewer blocker, item 2).
        check("full config, 5 groups, all 26 options",
                format.invoke(null, (Object) new String[][] {
                        { "Graphics: Low", "Resolution: 540p", "Aspect: Full",
                          "Interlaced: Auto", "Frame Rate: 30" },
                        { "DXVK: 2.6.9", "Async: GPL", "Driver: PanVK",
                          "VRAM: 1800 MB", "Frame Queue: 1", "TBDR Safe: On" },
                        { "CPU Cores: Auto", "Shader Threads: 2", "Thermal: Off",
                          "Adreno Turbo: Off", "Telemetry Log: Off", "GPU Prof: Off" },
                        { "JIT Compat: Off", "JIT Precompile: On",
                          "Precompile Everything: Off", "Wait: Off",
                          "Resolution Index Fix: On", "FPS HUD: Off" },
                        { "Touch: Auto", "Rumble: Both", "Language: Português" } }),
                "Graphics: Low  ·  Resolution: 540p  ·  Aspect: Full  ·  "
                + "Interlaced: Auto  ·  Frame Rate: 30\n"
                + "DXVK: 2.6.9  ·  Async: GPL  ·  Driver: PanVK  ·  "
                + "VRAM: 1800 MB  ·  Frame Queue: 1  ·  TBDR Safe: On\n"
                + "CPU Cores: Auto  ·  Shader Threads: 2  ·  Thermal: Off  ·  "
                + "Adreno Turbo: Off  ·  Telemetry Log: Off  ·  GPU Prof: Off\n"
                + "JIT Compat: Off  ·  JIT Precompile: On  ·  "
                + "Precompile Everything: Off  ·  Wait: Off  ·  "
                + "Resolution Index Fix: On  ·  FPS HUD: Off\n"
                + "Touch: Auto  ·  Rumble: Both  ·  Language: Português");

        if (failures > 0) {
            System.out.println(failures + " FAILURE(S)");
            System.exit(1);
        }
        System.out.println("ALL PASS");
    }
}
