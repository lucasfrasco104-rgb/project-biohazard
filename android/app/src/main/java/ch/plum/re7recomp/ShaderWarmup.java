package ch.plum.re7recomp;

import android.util.Log;

import java.io.BufferedReader;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStreamReader;
import java.nio.charset.StandardCharsets;
import java.security.MessageDigest;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Comparator;
import java.util.HashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;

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
 * Hot-first (1.0.20-aot.1), honestly scoped: there is NO point
 * of control on our side over DXVK's compile order. The order
 * in which recorded combinations are precompiled is internal
 * to DXVK's state-cache/compiler workers; no dxvk.conf key,
 * env var or API exposes a priority, and the cache files are
 * opaque per-backend blobs (no per-shader timestamp/draw_count
 * readable or reorderable by us -- the format is internal and
 * differs across the bundled backends). So this class does NOT
 * reorder compilation and must never be described as doing so.
 *
 * What it does instead, at the granularity we really control
 * (whole cache files):
 *  - usage metadata: user/shader_warmup_hotfirst.txt tracks,
 *    per cache file, first_seen / last_seen / last_changed
 *    (epoch ms), a change counter (passes where the SHA-256
 *    differed from the previous pass = new combinations were
 *    recorded while playing) and size. A file that keeps
 *    changing is the backend in active use: that is our real
 *    "hot" signal, in place of the per-shader draw_count we
 *    do not have.
 *  - hot-first preservation: files are hashed, backed up and
 *    inventoried hottest-first (most recently changed, then
 *    most changes, then largest). If the pass is interrupted
 *    (process death, user taps PLAY immediately), the hottest
 *    recorded combinations are the ones already preserved and
 *    already read into the page cache. Restore of missing/
 *    empty primaries still runs before everything, unchanged.
 *  - inventory: user/shader_warmup_inventory.txt lists files
 *    in that hot-first order with rank + metadata, so a log/
 *    diagnostic shows which backend/cache is actually hot.
 *
 * Everything else is unchanged from the previous version:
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
 * never mixed or copied across backends. Metadata state is
 * best-effort bookkeeping: a corrupt/absent state file only
 * resets the hot ranking, never the backup/restore safety.
 */
final class ShaderWarmup {
    private static final String TAG = "RE7Recomp";
    private static final String BAK_SUFFIX = ".warmup-bak";
    private static final String STATE_NAME = "shader_warmup_hotfirst.txt";
    private static final long MAX_BACKUP_BYTES = 256L * 1024 * 1024;
    /** State entries for files that vanished are kept this long
     *  (a backend unused for a while keeps its history), then
     *  pruned so the state file cannot grow without bound. */
    private static final long STATE_KEEP_MS = 90L * 24 * 3600 * 1000;
    private static final int STATE_MAX_ENTRIES = 512;

    private ShaderWarmup() { }

    /** Usage metadata for one cache file (key = dir/name). */
    private static final class Hot {
        String key;
        long firstSeenMs;
        long lastSeenMs;
        long lastChangedMs;
        long changes;
        long size;
        String sha = "";
    }

    /** Hottest first: most recently changed, then most changes,
     *  then largest, then key (deterministic tie-break). */
    private static final Comparator<Hot> HOT_FIRST = (a, b) -> {
        int c = Long.compare(b.lastChangedMs, a.lastChangedMs);
        if (c != 0) return c;
        c = Long.compare(b.changes, a.changes);
        if (c != 0) return c;
        c = Long.compare(b.size, a.size);
        if (c != 0) return c;
        return a.key.compareTo(b.key);
    };

