package ch.plum.re7recomp;

import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.RandomAccessFile;
import java.nio.charset.StandardCharsets;
import java.nio.file.AtomicMoveNotSupportedException;
import java.nio.file.Files;
import java.nio.file.LinkOption;
import java.nio.file.StandardCopyOption;
import java.text.Normalizer;
import java.text.SimpleDateFormat;
import java.util.ArrayList;
import java.util.Collections;
import java.util.Date;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Locale;
import java.util.Set;
import java.util.TimeZone;

/**
 * Item 3 da fila local: etiquetas personalizadas nos logs salvos.
 *
 * Pure Java core (no Android imports, host-testable with plain
 * javac, like LogSummary; java.nio.file needs API 26+, minSdk is 29).
 * A saved log is a snapshot of the export
 * payload kept under {@code <userDir>/saved_logs/} as
 * {@code re7-log-yyyyMMdd-HHmmss[-n].txt} plus an optional sidecar
 * {@code <base>.tags} (one sanitized tag per line). The tags are also
 * prepended to the snapshot itself as a {@code Log Tags: a, b} line,
 * so a copied/shared file still says what it was labelled.
 *
 * Sanitizing is the security boundary: a tag can never become a path.
 * Tags are lower-cased, accents are stripped (NFD), and every
 * character outside {@code [a-z0-9_-]} collapses to a single '-';
 * leading/trailing separators are trimmed and the result is capped
 * at {@link #MAX_TAG_LEN}. "../etc", "a/b", control characters and
 * emoji therefore degrade to a harmless label or to "" (dropped).
 * Every file operation additionally verifies, via canonical paths,
 * that the target is a direct child of the saved-logs directory, and
 * refuses symlinks at every level it touches: the saved_logs dir
 * itself, a log/sidecar entry, and the atomic-write temp file (an
 * unpredictable, exclusively-created name, never the predictable
 * "<target>.tmp" a planted link could redirect outside). Copying
 * re-validates at read time, so an entry swapped for a symlink after
 * listing is refused instead of leaking the link target. (A swap
 * racing the check itself cannot be closed from pure Java without
 * openat; the planted-link cases are.)
 *
 * Filtering: the filter text is parsed like tag input (comma /
 * semicolon / newline separated). An empty filter matches everything;
 * otherwise every filter term must be a substring of at least one of
 * the entry's tags (AND across terms), so "casa, mali" finds logs
 * tagged with both. Matching runs on sanitized forms on both sides,
 * so accents/case in the filter do not matter.
 */
final class LogTags {
    static final int MAX_TAG_LEN = 32;
    static final int MAX_TAGS = 8;
    static final int MAX_SAVED_LOGS = 50;
    static final long MAX_LOG_BYTES = 16L * 1024L * 1024L;
    private static final int MAX_SIDECAR_BYTES = 4096;

    private LogTags() { }

    /** One saved log snapshot and its (sanitized) tags. */
    static final class Entry {
        final File file;
        final List<String> tags;
        final long modifiedMs;
        final long bytes;

        Entry(File file, List<String> tags, long modifiedMs, long bytes) {
            this.file = file;
            this.tags = Collections.unmodifiableList(new ArrayList<>(tags));
            this.modifiedMs = modifiedMs;
            this.bytes = bytes;
        }

        String name() { return file.getName(); }
    }

    /* ---------------- sanitizing / parsing ---------------- */

