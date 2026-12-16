package ch.plum.re7recomp;

import java.io.File;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.text.SimpleDateFormat;
import java.util.Arrays;
import java.util.Comparator;
import java.util.Date;
import java.util.List;
import java.util.Locale;
import java.util.TimeZone;

/**
 * Host-JVM tests for LogTags (pure java.io core).
 * Run: javac -d /tmp/lt-test \
 *   android/app/src/main/java/ch/plum/re7recomp/LogTags.java \
 *   tools/TestLogTags.java
 *      java -cp /tmp/lt-test ch.plum.re7recomp.TestLogTags
 */
public final class TestLogTags {
    private static int checks;

    public static void main(String[] args) throws Exception {
        sanitize();
        parseAndFormat();
        filter();
        store();
        guards();
        symlinkGuards();
        System.out.println("TestLogTags: " + checks + " checks OK");
    }

    private static void eq(Object want, Object got, String what) {
        checks++;
        if (want == null ? got != null : !want.equals(got))
            throw new AssertionError(what + ": want <" + want + "> got <" + got + ">");
    }

    private static void ok(boolean cond, String what) {
        checks++;
        if (!cond) throw new AssertionError(what);
    }

    private static void sanitize() {
        eq("casa", LogTags.sanitizeTag("  Casa  "), "trim+lower");
        eq("entrada-casa", LogTags.sanitizeTag("Entrada da Casa".replace(" da ", "-")),
                "spaces collapse");
        eq("acao", LogTags.sanitizeTag("Ação"), "accents stripped");
        eq("mali-g57", LogTags.sanitizeTag("#Mali_G57".replace('_', '-')), "hash prefix");
        eq("mali_g57", LogTags.sanitizeTag("mali_g57"), "underscore kept");
        // Path traversal / separators can never survive.
        eq("etc-passwd", LogTags.sanitizeTag("../../etc/passwd"), "traversal");
        eq("a-b", LogTags.sanitizeTag("a/b"), "slash");
        eq("a-b", LogTags.sanitizeTag("a\\b"), "backslash");
        eq("", LogTags.sanitizeTag(".."), "dots only");
        eq("", LogTags.sanitizeTag("///"), "slashes only");
        eq("", LogTags.sanitizeTag(null), "null");
        eq("", LogTags.sanitizeTag("   "), "blank");
        eq("crash", LogTags.sanitizeTag("\u0000crash\u001f"), "control chars");
        eq("fps-30", LogTags.sanitizeTag("fps 🎮 30"), "emoji dropped");
        eq("a-b", LogTags.sanitizeTag("--a---b--"), "separator collapse/trim");
        String longTag = LogTags.sanitizeTag(
                "abcdefghijklmnopqrstuvwxyz0123456789extra");
        eq(LogTags.MAX_TAG_LEN, longTag.length(), "length cap");
        ok(!LogTags.sanitizeTag("a".repeat(31) + "-b").endsWith("-"),
                "cap trims trailing separator");
    }

    private static void parseAndFormat() {
        eq(Arrays.asList("casa", "mali", "crash"),
                LogTags.parseTags("Casa, #mali; crash\nCASA"), "parse+dedupe");
        eq(Arrays.asList("sem-virgula"),
                LogTags.parseTags("sem virgula"), "space becomes hyphen");
        eq(0, LogTags.parseTags(" , ; ").size(), "only separators");
        eq(0, LogTags.parseTags(null).size(), "null input");
        List<String> many = LogTags.parseTags(
                "a,b,c,d,e,f,g,h,i,j,k");
        eq(LogTags.MAX_TAGS, many.size(), "tag count cap");
        eq("casa, mali", LogTags.formatTags(Arrays.asList("casa", "mali")),
                "format");
        eq("", LogTags.formatTags(null), "format null");
        eq("Log Tags: casa, mali\n",
                LogTags.headerLine(Arrays.asList("casa", "mali")), "header");
        eq("", LogTags.headerLine(Arrays.asList()), "header empty");
    }

    private static void filter() {
        List<String> tags = Arrays.asList("entrada-casa", "mali-g57");
        ok(LogTags.matches(tags, ""), "empty filter matches");
        ok(LogTags.matches(tags, null), "null filter matches");
        ok(LogTags.matches(tags, "casa"), "substring term");
        ok(LogTags.matches(tags, "CASA, mali"), "AND across terms, case-free");
        ok(LogTags.matches(tags, "entráda"), "accent-free filter");
        ok(!LogTags.matches(tags, "casa, crash"), "AND fails on missing term");
        ok(!LogTags.matches(tags, "garagem"), "no hit");
        ok(!LogTags.matches(Arrays.asList(), "casa"), "untagged vs filter");
        ok(LogTags.matches(Arrays.asList(), ""), "untagged vs empty filter");
    }