    /** One inventory/backup/restore pass over userDir/dxvk*_cache.
     *  Synchronized: two passes (start + return-from-game) must
     *  never share the same .tmp names concurrently. */
    static synchronized void runPass(File userDir) {
        try {
            if (userDir == null || !userDir.isDirectory()) return;
            File[] dirs = userDir.listFiles((d, name) ->
                    name.startsWith("dxvk") && name.endsWith("_cache"));
            long now = System.currentTimeMillis();

            // 1) Restore first, for every backend, exactly as
            //    before: safety before ranking. Restore must
            //    also see primaries that are MISSING entirely:
            //    those are not in cacheFiles(dir), only their
            //    .warmup-bak is.
            List<File> primaries = new ArrayList<>();
            if (dirs != null) {
                Arrays.sort(dirs, Comparator.comparing(File::getName));
                for (File dir : dirs) {
                    if (!dir.isDirectory()) continue;
                    for (File bak : backupFiles(dir)) {
                        String name = bak.getName();
                        restoreIfMissingOrEmpty(new File(dir,
                                name.substring(0, name.length()
                                        - BAK_SUFFIX.length())));
                    }
                    for (File f : cacheFiles(dir)) {
                        if (f.isFile() && f.length() > 0) primaries.add(f);
                    }
                }
            }

            // 2) Rank by the PREVIOUS pass's metadata, so the
            //    hottest files are hashed + backed up first in
            //    this pass. Unknown files rank coldest (their
            //    real age is unknown until observed once).
            Map<String, Hot> state = loadState(userDir);
            List<Hot> ranked = new ArrayList<>();
            Map<String, File> byKey = new HashMap<>();
            for (File f : primaries) {
                String key = f.getParentFile().getName()
                        + "/" + f.getName();
                byKey.put(key, f);
                Hot h = state.get(key);
                if (h == null) {
                    h = new Hot();
                    h.key = key;
                    // 0 = never observed: ranks coldest this
                    // pass, seeded to now after first hash.
                    h.firstSeenMs = 0;
                    h.lastChangedMs = 0;
                    state.put(key, h);
                }
                ranked.add(h);
            }
            ranked.sort(HOT_FIRST);

            // 3) Hash + backup hottest-first; update metadata.
            //    A changed SHA means new combinations were
            //    recorded while playing since the last pass:
            //    that file is hot. First observation only seeds
            //    the baseline (changes stays 0).
            StringBuilder inv = new StringBuilder();
            inv.append("# shader warmup inventory (hot-first) ")
                    .append(new java.util.Date()).append('\n');
            int files = 0;
            long bytes = 0;
            List<Hot> done = new ArrayList<>();
            for (Hot h : ranked) {
                File f = byKey.get(h.key);
                if (f == null || !f.isFile() || f.length() == 0) continue;
                String sha = sha256(f);
                if (!h.sha.isEmpty() && !"-".equals(h.sha)
                        && !h.sha.equals(sha)) {
                    h.changes++;
                    h.lastChangedMs = now;
                }
                h.sha = sha;
                h.size = f.length();
                h.lastSeenMs = now;
                if (h.firstSeenMs == 0) h.firstSeenMs = now;
                if (h.lastChangedMs == 0) h.lastChangedMs = now;
                done.add(h);
                files++;
                bytes += f.length();
                backupIfChanged(f, sha);
            }

            // Inventory in final hot-first order (metadata now
            // includes this pass), with rank for the log reader.
            done.sort(HOT_FIRST);
            int rank = 0;
            for (Hot h : done) {
                rank++;
                inv.append("rank=").append(rank).append(' ')
                        .append(h.key)
                        .append(" size=").append(h.size)
                        .append(" changes=").append(h.changes)
                        .append(" first_seen=").append(h.firstSeenMs)
                        .append(" last_changed=").append(h.lastChangedMs)
                        .append(" sha256=").append(h.sha)
                        .append('\n');
            }
            inv.append("# total files=").append(files)
                    .append(" bytes=").append(bytes).append('\n');
            writeAtomic(new File(userDir, "shader_warmup_inventory.txt"),
                    inv.toString().getBytes(StandardCharsets.UTF_8));
            saveState(userDir, state, byKey.keySet(), now);
            Log.i(TAG, "[shader-warmup] inventory files=" + files
                    + " bytes=" + bytes
                    + (done.isEmpty() ? ""
                            : " hottest=" + done.get(0).key
                                    + " changes=" + done.get(0).changes)
                    + " (recorded combinations preserved hot-first"
                    + " for DXVK background precompile on next boot;"
                    + " compile order itself is internal to DXVK)");
        } catch (Exception e) {
            // Warmup bookkeeping must never break the launcher.
            Log.w(TAG, "[shader-warmup] pass failed: " + e);
        }
    }