    /** One raw label -> safe tag, or "" when nothing usable remains. */
    static String sanitizeTag(String raw) {
        if (raw == null) return "";
        String s = raw.trim();
        while (s.startsWith("#")) s = s.substring(1).trim();
        if (s.isEmpty()) return "";
        s = Normalizer.normalize(s, Normalizer.Form.NFD)
                .replaceAll("\\p{M}+", "")
                .toLowerCase(Locale.ROOT);
        StringBuilder sb = new StringBuilder(s.length());
        boolean lastSep = true; // also trims leading separators
        for (int i = 0; i < s.length(); i++) {
            char c = s.charAt(i);
            if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_') {
                sb.append(c);
                lastSep = false;
            } else if (!lastSep) {
                sb.append('-');
                lastSep = true;
            }
        }
        String out = sb.toString();
        while (out.endsWith("-") || out.endsWith("_"))
            out = out.substring(0, out.length() - 1);
        if (out.length() > MAX_TAG_LEN) {
            out = out.substring(0, MAX_TAG_LEN);
            while (out.endsWith("-") || out.endsWith("_"))
                out = out.substring(0, out.length() - 1);
        }
        return out;
    }

    /** Free-form input ("Casa, #mali-g57; crash") -> deduped sanitized
     *  tags, first-seen order, at most {@link #MAX_TAGS}. */
    static List<String> parseTags(String raw) {
        List<String> out = new ArrayList<>();
        if (raw == null) return out;
        Set<String> seen = new LinkedHashSet<>();
        for (String part : raw.split("[,;\\n\\r]+")) {
            String tag = sanitizeTag(part);
            if (!tag.isEmpty() && seen.add(tag)) {
                out.add(tag);
                if (out.size() >= MAX_TAGS) break;
            }
        }
        return out;
    }

    static String formatTags(List<String> tags) {
        StringBuilder sb = new StringBuilder();
        if (tags != null) {
            for (String t : tags) {
                if (t == null || t.isEmpty()) continue;
                if (sb.length() > 0) sb.append(", ");
                sb.append(t);
            }
        }
        return sb.toString();
    }

    /** Header line prepended to a snapshot; "" when untagged. */
    static String headerLine(List<String> tags) {
        String joined = formatTags(tags);
        return joined.isEmpty() ? "" : "Log Tags: " + joined + "\n";
    }

    /* ---------------- filtering ---------------- */

    static boolean matches(List<String> tags, String rawFilter) {
        List<String> terms = parseTags(rawFilter);
        if (terms.isEmpty()) return true;
        if (tags == null || tags.isEmpty()) return false;
        for (String term : terms) {
            boolean hit = false;
            for (String tag : tags) {
                if (tag != null && tag.contains(term)) { hit = true; break; }
            }
            if (!hit) return false;
        }
        return true;
    }

    /** Every distinct tag across entries, sorted (for hints/chips). */
    static List<String> allTags(List<Entry> entries) {
        Set<String> set = new LinkedHashSet<>();
        if (entries != null) {
            for (Entry e : entries) set.addAll(e.tags);
        }
        List<String> out = new ArrayList<>(set);
        Collections.sort(out);
        return out;
    }

    /* ---------------- store ---------------- */

    static File savedLogsDir(File userDir) {
        return new File(userDir, "saved_logs");
    }

    /** Saved logs newest-first, filtered. Missing dir = empty list.
     *  Only direct-child regular .txt files are listed; symlinks and
     *  stray files are ignored, never followed. */
    static List<Entry> listSaved(File dir, String rawFilter) {
        List<Entry> out = new ArrayList<>();
        // A symlinked saved_logs would make every canonical-child
        // check pass against the link target: refuse the dir itself.
        if (dir == null || isSymlink(dir)) return out;
        File[] files = dir.listFiles();
        if (files == null) return out;
        for (File f : files) {
            if (f == null || !f.isFile()) continue;
            String name = f.getName();
            if (!name.toLowerCase(Locale.ROOT).endsWith(".txt")) continue;
            if (!isDirectChild(dir, f)) continue;
            File sidecar = sidecarFor(f);
            List<String> tags = isDirectChild(dir, sidecar)
                    ? readTags(sidecar) : new ArrayList<>();
            if (!matches(tags, rawFilter)) continue;
            out.add(new Entry(f, tags, f.lastModified(), f.length()));
        }
        Collections.sort(out, (a, b) -> {
            int byTime = Long.compare(b.modifiedMs, a.modifiedMs);
            return byTime != 0 ? byTime : b.name().compareTo(a.name());
        });
        return out;
    }

    static int countSaved(File dir) {
        return listSaved(dir, "").size();
    }

    /**
     * Writes a new snapshot (content + tag header) and its sidecar.
     * Refuses past {@link #MAX_SAVED_LOGS} entries instead of silently
     * deleting an older log the user labelled on purpose.
     */
    static synchronized Entry save(File dir, String content, String rawTags,
                      long nowMs) throws IOException {
        if (dir == null) throw new IOException("no saved-logs dir");
        if (content == null) content = "";
        List<String> tags = parseTags(rawTags);
        String payload = headerLine(tags) + content;
        byte[] bytes = payload.getBytes(StandardCharsets.UTF_8);
        if (bytes.length > MAX_LOG_BYTES)
            throw new IOException("log too large: " + (bytes.length >> 20) + " MiB");
        if (isSymlink(dir))
            throw new IOException("saved-logs is a symlink: " + dir.getName());
        if (!dir.isDirectory() && !dir.mkdirs() && !dir.isDirectory())
            throw new IOException("cannot create " + dir.getName());
        if (isSymlink(dir) || !dir.isDirectory())
            throw new IOException("saved-logs is not a directory: " + dir.getName());
        if (countSaved(dir) >= MAX_SAVED_LOGS)
            throw new IOException("saved-logs full (" + MAX_SAVED_LOGS + ")");
        File target = uniqueLogFile(dir, nowMs);
        writeAtomic(dir, target, bytes);
        try {
            writeTagsFile(dir, sidecarFor(target), tags);
        } catch (IOException e) {
            target.delete();
            throw e;
        }
        return new Entry(target, tags, target.lastModified(), target.length());
    }

    /** Replaces an entry's tags (empty input clears them). */
    static synchronized List<String> setTags(File dir, File logFile, String rawTags)
            throws IOException {
        File checked = requireDirectChild(dir, logFile);
        List<String> tags = parseTags(rawTags);
        writeTagsFile(dir, sidecarFor(checked), tags);
        return tags;
    }

    /**
     * Clipboard payload for one saved log: current sidecar tags as
     * the header line plus a bounded tail (first partial line of a
     * truncated tail dropped, like Copy Runtime Log). Re-validates
     * dir + file at read time -- an entry listed earlier and since
     * swapped for a symlink (or a saved_logs dir swapped for one)
     * throws instead of copying the link target's contents.
     */
    static synchronized String copyText(File dir, File logFile, long maxBytes)
            throws IOException {
        File checked = requireDirectChild(dir, logFile);
        if (!checked.isFile())
            throw new IOException("saved log missing: " + checked.getName());
        File sidecar = sidecarFor(checked);
        List<String> tags = isDirectChild(dir, sidecar)
                ? readTags(sidecar) : new ArrayList<>();
        long cap = Math.max(0L, Math.min(maxBytes, MAX_LOG_BYTES));
        String tail;
        try (RandomAccessFile raf = new RandomAccessFile(checked, "r")) {
            long len = raf.length();
            int n = (int) Math.min(len, cap);
            if (len > n) raf.seek(len - n);
            byte[] buf = new byte[n];
            raf.readFully(buf);
            tail = new String(buf, StandardCharsets.UTF_8);
            if (len > n) {
                int nl = tail.indexOf('\n');
                if (nl >= 0) tail = tail.substring(nl + 1);
            }
        }
        // Drop the snapshot-time header if the tail still has it;
        // the current sidecar tags go on top instead.
        if (tail.startsWith("Log Tags: ")) {
            int nl = tail.indexOf('\n');
            if (nl >= 0) tail = tail.substring(nl + 1);
        }
        return headerLine(tags) + tail;
    }

    /** Deletes a saved log and its sidecar. */
    static synchronized void delete(File dir, File logFile) throws IOException {
        File checked = requireDirectChild(dir, logFile);
        // A symlinked sidecar loses only the link itself here.
        sidecarFor(checked).delete();
        if (checked.exists() && !checked.delete())
            throw new IOException("cannot delete " + checked.getName());
    }

    /* ---------------- internals ---------------- */

    private static File sidecarFor(File logFile) {
        String name = logFile.getName();
        String base = name.toLowerCase(Locale.ROOT).endsWith(".txt")
                ? name.substring(0, name.length() - 4) : name;
        return new File(logFile.getParentFile(), base + ".tags");
    }

    private static List<String> readTags(File sidecar) {
        if (sidecar == null || isSymlink(sidecar) || !sidecar.isFile())
            return new ArrayList<>();
        try (FileInputStream in = new FileInputStream(sidecar)) {
            byte[] buf = new byte[(int) Math.min(sidecar.length(), MAX_SIDECAR_BYTES)];
            int n = 0;
            while (n < buf.length) {
                int r = in.read(buf, n, buf.length - n);
                if (r < 0) break;
                n += r;
            }
            return parseTags(new String(buf, 0, n, StandardCharsets.UTF_8));
        } catch (Exception e) {
            return new ArrayList<>();
        }
    }

    private static void writeTagsFile(File dir, File sidecar, List<String> tags)
            throws IOException {
        if (tags == null || tags.isEmpty()) {
            // delete() on a symlink removes the link itself, never
            // its target, so clearing through a planted link is safe.
            if (lexists(sidecar) && !sidecar.delete())
                throw new IOException("cannot clear " + sidecar.getName());
            return;
        }
        StringBuilder sb = new StringBuilder();
        for (String t : tags) sb.append(t).append('\n');
        writeAtomic(dir, sidecar, sb.toString().getBytes(StandardCharsets.UTF_8));
    }

    /** Temp file in the same dir + rename, so a crash mid-write never
     *  leaves a half snapshot that looks complete. The temp name is
     *  unpredictable and created exclusively (createTempFile): the
     *  old predictable "<target>.tmp" could be pre-planted as a
     *  symlink and FileOutputStream would write through it, outside
     *  saved_logs. A symlinked target is refused outright instead of
     *  being replaced. */
    private static void writeAtomic(File dir, File target, byte[] bytes)
            throws IOException {
        if (isSymlink(dir) || isSymlink(target) || !isDirectChild(dir, target))
            throw new IOException("refusing write outside saved-logs: "
                    + target.getName());
        File tmp = Files.createTempFile(dir.toPath(), ".logtags-", ".part")
                .toFile();
        boolean moved = false;
        try {
            try (FileOutputStream out = new FileOutputStream(tmp)) {
                out.write(bytes);
                out.flush();
                try { out.getFD().sync(); } catch (Exception ignored) { }
            }
            try {
                Files.move(tmp.toPath(), target.toPath(),
                        StandardCopyOption.ATOMIC_MOVE,
                        StandardCopyOption.REPLACE_EXISTING);
            } catch (AtomicMoveNotSupportedException e) {
                Files.move(tmp.toPath(), target.toPath(),
                        StandardCopyOption.REPLACE_EXISTING);
            } catch (IOException e) {
                // Some FUSE volumes refuse rename-over; the temp is
                // complete by construction, so fall back to replace --
                // but never delete a directory planted at the target.
                if (target.isDirectory() && !isSymlink(target)) throw e;
                if (lexists(target) && !target.delete()) throw e;
                if (!tmp.renameTo(target)) throw e;
            }
            moved = true;
        } finally {
            if (!moved) tmp.delete();
        }
    }

    private static File uniqueLogFile(File dir, long nowMs) {
        SimpleDateFormat fmt = new SimpleDateFormat("yyyyMMdd-HHmmss", Locale.US);
        fmt.setTimeZone(TimeZone.getDefault());
        String base = "re7-log-" + fmt.format(new Date(nowMs));
        File f = new File(dir, base + ".txt");
        // lexists, not exists: a dangling symlink planted at the
        // predicted name must be skipped, not written over/through.
        for (int i = 2; lexists(f); i++) {
            f = new File(dir, base + "-" + i + ".txt");
        }
        return f;
    }

    private static boolean isSymlink(File f) {
        return f != null && Files.isSymbolicLink(f.toPath());
    }

    /** Exists as a directory entry, dangling symlink included. */
    private static boolean lexists(File f) {
        return f != null
                && Files.exists(f.toPath(), LinkOption.NOFOLLOW_LINKS);
    }

    private static boolean isDirectChild(File dir, File f) {
        // Neither the dir nor the entry may be a symlink: canonical
        // comparison alone would bless a symlinked saved_logs (its
        // children canonicalize into the target) and a link pointing
        // at another file inside the dir.
        if (dir == null || f == null || isSymlink(dir) || isSymlink(f))
            return false;
        try {
            File parent = f.getCanonicalFile().getParentFile();
            return parent != null
                    && parent.getPath().equals(dir.getCanonicalFile().getPath());
        } catch (Exception e) {
            return false;
        }
    }

    private static File requireDirectChild(File dir, File f) throws IOException {
        if (dir == null || f == null || !isDirectChild(dir, f)
                || !f.getName().toLowerCase(Locale.ROOT).endsWith(".txt"))
            throw new IOException("not a saved log: "
                    + (f == null ? "null" : f.getName()));
        return f;
    }
}
