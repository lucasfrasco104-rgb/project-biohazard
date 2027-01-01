package ch.plum.re7recomp;

import android.os.StatFs;
import android.util.Log;

import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.text.SimpleDateFormat;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Date;
import java.util.List;
import java.util.Locale;
import java.util.zip.Deflater;
import java.util.zip.ZipEntry;
import java.util.zip.ZipOutputStream;

/**
 * Automatic save + cache backup (owner request, 0.5.13-exp).
 *
 * One ZIP per backup in the accessible backups folder
 * (Android/media/&lt;pkg&gt;/backups, see Launcher.backupDir):
 * <pre>
 *   saves/&lt;win64_save_*.bin and every other flat save file&gt;
 *   saves-fallback/&lt;only when the fallback steam_saves dir also has saves&gt;
 *   jit_cache/&lt;whole JIT cache, incl. precompile_all.state/.progress&gt;
 *   dxvk_cache/, dxvk269_cache/, dxvk1103_cache/, dxvk321_cache/,
 *   dxvk271_cache/, dxvk311_cache/, dxvk173_cache/, dxvk172_cache/, dxvk155_cache/, dxvkpan_cache/, dxvk320_cache/, dxvk310_cache/, dxvk270_cache/, dxvk262_cache/,
 *   app_process64.dxvk-cache, vk_pipeline.cache
 *   backup-info.txt   (when/why/what, restore instructions)
 * </pre>
 * Transient sweep control files (precompile_all.cancel,
 * precompile_wait.hold) and in-flight "*.tmp" writes are excluded, so
 * restoring a backup can never resurrect a cancel/hold the user has
 * since cleared.
 *
 * Safety rules:
 * - Runs only on a background thread (Launcher never calls this on the
 *   UI thread, and never while the game is running: triggers are the
 *   return to the launcher, a periodic check while the launcher is
 *   open, and right before a cache import replaces the cache folders).
 * - Written to a ".part" temp file in the same folder and renamed into
 *   place; a crash/power loss mid-write leaves at most a stale ".part"
 *   (cleaned up on the next run), never a half-written backup that
 *   looks complete. Existing backups are never overwritten (unique
 *   timestamped names).
 * - Rotation: keeps the newest {@link #KEEP} backups and at most
 *   {@link #MAX_TOTAL_BYTES} in total, pruning oldest first. The
 *   just-written backup is never pruned by its own run.
 * - Space: skipped (after pruning what rotation allows) when the
 *   volume cannot hold the estimated ZIP plus a safety margin, so a
 *   backup can never fill the phone.
 * - Dedup: a fingerprint of saves (name/size/mtime) + cache (per-folder
 *   bytes/count/newest mtime) is stored by the caller; an unchanged
 *   fingerprint means the newest backup already covers this state.
 * - Restore is manual only (unzip over the saves/user folders; see
 *   backup-info.txt). Nothing here ever writes into the live save or
 *   cache folders, so a backup can never overwrite the current save.
 * - Cooperative cancellation: the launcher cancels a background
 *   (return/periodic/launcher) backup when PLAY is tapped, so the
 *   game never competes with backup I/O. The flag is checked per
 *   entry, per read block and again right before the rename; a
 *   cancelled run deletes its ".part", publishes nothing, prunes
 *   nothing and reports {@link Kind#CANCELLED} (the caller then
 *   records no prefs). The pre-import backup passes no token and
 *   is therefore never cancelled this way.
 * - Consistency: every entry snapshots size+mtime at collect time.
 *   An entry that vanishes or changes size/mtime before or during
 *   its read aborts publication (".part" deleted, nothing renamed,
 *   no prune) instead of publishing a torn backup; the next
 *   trigger retries against the new state.
 */
final class AutoBackup {
    private AutoBackup() { }