    /** Load hot-first state; any problem yields an empty state
     *  (ranking resets, backup/restore unaffected). Lines:
     *  key first_seen last_seen last_changed changes size sha
     *  Keys contain no spaces (dxvk*_cache/<cache file name>). */
    private static Map<String, Hot> loadState(File userDir) {
        Map<String, Hot> out = new HashMap<>();
        File f = new File(userDir, STATE_NAME);
        if (!f.isFile()) return out;
        try (BufferedReader r = new BufferedReader(new InputStreamReader(
                new FileInputStream(f), StandardCharsets.UTF_8))) {
            String line;
            while ((line = r.readLine()) != null
                    && out.size() < STATE_MAX_ENTRIES) {
                if (line.isEmpty() || line.startsWith("#")) continue;
                String[] p = line.trim().split("\\s+");
                if (p.length != 7 || !p[0].contains("/")) continue;
                try {
                    Hot h = new Hot();
                    h.key = p[0];
                    h.firstSeenMs = Long.parseLong(p[1]);
                    h.lastSeenMs = Long.parseLong(p[2]);
                    h.lastChangedMs = Long.parseLong(p[3]);
                    h.changes = Long.parseLong(p[4]);
                    h.size = Long.parseLong(p[5]);
                    h.sha = p[6];
                    out.put(h.key, h);
                } catch (NumberFormatException ignored) {
                    // Corrupt line: skip it, keep the rest.
                }
            }
        } catch (IOException e) {
            Log.w(TAG, "[shader-warmup] hot-first state unreadable,"
                    + " ranking reset: " + e);
            return new HashMap<>();
        }
        return out;
    }

    /** Persist state atomically, hot-first. Entries for files
     *  absent from this pass survive STATE_KEEP_MS (history of
     *  a temporarily unused backend), then are pruned. */
    private static void saveState(File userDir, Map<String, Hot> state,
                                  java.util.Set<String> presentKeys,
                                  long now) {
        try {
            List<Hot> all = new ArrayList<>();
            for (Hot h : state.values()) {
                if (presentKeys.contains(h.key)
                        || now - h.lastSeenMs < STATE_KEEP_MS) {
                    all.add(h);
                }
            }
            all.sort(HOT_FIRST);
            if (all.size() > STATE_MAX_ENTRIES) {
                all = all.subList(0, STATE_MAX_ENTRIES);
            }
            StringBuilder sb = new StringBuilder();
            sb.append("# shader warmup hot-first state"
                    + " (key first_seen last_seen last_changed"
                    + " changes size sha256)\n");
            for (Hot h : all) {
                sb.append(h.key).append(' ')
                        .append(h.firstSeenMs).append(' ')
                        .append(h.lastSeenMs).append(' ')
                        .append(h.lastChangedMs).append(' ')
                        .append(h.changes).append(' ')
                        .append(h.size).append(' ')
                        .append(h.sha.isEmpty() ? "-" : h.sha)
                        .append('\n');
            }
            writeAtomic(new File(userDir, STATE_NAME),
                    sb.toString().getBytes(StandardCharsets.UTF_8));
        } catch (Exception e) {
            // Ranking bookkeeping only; never fail the pass.
            Log.w(TAG, "[shader-warmup] hot-first state save failed: " + e);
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
