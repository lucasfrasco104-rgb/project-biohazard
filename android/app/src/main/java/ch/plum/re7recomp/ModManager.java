package ch.plum.re7recomp;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;
import java.nio.file.AtomicMoveNotSupportedException;
import java.nio.file.FileAlreadyExistsException;
import java.nio.file.Files;
import java.nio.file.StandardCopyOption;
import java.util.ArrayList;
import java.util.Collection;
import java.util.HashSet;
import java.util.List;
import java.util.Locale;
import java.util.Set;

/**
 * Imported .pak mods (Cheats & Mods tab). Pure java.io logic, no
 * Android types, so the numbering/registry rules are host-testable
 * (tools/TestModManager.java).
 *
 * An imported mod is copied into userDir/game_overlay as the next
 * re_chunk_000.pak.patch_NNN.pak (NNN = highest existing patch in
 * the game dir or the overlay, + 1, at least 002, at most 999), so
 * the guest's own patch scan loads it after every official/existing
 * patch and the game files themselves are never modified. The
 * runtime merges the overlay into C:\Game enumeration
 * (hp_dir_merge.h) and name opens already prefer the overlay, so
 * the mod is visible exactly like an official patch.
 *
 * Every import is recorded in userDir/mods_installed.txt
 * (patchFile TAB size TAB dateMs TAB originalName). Removal deletes
 * ONLY files named by that registry, inside the overlay, whose
 * names are valid patch names: an official or manually placed
 * patch is never touched.
 */
final class ModManager {
    private ModManager() { }

    static final String PATCH_PREFIX = "re_chunk_000.pak.patch_";
    static final String PATCH_SUFFIX = ".pak";
    static final String REGISTRY_NAME = "mods_installed.txt";
    static final int MIN_PATCH = 2;
    static final int MAX_PATCH = 999;
    /** Free space that must remain after a mod import (same
     *  reserve as GameImporter's import floor). No fixed size cap:
     *  a legitimate mod may be larger than any official patch;
     *  the limit is free space minus this reserve. */
    static final long FREE_RESERVE_BYTES = 500L << 20;

    static final class ModRecord {
        final String patchFile;    // re_chunk_000.pak.patch_NNN.pak
        final String originalName; // display name the user picked
        final long size;
        final long dateMs;

        ModRecord(String patchFile, String originalName, long size, long dateMs) {
            this.patchFile = patchFile;
            this.originalName = originalName;
            this.size = size;
            this.dateMs = dateMs;
        }
    }

    static final class RemoveResult {
        int removed;
        int missing;
        int failed;
        int remaining; // records kept because their file would not delete
    }

    /** Patch number of a file name, or -1 when it is not a
     *  re_chunk_000.pak.patch_NNN.pak name (case-insensitive,
     *  1-3 digits so an official patch_1 still counts). */
    static int parsePatchNumber(String name) {
        if (name == null) return -1;
        String n = name.toLowerCase(Locale.ROOT);
        if (!n.startsWith(PATCH_PREFIX) || !n.endsWith(PATCH_SUFFIX)) return -1;
        String digits = n.substring(PATCH_PREFIX.length(),
                n.length() - PATCH_SUFFIX.length());
        if (digits.isEmpty() || digits.length() > 3) return -1;
        int v = 0;
        for (int i = 0; i < digits.length(); i++) {
            char c = digits.charAt(i);
            if (c < '0' || c > '9') return -1;
            v = v * 10 + (c - '0');
        }
        return v;
    }

    static boolean isPatchName(String name) {
        return parsePatchNumber(name) >= 0;
    }

    static String patchFileName(int n) {
        String d = Integer.toString(n);
        StringBuilder sb = new StringBuilder(PATCH_PREFIX);
        for (int i = d.length(); i < 3; i++) sb.append('0');
        return sb.append(d).append(PATCH_SUFFIX).toString();
    }

