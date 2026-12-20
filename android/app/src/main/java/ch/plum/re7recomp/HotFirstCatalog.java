package ch.plum.re7recomp;

import android.util.Log;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.security.MessageDigest;
import java.util.HashSet;
import java.util.Locale;
import java.util.Set;
import java.util.regex.Matcher;
import java.util.regex.Pattern;

/**
 * Master hot-first catalog (owner-authorized 2026-12-20): a heat
 * map of shader hashes in compile-miss order, recorded by playing
 * on a reference device, so a NEW install already queues the main
 * shaders at High compile priority on the first boot instead of
 * only learning from its own first session. Hashes + order only,
 * no personal data (tools/make_hotfirst_master.py sanitizes).
 *
 * Sources, highest catalog_version wins, never a downgrade:
 *  - bundled asset hp_hotfirst_master.txt (placeholder v0 with
 *    zero entries until a real catalog is recorded and shipped);
 *  - user/hp_hotfirst_master_update.txt, dropped by the user, so
 *    the catalog can update without a new APK.
 * The winner is installed atomically (tmp+rename) as
 * user/dxvk321_cache/hp_hotfirst_master.txt, NEXT TO the user's
 * own hp_hotfirst.txt, never merged into it: DXVK 3.2.1
 * (prepare_321.py step 16) reads both, the local file has
 * absolute priority for the 1024 High slots, and master entries
 * (gameplay-tagged first, then untagged, then menu-tagged) only
 * fill the slots the local recording does not use. The user's
 * progress is therefore never erased or reordered by a catalog
 * update, and deleting the installed master fully reverts.
 *
 * Validation is strict (magic header, catalog_version, entry
 * count, SHA-256 of the entry lines, entry shape
 * stage.32hex with optional ' g'/' m' phase, no duplicates,
 * size/entry caps) and mirrors make_hotfirst_master.py. Any
 * invalid candidate is ignored with a log line; a corrupt
 * installed copy is replaced by a valid candidate. Worst case
 * is exactly the previous behaviour (local file only, or plain
 * upstream scheduling with HP_DXVK_HOTFIRST=0). No FPS promise:
 * this only changes compile-queue order.
 *
 * Runs on the launcher background thread with the shader-warmup
 * pass; never blocks PLAY. If PLAY wins the race on the very
 * first launch, the catalog simply applies from the next boot.
 */
final class HotFirstCatalog {
    private static final String TAG = "RE7Recomp";
    static final String ASSET_NAME = "hp_hotfirst_master.txt";
    static final String UPDATE_NAME = "hp_hotfirst_master_update.txt";
    static final String INSTALLED_NAME = "hp_hotfirst_master.txt";
    private static final String MAGIC = "# hp-hotfirst-master v1";
    private static final int MAX_BYTES = 1024 * 1024;
    private static final int MAX_ENTRIES = 16384;
    private static final Pattern ENTRY = Pattern.compile(
            "^(vs|tcs|tes|gs|fs|cs|shdr|xfb)\\.[0-9a-f]{32}( [gm])?$");
    private static final Pattern META = Pattern.compile(
            "^# ([a-z0-9_]+): (.*)$");

    private HotFirstCatalog() { }

    static final class Catalog {
        int version;
        int entries;
        String sha = "";
    }

    /** Read at most MAX_BYTES; null when the stream is larger. */
    static byte[] readCapped(InputStream in) throws IOException {
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        byte[] buf = new byte[16 * 1024];
        int n;
        while ((n = in.read(buf)) > 0) {
            if (out.size() + n > MAX_BYTES) return null;
            out.write(buf, 0, n);
        }
        return out.toByteArray();
    }

    private static byte[] readCapped(File f) {
        try (InputStream in = new FileInputStream(f)) {
            return readCapped(in);
        } catch (IOException e) {
            return null;
        }
    }

    /** Strict parse; null on any format problem. */
    static Catalog parse(byte[] data) {
        if (data == null || data.length == 0
                || data.length > MAX_BYTES) {
            return null;
        }
        String text = new String(data, StandardCharsets.UTF_8);
        String[] lines = text.split("\n", -1);
        int count = lines.length;
        if (count > 0 && lines[count - 1].isEmpty()) count--;
        if (count == 0 || !stripCr(lines[0]).equals(MAGIC)) return null;
        String versionS = null, entriesS = null, shaS = null, dxvkS = null;
        Set<String> seen = new HashSet<>();
        StringBuilder entryBytes = new StringBuilder();
        int entries = 0;
        for (int i = 1; i < count; i++) {
            String line = stripCr(lines[i]);
            if (line.startsWith("#")) {
                if (entries > 0) return null; // header after entries
                Matcher m = META.matcher(line);
                if (m.matches()) {
                    String key = m.group(1);
                    String value = m.group(2).trim();
                    if (key.equals("catalog_version")) versionS = value;
                    else if (key.equals("entries")) entriesS = value;
                    else if (key.equals("sha256")) shaS = value;
                    else if (key.equals("dxvk")) dxvkS = value;
                }
                continue;
            }
            if (!ENTRY.matcher(line).matches()) return null;
            int sp = line.indexOf(' ');
            String name = sp >= 0 ? line.substring(0, sp) : line;
            if (!seen.add(name)) return null; // duplicate
            entries++;
            if (entries > MAX_ENTRIES) return null;
            entryBytes.append(line).append('\n');
        }
        if (versionS == null || entriesS == null || shaS == null) {
            return null;
        }
        if (dxvkS != null && !dxvkS.equals("3.2.1")) return null;
        Catalog c = new Catalog();
        try {
            c.version = Integer.parseInt(versionS);
            c.entries = Integer.parseInt(entriesS);
        } catch (NumberFormatException e) {
            return null;
        }
        if (c.version < 0 || c.entries != entries) return null;
        c.sha = sha256Hex(entryBytes.toString()
                .getBytes(StandardCharsets.UTF_8));
        if (!c.sha.equals(shaS)) return null; // corrupt
        return c;
    }