    static final String TAG = "re7-auto-backup";
    static final int KEEP = 3;
    static final long MAX_TOTAL_BYTES = 1536L * 1024L * 1024L; // 1.5 GiB
    private static final long SPACE_MARGIN_BYTES = 256L * 1024L * 1024L;
    private static final String PREFIX = "re7-auto-backup-";
    /** Cache roots under userDir, in backup order. */
    private static final String[] CACHE_DIRS =
            { "jit_cache", "dxvk269_cache", "dxvk_cache", "dxvk1103_cache", "dxvk321_cache", "dxvk271_cache", "dxvk311_cache", "dxvk173_cache", "dxvk172_cache", "dxvk155_cache", "dxvkpan_cache", "dxvk320_cache", "dxvk310_cache", "dxvk270_cache", "dxvk262_cache" };
    /** Loose cache files directly under userDir. The ".tmp" sibling
     *  of vk_pipeline.cache is an in-flight write and stays out. */
    private static final String[] LOOSE_CACHE_FILES =
            { "app_process64.dxvk-cache", "vk_pipeline.cache" };

    /** Serializes every run: a pre-import backup waits for an
     *  in-flight return/periodic backup (then usually dedups). */
    private static final Object LOCK = new Object();

    enum Kind { DONE, SKIPPED_UNCHANGED, SKIPPED_EMPTY, SKIPPED_SPACE,
                CANCELLED, FAILED }

    /** Cooperative cancel token for one background run. A null
     *  token (pre-import) means "never cancel". */
    static final class Cancellation {
        private volatile boolean cancelled;
        void cancel() { cancelled = true; }
        boolean isCancelled() { return cancelled; }
    }

    private static boolean isCancelled(Cancellation c) {
        return c != null && c.isCancelled();
    }

    /** Internal abort: carries the Result kind to report (CANCELLED
     *  for PLAY, FAILED for a vanished/changed entry). Always
     *  deletes the ".part" and publishes nothing. */
    private static final class Abort extends IOException {
        final Kind kind;
        Abort(Kind kind, String message) { super(message); this.kind = kind; }
    }

    private static Result cancelledResult(String reason) {
        Log.i(TAG, "cancelled (" + reason + "): PLAY requested, "
                + "nothing published");
        return new Result(Kind.CANCELLED, null, 0L, "", "");
    }

    static final class Result {
        final Kind kind;
        final File file;          // DONE only
        final long bytes;         // DONE: ZIP size
        final String fingerprint; // state this result covers ("" if none)
        final String message;     // FAILED/SKIPPED_SPACE detail, else ""
        Result(Kind kind, File file, long bytes, String fingerprint, String message) {
            this.kind = kind;
            this.file = file;
            this.bytes = bytes;
            this.fingerprint = fingerprint != null ? fingerprint : "";
            this.message = message != null ? message : "";
        }
    }

    private static final class Entry {
        final File file;
        final String zipName;
        final long size;   // snapshot at collect time
        final long mtime;  // snapshot at collect time
        Entry(File file, String zipName) {
            this.file = file;
            this.zipName = zipName;
            this.size = file.length();
            this.mtime = file.lastModified();
        }
        /** True while the file still matches the snapshot. */
        boolean unchanged() {
            return file.isFile() && file.length() == size
                    && file.lastModified() == mtime;
        }
    }

    private static boolean isTransient(String name) {
        return name.endsWith(".tmp")
                || "precompile_all.cancel".equals(name)
                || "precompile_wait.hold".equals(name);
    }

    /** Flat save files of one dir (same rule as the manual backup:
     *  regular files only, in-flight ".tmp" skipped, ".bak" kept). */
    private static List<File> saveFilesIn(File dir) {
        List<File> out = new ArrayList<>();
        File[] list = dir != null ? dir.listFiles() : null;
        if (list != null) {
            Arrays.sort(list, (a, b) -> a.getName().compareTo(b.getName()));
            for (File f : list) {
                // The save-profile marker is launcher bookkeeping,
                // not a save: never back it up (restoring it could
                // misidentify which profile the live saves belong to).
                if (f.isFile() && !f.getName().endsWith(".tmp")
                        && !SaveProfiles.MARKER_NAME.equals(f.getName()))
                    out.add(f);
            }
        }
        return out;
    }