    /** Next free patch number above every existing name: highest
     *  existing + 1, at least MIN_PATCH; -1 when that exceeds
     *  MAX_PATCH (never wraps, never reuses a lower free slot, so
     *  load order stays "imported last wins"). */
    static int nextPatchNumber(Collection<String> existingNames) {
        int max = 0;
        if (existingNames != null) {
            for (String name : existingNames) {
                int v = parsePatchNumber(name);
                if (v > max) max = v;
            }
        }
        int next = Math.max(MIN_PATCH, max + 1);
        return next > MAX_PATCH ? -1 : next;
    }

    static boolean isPakName(String name) {
        if (name == null) return false;
        String base = name.trim();
        int slash = Math.max(base.lastIndexOf('/'), base.lastIndexOf('\\'));
        if (slash >= 0) base = base.substring(slash + 1);
        return base.length() > PATCH_SUFFIX.length()
                && base.toLowerCase(Locale.ROOT).endsWith(PATCH_SUFFIX);
    }

    /** Display/registry-safe original name: basename only, no tabs
     *  or newlines (registry is TSV), bounded length. */
    static String sanitizeOriginalName(String name) {
        String base = name == null ? "" : name.trim();
        int slash = Math.max(base.lastIndexOf('/'), base.lastIndexOf('\\'));
        if (slash >= 0) base = base.substring(slash + 1).trim();
        StringBuilder sb = new StringBuilder();
        for (int i = 0; i < base.length() && sb.length() < 120; i++) {
            char c = base.charAt(i);
            sb.append(c == '\t' || c == '\n' || c == '\r' ? '_' : c);
        }
        String out = sb.toString().trim();
        return out.isEmpty() ? "mod.pak" : out;
    }

    static List<String> scanNames(File... dirs) {
        List<String> out = new ArrayList<>();
        if (dirs == null) return out;
        for (File d : dirs) {
            if (d == null) continue;
            String[] names = d.list();
            if (names != null) {
                for (String n : names) out.add(n);
            }
        }
        return out;
    }

    static String formatRegistry(List<ModRecord> records) {
        StringBuilder sb = new StringBuilder();
        if (records != null) {
            for (ModRecord r : records) {
                sb.append(r.patchFile).append('\t')
                        .append(r.size).append('\t')
                        .append(r.dateMs).append('\t')
                        .append(sanitizeOriginalName(r.originalName))
                        .append('\n');
            }
        }
        return sb.toString();
    }

    /** Tolerant parse: malformed lines and non-patch file names are
     *  skipped (a hand-edited registry can never aim removal at an
     *  arbitrary file), duplicate patch files keep the first. */
    static List<ModRecord> parseRegistry(String text) {
        List<ModRecord> out = new ArrayList<>();
        if (text == null) return out;
        Set<String> seen = new HashSet<>();
        for (String line : text.split("\n")) {
            String[] f = line.trim().split("\t", 4);
            if (f.length < 4) continue;
            String patch = f[0].trim();
            if (!isPatchName(patch)) continue;
            if (seen.contains(patch.toLowerCase(Locale.ROOT))) continue;
            long size;
            long date;
            try {
                size = Long.parseLong(f[1].trim());
                date = Long.parseLong(f[2].trim());
            } catch (NumberFormatException e) {
                continue;
            }
            if (size < 0) continue;
            // Mark seen only once the line is valid, so a later
            // well-formed line for the same patch still counts.
            seen.add(patch.toLowerCase(Locale.ROOT));
            out.add(new ModRecord(patch, sanitizeOriginalName(f[3]), size, date));
        }
        return out;
    }

    /** Tolerant read for the UI list: unreadable registry shows
     *  as empty instead of crashing the tab. */
    static List<ModRecord> listImported(File registryFile) {
        if (registryFile == null || !registryFile.isFile()) return new ArrayList<>();
        try {
            byte[] bytes = Files.readAllBytes(registryFile.toPath());
            return parseRegistry(new String(bytes, StandardCharsets.UTF_8));
        } catch (IOException e) {
            return new ArrayList<>();
        }
    }

