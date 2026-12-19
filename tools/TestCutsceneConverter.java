package ch.plum.re7recomp;

import java.io.File;
import java.io.FileOutputStream;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;

/**
 * Host-JVM tests for CutsceneConverter (pure java.io core).
 * Run: javac -d /tmp/cc-test \
 *   android/app/src/main/java/ch/plum/re7recomp/CutsceneConverter.java \
 *   tools/TestCutsceneConverter.java
 *      java -cp /tmp/cc-test ch.plum.re7recomp.TestCutsceneConverter
 */
public final class TestCutsceneConverter {
    private static int checks;

    private static void check(boolean cond, String what) {
        checks++;
        if (!cond) throw new AssertionError("FAIL: " + what);
    }

    private static void write(File f, byte[] data) throws Exception {
        f.getParentFile().mkdirs();
        try (FileOutputStream out = new FileOutputStream(f)) {
            out.write(data);
        }
    }

    private static byte[] wmvBytes() {
        byte[] b = new byte[70000];
        byte[] guid = { 0x30, 0x26, (byte) 0xb2, 0x75, (byte) 0x8e, 0x66,
                (byte) 0xcf, 0x11, (byte) 0xa6, (byte) 0xd9, 0x00, (byte) 0xaa,
                0x00, 0x62, (byte) 0xce, 0x6c };
        System.arraycopy(guid, 0, b, 0, guid.length);
        return b;
    }

    private static byte[] mp4Bytes() {
        byte[] b = new byte[1024];
        b[3] = 24;
        System.arraycopy("ftypisom".getBytes(StandardCharsets.US_ASCII),
                0, b, 4, 8);
        return b;
    }

