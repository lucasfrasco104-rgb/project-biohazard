package ch.plum.re7recomp;

import java.io.File;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;

/**
 * Host-JVM tests for ShaderWarmup hot-first metadata/order
 * (backup/restore semantics unchanged). Run:
 *   javac -d /tmp/sw-test tools/android_log_stub/android/util/Log.java \
 *     android/app/src/main/java/ch/plum/re7recomp/ShaderWarmup.java \
 *     tools/TestShaderWarmup.java
 *   java -cp /tmp/sw-test ch.plum.re7recomp.TestShaderWarmup
 */
public final class TestShaderWarmup {
    private static int checks;

    private static void check(boolean cond, String what) {
        checks++;
        if (!cond) throw new AssertionError("FAIL: " + what);
    }

    private static void write(File f, String s) throws Exception {
        f.getParentFile().mkdirs();
        Files.write(f.toPath(), s.getBytes(StandardCharsets.UTF_8));
    }

    private static String read(File f) throws Exception {
        return new String(Files.readAllBytes(f.toPath()),
                StandardCharsets.UTF_8);
    }

    public static void main(String[] args) throws Exception {
        File user = Files.createTempDirectory("sw-test").toFile();
        File d321 = new File(user, "dxvk321_cache");
        File d269 = new File(user, "dxvk269_cache");
        write(new File(d321, "vk_pipeline.cache"), "AAAA");
        write(new File(d269, "vk_pipeline.cache"), "BBBBBB");

        ShaderWarmup.runPass(user); // seed baseline
        String inv = read(new File(user, "shader_warmup_inventory.txt"));
        check(inv.contains("rank=1") && inv.contains("rank=2"),
                "inventory ranked");
        check(inv.contains("changes=0"), "first pass seeds, no changes");
        check(new File(d321, "vk_pipeline.cache.warmup-bak").isFile(),
                "backup created");

        Thread.sleep(5);
        write(new File(d269, "vk_pipeline.cache"), "BBBBBB-changed");
        ShaderWarmup.runPass(user);
        inv = read(new File(user, "shader_warmup_inventory.txt"));
        check(inv.contains("rank=1 dxvk269_cache/vk_pipeline.cache"),
                "changed cache ranks hottest");
        check(inv.contains("changes=1"), "change counted once");
        String state = read(new File(user, "shader_warmup_hotfirst.txt"));
        check(state.contains("dxvk269_cache/vk_pipeline.cache"),
                "state persisted");

        // Unchanged pass: no new change counted.
        ShaderWarmup.runPass(user);
        inv = read(new File(user, "shader_warmup_inventory.txt"));
        check(inv.contains("changes=1") && !inv.contains("changes=2"),
                "unchanged pass does not recount");

        // Restore of a missing primary still works.
        Files.delete(new File(d321, "vk_pipeline.cache").toPath());
        ShaderWarmup.runPass(user);
        check(new File(d321, "vk_pipeline.cache").isFile(),
                "missing primary restored from backup");

        // Corrupt state resets ranking, never breaks the pass.
        write(new File(user, "shader_warmup_hotfirst.txt"), "lixo\n@@@\n");
        ShaderWarmup.runPass(user);
        inv = read(new File(user, "shader_warmup_inventory.txt"));
        check(inv.contains("total files=2"),
                "corrupt state tolerated");

        System.out.println("TestShaderWarmup: " + checks + " checks PASS");
    }
}