    /** Strict read for install/remove: a registry that exists but
     *  cannot be read is an error, never "no mods" -- treating it
     *  as empty would let install overwrite the registry (losing
     *  the earlier records) or removal delete the registry while
     *  the registered patches stay behind unlisted. Callers abort
     *  before touching any patch or the registry itself. A
     *  missing registry is simply an empty one. */
    private static List<ModRecord> readRegistryStrict(File registryFile)
            throws IOException {
        if (registryFile == null) throw new IOException("no registry file");
        if (!registryFile.exists()) return new ArrayList<>();
        byte[] bytes = Files.readAllBytes(registryFile.toPath());
        return parseRegistry(new String(bytes, StandardCharsets.UTF_8));
    }

    private static void writeRegistry(File registryFile,
                                      List<ModRecord> records) throws IOException {
        File parent = registryFile.getAbsoluteFile().getParentFile();
        if (parent != null && !parent.isDirectory()) parent.mkdirs();
        File tmp = File.createTempFile("mods-registry-", ".tmp", parent);
        boolean ok = false;
        try {
            try (OutputStream os = new FileOutputStream(tmp)) {
                os.write(formatRegistry(records).getBytes(StandardCharsets.UTF_8));
                os.flush();
            }
            try {
                Files.move(tmp.toPath(), registryFile.toPath(),
                        StandardCopyOption.ATOMIC_MOVE,
                        StandardCopyOption.REPLACE_EXISTING);
            } catch (AtomicMoveNotSupportedException e) {
                Files.move(tmp.toPath(), registryFile.toPath(),
                        StandardCopyOption.REPLACE_EXISTING);
            }
            ok = true;
        } finally {
            if (!ok) tmp.delete();
        }
    }

    /**
     * Copy a picked .pak into the overlay as the next patch.
     * Validates the .pak name and a non-zero copied size, writes to
     * a temp file in the overlay and renames without ever
     * overwriting an existing patch; any failure deletes the temp
     * (and rolls the patch back if the registry write fails), so a
     * failed import leaves nothing half-installed.
     */
    static synchronized ModRecord install(InputStream in, File gameDir, File overlayDir,
                             File registryFile, String originalName,
                             long nowMs) throws IOException {
        return install(in, gameDir, overlayDir, registryFile,
                originalName, nowMs, Long.MAX_VALUE);
    }

