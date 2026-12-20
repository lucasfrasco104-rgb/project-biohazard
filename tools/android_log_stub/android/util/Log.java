package android.util;

/** Host-test stub only (never shipped in the APK): lets
 *  tools/TestShaderWarmup.java compile ShaderWarmup.java on a
 *  desktop JVM, where android.util.Log does not exist. */
public class Log {
    public static int i(String tag, String msg) {
        System.out.println("I " + tag + ": " + msg);
        return 0;
    }
    public static int w(String tag, String msg) {
        System.out.println("W " + tag + ": " + msg);
        return 0;
    }
}
