import java.io.ByteArrayInputStream;
import java.io.File;
import java.lang.reflect.Method;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.Arrays;
import java.util.List;

/**
 * Host test for ModManager (pure Java, no Android): patch numbering,
 * registry parse/format, install (temp+rename, no overwrite) and
 * remove-only-registered. Run:
 *   javac -d /tmp/modmgr android/app/src/main/java/ch/plum/re7recomp/ModManager.java tools/TestModManager.java
 *   java -cp /tmp/modmgr TestModManager
 * Reflection because ModManager is package-private.
 */
public class TestModManager {
    private static int failures = 0;

    private static void check(String name, Object actual, Object expected) {
        boolean ok = expected == null ? actual == null : expected.equals(actual);
        System.out.println((ok ? "PASS " : "FAIL ") + name
                + (ok ? "" : " expected=<" + expected + "> actual=<" + actual + ">"));
        if (!ok) failures++;
    }

    public static void main(String[] args) throws Exception {
        Class<?> cls = Class.forName("ch.plum.re7recomp.ModManager");
        Method parse = cls.getDeclaredMethod("parsePatchNumber", String.class);
        Method next = cls.getDeclaredMethod("nextPatchNumber",
                java.util.Collection.class);
        Method name = cls.getDeclaredMethod("patchFileName", int.class);
        Method isPak = cls.getDeclaredMethod("isPakName", String.class);
        for (Method m : new Method[] { parse, next, name, isPak }) {
            m.setAccessible(true);
        }

        check("parse 001", parse.invoke(null, "re_chunk_000.pak.patch_001.pak"), 1);
        check("parse 042", parse.invoke(null, "re_chunk_000.pak.patch_042.pak"), 42);
        check("parse case", parse.invoke(null, "RE_CHUNK_000.PAK.PATCH_007.PAK"), 7);
        check("parse base", parse.invoke(null, "re_chunk_000.pak"), -1);
        check("parse junk", parse.invoke(null, "mod.pak"), -1);
        check("parse 4 digits", parse.invoke(null,
                "re_chunk_000.pak.patch_1000.pak"), -1);

        check("next empty is 002", next.invoke(null, Arrays.asList()), 2);
        check("next after 001", next.invoke(null,
                Arrays.asList("re_chunk_000.pak", "re_chunk_000.pak.patch_001.pak")), 2);
        check("next after 002+005", next.invoke(null, Arrays.asList(
                "re_chunk_000.pak.patch_002.pak",
                "re_chunk_000.pak.patch_005.pak", "other.pak")), 6);
        check("next full", next.invoke(null,
                Arrays.asList("re_chunk_000.pak.patch_999.pak")), -1);
        check("name 2", name.invoke(null, 2), "re_chunk_000.pak.patch_002.pak");
        check("name 123", name.invoke(null, 123),
                "re_chunk_000.pak.patch_123.pak");
        check("isPak yes", isPak.invoke(null, "cool mod.PAK"), true);
        check("isPak no", isPak.invoke(null, "cool.zip"), false);
        check("isPak bare", isPak.invoke(null, ".pak"), false);

        // Install / registry / remove against a temp tree.
        File root = Files.createTempDirectory("modmgr-test").toFile();
        File game = new File(root, "game");
        File user = new File(root, "user");
        File overlay = new File(user, "game_overlay");
        game.mkdirs();
        user.mkdirs();
        Files.write(new File(game, "re_chunk_000.pak.patch_001.pak").toPath(),
                "official".getBytes(StandardCharsets.UTF_8));
        File registry = new File(user, "mods_installed.txt");

        Method install = cls.getDeclaredMethod("install",
                java.io.InputStream.class, File.class, File.class, File.class,
                String.class, long.class);
        install.setAccessible(true);
        Object rec = install.invoke(null,
                new ByteArrayInputStream("moddata".getBytes(StandardCharsets.UTF_8)),
                game, overlay, registry, "cool mod.pak", 123456L);
        check("installed as 002",
                rec.getClass().getDeclaredField("patchFile").get(rec),
                "re_chunk_000.pak.patch_002.pak");
        check("patch file exists",
                new File(overlay, "re_chunk_000.pak.patch_002.pak").isFile(), true);
        check("official untouched",
                new String(Files.readAllBytes(new File(game,
                        "re_chunk_000.pak.patch_001.pak").toPath()),
                        StandardCharsets.UTF_8), "official");

        Object rec2 = install.invoke(null,
                new ByteArrayInputStream("more".getBytes(StandardCharsets.UTF_8)),
                game, overlay, registry, "second.pak", 123457L);
        check("second is 003",
                rec2.getClass().getDeclaredField("patchFile").get(rec2),
                "re_chunk_000.pak.patch_003.pak");

        // Empty and non-pak imports fail and leave nothing behind.
        boolean threw = false;
        try {
            install.invoke(null, new ByteArrayInputStream(new byte[0]),
                    game, overlay, registry, "empty.pak", 1L);
        } catch (Exception e) { threw = true; }
        check("empty rejected", threw, true);
        check("no 004 left",
                new File(overlay, "re_chunk_000.pak.patch_004.pak").exists(), false);
        threw = false;
        try {
            install.invoke(null,
                    new ByteArrayInputStream("x".getBytes(StandardCharsets.UTF_8)),
                    game, overlay, registry, "notpak.zip", 1L);
        } catch (Exception e) { threw = true; }
        check("non-pak rejected", threw, true);

        // 10107 (audit M5): a mod larger than the free-space cap
        // aborts, leaves no patch/temp behind and does not touch
        // the registry. Explicit cap via the test overload.
        Method installCapped = cls.getDeclaredMethod("install",
                java.io.InputStream.class, File.class, File.class, File.class,
                String.class, long.class, long.class);
        installCapped.setAccessible(true);
        threw = false;
        try {
            installCapped.invoke(null,
                    new ByteArrayInputStream(new byte[4096]),
                    game, overlay, registry, "huge.pak", 2L, 1024L);
        } catch (Exception e) { threw = true; }
        check("over-cap rejected", threw, true);
        check("no 004 left after cap abort",
                new File(overlay, "re_chunk_000.pak.patch_004.pak").exists(), false);
        boolean tmpLeft = false;
        String[] overlayNames = overlay.list();
        if (overlayNames != null) {
            for (String n : overlayNames) {
                if (n.startsWith("mod-import-")) tmpLeft = true;
            }
        }
        check("no temp left after cap abort", tmpLeft, false);

        // A manually placed patch is never removed; registered ones are.
        Files.write(new File(overlay, "re_chunk_000.pak.patch_050.pak").toPath(),
                "manual".getBytes(StandardCharsets.UTF_8));
        Method remove = cls.getDeclaredMethod("removeImported",
                File.class, File.class);
        remove.setAccessible(true);
        Object res = remove.invoke(null, overlay, registry);
        check("removed 2", res.getClass().getDeclaredField("removed").get(res), 2);
        check("002 gone",
                new File(overlay, "re_chunk_000.pak.patch_002.pak").exists(), false);
        check("manual 050 kept",
                new File(overlay, "re_chunk_000.pak.patch_050.pak").isFile(), true);
        check("registry cleared", registry.exists(), false);

        // Registry parse tolerates junk and refuses non-patch names.
        Method parseReg = cls.getDeclaredMethod("parseRegistry", String.class);
        parseReg.setAccessible(true);
        List<?> parsed = (List<?>) parseReg.invoke(null,
                "re_chunk_000.pak.patch_002.pak\t7\t99\tcool mod.pak\n"
                + "evil.txt\t1\t1\tnope\n"
                + "garbage line\n"
                + "re_chunk_000.pak.patch_002.pak\t7\t99\tdup.pak\n");
        check("registry parse keeps 1", parsed.size(), 1);

        if (failures > 0) {
            System.out.println(failures + " FAILURES");
            System.exit(1);
        }
        System.out.println("ALL OK");
    }
}