    private static void store() throws Exception {
        Path tmp = Files.createTempDirectory("logtags-store");
        try {
            File dir = tmp.resolve("saved_logs").toFile();
            long t0 = 1_700_000_000_000L;
            LogTags.Entry a = LogTags.save(dir, "runtime body\n",
                    "Entrada Casa, Mali", t0);
            eq(Arrays.asList("entrada-casa", "mali"), a.tags, "save tags");
            String body = new String(Files.readAllBytes(a.file.toPath()),
                    StandardCharsets.UTF_8);
            ok(body.startsWith("Log Tags: entrada-casa, mali\nruntime body"),
                    "header prepended");
            // Same timestamp: unique name, no overwrite.
            LogTags.Entry b = LogTags.save(dir, "second\n", "crash", t0);
            ok(!a.name().equals(b.name()), "unique name same second");
            LogTags.Entry c = LogTags.save(dir, "third\n", "", t0 + 60_000L);
            eq(0, c.tags.size(), "untagged save");
            eq(3, LogTags.countSaved(dir), "count");
            eq(3, LogTags.listSaved(dir, "").size(), "list all");
            eq(1, LogTags.listSaved(dir, "casa").size(), "filter casa");
            eq(1, LogTags.listSaved(dir, "casa, mali").size(), "filter AND");
            eq(0, LogTags.listSaved(dir, "casa, crash").size(), "filter AND miss");
            eq(Arrays.asList("crash", "entrada-casa", "mali"),
                    LogTags.allTags(LogTags.listSaved(dir, "")), "allTags sorted");
            // Newest first (c saved last / latest mtime may tie: name breaks ties).
            List<LogTags.Entry> all = LogTags.listSaved(dir, "");
            ok(all.get(0).modifiedMs >= all.get(all.size() - 1).modifiedMs,
                    "newest first");
            // Edit + clear tags.
            eq(Arrays.asList("garagem"),
                    LogTags.setTags(dir, a.file, "Garagem"), "setTags");
            eq(1, LogTags.listSaved(dir, "garagem").size(), "edited filter");
            eq(0, LogTags.listSaved(dir, "casa").size(), "old tag gone");
            eq(0, LogTags.setTags(dir, a.file, "").size(), "clear tags");
            eq(3, LogTags.listSaved(dir, "").size(), "still listed untagged");
            // Corrupt sidecar is sanitized on read, never trusted raw.
            File sidecar = new File(dir,
                    b.name().replace(".txt", ".tags"));
            Files.write(sidecar.toPath(),
                    "../../evil\nOK Tag\n".getBytes(StandardCharsets.UTF_8));
            List<LogTags.Entry> evil = LogTags.listSaved(dir, "evil");
            eq(1, evil.size(), "corrupt sidecar sanitized");
            eq(Arrays.asList("evil", "ok-tag"), evil.get(0).tags,
                    "sidecar tags sanitized");
            // Stray files are not saved logs.
            Files.write(tmp.resolve("saved_logs/notes.md"),
                    "x".getBytes(StandardCharsets.UTF_8));
            eq(3, LogTags.countSaved(dir), "non-txt ignored");
            // Delete removes log + sidecar.
            LogTags.delete(dir, b.file);
            ok(!b.file.exists() && !sidecar.exists(), "delete removes both");
            eq(2, LogTags.countSaved(dir), "count after delete");
            // Oversized content refused, nothing written.
            char[] big = new char[(int) LogTags.MAX_LOG_BYTES + 1];
            Arrays.fill(big, 'x');
            boolean refused = false;
            try {
                LogTags.save(dir, new String(big), "big", t0);
            } catch (IOException e) {
                refused = true;
            }
            ok(refused, "oversized refused");
            eq(2, LogTags.countSaved(dir), "oversized wrote nothing");
        } finally {
            deleteTree(tmp);
        }
    }

