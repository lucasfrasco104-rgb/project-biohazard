package ch.plum.re7recomp;

import java.io.File;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.HashMap;
import java.util.Map;
import java.util.zip.ZipEntry;
import java.util.zip.ZipFile;

/**
 * Host tests for DiagnosticPackage (item 4, diagnostic .zip in Tools).
 * Run: javac -d /tmp/diagtest \
 *   android/app/src/main/java/ch/plum/re7recomp/LogSummary.java \
 *   android/app/src/main/java/ch/plum/re7recomp/DiagnosticPackage.java \
 *   tools/TestDiagnosticPackage.java
 *      java -cp /tmp/diagtest ch.plum.re7recomp.TestDiagnosticPackage
 */
public final class TestDiagnosticPackage {
    private static int checks;

    private static void ok(boolean cond, String what) {
        checks++;
        if (!cond) throw new AssertionError("FAIL: " + what);
    }

    private static Map<String, String> unzip(File zip) throws Exception {
        Map<String, String> out = new HashMap<>();
        try (ZipFile zf = new ZipFile(zip)) {
            java.util.Enumeration<? extends ZipEntry> en = zf.entries();
            while (en.hasMoreElements()) {
                ZipEntry e = en.nextElement();
                byte[] b = zf.getInputStream(e).readAllBytes();
                out.put(e.getName(), new String(b, StandardCharsets.UTF_8));
            }
        }
        return out;
    }

    private static void write(File f, String text) throws Exception {
        f.getParentFile().mkdirs();
        Files.write(f.toPath(), text.getBytes(StandardCharsets.UTF_8));
    }

