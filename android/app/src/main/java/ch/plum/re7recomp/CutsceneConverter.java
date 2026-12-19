package ch.plum.re7recomp;

import java.io.File;
import java.io.FileInputStream;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.ArrayList;
import java.util.Collections;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.concurrent.atomic.AtomicBoolean;

/**
 * Local cutscene conversion orchestration (pure Java, host-testable:
 * tools/TestCutsceneConverter.java).
 *
 * Flow, all on-device with the user's own files only:
 *   1. Playing a cutscene whose MP4 is missing makes the runtime
 *      capture the game's own ASF/WMV stream to
 *      user/videos_wmv/&lt;hash16&gt;.wmv (that first play still shows
 *      the grey/shim fallback -- honest limitation).
 *   2. "Converter cutscenes" in Dados e cache converts each captured
 *      WMV to user/videos_mp4/&lt;hash16&gt;.mp4 via the native engine
 *      (FFmpeg LGPL decode VC-1/WMA + MediaCodec H.264/AAC encode).
 *   3. The next play hits the MP4 override and the video appears.
 *
 * Fail-loud rules: if the native engine is not in this build,
 * nothing is converted, nothing is deleted and the caller must say
 * so. Audio that exists but cannot be decoded, and zero-frame /
 * zero-audio-sample output, are failures in the native engine
 * (codes -9/-10), never a silent video-only success. Conversion
 * is cancellable cooperatively (code -12) and every native
 * encoder wait is finite (code -11 on timeout). A WMV is deleted
 * only after its MP4 exists and validates
 * (regular file, &gt;64 B, ftyp signature -- the same check the
 * runtime override applies). Conversion writes to a .part file and
 * renames, so an interrupted conversion never leaves a broken MP4
 * that the override would try to play. Batches are single-flight
 * process-wide (static atomic guard in convertAll), so an
 * Activity recreation can never start a second batch over the
 * first one's .part.
 */
final class CutsceneConverter {
    private CutsceneConverter() { }

    interface Progress {
        void onProgress(String fileName, int percent);
    }

    /** Native return code for a user-cancelled conversion. */
    static final int CODE_CANCELLED = -12;

    /** Native engine seam. convert() writes mp4Part and returns 0
     *  on success, a negative code on failure (CODE_CANCELLED when
     *  cancel() interrupted it). cancel() may be called from any
     *  thread while convert() blocks on the worker. The caller
     *  must resetCancel() before starting a batch (on the UI
     *  thread, before the Cancel button is enabled) so a cancel
     *  tapped before the worker starts is never erased. */
    interface Engine {
        boolean available();
        int convert(File wmv, File mp4Part, Progress progress);
        default void cancel() { }
        default boolean cancelRequested() { return false; }
        default void resetCancel() { }
    }

    static final class Status {
        /** Captured WMVs waiting for conversion (sorted by name). */
        final List<File> pending = new ArrayList<>();
        /** Valid MP4 overrides already in videos_mp4/. */
        int ready;
        /** Known-missing cutscenes (videos_mp4_faltantes.txt) with
         *  neither MP4 nor captured WMV yet: play once to capture. */
        int missing;
    }

    static final class Result {
        int converted;
        int failed;
        /** WMV removed because a valid MP4 already existed. */
        int alreadyReady;
        /** Engine absent: stopped before touching anything. */
        boolean engineMissing;
        /** User cancelled: current WMV kept, .part discarded,
         *  remaining pending files untouched. */
        boolean cancelled;
        /** Another batch is already running (single-flight):
         *  this call touched nothing -- in particular it did
         *  not delete the running batch's .part. */
        boolean alreadyRunning;
        /** First failure detail for the status line (file + code). */
        String firstFailure;
    }

    static File wmvDir(File userDir) { return new File(userDir, "videos_wmv"); }
    static File mp4Dir(File userDir) { return new File(userDir, "videos_mp4"); }

    static boolean isHashName(String name, String ext) {
        if (name == null || name.length() != 16 + 1 + ext.length()) return false;
        if (!name.endsWith("." + ext)) return false;
        for (int i = 0; i < 16; i++) {
            char c = name.charAt(i);
            if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
        }
        return true;
    }

    /** Same validation the runtime MP4 override applies. */
    static boolean isValidMp4(File f) {
        if (f == null || !f.isFile() || f.length() <= 64
                || f.length() > (512L << 20)) return false;
        try (FileInputStream in = new FileInputStream(f)) {
            byte[] sig = new byte[12];
            int got = 0;
            while (got < sig.length) {
                int n = in.read(sig, got, sig.length - got);
                if (n < 0) break;
                got += n;
            }
            return got == sig.length
                    && sig[4] == 'f' && sig[5] == 't'
                    && sig[6] == 'y' && sig[7] == 'p';
        } catch (IOException e) {
            return false;
        }
    }