    private static void guards() throws Exception {
        Path tmp = Files.createTempDirectory("logtags-guards");
        try {
            File dir = tmp.resolve("saved_logs").toFile();
            dir.mkdirs();
            File outside = tmp.resolve("outside.txt").toFile();
            Files.write(outside.toPath(), "secret".getBytes(StandardCharsets.UTF_8));
            // Symlink inside saved_logs pointing out: not listed,
            // not taggable, not deletable through the store.
            Path link = tmp.resolve("saved_logs/link.txt");
            boolean linked = true;
            try {
                Files.createSymbolicLink(link, outside.toPath());
            } catch (Exception e) {
                linked = false;
            }
            if (linked) {
                eq(0, LogTags.countSaved(dir), "symlink not listed");
                ok(throwsIo(() -> LogTags.setTags(dir, link.toFile(), "x")),
                        "setTags refuses symlink escape");
                ok(throwsIo(() -> LogTags.delete(dir, link.toFile())),
                        "delete refuses symlink escape");
                ok(throwsIo(() -> LogTags.copyText(dir, link.toFile(), 1024)),
                        "copy refuses symlink escape");
                ok(outside.exists(), "outside file untouched");
            }
            ok(throwsIo(() -> LogTags.setTags(dir, outside, "x")),
                    "setTags refuses outside file");
            ok(throwsIo(() -> LogTags.delete(dir, outside)),
                    "delete refuses outside file");
            ok(throwsIo(() -> LogTags.copyText(dir, outside, 1024)),
                    "copy refuses outside file");
            ok(outside.exists(), "outside still there");
            // Full store refuses instead of pruning labelled logs.
            for (int i = 0; i < LogTags.MAX_SAVED_LOGS; i++) {
                LogTags.save(dir, "x\n", "t" + i, 1_700_000_000_000L + i * 1000L);
            }
            eq(LogTags.MAX_SAVED_LOGS, LogTags.countSaved(dir), "filled to cap");
            boolean full = false;
            try {
                LogTags.save(dir, "x\n", "extra", 1_700_100_000_000L);
            } catch (IOException e) {
                full = e.getMessage() != null
                        && e.getMessage().contains("saved-logs full");
            }
            ok(full, "full store refuses with marker");
            eq(LogTags.MAX_SAVED_LOGS, LogTags.countSaved(dir),
                    "nothing pruned silently");
        } finally {
            deleteTree(tmp);
        }
    }