    public static void main(String[] args) throws Exception {
        Path base = Files.createTempDirectory("cc-test");
        File user = base.toFile();
        String hashA = "0123456789abcdef";
        String hashB = "fedcba9876543210";
        String hashC = "aaaaaaaaaaaaaaaa";

        // Missing list: A captured, B not captured, C already ready.
        write(new File(user, "videos_mp4_faltantes.txt"),
                (hashA + ".mp4 size=70000\n"
                        + hashB + ".mp4 size=123456\n"
                        + hashC + ".mp4 size=999\n"
                        + "lixo linha invalida\n").getBytes(StandardCharsets.UTF_8));
        write(new File(user, "videos_wmv/" + hashA + ".wmv"), wmvBytes());
        write(new File(user, "videos_wmv/.capture_123456"), wmvBytes());
        write(new File(user, "videos_wmv/curto.wmv"), new byte[10]);
        write(new File(user, "videos_mp4/" + hashC + ".mp4"), mp4Bytes());
        write(new File(user, "videos_mp4/quebrado.mp4"), new byte[1024]);

        CutsceneConverter.Status st = CutsceneConverter.scan(user);
        check(st.pending.size() == 1, "one pending WMV");
        check(st.ready == 1, "one ready MP4");
        check(st.missing == 1, "one missing (B)");

        // Engine missing: fail-loud, nothing touched.
        CutsceneConverter.Engine absent = new CutsceneConverter.Engine() {
            public boolean available() { return false; }
            public int convert(File w, File p, CutsceneConverter.Progress pr) {
                throw new AssertionError("must not be called");
            }
        };
        CutsceneConverter.Result r0 =
                CutsceneConverter.convertAll(user, absent, null);
        check(r0.engineMissing && r0.converted == 0, "engine missing gate");
        check(new File(user, "videos_wmv/" + hashA + ".wmv").isFile(),
                "WMV kept when engine missing");

        // Engine failure: WMV kept, no MP4, no .part left.
        CutsceneConverter.Engine failing = new CutsceneConverter.Engine() {
            public boolean available() { return true; }
            public int convert(File w, File p, CutsceneConverter.Progress pr)
                    throws RuntimeException {
                try { write(p, mp4Bytes()); } catch (Exception e) { }
                return -6;
            }
        };
        CutsceneConverter.Result r1 =
                CutsceneConverter.convertAll(user, failing, null);
        check(r1.failed == 1 && r1.converted == 0, "failure counted");
        check(new File(user, "videos_wmv/" + hashA + ".wmv").isFile(),
                "WMV kept after failure");
        check(!new File(user, "videos_mp4/" + hashA + ".mp4").exists(),
                "no MP4 after failure");
        check(!new File(user, "videos_mp4/." + hashA + ".mp4.part").exists(),
                "no .part after failure");

        // Engine success: MP4 in place, WMV removed, counts update.
        CutsceneConverter.Engine ok = new CutsceneConverter.Engine() {
            public boolean available() { return true; }
            public int convert(File w, File p, CutsceneConverter.Progress pr) {
                try { write(p, mp4Bytes()); } catch (Exception e) {
                    return -7;
                }
                if (pr != null) pr.onProgress(w.getName(), 50);
                return 0;
            }
        };
        CutsceneConverter.Result r2 =
                CutsceneConverter.convertAll(user, ok, (n, pct) -> { });
        check(r2.converted == 1 && r2.failed == 0, "converted");
        check(CutsceneConverter.isValidMp4(
                new File(user, "videos_mp4/" + hashA + ".mp4")), "MP4 valid");
        check(!new File(user, "videos_wmv/" + hashA + ".wmv").exists(),
                "WMV removed after success");
        CutsceneConverter.Status st2 = CutsceneConverter.scan(user);
        check(st2.pending.isEmpty() && st2.ready == 2 && st2.missing == 1,
                "status after conversion");

        // Invalid MP4 output from engine is rejected, WMV kept.
        write(new File(user, "videos_wmv/" + hashB + ".wmv"), wmvBytes());
        CutsceneConverter.Engine garbage = new CutsceneConverter.Engine() {
            public boolean available() { return true; }
            public int convert(File w, File p, CutsceneConverter.Progress pr) {
                try { write(p, new byte[2048]); } catch (Exception e) { }
                return 0;
            }
        };
        CutsceneConverter.Result r3 =
                CutsceneConverter.convertAll(user, garbage, null);
        check(r3.failed == 1 && r3.converted == 0, "garbage rejected");
        check(new File(user, "videos_wmv/" + hashB + ".wmv").isFile(),
                "WMV kept after garbage");

        // Cancel requested before the batch: nothing is touched.
        // hashD sorts AFTER hashB (fedc... < ffff...), so in the
        // mid-conversion cancel below B is the file converting.
        String hashD = "ffffffffffffffff";
        write(new File(user, "videos_wmv/" + hashD + ".wmv"), wmvBytes());
        CutsceneConverter.Engine preCancelled =
                new CutsceneConverter.Engine() {
            public boolean available() { return true; }
            public boolean cancelRequested() { return true; }
            public int convert(File w, File p, CutsceneConverter.Progress pr) {
                throw new AssertionError("must not be called");
            }
        };
        CutsceneConverter.Result r4 =
                CutsceneConverter.convertAll(user, preCancelled, null);
        check(r4.cancelled && r4.converted == 0 && r4.failed == 0,
                "pre-cancelled batch");
        check(new File(user, "videos_wmv/" + hashB + ".wmv").isFile()
                && new File(user, "videos_wmv/" + hashD + ".wmv").isFile(),
                "WMVs kept when pre-cancelled");

        // Cancel mid-conversion (native -12): current WMV kept,
        // .part discarded, rest of the batch untouched, and the
        // cancelled file is not counted as a failure.
        CutsceneConverter.Engine cancelling = new CutsceneConverter.Engine() {
            public boolean available() { return true; }
            public int convert(File w, File p, CutsceneConverter.Progress pr) {
                try { write(p, mp4Bytes()); } catch (Exception e) { }
                return CutsceneConverter.CODE_CANCELLED;
            }
        };
        CutsceneConverter.Result r5 =
                CutsceneConverter.convertAll(user, cancelling, null);
        check(r5.cancelled && r5.converted == 0 && r5.failed == 0,
                "mid-conversion cancel");
        check(new File(user, "videos_wmv/" + hashB + ".wmv").isFile()
                && new File(user, "videos_wmv/" + hashD + ".wmv").isFile(),
                "WMVs kept after cancel");
        check(!new File(user, "videos_mp4/." + hashB + ".mp4.part").exists(),
                "converting file's .part deleted after cancel (B)");

        // Audio-undecodable failure (-9 from native): counted as
        // failure, WMVs kept for retry, never video-only success.
        CutsceneConverter.Engine audioBad = new CutsceneConverter.Engine() {
            public boolean available() { return true; }
            public int convert(File w, File p, CutsceneConverter.Progress pr) {
                return -9;
            }
        };
        CutsceneConverter.Result r6 =
                CutsceneConverter.convertAll(user, audioBad, null);
        check(!r6.cancelled && r6.failed == 2 && r6.converted == 0,
                "audio failure counted");
        check(new File(user, "videos_wmv/" + hashB + ".wmv").isFile()
                && new File(user, "videos_wmv/" + hashD + ".wmv").isFile(),
                "WMVs kept after audio failure");
        check(r6.firstFailure != null && r6.firstFailure.contains("(-9)"),
                "audio failure code surfaced");

        // Single-flight: a second convertAll while a batch runs
        // (e.g. from a recreated Activity) must return
        // alreadyRunning and touch nothing -- above all it must
        // not delete the running batch's .part. Simulated
        // reentrantly from inside the first batch's convert().
        final boolean[] innerChecked = { false };
        CutsceneConverter.Engine reentrant = new CutsceneConverter.Engine() {
            public boolean available() { return true; }
            public int convert(File w, File p, CutsceneConverter.Progress pr) {
                try { write(p, mp4Bytes()); } catch (Exception e) { }
                CutsceneConverter.Engine mustNotRun =
                        new CutsceneConverter.Engine() {
                    public boolean available() { return true; }
                    public int convert(File w2, File p2,
                                       CutsceneConverter.Progress pr2) {
                        throw new AssertionError("second batch ran");
                    }
                };
                CutsceneConverter.Result inner =
                        CutsceneConverter.convertAll(user, mustNotRun, null);
                check(inner.alreadyRunning && inner.converted == 0
                        && inner.failed == 0 && !inner.cancelled,
                        "second batch refused as alreadyRunning");
                check(p.isFile(),
                        "running batch's .part kept by second batch");
                check(CutsceneConverter.isBatchRunning(),
                        "batch guard held during conversion");
                innerChecked[0] = true;
                return CutsceneConverter.CODE_CANCELLED;
            }
        };
        CutsceneConverter.Result r7 =
                CutsceneConverter.convertAll(user, reentrant, null);
        check(innerChecked[0], "reentrant second batch was attempted");
        check(r7.cancelled && !r7.alreadyRunning,
                "outer batch completes as cancelled");
        check(!CutsceneConverter.isBatchRunning(),
                "batch guard released after batch");
        check(new File(user, "videos_wmv/" + hashB + ".wmv").isFile()
                && new File(user, "videos_wmv/" + hashD + ".wmv").isFile(),
                "WMVs kept after single-flight test");

        System.out.println("TestCutsceneConverter: " + checks + " checks OK");
    }
}
