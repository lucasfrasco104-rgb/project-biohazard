package ch.plum.re7recomp;

/**
 * Single FPS-cap domain shared by the Launcher settings row, the
 * hero profiles (Mali G99 = 30, Balanced = 48), the in-game Quick
 * Menu and the native boot parse (android_main.c W64_FPS_CAP).
 *
 * Before this, the domains disagreed: Launcher/native knew
 * {30, 48, 60} while the Quick Menu knew {30, 40, 60} and coerced
 * a stored 48 to 60 on screen (the pacer still ran 48), and a
 * Quick-Menu 40 was displayed as 60 in the Launcher and parsed as
 * 60 by the native seed/diag path (the pacer still ran 40). Both
 * intermediate steps are kept -- 40 from the Quick Menu, 48 from
 * the Launcher/thermal ceiling -- so no existing choice is lost;
 * every surface now cycles and displays the same set. 0 is the
 * pacer's "uncapped" sentinel (Quick Menu "Livre", HP_FPS_LIMIT /
 * W64_FPS_CAP semantics in hp_d3d11.cpp; ThermalPolicy already
 * treats it as uncapped), ranked above every finite cap.
 *
 * Pure Java, no Android types, host-testable
 * (tools/TestFpsCap.java).
 */
final class FpsCap {
    private FpsCap() { }

    static final int[] VALUES = { 30, 40, 48, 60, 0 };

    /** Exact value if supported, else the nearest supported cap
     *  (ties to the lower step); out-of-range clamps to the ends.
     *  A legacy/foreign pref therefore lands on a real step
     *  instead of being silently shown as a different cap. */
    static int normalize(int cap) {
        if (cap <= 0) return 0; /* uncapped sentinel, never coerced */
        int best = 30;
        for (int v : VALUES) {
            if (v > 0 && Math.abs(cap - v) < Math.abs(cap - best)) best = v;
        }
        return best;
    }

    /** Quick Menu cycle: ascending, 60 -> Livre (0) -> 30. */
    static int next(int cap) {
        int n = normalize(cap);
        for (int i = 0; i < VALUES.length; i++) {
            if (VALUES[i] == n) return VALUES[(i + 1) % VALUES.length];
        }
        return VALUES[0];
    }

    /** Launcher settings cycle: descending (its historical
     *  60 -> 48 -> 30 direction), 30 -> Livre (0) -> 60. */
    static int prev(int cap) {
        int n = normalize(cap);
        for (int i = 0; i < VALUES.length; i++) {
            if (VALUES[i] == n) {
                return VALUES[(i + VALUES.length - 1) % VALUES.length];
            }
        }
        return VALUES[VALUES.length - 1];
    }
}