    private static void collectTree(File dir, String zipPrefix,
                                    List<Entry> out, long[] stats) {
        File[] list = dir.listFiles();
        if (list == null) return;
        Arrays.sort(list, (a, b) -> a.getName().compareTo(b.getName()));
        for (File f : list) {
            if (f.isDirectory()) {
                collectTree(f, zipPrefix + f.getName() + "/", out, stats);
            } else if (f.isFile() && !isTransient(f.getName())) {
                Entry e = new Entry(f, zipPrefix + f.getName());
                out.add(e);
                stats[0] += e.size;                        // bytes
                stats[1]++;                                // count
                if (e.mtime > stats[2]) stats[2] = e.mtime;
            }
        }
    }

    private static List<File> existingBackups(File backupDir) {
        List<File> out = new ArrayList<>();
        File[] list = backupDir != null ? backupDir.listFiles() : null;
        if (list != null) {
            for (File f : list) {
                String n = f.getName();
                if (f.isFile() && n.startsWith(PREFIX) && n.endsWith(".zip")) out.add(f);
            }
        }
        // Timestamped names sort chronologically; mtime breaks ties.
        out.sort((a, b) -> {
            int c = a.getName().compareTo(b.getName());
            return c != 0 ? c : Long.compare(a.lastModified(), b.lastModified());
        });
        return out;
    }

    /** Deletes stale ".part" files and prunes rotation overflow.
     *  {@code protect} (the just-written backup) is never deleted. */
    private static void prune(File backupDir, File protect) {
        File[] list = backupDir.listFiles();
        if (list != null) {
            long staleBefore = System.currentTimeMillis() - 60L * 60L * 1000L;
            for (File f : list) {
                if (f.isFile() && f.getName().endsWith(".part")
                        && f.lastModified() < staleBefore) {
                    //noinspection ResultOfMethodCallIgnored
                    f.delete();
                }
            }
        }
        List<File> backups = existingBackups(backupDir);
        long total = 0L;
        for (File f : backups) total += f.length();
        int i = 0;
        // Never delete the last remaining backup, even if it alone
        // exceeds the total cap: one oversized backup beats none.
        while (backups.size() - i > 1
                && (backups.size() - i > KEEP || total > MAX_TOTAL_BYTES)) {
            File victim = backups.get(i);
            if (protect != null && victim.equals(protect)) break;
            long len = victim.length();
            if (victim.delete()) {
                total -= len;
                Log.i(TAG, "pruned old backup " + victim.getName()
                        + " (" + (len >> 20) + " MiB)");
                i++;
            } else {
                break; // cannot delete: stop rather than spin
            }
        }
    }

    /**
     * Runs one backup synchronously on the caller's (background)
     * thread. {@code lastFingerprint} is the fingerprint of the newest
     * completed backup ("" if none); an unchanged state is skipped
     * unless {@code force} (pre-import: the caller still wants the
     * guarantee, but an identical fingerprint already is that
     * guarantee, so force only bypasses the caller's time throttle,
     * not the dedup). {@code cancellation} is the PLAY token for
     * background runs, or null for the pre-import backup, which
     * must run to completion (or fail) before the import swaps the
     * cache folders.
     */
    static Result run(File backupDir, File saveDir, File fallbackSaveDir,
                      File userDir, String reason, String appVersion,
                      String lastFingerprint, String lastBackupName,
                      Cancellation cancellation, boolean includeJit) {
        synchronized (LOCK) {
            try {
                return runLocked(backupDir, saveDir, fallbackSaveDir,
                        userDir, reason, appVersion, lastFingerprint,
                        lastBackupName, cancellation, includeJit);
            } catch (Exception e) {
                Log.w(TAG, "backup failed (" + reason + "): " + e);
                return new Result(Kind.FAILED, null, 0L, "",
                        String.valueOf(e.getMessage()));
            }
        }
    }

