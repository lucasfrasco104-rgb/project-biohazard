package ch.plum.re7recomp;

import android.util.Log;

import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.security.MessageDigest;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Comparator;
import java.util.List;
import java.util.Locale;

/**
 * Profile-guided shader warmup support (owner request
 * 2026-12-19): while playing, DXVK records the shader/pipeline
 * combinations actually used into its per-backend cache dir
 * (dxvk*_cache: state cache + vk_pipeline.cache + shader cache,
 * see android_main.c). On the next boot DXVK's own state-cache
 * workers precompile those recorded combinations in the
 * background -- that mechanism already exists upstream and is
 * what "pre-compiling on the next opening" means here; this
 * class does NOT compile shaders itself and promises no FPS.
 *
 * What this class adds, honestly and only this:
 *  - inventory: after a session (launcher return) and at
 *    launcher start, record every backend cache file (name,
 *    size, SHA-256) into user/shader_warmup_inventory.txt
 *    (atomic tmp+rename), so a log/diagnostic proves which
 *    recorded combinations exist for the next boot;
 *  - atomic backup: each cache file gets a .warmup-bak copy
 *    (tmp+rename, only when content changed), so a crash or a
 *    truncated write cannot silently lose the combinations
 *    recorded while playing;
 *  - restore: a primary cache file that is missing or zero
 *    bytes is restored from its backup before the next launch.
 *    A non-empty primary is NEVER overwritten (it is newer
 *    than the backup by construction). DXVK/the driver still
 *    validate cache contents themselves on load.
 *
 * Runs on a background thread from the launcher; never blocks
 * PLAY and shows no progress (DXVK exposes no warmup progress
 * API to report). Cache dirs are per-DXVK-backend and are
 * never mixed or copied across backends.
 */
final class ShaderWarmup {
    private static final String TAG = "RE7Recomp";
    private static final String BAK_SUFFIX = ".warmup-bak";
    private static final long MAX_BACKUP_BYTES = 256L * 1024 * 1024;

    private ShaderWarmup() { }

    /** One inventory/backup/restore pass over userDir/dxvk*_cache.
     *  Synchronized: two passes (start + return-from-game) must
     *  never share the same .tmp names concurrently. */
    static synchronized void runPass(File userDir) {
        try {
            if (userDir == null || !userDir.isDirectory()) return;
            File[] dirs = userDir.listFiles((d, name) ->
                    name.startsWith("dxvk") && name.endsWith("_cache"));
            StringBuilder inv = new StringBuilder();
            inv.append("# shader warmup inventory ")
                    .append(new java.util.Date()).append('\n');
            int files = 0;
            long bytes = 0;
            if (dirs != null) {
                Arrays.sort(dirs, Comparator.comparing(File::getName));
                for (File dir : dirs) {
                    if (!dir.isDirectory()) continue;
                    // Restore must also see primaries that are
                    // MISSING entirely: those are not in
                    // cacheFiles(dir), only their .warmup-bak is.
                    for (File bak : backupFiles(dir)) {
                        String name = bak.getName();
                        restoreIfMissingOrEmpty(new File(dir,
                                name.substring(0, name.length()
                                        - BAK_SUFFIX.length())));
                    }
                    for (File f : cacheFiles(dir)) {
                        if (!f.isFile() || f.length() == 0) continue;
                        String sha = sha256(f);
                        inv.append(dir.getName()).append('/')
                                .append(f.getName())
                                .append(" size=").append(f.length())
                                .append(" sha256=").append(sha)
                                .append('\n');
                        files++;
                        bytes += f.length();
                        backupIfChanged(f, sha);
                    }
                }
            }
            inv.append("# total files=").append(files)
                    .append(" bytes=").append(bytes).append('\n');
            writeAtomic(new File(userDir, "shader_warmup_inventory.txt"),
                    inv.toString().getBytes(StandardCharsets.UTF_8));
            Log.i(TAG, "[shader-warmup] inventory files=" + files
                    + " bytes=" + bytes
                    + " (recorded combinations preserved for DXVK"
                    + " background precompile on next boot)");
        } catch (Exception e) {
            // Warmup bookkeeping must never break the launcher.
            Log.w(TAG, "[shader-warmup] pass failed: " + e);
        }
    }