    public static void main(String[] args) throws Exception {
        File root = Files.createTempDirectory("diagpkg-test").toFile();
        long now = 1766000000000L;

        // --- Full package: log + crash + tags + config + resumo ---
        File user = new File(root, "user");
        write(new File(user, "runtime.log"),
                "[+00:01.000] boot\n"
                + "[diag] Render: 1280x720 dxvk\n"
                + "[dxgi] 1234 presents\n"
                + "[dxgi] 29.8 fps\n"
                + "[stutter] 150f p50=20.0 p99=55.5 max=210.0 ms\n"
                + "[thermal] status=3(SEVERE) effective_cap=30 adaptive=on\n"
                + "[+02:30.000] end\n");
        write(new File(user, "mali_crash_log.txt"), "mali crash here\n");
        String hotFirstBody = "vs_deadbeef 12\nps_cafef00d 34\n";
        write(new File(user, "dxvk321_cache/hp_hotfirst.txt"), hotFirstBody);
        write(new File(user, "saved_logs/re7-log-20261216-120000.tags"),
                "casa\nmali-g57\n");
        write(new File(user, "saved_logs/re7-log-20261216-130000.tags"),
                "casa\nqueda-fps\n");
        String tags = DiagnosticPackage.collectTagsText(user, "casa, mali", "casa");
        ok(tags.contains("casa") && tags.contains("mali-g57")
                && tags.contains("queda-fps"), "tags collected from sidecars");
        ok(tags.contains("Todas: casa, mali-g57, queda-fps"), "tags deduped union");
        ok(tags.contains("Últimas etiquetas usadas: casa, mali"), "last tags pref");
        ok(tags.contains("Filtro atual: casa"), "filter pref");

        File out = new File(root, "diagnostics");
        DiagnosticPackage.Result r = DiagnosticPackage.create(
                out, user, "CONFIG-SNAPSHOT-BODY", tags, "v0.5.15-exp (code 56)", now);
        ok(r.file.isFile() && r.file.getName().startsWith("re7-diagnostico-")
                && r.file.getName().endsWith(".zip"), "zip named in diagnostics dir");
        ok(r.hasRuntime && r.hasCrash && r.hasTags && r.hasHotFirst,
                "result flags full");
        Map<String, String> z = unzip(r.file);
        ok(z.keySet().equals(java.util.Set.of("MANIFEST.txt", "config_snapshot.txt",
                "resumo.txt", "etiquetas.txt", "runtime.log", "mali_crash_log.txt",
                "hp_hotfirst.txt")),
                "exact entry set, fixed names: " + z.keySet());
        ok(z.get("hp_hotfirst.txt").equals(hotFirstBody),
                "hotfirst body intact, order preserved");
        ok(z.get("config_snapshot.txt").equals("CONFIG-SNAPSHOT-BODY"), "config body");
        ok(z.get("runtime.log").contains("1234 presents"), "runtime body raw");
        ok(z.get("mali_crash_log.txt").contains("mali crash"), "crash body");
        ok(z.get("etiquetas.txt").contains("mali-g57"), "etiquetas body");
        String resumo = z.get("resumo.txt");
        ok(resumo.contains("Duração registrada: 2.5 min"), "resumo duration");
        ok(resumo.contains("Presents: 1234"), "resumo presents");
        ok(resumo.contains("Janelas de travamento: 1"), "resumo stutter");
        ok(resumo.contains("Térmica máxima: 3 (SEVERE)"), "resumo thermal");
        String manifest = z.get("MANIFEST.txt");
        ok(manifest.contains("v0.5.15-exp (code 56)"), "manifest app label");
        ok(manifest.contains("- runtime.log ("), "manifest lists runtime");
        ok(manifest.contains("- hp_hotfirst.txt ("), "manifest lists hotfirst");
        ok(manifest.contains("- nada"), "manifest nothing missing");
        ok(manifest.contains("Saves, cache JIT"), "manifest notes no saves/cache");

        // Same-second second package gets a unique name, first untouched.
        long firstLen = r.file.length();
        DiagnosticPackage.Result r2 = DiagnosticPackage.create(
                out, user, "CONFIG2", tags, "vX", now);
        ok(!r2.file.getName().equals(r.file.getName())
                && r2.file.getName().contains("-2.zip"), "unique same-second name");
        ok(r.file.length() == firstLen, "first package untouched");
        File[] parts = out.listFiles((d, n) -> n.endsWith(".part"));
        ok(parts == null || parts.length == 0, "no temp residue");

        // --- Empty phone: no log, no crash, no tags still packages ---
        File emptyUser = new File(root, "empty-user");
        emptyUser.mkdirs();
        ok(DiagnosticPackage.collectTagsText(emptyUser, "", "").isEmpty(),
                "no tags -> empty text");
        ok(DiagnosticPackage.collectTagsText(null, null, null).isEmpty(),
                "null inputs -> empty tags");
        DiagnosticPackage.Result re = DiagnosticPackage.create(
                new File(root, "diag-empty"), emptyUser, "CFG", "", "vX", now);
        ok(!re.hasRuntime && !re.hasCrash && !re.hasTags && !re.hasHotFirst,
                "empty flags");
        Map<String, String> ze = unzip(re.file);
        ok(ze.keySet().equals(java.util.Set.of("MANIFEST.txt",
                "config_snapshot.txt", "resumo.txt")), "empty entry set");
        ok(ze.get("MANIFEST.txt").contains("runtime.log:")
                && ze.get("MANIFEST.txt").contains("mali_crash_log.txt:")
                && ze.get("MANIFEST.txt").contains("sem etiquetas")
                && ze.get("MANIFEST.txt").contains(
                        "- hp_hotfirst.txt: hp_hotfirst.txt não encontrado"),
                "manifest explains every missing piece");
        ok(!ze.containsKey("hp_hotfirst.txt"), "absent hotfirst not in zip");
        ok(ze.get("resumo.txt").contains("Sem runtime.log"), "resumo explains no log");

        // --- stderr.log fallback keeps its own name ---
        File u3 = new File(root, "u3");
        write(new File(u3, "runtime.log"), "[+00:05.000] hi\n");
        write(new File(u3, "stderr.log"), "stderr body\n");
        DiagnosticPackage.Result r3 = DiagnosticPackage.create(
                new File(root, "diag3"), u3, "CFG", "", "vX", now);
        Map<String, String> z3 = unzip(r3.file);
        ok(z3.containsKey("stderr.log") && !z3.containsKey("mali_crash_log.txt"),
                "stderr fallback name");
        ok(r3.hasCrash, "stderr counts as crash file");

        // --- Oversized runtime: tail capped, manifest + resumo say so ---
        File u4 = new File(root, "u4");
        u4.mkdirs();
        StringBuilder big = new StringBuilder();
        String line = "[+00:01.000] padding padding padding padding\n";
        while (big.length() < DiagnosticPackage.MAX_RUNTIME_BYTES + 100000)
            big.append(line);
        big.append("[+09:59.000] TAIL-MARKER\n");
        write(new File(u4, "runtime.log"), big.toString());
        DiagnosticPackage.Result r4 = DiagnosticPackage.create(
                new File(root, "diag4"), u4, "CFG", "", "vX", now);
        Map<String, String> z4 = unzip(r4.file);
        ok(z4.get("runtime.log").length() <= DiagnosticPackage.MAX_RUNTIME_BYTES,
                "runtime tail capped");
        ok(z4.get("runtime.log").contains("TAIL-MARKER"), "tail keeps the end");
        ok(z4.get("MANIFEST.txt").contains("começo truncado"),
                "manifest notes truncation");
        ok(z4.get("resumo.txt").contains("cauda do log"),
                "resumo notes tail parse");

        // --- Oversized crash log: tail capped, 16 KB boot head kept ---
        File u4c = new File(root, "u4c");
        u4c.mkdirs();
        StringBuilder bigCrash = new StringBuilder("[FristOneRR] kraid mask=0x0\n");
        String padLine = "shader compile padding padding padding padding\n";
        while (bigCrash.length() < DiagnosticPackage.MAX_CRASH_BYTES + 100000)
            bigCrash.append(padLine);
        bigCrash.append("CRASH-TAIL-MARKER\n");
        write(new File(u4c, "mali_crash_log.txt"), bigCrash.toString());
        DiagnosticPackage.Result r4c = DiagnosticPackage.create(
                new File(root, "diag4c"), u4c, "CFG", "", "vX", now);
        Map<String, String> z4c = unzip(r4c.file);
        ok(z4c.get("mali_crash_log.txt").contains("CRASH-TAIL-MARKER"),
                "crash tail keeps the end");
        ok(!z4c.get("mali_crash_log.txt").contains("kraid mask=0x0"),
                "crash tail drops the boot head");
        ok(z4c.containsKey(DiagnosticPackage.ENTRY_CRASH_HEAD)
                && z4c.get(DiagnosticPackage.ENTRY_CRASH_HEAD)
                        .contains("kraid mask=0x0"),
                "crash boot head kept in its own entry");
        ok(z4c.get(DiagnosticPackage.ENTRY_CRASH_HEAD).length()
                <= DiagnosticPackage.MAX_CRASH_HEAD_BYTES,
                "crash head capped at 16 KiB");
        ok(z4c.get("MANIFEST.txt").contains(DiagnosticPackage.ENTRY_CRASH_HEAD),
                "manifest lists the crash head");
        // Small crash logs ship whole: no head entry.
        ok(!z.containsKey(DiagnosticPackage.ENTRY_CRASH_HEAD),
                "no head entry when crash log fits in the tail");

        // --- Symlink sources are refused, never followed ---
        File u5 = new File(root, "u5");
        u5.mkdirs();
        File secret = new File(root, "outside-secret.txt");
        write(secret, "SECRET-OUTSIDE\n");
        boolean linked = true;
        try {
            Files.createSymbolicLink(new File(u5, "runtime.log").toPath(),
                    secret.toPath());
            Files.createSymbolicLink(new File(u5, "mali_crash_log.txt").toPath(),
                    secret.toPath());
            File cache5 = new File(u5, "dxvk321_cache");
            cache5.mkdirs();
            Files.createSymbolicLink(new File(cache5, "hp_hotfirst.txt").toPath(),
                    secret.toPath());
            File saved = new File(u5, "saved_logs");
            saved.mkdirs();
            Files.createSymbolicLink(new File(saved, "x.tags").toPath(),
                    secret.toPath());
        } catch (Exception e) {
            linked = false;
        }
        if (linked) {
            ok(DiagnosticPackage.collectTagsText(u5, "", "").isEmpty(),
                    "symlink sidecar not read");
            DiagnosticPackage.Result r5 = DiagnosticPackage.create(
                    new File(root, "diag5"), u5, "CFG", "", "vX", now);
            Map<String, String> z5 = unzip(r5.file);
            ok(!z5.containsKey("runtime.log")
                    && !z5.containsKey("mali_crash_log.txt")
                    && !z5.containsKey("hp_hotfirst.txt") && !r5.hasHotFirst,
                    "symlink log/crash/hotfirst excluded");
            ok(z5.get("MANIFEST.txt").contains("link simbólico"),
                    "manifest notes symlink refusal");
            for (String body : z5.values())
                ok(!body.contains("SECRET-OUTSIDE"), "outside content never shipped");
            // Symlinked destination folder is refused outright.
            File linkOut = new File(root, "diag-link");
            Files.createSymbolicLink(linkOut.toPath(),
                    new File(root, "diag5").toPath());
            boolean refused = false;
            try {
                DiagnosticPackage.create(linkOut, u5, "CFG", "", "vX", now);
            } catch (java.io.IOException e) {
                refused = true;
            }
            ok(refused, "symlink destination refused");
            // Symlinked saved_logs folder is not read at all.
            File u6 = new File(root, "u6");
            u6.mkdirs();
            File realSaved = new File(root, "real-saved");
            write(new File(realSaved, "a.tags"), "plantada\n");
            Files.createSymbolicLink(new File(u6, "saved_logs").toPath(),
                    realSaved.toPath());
            ok(DiagnosticPackage.collectTagsText(u6, "", "").isEmpty(),
                    "symlink saved_logs folder not read");
            // Symlinked dxvk321_cache folder is not read at all.
            File u9 = new File(root, "u9");
            u9.mkdirs();
            File realCache = new File(root, "real-cache");
            write(new File(realCache, "hp_hotfirst.txt"), "SECRET-OUTSIDE\n");
            Files.createSymbolicLink(new File(u9, "dxvk321_cache").toPath(),
                    realCache.toPath());
            DiagnosticPackage.Result r9 = DiagnosticPackage.create(
                    new File(root, "diag9"), u9, "CFG", "", "vX", now);
            Map<String, String> z9 = unzip(r9.file);
            ok(!z9.containsKey("hp_hotfirst.txt") && !r9.hasHotFirst,
                    "symlink dxvk321_cache folder not read");
            ok(z9.get("MANIFEST.txt").contains(
                    "dxvk321_cache é um link simbólico"),
                    "manifest notes cache folder symlink refusal");
            for (String body : z9.values())
                ok(!body.contains("SECRET-OUTSIDE"),
                        "cache folder outside content never shipped");
        }

        // --- Oversized hp_hotfirst: HEAD capped (order = ranking) ---
        File u8 = new File(root, "u8");
        StringBuilder bigHot = new StringBuilder("vs_headmarker 1\n");
        while (bigHot.length() < DiagnosticPackage.MAX_HOTFIRST_BYTES + 100000)
            bigHot.append("ps_paddingpadding 2\n");
        bigHot.append("ps_tailmarker 3\n");
        write(new File(u8, "dxvk321_cache/hp_hotfirst.txt"), bigHot.toString());
        DiagnosticPackage.Result r8 = DiagnosticPackage.create(
                new File(root, "diag8"), u8, "CFG", "", "vX", now);
        Map<String, String> z8 = unzip(r8.file);
        ok(r8.hasHotFirst, "truncated hotfirst still included");
        ok(z8.get("hp_hotfirst.txt").length()
                == DiagnosticPackage.MAX_HOTFIRST_BYTES,
                "hotfirst capped at 1 MiB");
        ok(z8.get("hp_hotfirst.txt").contains("vs_headmarker")
                && !z8.get("hp_hotfirst.txt").contains("ps_tailmarker"),
                "hotfirst keeps head, drops tail");
        ok(z8.get("MANIFEST.txt").contains("fim truncado"),
                "manifest notes hotfirst truncation");

        // --- Oversized config text is capped with a note ---
        StringBuilder hugeCfg = new StringBuilder();
        while (hugeCfg.length() < DiagnosticPackage.MAX_TEXT_BYTES + 5000)
            hugeCfg.append("k=v\n");
        DiagnosticPackage.Result r7 = DiagnosticPackage.create(
                new File(root, "diag7"), emptyUser, hugeCfg.toString(), "", "vX", now);
        String cfg = unzip(r7.file).get("config_snapshot.txt");
        ok(cfg.contains("[truncado no pacote]"), "config cap noted in entry");

        System.out.println("TestDiagnosticPackage: " + checks + " checks OK");
    }
}