    private static Result runLocked(File backupDir, File saveDir,
                                    File fallbackSaveDir, File userDir,
                                    String reason, String appVersion,
                                    String lastFingerprint,
                                    String lastBackupName,
                                    Cancellation cancellation,
                                    boolean includeJit)
            throws IOException {
        // PLAY already tapped while this run was queued: publish
        // and prune nothing at all.
        if (isCancelled(cancellation)) return cancelledResult(reason);
        if (!backupDir.exists() && !backupDir.mkdirs()) {
            throw new IOException("cannot create " + backupDir.getAbsolutePath());
        }
        prune(backupDir, null);

        // ---- collect sources + fingerprint ----
        List<Entry> entries = new ArrayList<>();
        StringBuilder fp = new StringBuilder();
        long sourceBytes = 0L;
        int saveCount = 0;
        boolean sameSaveDir;
        try {
            sameSaveDir = saveDir.getCanonicalPath()
                    .equals(fallbackSaveDir.getCanonicalPath());
        } catch (Exception e) {
            sameSaveDir = saveDir.equals(fallbackSaveDir);
        }
        for (int pass = 0; pass < 2; pass++) {
            if (pass == 1 && sameSaveDir) break;
            File dir = pass == 0 ? saveDir : fallbackSaveDir;
            String prefix = pass == 0 ? "saves/" : "saves-fallback/";
            for (File f : saveFilesIn(dir)) {
                Entry e = new Entry(f, prefix + f.getName());
                entries.add(e);
                fp.append(prefix).append(f.getName()).append(':')
                        .append(e.size).append(':')
                        .append(e.mtime).append(';');
                sourceBytes += e.size;
                saveCount++;
            }
        }
        long cacheBytes = 0L;
        for (String top : CACHE_DIRS) {
            // Automatic backups (return/launcher/periodic/quick-menu)
            // leave the JIT cache out: it is ~1.9 GB of big binaries
            // that change every session (the fingerprint never
            // repeats), so every backup read ~1.9 GB and wrote ~590 MB
            // in 70-80 s of FUSE I/O that froze the launcher. Saves and
            // DXVK pipelines stay (tens of MB, a few seconds). Only the
            // pre-import guard still takes the whole cache.
            if (!includeJit && "jit_cache".equals(top)) continue;
            File dir = new File(userDir, top);
            if (!dir.isDirectory()) continue;
            long[] stats = new long[3];
            int before = entries.size();
            collectTree(dir, top + "/", entries, stats);
            if (entries.size() == before) continue;
            fp.append(top).append(':').append(stats[0]).append(':')
                    .append(stats[1]).append(':').append(stats[2]).append(';');
            sourceBytes += stats[0];
            cacheBytes += stats[0];
        }
        for (String loose : LOOSE_CACHE_FILES) {
            File f = new File(userDir, loose);
            if (!f.isFile()) continue;
            Entry e = new Entry(f, loose);
            entries.add(e);
            fp.append(loose).append(':').append(e.size)
                    .append(':').append(e.mtime).append(';');
            sourceBytes += e.size;
            cacheBytes += e.size;
        }
        // Backups without the JIT cache cover a different set of files
        // than the full (pre-import) ones, so they live in their own
        // fingerprint namespace. Without the "nj:" prefix the quick-menu
        // backup taken inside the game (saves + DXVK only) would equal
        // the automatic return-from-game backup and dedup would skip
        // the one that actually carries the newest save.
        String fingerprint = (includeJit ? "" : "nj:") + fp.toString();
        // Cancelled while collecting: no space-gate prune either.
        if (isCancelled(cancellation)) return cancelledResult(reason);
        if (entries.isEmpty()) {
            Log.i(TAG, "skipped (" + reason + "): no saves or cache yet");
            return new Result(Kind.SKIPPED_EMPTY, null, 0L, "", "");
        }
        // Dedup only when the backup that covered this fingerprint
        // still exists (the user may have deleted it by hand).
        if (fingerprint.equals(lastFingerprint)
                && lastBackupName != null && !lastBackupName.isEmpty()
                && new File(backupDir, lastBackupName).isFile()) {
            Log.i(TAG, "skipped (" + reason + "): unchanged since last backup");
            return new Result(Kind.SKIPPED_UNCHANGED, null, 0L, fingerprint, "");
        }

        // ---- space gate (prune first, then decide) ----
        long estimate = sourceBytes + sourceBytes / 50L + 16L * 1024L * 1024L;
        long available = new StatFs(backupDir.getAbsolutePath()).getAvailableBytes();
        if (available < estimate + SPACE_MARGIN_BYTES) {
            // Rotation already ran; dropping to a single older backup
            // is the most a new backup may displace on its own.
            List<File> backups = existingBackups(backupDir);
            for (int i = 0; i + 1 < backups.size()
                    && available < estimate + SPACE_MARGIN_BYTES; i++) {
                if (isCancelled(cancellation)) {
                    return cancelledResult(reason);
                }
                File victim = backups.get(i);
                long len = victim.length();
                if (victim.delete()) {
                    available += len;
                    Log.i(TAG, "pruned for space: " + victim.getName());
                }
            }
        }
        if (available < estimate + SPACE_MARGIN_BYTES) {
            String msg = "free " + (available >> 20) + " MiB, need ~"
                    + ((estimate + SPACE_MARGIN_BYTES) >> 20) + " MiB";
            Log.w(TAG, "skipped (" + reason + "): not enough space, " + msg);
            return new Result(Kind.SKIPPED_SPACE, null, 0L, "", msg);
        }

        // ---- write tmp, then rename ----
        String stamp = new SimpleDateFormat("yyyyMMdd-HHmmss", Locale.US)
                .format(new Date());
        String safeReason = reason.replaceAll("[^a-z0-9-]", "-");
        File dest = new File(backupDir, PREFIX + stamp + "-" + safeReason + ".zip");
        for (int n = 2; dest.exists(); n++) {
            dest = new File(backupDir,
                    PREFIX + stamp + "-" + safeReason + "-" + n + ".zip");
        }
        File tmp = new File(backupDir, "." + dest.getName() + ".part");
        long started = System.currentTimeMillis();
        int written = 0;
        try {
            try (ZipOutputStream zos = new ZipOutputStream(
                    new FileOutputStream(tmp))) {
                // Cache payloads barely compress; fastest level keeps
                // the background thread cheap on little cores.
                zos.setLevel(Deflater.BEST_SPEED);
                // Paths come from the real dirs, never hardcoded:
                // the .aot variant's saves live under its own
                // package, and pointing at the main app's folder
                // could make the user restore over the wrong app.
                String info = "Project Biohazard automatic backup\n"
                        + "Created: " + new Date() + "\n"
                        + "Reason: " + reason + "\n"
                        + "App: " + appVersion + "\n"
                        + "Save files: " + saveCount + "\n"
                        + "Cache bytes: " + cacheBytes + "\n"
                        + "JIT cache included: " + (includeJit ? "yes" : "no")
                        + "\n"
                        + "Backups folder: " + backupDir.getAbsolutePath() + "\n"
                        + "\nRestore (manual only, game closed):\n"
                        + "1. Copy saves/* into the accessible saves folder:\n"
                        + "   " + (saveDir != null
                                ? saveDir.getAbsolutePath()
                                : "Android/media/<this app package>/saves")
                        + "\n"
                        + "2. Copy jit_cache/ and dxvk269_cache/ (and any other\n"
                        + "   dxvk*_cache) into the user folder shown in Help,\n"
                        + "   replacing the folders there.\n"
                        + "3. Copy app_process64.dxvk-cache and\n"
                        + "   vk_pipeline.cache (when present in this ZIP)\n"
                        + "   into that same user folder.\n"
                        + "Nothing is restored automatically; the current save\n"
                        + "is never overwritten without you doing this by hand.\n";
                if (isCancelled(cancellation)) {
                    throw new Abort(Kind.CANCELLED, "cancelled before write");
                }
                zos.putNextEntry(new ZipEntry("backup-info.txt"));
                zos.write(info.getBytes(StandardCharsets.UTF_8));
                zos.closeEntry();
                byte[] buf = new byte[65536];
                for (Entry e : entries) {
                    // Cooperative cancel, checked per entry and per
                    // read block below: PLAY never waits on us and
                    // never competes with backup I/O.
                    if (isCancelled(cancellation)) {
                        throw new Abort(Kind.CANCELLED,
                                "cancelled at " + e.zipName);
                    }
                    // Vanished/changed since collect: abort the
                    // whole publication rather than publish a torn
                    // backup; the next trigger retries.
                    if (!e.unchanged()) {
                        throw new Abort(Kind.FAILED,
                                "entry vanished/changed: " + e.zipName);
                    }
                    zos.putNextEntry(new ZipEntry(e.zipName));
                    long read = 0L;
                    try (FileInputStream fis = new FileInputStream(e.file)) {
                        while (true) {
                            int n;
                            try {
                                n = fis.read(buf);
                            } catch (IOException ioe) {
                                throw new Abort(Kind.FAILED,
                                        "entry unreadable mid-backup: "
                                                + e.zipName);
                            }
                            if (n <= 0) break;
                            if (isCancelled(cancellation)) {
                                throw new Abort(Kind.CANCELLED,
                                        "cancelled in " + e.zipName);
                            }
                            read += n;
                            if (read > e.size) {
                                throw new Abort(Kind.FAILED,
                                        "entry grew mid-backup: "
                                                + e.zipName);
                            }
                            zos.write(buf, 0, n);
                        }
                    }
                    if (read != e.size || !e.unchanged()) {
                        throw new Abort(Kind.FAILED,
                                "entry changed mid-backup: " + e.zipName);
                    }
                    zos.closeEntry();
                    written++;
                }
            }
            // Last cancel check before publication: a PLAY that
            // landed during the final entry still wins.
            if (isCancelled(cancellation)) {
                throw new Abort(Kind.CANCELLED, "cancelled before rename");
            }
            if (!tmp.renameTo(dest)) {
                throw new IOException("rename failed: " + dest.getAbsolutePath());
            }
        } catch (Abort a) {
            // Cancelled or torn: delete the ".part", publish and
            // prune nothing. The caller records no prefs for
            // CANCELLED; FAILED only records the attempt throttle.
            //noinspection ResultOfMethodCallIgnored
            tmp.delete();
            if (a.kind == Kind.CANCELLED) return cancelledResult(reason);
            Log.w(TAG, "aborted (" + reason + "): " + a.getMessage());
            return new Result(Kind.FAILED, null, 0L, "", a.getMessage());
        } catch (IOException | RuntimeException e) {
            //noinspection ResultOfMethodCallIgnored
            tmp.delete();
            throw e;
        }
        // Published. Rotation is skipped if PLAY landed after the
        // rename, so launch still gets no backup I/O; the next run
        // prunes.
        if (!isCancelled(cancellation)) prune(backupDir, dest);
        long ms = System.currentTimeMillis() - started;
        Log.i(TAG, "done (" + reason + "): " + dest.getName() + " "
                + (dest.length() >> 20) + " MiB, " + written + " files"
                + ", " + ms + " ms");
        return new Result(Kind.DONE, dest, dest.length(), fingerprint, "");
    }
}