    private static List<File> cacheFiles(File dir) {
        List<File> out = new ArrayList<>();
        File[] all = dir.listFiles();
        if (all == null) return out;
        Arrays.sort(all, Comparator.comparing(File::getName));
        for (File f : all) {
            String n = f.getName().toLowerCase(Locale.ROOT);
            if (!f.isFile()) continue;
            if (n.endsWith(BAK_SUFFIX) || n.endsWith(".tmp")) continue;
            // Only known DXVK cache payloads: state cache,
            // Vulkan pipeline cache, shader cache. Anything
            // else in the dir is left untouched.
            if (n.endsWith(".dxvk-cache")
                    || n.equals("vk_pipeline.cache")
                    || n.endsWith(".dxvk-shader-cache")
                    || n.endsWith(".cache")) {
                out.add(f);
            }
        }
        return out;
    }

    private static List<File> backupFiles(File dir) {
        List<File> out = new ArrayList<>();
        File[] all = dir.listFiles();
        if (all == null) return out;
        Arrays.sort(all, Comparator.comparing(File::getName));
        for (File f : all) {
            if (f.isFile() && f.getName().endsWith(BAK_SUFFIX)) {
                out.add(f);
            }
        }
        return out;
    }

    private static void restoreIfMissingOrEmpty(File primary) {
        File bak = new File(primary.getParentFile(),
                primary.getName() + BAK_SUFFIX);
        if (!bak.isFile() || bak.length() == 0) return;
        if (primary.isFile() && primary.length() > 0) return;
        try {
            copyAtomic(bak, primary, sha256(bak));
            Log.i(TAG, "[shader-warmup] restored "
                    + primary.getParentFile().getName() + "/"
                    + primary.getName() + " (" + bak.length()
                    + " bytes) from backup");
        } catch (IOException e) {
            Log.w(TAG, "[shader-warmup] restore failed for "
                    + primary.getName() + ": " + e);
        }
    }

    private static void backupIfChanged(File primary, String sha) {
        if (primary.length() > MAX_BACKUP_BYTES) return;
        File bak = new File(primary.getParentFile(),
                primary.getName() + BAK_SUFFIX);
        try {
            if (bak.isFile() && bak.length() == primary.length()
                    && sha.equals(sha256(bak))) {
                return; // unchanged: no I/O churn per launch
            }
            copyAtomic(primary, bak, sha);
        } catch (IOException e) {
            Log.w(TAG, "[shader-warmup] backup failed for "
                    + primary.getName() + ": " + e);
        }
    }

    /** Copy via tmp+rename, verified against the expected
     *  SHA-256 before the rename: if the source changed while
     *  copying (e.g. PLAY started and DXVK is writing the
     *  cache), the torn copy is discarded and the previous
     *  destination is kept. No direct-overwrite fallback:
     *  that would break atomicity exactly on failure. */
    private static void copyAtomic(File src, File dst,
                                   String expectedSha)
            throws IOException {
        File tmp = new File(dst.getParentFile(), dst.getName() + ".tmp");
        try (FileInputStream in = new FileInputStream(src);
             FileOutputStream out = new FileOutputStream(tmp)) {
            byte[] buf = new byte[64 * 1024];
            int n;
            while ((n = in.read(buf)) > 0) out.write(buf, 0, n);
            out.getFD().sync();
        }
        if (expectedSha != null && !expectedSha.equals(sha256(tmp))) {
            //noinspection ResultOfMethodCallIgnored
            tmp.delete();
            throw new IOException("source changed during copy of "
                    + src.getName() + "; previous copy kept");
        }
        if (!tmp.renameTo(dst)) {
            //noinspection ResultOfMethodCallIgnored
            tmp.delete();
            throw new IOException("atomic rename failed for "
                    + dst.getName() + "; previous copy kept");
        }
    }

    private static void writeAtomic(File dst, byte[] data)
            throws IOException {
        File tmp = new File(dst.getParentFile(), dst.getName() + ".tmp");
        try (FileOutputStream out = new FileOutputStream(tmp)) {
            out.write(data);
            out.getFD().sync();
        }
        if (!tmp.renameTo(dst)) {
            //noinspection ResultOfMethodCallIgnored
            tmp.delete();
            throw new IOException("atomic rename failed for "
                    + dst.getName());
        }
    }

    private static String sha256(File f) throws IOException {
        try {
            MessageDigest md = MessageDigest.getInstance("SHA-256");
            try (FileInputStream in = new FileInputStream(f)) {
                byte[] buf = new byte[64 * 1024];
                int n;
                while ((n = in.read(buf)) > 0) md.update(buf, 0, n);
            }
            StringBuilder sb = new StringBuilder();
            for (byte b : md.digest()) {
                sb.append(String.format(Locale.ROOT, "%02x", b));
            }
            return sb.toString();
        } catch (java.security.NoSuchAlgorithmException e) {
            throw new IOException(e);
        }
    }
}