    private static String stripCr(String s) {
        return s.endsWith("\r") ? s.substring(0, s.length() - 1) : s;
    }

    private static String sha256Hex(byte[] data) {
        try {
            MessageDigest md = MessageDigest.getInstance("SHA-256");
            StringBuilder sb = new StringBuilder();
            for (byte b : md.digest(data)) {
                sb.append(String.format(Locale.ROOT, "%02x", b));
            }
            return sb.toString();
        } catch (java.security.NoSuchAlgorithmException e) {
            return "";
        }
    }

    /**
     * Install the best valid candidate next to the local
     * recording. Never throws, never downgrades, never touches
     * hp_hotfirst.txt itself.
     */
    static void install(File userDir, byte[] bundled) {
        try {
            if (userDir == null || !userDir.isDirectory()) return;
            File destDir = new File(userDir, "dxvk321_cache");
            File dest = new File(destDir, INSTALLED_NAME);
            Catalog installed = dest.isFile()
                    ? parse(readCapped(dest)) : null;
            boolean installedCorrupt = dest.isFile() && installed == null;

            Catalog bundledCat = parse(bundled);
            if (bundled != null && bundledCat == null) {
                Log.w(TAG, "[hotfirst-catalog] bundled catalog invalid,"
                        + " ignored");
            }
            File updateFile = new File(userDir, UPDATE_NAME);
            byte[] updateBytes = updateFile.isFile()
                    ? readCapped(updateFile) : null;
            Catalog updateCat = parse(updateBytes);
            if (updateFile.isFile() && updateCat == null) {
                Log.w(TAG, "[hotfirst-catalog] " + UPDATE_NAME
                        + " invalid/corrupt, ignored (previous"
                        + " catalog kept)");
            }

            // Highest version wins; the user's explicit update
            // file wins a tie against the bundled asset.
            Catalog cand;
            byte[] candBytes;
            boolean fromUpdate;
            if (updateCat != null && (bundledCat == null
                    || updateCat.version >= bundledCat.version)) {
                cand = updateCat;
                candBytes = updateBytes;
                fromUpdate = true;
            } else {
                cand = bundledCat;
                candBytes = bundled;
                fromUpdate = false;
            }

            if (cand == null) {
                if (installedCorrupt) {
                    // No valid replacement: drop the corrupt copy
                    // so DXVK never sees it (it would ignore the
                    // bad header anyway; local file unaffected).
                    //noinspection ResultOfMethodCallIgnored
                    dest.delete();
                    Log.w(TAG, "[hotfirst-catalog] installed catalog"
                            + " corrupt and no valid candidate;"
                            + " removed, local recording only");
                }
                return;
            }
            if (installed != null) {
                if (installed.version > cand.version) {
                    Log.i(TAG, "[hotfirst-catalog] keeping installed"
                            + " v" + installed.version + " (candidate v"
                            + cand.version + " is older, no downgrade)");
                    return;
                }
                if (installed.version == cand.version
                        && installed.sha.equals(cand.sha)) {
                    return; // already installed, no I/O churn
                }
                if (installed.version == cand.version && !fromUpdate) {
                    // Same version, different content, only the
                    // bundled asset: keep what is installed (it
                    // may be a manual catalog); a real update
                    // must bump catalog_version or use the
                    // update file.
                    Log.i(TAG, "[hotfirst-catalog] keeping installed"
                            + " v" + installed.version
                            + " (bundled same version, different"
                            + " content; bump catalog_version to"
                            + " replace)");
                    return;
                }
            }
            if (!destDir.isDirectory() && !destDir.mkdirs()) {
                Log.w(TAG, "[hotfirst-catalog] cannot create "
                        + destDir.getName() + ", catalog not installed");
                return;
            }
            File tmp = new File(destDir, INSTALLED_NAME + ".tmp");
            try (FileOutputStream out = new FileOutputStream(tmp)) {
                out.write(candBytes);
                out.getFD().sync();
            }
            if (!tmp.renameTo(dest)) {
                //noinspection ResultOfMethodCallIgnored
                tmp.delete();
                Log.w(TAG, "[hotfirst-catalog] atomic rename failed,"
                        + " previous catalog kept");
                return;
            }
            Log.i(TAG, "[hotfirst-catalog] installed v" + cand.version
                    + " entries=" + cand.entries + " from "
                    + (fromUpdate ? UPDATE_NAME : "bundled asset")
                    + " (local hp_hotfirst.txt keeps priority;"
                    + " no FPS promised)");
        } catch (Exception e) {
            // Catalog bookkeeping must never break the launcher.
            Log.w(TAG, "[hotfirst-catalog] install failed: " + e);
        }
    }
}
