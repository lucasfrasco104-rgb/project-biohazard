import java.lang.reflect.Method;

/**
 * Host test for FpsCap (pure Java, no Android).
 * Run: javac -d /tmp/fpscap android/app/src/main/java/ch/plum/re7recomp/FpsCap.java tools/TestFpsCap.java
 *      java -cp /tmp/fpscap TestFpsCap
 * Reflection because FpsCap is package-private.
 */
public class TestFpsCap {
    private static int failures = 0;

    private static void check(String name, Object actual, Object expected) {
        boolean ok = expected == null ? actual == null : expected.equals(actual);
        System.out.println((ok ? "PASS " : "FAIL ") + name
                + (ok ? "" : " expected=<" + expected + "> actual=<" + actual + ">"));
        if (!ok) failures++;
    }

    public static void main(String[] args) throws Exception {
        Class<?> cls = Class.forName("ch.plum.re7recomp.FpsCap");
        Method normalize = cls.getDeclaredMethod("normalize", int.class);
        Method next = cls.getDeclaredMethod("next", int.class);
        Method prev = cls.getDeclaredMethod("prev", int.class);
        normalize.setAccessible(true);
        next.setAccessible(true);
        prev.setAccessible(true);

        // Every supported step survives normalization (48 was the
        // Quick-Menu coercion bug, 40 the Launcher/native one).
        for (int v : new int[] { 30, 40, 48, 60, 0 }) {
            check("normalize " + v, normalize.invoke(null, v), v);
        }
        check("normalize 0 is Livre", normalize.invoke(null, 0), 0);
        check("normalize negative is Livre", normalize.invoke(null, -5), 0);
        check("normalize 15 clamps low", normalize.invoke(null, 15), 30);
        check("normalize 240 clamps high", normalize.invoke(null, 240), 60);
        check("normalize 35 ties low", normalize.invoke(null, 35), 30);
        check("normalize 44 ties low", normalize.invoke(null, 44), 40);
        check("normalize 45 nearest", normalize.invoke(null, 45), 48);

        // Quick Menu ascending cycle covers the whole domain.
        check("next 30", next.invoke(null, 30), 40);
        check("next 40", next.invoke(null, 40), 48);
        check("next 48", next.invoke(null, 48), 60);
        check("next 60 to Livre", next.invoke(null, 60), 0);
        check("next Livre wraps", next.invoke(null, 0), 30);

        // Launcher descending cycle covers the same domain.
        check("prev 60", prev.invoke(null, 60), 48);
        check("prev 48", prev.invoke(null, 48), 40);
        check("prev 40", prev.invoke(null, 40), 30);
        check("prev 30 to Livre", prev.invoke(null, 30), 0);
        check("prev Livre wraps", prev.invoke(null, 0), 60);

        if (failures > 0) {
            System.out.println(failures + " FAILURES");
            System.exit(1);
        }
        System.out.println("ALL OK");
    }
}