    /** Reviewer blockers: predictable-tmp symlink, saved_logs dir
     *  symlink, and copy re-validation. */
    private static void symlinkGuards() throws Exception {
        Path tmp = Files.createTempDirectory("logtags-symlink");
        try {
            File dir = tmp.resolve("saved_logs").toFile();
            dir.mkdirs();
            File victim = tmp.resolve("victim.txt").toFile();
            Files.write(victim.toPath(),
                    "victim-original".getBytes(StandardCharsets.UTF_8));
            long t0 = 1_700_000_000_000L;
            SimpleDateFormat fmt =
                    new SimpleDateFormat("yyyyMMdd-HHmmss", Locale.US);
            fmt.setTimeZone(TimeZone.getDefault());
            String base = "re7-log-" + fmt.format(new Date(t0));

            // Planted symlinks at the OLD predictable temp names:
            // save + setTags must not write through them.
            Path txtTmp = tmp.resolve("saved_logs/" + base + ".txt.tmp");
            Path tagsTmp = tmp.resolve("saved_logs/" + base + ".tags.tmp");
            boolean linked = true;
            try {
                Files.createSymbolicLink(txtTmp, victim.toPath());
                Files.createSymbolicLink(tagsTmp, victim.toPath());
            } catch (Exception e) {
                linked = false;
            }
            LogTags.Entry e = LogTags.save(dir, "body\n", "casa", t0);
            eq(base + ".txt", e.name(), "save beside planted tmp links");
            eq("victim-original", read(victim), "tmp symlink not written through");
            LogTags.setTags(dir, e.file, "garagem");
            eq("victim-original", read(victim),
                    "sidecar tmp symlink not written through");
            if (linked) {
                ok(Files.isSymbolicLink(txtTmp), "planted txt tmp left alone");
                ok(Files.isSymbolicLink(tagsTmp), "planted tags tmp left alone");
            }
            try (java.util.stream.Stream<Path> s = Files.list(dir.toPath())) {
                eq(0L, s.filter(p -> p.getFileName().toString()
                        .endsWith(".part")).count(), "no temp residue");
            }
            // Copy: current tags on top, snapshot-time header stripped.
            eq("Log Tags: garagem\nbody\n",
                    LogTags.copyText(dir, e.file, 256L * 1024L),
                    "copy uses current tags");
            LogTags.Entry lines = LogTags.save(dir,
                    "line1\nline2\nline3\n", "x", t0 + 1000L);
            eq("Log Tags: x\nline3\n",
                    LogTags.copyText(dir, lines.file, 12L),
                    "copy tail bounded, partial line dropped");

            if (linked) {
                // Alias to a real saved log inside the same dir:
                // canonical checks alone would bless it; still refused.
                Path alias = tmp.resolve("saved_logs/alias.txt");
                Files.createSymbolicLink(alias, e.file.toPath());
                eq(2, LogTags.countSaved(dir), "internal alias not listed");
                ok(throwsIo(() -> LogTags.setTags(dir, alias.toFile(), "y")),
                        "setTags refuses internal alias");
                ok(throwsIo(() -> LogTags.delete(dir, alias.toFile())),
                        "delete refuses internal alias");
                ok(throwsIo(() -> LogTags.copyText(dir, alias.toFile(), 1024)),
                        "copy refuses internal alias");
                ok(e.file.exists(), "alias target intact");

                // Sidecar symlink: never read, never written through.
                LogTags.Entry f = LogTags.save(dir, "f-body\n", "antes",
                        t0 + 2000L);
                File sidecar = new File(dir, f.name().replace(".txt", ".tags"));
                sidecar.delete();
                Files.createSymbolicLink(sidecar.toPath(), victim.toPath());
                eq(0, LogTags.listSaved(dir, "victim").size(),
                        "sidecar symlink not read");
                ok(throwsIo(() -> LogTags.setTags(dir, f.file, "novo")),
                        "setTags refuses sidecar symlink");
                eq("victim-original", read(victim),
                        "sidecar symlink target untouched");
                ok(!LogTags.copyText(dir, f.file, 1024).contains("victim"),
                        "copy ignores sidecar symlink");

                // Dangling symlink at the predicted name is skipped.
                long t1 = t0 + 3_600_000L;
                String base1 = "re7-log-" + fmt.format(new Date(t1));
                Path dangling = tmp.resolve("saved_logs/" + base1 + ".txt");
                Files.createSymbolicLink(dangling,
                        tmp.resolve("nope.txt"));
                LogTags.Entry g = LogTags.save(dir, "g\n", "", t1);
                eq(base1 + "-2.txt", g.name(), "dangling name skipped");
                ok(Files.isSymbolicLink(dangling), "dangling link left alone");
                ok(!tmp.resolve("nope.txt").toFile().exists(),
                        "dangling target not created");

                // Entry swapped for a symlink after listing: copy
                // re-validates and refuses the secret outside.
                File secret = tmp.resolve("secret.txt").toFile();
                Files.write(secret.toPath(),
                        "secret".getBytes(StandardCharsets.UTF_8));
                g.file.delete();
                Files.createSymbolicLink(g.file.toPath(), secret.toPath());
                ok(throwsIo(() -> LogTags.copyText(dir, g.file, 1024)),
                        "copy refuses swapped entry");
                eq("secret", read(secret), "secret untouched");
            }

            // saved_logs itself a symlink to a dir outside: nothing
            // is listed, saved, tagged, copied or deleted through it.
            Path outsideDir = tmp.resolve("outside-dir");
            Files.createDirectories(outsideDir);
            File planted = outsideDir.resolve("planted.txt").toFile();
            Files.write(planted.toPath(),
                    "planted".getBytes(StandardCharsets.UTF_8));
            Path linkDirPath = tmp.resolve("linked_saved_logs");
            boolean dirLinked = true;
            try {
                Files.createSymbolicLink(linkDirPath, outsideDir);
            } catch (Exception ex) {
                dirLinked = false;
            }
            if (dirLinked) {
                File linkDir = linkDirPath.toFile();
                File viaLink = new File(linkDir, "planted.txt");
                eq(0, LogTags.listSaved(linkDir, "").size(),
                        "symlinked saved_logs not listed");
                ok(throwsIo(() -> LogTags.save(linkDir, "x\n", "t", t0)),
                        "save refuses symlinked saved_logs");
                ok(throwsIo(() -> LogTags.setTags(linkDir, viaLink, "t")),
                        "setTags refuses symlinked saved_logs");
                ok(throwsIo(() -> LogTags.delete(linkDir, viaLink)),
                        "delete refuses symlinked saved_logs");
                ok(throwsIo(() -> LogTags.copyText(linkDir, viaLink, 1024)),
                        "copy refuses symlinked saved_logs");
                eq("planted", read(planted), "outside dir file untouched");
                eq(1L, Files.list(outsideDir).count(),
                        "nothing written into outside dir");
                // Dangling dir link: save refuses, creates nothing.
                Path danglingDir = tmp.resolve("dangling_saved_logs");
                Files.createSymbolicLink(danglingDir,
                        tmp.resolve("missing-dir"));
                ok(throwsIo(() -> LogTags.save(
                        danglingDir.toFile(), "x\n", "t", t0)),
                        "save refuses dangling saved_logs link");
                ok(!tmp.resolve("missing-dir").toFile().exists(),
                        "dangling dir target not created");
            }
        } finally {
            deleteTree(tmp);
        }
    }

    private static String read(File f) throws IOException {
        return new String(Files.readAllBytes(f.toPath()),
                StandardCharsets.UTF_8);
    }

    private interface IoCall { void run() throws Exception; }

    private static boolean throwsIo(IoCall call) {
        try {
            call.run();
            return false;
        } catch (IOException e) {
            return true;
        } catch (Exception e) {
            return false;
        }
    }

    private static void deleteTree(Path root) throws IOException {
        if (!Files.exists(root)) return;
        Files.walk(root).sorted(Comparator.reverseOrder())
                .forEach(p -> p.toFile().delete());
    }
}