    static Status scan(File userDir) {
        Status st = new Status();
        Map<String, Long> missingByHash = new LinkedHashMap<>();
        File list = new File(userDir, "videos_mp4_faltantes.txt");
        if (list.isFile()) {
            try {
                for (String line : Files.readAllLines(
                        list.toPath(), StandardCharsets.UTF_8)) {
                    String[] parts = line.trim().split("\\s+");
                    if (parts.length == 0 || !isHashName(parts[0], "mp4")) continue;
                    long size = 0;
                    for (int i = 1; i < parts.length; i++) {
                        if (parts[i].startsWith("size=")) {
                            try {
                                size = Long.parseLong(parts[i].substring(5));
                            } catch (NumberFormatException ignored) { }
                        }
                    }
                    missingByHash.put(parts[0].substring(0, 16), size);
                }
            } catch (IOException ignored) {
                /* status only; a torn list must not break the launcher */
            }
        }
        File[] wmvs = wmvDir(userDir).listFiles();
        if (wmvs != null) {
            for (File f : wmvs) {
                if (f.isFile() && isHashName(f.getName(), "wmv")
                        && f.length() > 65536) {
                    st.pending.add(f);
                }
            }
        }
        Collections.sort(st.pending,
                (a, b) -> a.getName().compareTo(b.getName()));
        File[] mp4s = mp4Dir(userDir).listFiles();
        if (mp4s != null) {
            for (File f : mp4s) {
                String n = f.getName();
                boolean named = isHashName(n, "mp4")
                        || n.matches("[0-9]+\\.mp4");
                if (named && isValidMp4(f)) st.ready++;
            }
        }
        for (Map.Entry<String, Long> e : missingByHash.entrySet()) {
            String hash = e.getKey();
            boolean hasMp4 = isValidMp4(new File(mp4Dir(userDir), hash + ".mp4"))
                    || (e.getValue() > 0 && isValidMp4(
                            new File(mp4Dir(userDir), e.getValue() + ".mp4")));
            boolean hasWmv = new File(wmvDir(userDir), hash + ".wmv").isFile();
            if (!hasMp4 && !hasWmv) st.missing++;
        }
        return st;
    }

    /** Process-wide single-flight guard. Static on purpose: the
     *  Launcher Activity can be recreated (rotation, theme, font,
     *  language) while a batch runs on its worker thread, and the
     *  new instance must not start a second batch -- the second
     *  batch would delete the first batch's .part before the
     *  native engine could refuse it (-13). The guard is claimed
     *  before anything is scanned or touched. */
    private static final AtomicBoolean BATCH_RUNNING =
            new AtomicBoolean(false);

    static boolean isBatchRunning() { return BATCH_RUNNING.get(); }

    /**
     * Convert every pending WMV. Blocking: call off the UI thread.
     * Progress percent is per file (0..100, -1 when unknown).
     * Single-flight: a concurrent call returns alreadyRunning
     * immediately and touches nothing.
     */
    static Result convertAll(File userDir, Engine engine, Progress progress) {
        if (!BATCH_RUNNING.compareAndSet(false, true)) {
            Result r = new Result();
            r.alreadyRunning = true;
            return r;
        }
        try {
            return convertAllLocked(userDir, engine, progress);
        } finally {
            BATCH_RUNNING.set(false);
        }
    }

    private static Result convertAllLocked(File userDir, Engine engine,
                                           Progress progress) {
        Result r = new Result();
        Status st = scan(userDir);
        if (st.pending.isEmpty()) return r;
        if (engine == null || !engine.available()) {
            r.engineMissing = true;
            return r;
        }
        File mp4Dir = mp4Dir(userDir);
        if (!mp4Dir.isDirectory() && !mp4Dir.mkdirs() && !mp4Dir.isDirectory()) {
            r.failed = st.pending.size();
            r.firstFailure = "videos_mp4";
            return r;
        }
        for (File wmv : st.pending) {
            if (engine.cancelRequested()) {
                r.cancelled = true;
                break;
            }
            String hash = wmv.getName().substring(0, 16);
            File target = new File(mp4Dir, hash + ".mp4");
            if (isValidMp4(target)) {
                if (wmv.delete()) r.alreadyReady++;
                else r.failed++;
                continue;
            }
            /* The MP4 is usually smaller than the WMV, but never
             * start a conversion that cannot plausibly fit. */
            long usable = userDir.getUsableSpace();
            if (usable > 0 && usable < (128L << 20)) {
                r.failed++;
                if (r.firstFailure == null) r.firstFailure = wmv.getName() + " (no-space)";
                continue;
            }
            File part = new File(mp4Dir, "." + hash + ".mp4.part");
            if (part.exists() && !part.delete()) {
                r.failed++;
                if (r.firstFailure == null) r.firstFailure = wmv.getName() + " (.part)";
                continue;
            }
            int code;
            try {
                code = engine.convert(wmv, part, progress);
            } catch (RuntimeException e) {
                code = -1000;
            }
            if (code == CODE_CANCELLED) {
                if (part.exists()) part.delete();
                r.cancelled = true;
                break; /* WMV kept; rest of the batch untouched */
            }
            if (code != 0 || !isValidMp4(part)) {
                if (part.exists()) part.delete();
                r.failed++;
                if (r.firstFailure == null) {
                    r.firstFailure = wmv.getName() + " (" + code + ")";
                }
                continue; /* WMV kept: retry stays possible */
            }
            if (target.exists() && !target.delete()) {
                part.delete();
                r.failed++;
                if (r.firstFailure == null) r.firstFailure = wmv.getName() + " (rename)";
                continue;
            }
            if (!part.renameTo(target)) {
                part.delete();
                r.failed++;
                if (r.firstFailure == null) r.firstFailure = wmv.getName() + " (rename)";
                continue;
            }
            wmv.delete(); /* only now: the MP4 is in place and valid */
            r.converted++;
            if (progress != null) progress.onProgress(wmv.getName(), 100);
        }
        return r;
    }
}