    /** install with an explicit byte cap (host tests); the public
     *  entry passes Long.MAX_VALUE and the cap is then derived
     *  from the overlay filesystem's usable space. */
    static synchronized ModRecord install(InputStream in, File gameDir, File overlayDir,
                             File registryFile, String originalName,
                             long nowMs, long maxBytes) throws IOException {
        if (in == null) throw new IOException("no input");
        if (!isPakName(originalName)) {
            throw new IOException("not a .pak file: "
                    + sanitizeOriginalName(originalName));
        }
        String cleanName = sanitizeOriginalName(originalName);
        // Strict registry read before anything is copied or moved:
        // an unreadable registry aborts the import with the
        // registry and every existing patch untouched.
        List<ModRecord> records = readRegistryStrict(registryFile);
        if (overlayDir == null) throw new IOException("no overlay dir");
        if (!overlayDir.isDirectory() && !overlayDir.mkdirs()
                && !overlayDir.isDirectory()) {
            throw new IOException("cannot create " + overlayDir);
        }
        int next = nextPatchNumber(scanNames(gameDir, overlayDir));
        if (next < 0) throw new IOException("no free patch slot (max "
                + MAX_PATCH + ")");
        File dest = new File(overlayDir, patchFileName(next));
        if (dest.exists()) throw new IOException("patch already exists: "
                + dest.getName());
        // 10107 (audit M5): cap the copy at free space minus the
        // reserve, checked before each write, so a giant .pak
        // picked by mistake aborts cleanly (temp deleted by the
        // finally below) instead of filling the storage. Usable
        // space 0 means "unknown" on some filesystems: then only
        // an explicit cap applies.
        long cap = maxBytes;
        long usable = overlayDir.getUsableSpace();
        if (usable > 0) {
            cap = Math.min(cap, usable - FREE_RESERVE_BYTES);
        }
        if (cap <= 0) {
            throw new IOException("not enough free storage for this mod");
        }

        File tmp = File.createTempFile("mod-import-", ".tmp", overlayDir);
        long copied = 0;
        boolean moved = false;
        try {
            try (OutputStream os = new FileOutputStream(tmp)) {
                byte[] buf = new byte[64 * 1024];
                int r;
                int zeroReads = 0;
                while ((r = in.read(buf)) != -1) {
                    if (r == 0) {
                        // A 0-byte read is not EOF; retry, but a
                        // stream that never yields data must not
                        // spin forever.
                        if (++zeroReads > 1024) {
                            throw new IOException("input stream stalled");
                        }
                        continue;
                    }
                    zeroReads = 0;
                    if (r > cap - copied) {
                        throw new IOException(
                                "not enough free storage for this mod");
                    }
                    os.write(buf, 0, r);
                    copied += r;
                }
                os.flush();
            }
            if (copied <= 0) throw new IOException("empty .pak file");
            // Plain same-directory move, no REPLACE_EXISTING and
            // no ATOMIC_MOVE: with ATOMIC_MOVE the provider may
            // use rename(2) directly, which silently overwrites
            // an existing target. Without it, a patch that
            // appeared meanwhile (or an official one) raises
            // FileAlreadyExistsException and is never overwritten
            // (same pattern as DiagnosticPackage).
            try {
                Files.move(tmp.toPath(), dest.toPath());
            } catch (FileAlreadyExistsException e) {
                throw new IOException("patch already exists: "
                        + dest.getName(), e);
            }
            moved = true;
        } finally {
            if (!moved) tmp.delete();
        }

        ModRecord record = new ModRecord(dest.getName(), cleanName, copied, nowMs);
        try {
            records.add(record);
            writeRegistry(registryFile, records);
        } catch (IOException | RuntimeException e) {
            dest.delete(); // roll back: unregistered patch must not linger
            throw e instanceof IOException ? (IOException) e
                    : new IOException(String.valueOf(e.getMessage()));
        }
        return record;
    }

    /**
     * Delete only the overlay files named by the registry (valid
     * patch names, basename only). Official/manual patches and any
     * other overlay file are untouched. Records whose file refuses
     * to delete stay registered so the user can retry; otherwise
     * the registry file itself is removed.
     */
    static synchronized RemoveResult removeImported(File overlayDir,
                                                    File registryFile)
            throws IOException {
        RemoveResult result = new RemoveResult();
        // Strict read first: an unreadable registry aborts before
        // any patch or the registry itself is deleted, and the
        // caller reports the error.
        List<ModRecord> records = readRegistryStrict(registryFile);
        List<ModRecord> keep = new ArrayList<>();
        for (ModRecord r : records) {
            // parseRegistry already validated the patch name; the
            // File is built from the bare name, never a path.
            File f = new File(overlayDir, new File(r.patchFile).getName());
            if (!f.exists()) {
                result.missing++;
            } else if (f.isFile() && f.delete()) {
                result.removed++;
            } else {
                result.failed++;
                keep.add(r);
            }
        }
        result.remaining = keep.size();
        try {
            if (keep.isEmpty()) {
                if (registryFile != null) registryFile.delete();
            } else {
                writeRegistry(registryFile, keep);
            }
        } catch (IOException ignored) {
            // Files already deleted stay deleted; a stale registry
            // only re-lists them as missing on the next removal.
        }
        return result;
    }
}
