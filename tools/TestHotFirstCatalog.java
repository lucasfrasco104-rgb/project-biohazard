package ch.plum.re7recomp;

import java.io.File;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.security.MessageDigest;
import java.util.Locale;

/**
 * Host-JVM tests for HotFirstCatalog install/validation
 * (master catalog merge rules; DXVK-side slot allocation is
 * covered by tools/test_hotfirst_catalog.py). Run:
 *   javac -d /tmp/hfc-test tools/android_log_stub/android/util/Log.java \
 *     android/app/src/main/java/ch/plum/re7recomp/HotFirstCatalog.java \
 *     tools/TestHotFirstCatalog.java
 *   java -cp /tmp/hfc-test ch.plum.re7recomp.TestHotFirstCatalog
 */
public final class TestHotFirstCatalog {
    private static int checks;

    private static void check(boolean cond, String what) {
        checks++;
        if (!cond) throw new AssertionError("FAIL: " + what);
    }

    private static String sha(String s) throws Exception {
        MessageDigest md = MessageDigest.getInstance("SHA-256");
        StringBuilder sb = new StringBuilder();
        for (byte b : md.digest(s.getBytes(StandardCharsets.UTF_8))) {
            sb.append(String.format(Locale.ROOT, "%02x", b));
        }
        return sb.toString();
    }

    private static byte[] catalog(int version, String... entries)
            throws Exception {
        StringBuilder body = new StringBuilder();
        for (String e : entries) body.append(e).append('\n');
        String text = "# hp-hotfirst-master v1\n"
                + "# catalog_version: " + version + "\n"
                + "# dxvk: 3.2.1\n"
                + "# entries: " + entries.length + "\n"
                + "# sha256: " + sha(body.toString()) + "\n"
                + body;
        return text.getBytes(StandardCharsets.UTF_8);
    }

    private static String name(char c) {
        StringBuilder sb = new StringBuilder("fs.");
        for (int i = 0; i < 32; i++) sb.append(c);
        return sb.toString();
    }

    private static String read(File f) throws Exception {
        return new String(Files.readAllBytes(f.toPath()),
                StandardCharsets.UTF_8);
    }

    public static void main(String[] args) throws Exception {
        File user = Files.createTempDirectory("hfc-test").toFile();
        File cache = new File(user, "dxvk321_cache");
        File installed = new File(cache, "hp_hotfirst_master.txt");
        File local = new File(cache, "hp_hotfirst.txt");
        cache.mkdirs();
        Files.write(local.toPath(),
                (name('a') + " 12\n").getBytes(StandardCharsets.UTF_8));

        // Bundled placeholder v0 installs, local file untouched.
        HotFirstCatalog.install(user, catalog(0));
        check(installed.isFile(), "placeholder installed");
        check(read(installed).contains("catalog_version: 0"),
                "placeholder version");
        check(read(local).equals(name('a') + " 12\n"),
                "local recording untouched");

        // User update v2 wins over bundled v0.
        File update = new File(user, "hp_hotfirst_master_update.txt");
        Files.write(update.toPath(),
                catalog(2, name('b') + " g", name('c') + " m"));
        HotFirstCatalog.install(user, catalog(0));
        check(read(installed).contains("catalog_version: 2"),
                "update v2 installed");

        // No downgrade: bundled v1 / update v1 cannot replace v2.
        Files.write(update.toPath(), catalog(1, name('d') + " g"));
        HotFirstCatalog.install(user, catalog(1, name('e') + " g"));
        check(read(installed).contains("catalog_version: 2"),
                "downgrade refused");

        // Corrupt update ignored, installed kept.
        Files.write(update.toPath(),
                "lixo\n".getBytes(StandardCharsets.UTF_8));
        HotFirstCatalog.install(user, catalog(0));
        check(read(installed).contains("catalog_version: 2"),
                "corrupt update ignored");

        // Same version via update file replaces (explicit user act);
        // same version via bundled only does not.
        Files.write(update.toPath(), catalog(2, name('f') + " g"));
        HotFirstCatalog.install(user, catalog(0));
        check(read(installed).contains(name('f')),
                "same-version update replaces");
        Files.delete(update.toPath());
        HotFirstCatalog.install(user, catalog(2, name('9') + " g"));
        check(read(installed).contains(name('f')),
                "same-version bundled kept out");

        // Corrupt installed copy replaced by valid candidate.
        Files.write(installed.toPath(),
                "corrompido".getBytes(StandardCharsets.UTF_8));
        HotFirstCatalog.install(user, catalog(3, name('1') + " g"));
        check(read(installed).contains("catalog_version: 3"),
                "corrupt installed replaced");

        // Validation: bad entry shape, duplicate, sha lie, wrong dxvk.
        check(HotFirstCatalog.parse(catalog(4, "fs.nothex")) == null,
                "bad entry rejected");
        check(HotFirstCatalog.parse(
                catalog(4, name('a'), name('a'))) == null,
                "duplicate rejected");
        byte[] lie = catalog(4, name('a') + " g");
        String lieText = new String(lie, StandardCharsets.UTF_8)
                .replace(name('a'), name('b'));
        check(HotFirstCatalog.parse(
                lieText.getBytes(StandardCharsets.UTF_8)) == null,
                "sha mismatch rejected");
        String wrongDxvk = new String(catalog(4, name('a')),
                StandardCharsets.UTF_8).replace("3.2.1", "2.6.9");
        check(HotFirstCatalog.parse(
                wrongDxvk.getBytes(StandardCharsets.UTF_8)) == null,
                "wrong dxvk rejected");
        check(HotFirstCatalog.parse(catalog(4, name('a') + " g"))
                != null, "valid catalog parses");

        System.out.println("TestHotFirstCatalog: " + checks
                + " checks PASS");
    }
}
