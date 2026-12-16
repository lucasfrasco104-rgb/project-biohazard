package ch.plum.re7recomp;

import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.nio.file.Files;
import java.nio.charset.StandardCharsets;
import java.security.MessageDigest;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Base64;
import java.util.HashSet;
import java.util.List;
import java.util.Locale;
import java.util.Set;
import java.util.UUID;

/**
 * Isolated save profiles (owner queue item 1, local only).
 *
 * Model: the game's live save directory (Android/media/&lt;pkg&gt;/saves,
 * W64_SAVEDIR) stays exactly where it always was and holds the ACTIVE
 * profile's working copy, so the game, the manual backup and the
 * automatic backup keep reading the same place. Every profile also has
 * an isolated folder under the sibling save_profiles/&lt;id&gt;/ folder.
 * Switching first snapshots the live folder into the previous profile's
 * isolated folder and only then loads the target profile into the live
 * folder, so a profile's saves are never overwritten by another's.
 *
 * Managed files are the flat regular files the Steam shim writes
 * (win64_save_data000.bin and friends, .bak kept). In-flight "*.tmp"
 * writes, the active-profile marker and the per-profile name file are
 * never copied between profiles; stale "*.tmp" files in the destination
 * are removed on sync (the game is not running while the launcher
 * switches). Subdirectories are left untouched: the shim flattens save
 * names, so nothing the game writes lives in one.
 *
 * Crash safety: a switch is journaled in save_profiles/.profiles.journal
 * (snapshot -&gt; load -&gt; done). The source of each phase is never
 * mutated during that phase, so recovery on the next launcher start
 * simply redoes the interrupted phase from its intact source. The
 * active id in the metadata only changes after the target profile is
 * fully loaded into the live folder. Every copied file is written to a
 * temp file in the destination folder, fsynced, SHA-256 verified
 * against the source bytes and renamed into place; obsolete files are
 * deleted only after every copy verified.
 *
 * Pure java.io (no Android APIs) so the whole state machine is unit
 * tested on the host JVM (tools/TestSaveProfiles.java). All entry
 * points are synchronized; the launcher additionally refuses to switch
 * while the game, an import or a backup is running.
 */
final class SaveProfiles {
    private SaveProfiles() { }

    /** Dotfile in the live save dir naming the active profile. The
     *  game's GetFileCount skips dotfiles, and the backup paths skip
     *  this name explicitly, so it never leaks into a backup or a
     *  profile folder. It lets recovery trust the live folder's own
     *  identity if the metadata file is ever lost. */
    static final String MARKER_NAME = ".re7-active-profile";
    static final String DEFAULT_ID = "default";
    static final int MAX_PROFILES = 32;
    static final int MAX_NAME_CHARS = 48;
    private static final int MAX_FILES = 4096;
    private static final long MAX_TOTAL_BYTES = 1024L * 1024L * 1024L;
    private static final long SPACE_MARGIN_BYTES = 16L * 1024L * 1024L;
    private static final String META_NAME = "profiles.meta";
    private static final String JOURNAL_NAME = ".profiles.journal";
    private static final String NAME_FILE = ".profile-name";
    /** Written inside a profile folder before an adoption copy
     *  (live -&gt; isolated) starts and removed only after the copy
     *  completes. Its presence on a retry means the isolated copy
     *  may be PARTIAL (crash/failure mid-adoption) and the sync must
     *  be redone even though the folder is non-empty; its absence
     *  means a non-empty isolated copy is a complete snapshot (e.g.
     *  metadata-loss rebuild) that must not be overwritten from
     *  live. Never copied between profiles. */
    static final String ADOPTION_PENDING_NAME = ".re7-adoption-pending";
    private static final String TEMP_PREFIX = ".re7-profile-tmp-";
    private static final String TRASH_PREFIX = ".trash-";

    static final class Profile {
        final String id;
        String name;
        final long createdMs;
        int fileCount;
        long bytes;
        long lastModifiedMs;
        Profile(String id, String name, long createdMs) {
            this.id = id;
            this.name = name;
            this.createdMs = createdMs;
        }
    }

    /** A switch journal exists and recovery could not complete: the
     *  live folder's owner is uncertain, so the caller must block
     *  PLAY. Every other ensure()/migration failure (first-run
     *  adoption, fallback migration, metadata rebuild -- no journal)
     *  is a plain IOException: the live saves are untouched and the
     *  caller may degrade to "profiles disabled, PLAY allowed". */
    static final class JournalRecoveryException extends IOException {
        JournalRecoveryException(String message) { super(message); }
        JournalRecoveryException(String message, Throwable cause) {
            super(message, cause);
        }
    }

    static boolean hasJournal(File rootDir) {
        return rootDir != null
                && new File(rootDir, JOURNAL_NAME).isFile();
    }

    /** Journal presence for failure classification. If even asking
     *  fails (SecurityException and friends), the live folder's
     *  owner is unknown, so answer "present": blocking PLAY is the
     *  safe side. */
    private static boolean journalPresent(File... rootDirs) {
        try {
            for (File rootDir : rootDirs)
                if (hasJournal(rootDir)) return true;
            return false;
        } catch (RuntimeException e) {
            return true;
        }
    }

    /** Classifies an ensure()/migration failure: with a switch
     *  journal present (at entry or left behind) it is blocking
     *  ({@link JournalRecoveryException}); without one the live
     *  saves are untouched and the failure is a plain IOException
     *  the caller may degrade on. RuntimeExceptions are classified
     *  the same way -- a SecurityException/NPE during journal
     *  recovery must not slip past the launcher as non-blocking. */
    private static IOException classifyFailure(Exception e,
                                               boolean journalAtEntry,
                                               File... rootDirs) {
        if (e instanceof JournalRecoveryException)
            return (JournalRecoveryException) e;
        String message = e instanceof RuntimeException
                ? String.valueOf(e) : String.valueOf(e.getMessage());
        if (journalAtEntry || journalPresent(rootDirs))
            return new JournalRecoveryException(message, e);
        return e instanceof IOException
                ? (IOException) e : new IOException(message, e);
    }

    static final class State {
        String activeId;
        final List<Profile> profiles = new ArrayList<>();
        Profile active() { return byId(activeId); }
        Profile byId(String id) {
            if (id == null) return null;
            for (Profile p : profiles) if (p.id.equals(id)) return p;
            return null;
        }
    }

    // ------------------------------------------------------------ API

    /** Creates/repairs the profile store and recovers an interrupted
     *  switch. First run adopts the existing live saves into the
     *  default profile (copy only; the live folder is not touched).
     *  A failure with a switch journal present is rethrown as
     *  {@link JournalRecoveryException} (block PLAY rather than
     *  guess); a failure without one leaves the live saves untouched
     *  and may degrade to profiles-disabled. */
    static synchronized State ensure(File liveDir, File rootDir,
                                     String defaultName) throws IOException {
        boolean journalAtEntry = journalPresent(rootDir);
        try {
            return ensureInternal(liveDir, rootDir, defaultName);
        } catch (IOException | RuntimeException e) {
            throw classifyFailure(e, journalAtEntry, rootDir);
        }
    }

    private static State ensureInternal(File liveDir, File rootDir,
                                        String defaultName)
            throws IOException {
        mkdirsChecked(liveDir);
        mkdirsChecked(rootDir);
        cleanTemps(liveDir);
        cleanTemps(rootDir);
        State st = readMeta(rootDir);
        if (st == null && hasJournal(rootDir))
            throw new JournalRecoveryException(
                    "save-profile switch journal without metadata: "
                    + new File(rootDir, JOURNAL_NAME).getAbsolutePath()
                    + " (kept for manual recovery)");
        if (st == null) {
            st = adoptOrphans(rootDir);
            String marker = readMarker(liveDir);
            if (st.profiles.isEmpty()) {
                Profile def = new Profile(
                        marker != null ? marker : DEFAULT_ID,
                        cleanName(defaultName, "Principal"),
                        System.currentTimeMillis());
                mkdirsChecked(profileDir(rootDir, def.id));
                writeNameFile(rootDir, def);
                st.profiles.add(def);
                st.activeId = def.id;
                // Adopt the saves that already exist. Marker first:
                // if the copy fails/crashes (degraded, PLAY allowed),
                // the retry knows the live saves belong to this
                // profile instead of adopting them into a duplicate.
                // The adoption-pending sentinel (written before the
                // copy, removed after) tells the retry the isolated
                // copy may be partial and must be re-synced, even
                // though it is already non-empty.
                writeMarker(liveDir, def.id);
                adoptLiveInto(liveDir, rootDir, def.id);
            } else if (marker != null && st.byId(marker) == null) {
                Profile p = new Profile(marker, marker,
                        System.currentTimeMillis());
                mkdirsChecked(profileDir(rootDir, p.id));
                writeNameFile(rootDir, p);
                st.profiles.add(p);
                adoptLiveInto(liveDir, rootDir, p.id);
                st.activeId = p.id;
            } else if (marker != null && st.byId(marker) != null) {
                st.activeId = marker;
                // Interrupted adoption (marker written, copy failed
                // or crashed part-way, metadata never written):
                // complete it -- the sentinel marks a possibly
                // partial copy, and an empty isolated copy means
                // the copy never landed at all. A non-empty copy
                // WITHOUT the sentinel is a metadata-loss rebuild
                // instead -- never overwrite it from live. An empty
                // live folder never syncs either (it would delete
                // the isolated copy); the sentinel is settled and
                // the isolated copy is kept as the snapshot.
                File dir = profileDir(rootDir, marker);
                if (!managedFiles(liveDir).isEmpty()
                        && (adoptionPending(dir)
                            || managedFiles(dir).isEmpty()))
                    adoptLiveInto(liveDir, rootDir, marker);
                else
                    clearAdoptionPending(dir);
            } else if (managedFiles(liveDir).isEmpty()) {
                // Live folder emptied from outside (USB cleanup took
                // saves + marker, isolated folders survived): the
                // isolated copy is the only progress left. Restore
                // it into live instead of declaring an empty active
                // profile whose first snapshot would overwrite it.
                // (Deleting a save inside the game keeps the marker,
                // so this never resurrects a deliberate delete.)
                st.activeId = st.profiles.get(0).id;
                File dir = profileDir(rootDir, st.activeId);
                if (!managedFiles(dir).isEmpty())
                    syncDir(dir, liveDir);
            } else {
                // Orphan profiles exist but nothing says which one
                // the live saves belong to. Adopt the live saves
                // into a fresh profile instead of guessing and
                // overwriting an orphan on the next switch.
                String base = cleanName(defaultName, "Principal");
                String name = base;
                int suffix = 2;
                while (nameTaken(st, name, null))
                    name = base + " (" + (suffix++) + ")";
                Profile p = new Profile(newId(rootDir, st, name), name,
                        System.currentTimeMillis());
                mkdirsChecked(profileDir(rootDir, p.id));
                writeNameFile(rootDir, p);
                st.profiles.add(p);
                writeMarker(liveDir, p.id);
                adoptLiveInto(liveDir, rootDir, p.id);
                st.activeId = p.id;
            }
            writeMeta(rootDir, st);
            writeMarker(liveDir, st.activeId);
            return finish(liveDir, rootDir, st);
        }
        recoverTrash(rootDir, st);
        adoptOrphansInto(rootDir, st);
        for (Profile p : st.profiles) mkdirsChecked(profileDir(rootDir, p.id));
        if (st.byId(st.activeId) == null) {
            st.activeId = st.profiles.get(0).id;
            writeMeta(rootDir, st);
        }
        File journal = new File(rootDir, JOURNAL_NAME);
        if (journal.isFile()) {
            recoverSwitch(liveDir, rootDir, st);
            return finish(liveDir, rootDir, st);
        }
        // No switch in flight: the marker in the live folder is the
        // live folder's own identity. If it disagrees with the
        // metadata (metadata restored from an old copy, split
        // fallback/media roots), trust the marker so the next switch
        // snapshots the live saves into the profile they belong to,
        // never over a different profile.
        String marker = readMarker(liveDir);
        if (marker != null && !marker.equals(st.activeId)
                && isValidId(marker)) {
            if (st.byId(marker) == null) {
                Profile p = new Profile(marker, marker,
                        System.currentTimeMillis());
                mkdirsChecked(profileDir(rootDir, p.id));
                writeNameFile(rootDir, p);
                st.profiles.add(p);
                adoptLiveInto(liveDir, rootDir, p.id);
            } else if (adoptionPending(profileDir(rootDir, marker))) {
                // Retry of an adoption that failed part-way before
                // the metadata caught up (the profile folder was
                // adopted as an orphan above): redo the sync so
                // the isolated copy is complete, unless live is
                // now empty -- then keep the partial copy as the
                // snapshot instead of deleting it.
                if (!managedFiles(liveDir).isEmpty())
                    adoptLiveInto(liveDir, rootDir, marker);
                else
                    clearAdoptionPending(profileDir(rootDir, marker));
            }
            st.activeId = marker;
            writeMeta(rootDir, st);
        } else if (marker == null) {
            // Same external-wipe case with metadata intact: marker
            // gone + live empty + isolated snapshot present means
            // restore, not just re-mark an empty folder (the first
            // snapshot would destroy the only copy). Marker present
            // + live empty is a deliberate in-game delete: untouched.
            File dir = profileDir(rootDir, st.activeId);
            if (managedFiles(liveDir).isEmpty()
                    && !managedFiles(dir).isEmpty())
                syncDir(dir, liveDir);
            writeMarker(liveDir, st.activeId);
        }
        return finish(liveDir, rootDir, st);
    }

    static synchronized State create(File liveDir, File rootDir,
                                     String defaultName, String name)
            throws IOException {
        State st = ensure(liveDir, rootDir, defaultName);
        String clean = validateName(name);
        if (st.profiles.size() >= MAX_PROFILES)
            throw new IOException("too many save profiles (max "
                    + MAX_PROFILES + ")");
        checkDuplicate(st, clean, null);
        String id = newId(rootDir, st, clean);
        Profile p = new Profile(id, clean, System.currentTimeMillis());
        mkdirsChecked(profileDir(rootDir, id));
        try {
            writeNameFile(rootDir, p);
            st.profiles.add(p);
            writeMeta(rootDir, st);
        } catch (IOException e) {
            st.profiles.remove(p);
            deleteRecursive(profileDir(rootDir, id));
            throw e;
        }
        return finish(liveDir, rootDir, st);
    }

    static synchronized State rename(File liveDir, File rootDir,
                                     String defaultName, String id,
                                     String name) throws IOException {
        State st = ensure(liveDir, rootDir, defaultName);
        Profile p = require(st, id);
        String clean = validateName(name);
        checkDuplicate(st, clean, id);
        String old = p.name;
        p.name = clean;
        try {
            writeNameFile(rootDir, p);
            writeMeta(rootDir, st);
        } catch (IOException e) {
            p.name = old;
            try { writeNameFile(rootDir, p); } catch (IOException ignored) { }
            throw e;
        }
        return finish(liveDir, rootDir, st);
    }

    /** Deletes an INACTIVE profile. The folder is renamed to a trash
     *  name first, then the metadata drops the entry, then the trash
     *  is removed; a crash in between is recovered by ensure()
     *  (restored while the metadata still lists it, cleaned once it
     *  does not). The active profile and the last remaining profile
     *  can never be deleted. */
    static synchronized State delete(File liveDir, File rootDir,
                                     String defaultName, String id)
            throws IOException {
        State st = ensure(liveDir, rootDir, defaultName);
        Profile p = require(st, id);
        if (id.equals(st.activeId))
            throw new IOException("the active save profile cannot be deleted");
        if (st.profiles.size() <= 1)
            throw new IOException("the last save profile cannot be deleted");
        File dir = profileDir(rootDir, id);
        File trash = new File(rootDir, TRASH_PREFIX + id + "-"
                + UUID.randomUUID().toString().replace("-", ""));
        if (dir.isDirectory() && !dir.renameTo(trash))
            throw new IOException("could not move profile folder aside: "
                    + dir.getAbsolutePath());
        st.profiles.remove(p);
        try {
            writeMeta(rootDir, st);
        } catch (IOException e) {
            st.profiles.add(p);
            if (trash.isDirectory()) trash.renameTo(dir);
            throw e;
        }
        deleteRecursive(trash);
        return finish(liveDir, rootDir, st);
    }

    /** Switches the active profile: snapshot live -&gt; previous
     *  profile first, then load target -&gt; live. Journaled; see the
     *  class comment. Switching to the already-active profile is a
     *  no-op (the live folder already is that profile). */
    static synchronized State switchTo(File liveDir, File rootDir,
                                       String defaultName, String id)
            throws IOException {
        State st = ensure(liveDir, rootDir, defaultName);
        require(st, id);
        if (id.equals(st.activeId)) return finish(liveDir, rootDir, st);
        runSwitch(liveDir, rootDir, st, st.activeId, id, "snapshot");
        return finish(liveDir, rootDir, st);
    }

    /** One-way migration when the live folder moves from the fallback
     *  (user/steam_saves, media unavailable) to the accessible media
     *  folder: if the destination root has no metadata yet but the
     *  fallback root does, copy the profiles over (fallback kept as
     *  a backup) so profiles created while media was unavailable do
     *  not vanish. A destination that already has metadata is never
     *  touched. */
    static synchronized void migrateRootIfNeeded(File fromRoot, File toRoot)
            throws IOException {
        boolean journalAtEntry = journalPresent(fromRoot, toRoot);
        try {
            migrateRootInternal(fromRoot, toRoot);
        } catch (IOException | RuntimeException e) {
            // Migration carrying an interrupted switch must finish
            // (then ensure() recovers it); without a journal the
            // caller may degrade and play with profiles disabled.
            throw classifyFailure(e, journalAtEntry, fromRoot, toRoot);
        }
    }

    private static void migrateRootInternal(File fromRoot, File toRoot)
            throws IOException {
        if (fromRoot == null || toRoot == null) return;
        if (fromRoot.getCanonicalPath().equals(toRoot.getCanonicalPath()))
            return;
        File fromMeta = new File(fromRoot, META_NAME);
        File toMeta = new File(toRoot, META_NAME);
        if (!fromMeta.isFile() || toMeta.isFile()) return;
        State st = readMeta(fromRoot);
        if (st == null) return;
        mkdirsChecked(toRoot);
        // Combined preflight over every profile copy before the
        // first byte moves: each copy's retained growth stays on
        // the destination volume, so checking profiles one by one
        // would pass a migration that runs out of space half-way.
        List<File> srcs = new ArrayList<>();
        List<File> dsts = new ArrayList<>();
        for (Profile p : st.profiles) {
            File src = profileDir(fromRoot, p.id);
            if (!src.isDirectory()) continue;
            srcs.add(src);
            dsts.add(profileDir(toRoot, p.id));
        }
        checkCombinedSyncSpace(srcs, dsts);
        for (Profile p : st.profiles) {
            File src = profileDir(fromRoot, p.id);
            File dst = profileDir(toRoot, p.id);
            mkdirsChecked(dst);
            if (src.isDirectory()) {
                syncDir(src, dst);
                // A pending adoption in the source is still pending
                // in the destination: carry the sentinel so the
                // destination ensure() redoes the partial sync.
                File sentinel = new File(src, ADOPTION_PENDING_NAME);
                if (sentinel.isFile())
                    copyVerified(sentinel,
                            new File(dst, ADOPTION_PENDING_NAME));
            }
            writeNameFile(toRoot, p);
        }
        File fromJournal = new File(fromRoot, JOURNAL_NAME);
        if (fromJournal.isFile()) {
            copyVerified(fromJournal, new File(toRoot, JOURNAL_NAME));
        }
        // Metadata last: a crash before this point leaves the
        // destination without metadata and the migration redoes.
        copyVerified(fromMeta, toMeta);
    }

    static boolean isManagedName(String name) {
        return name != null
                && !MARKER_NAME.equals(name)
                && !NAME_FILE.equals(name)
                && !ADOPTION_PENDING_NAME.equals(name)
                && !name.startsWith(TEMP_PREFIX)
                && !name.endsWith(".tmp");
    }

    /** Adoption copy live -&gt; isolated, bracketed by the
     *  adoption-pending sentinel: written before the first byte is
     *  copied, removed only after the sync completes. A failure or
     *  crash in between leaves the sentinel behind, and the retry
     *  redoes the whole sync (syncDir converges a partial copy)
     *  instead of mistaking the partial copy for a complete
     *  snapshot. */
    private static void adoptLiveInto(File liveDir, File rootDir,
                                      String id) throws IOException {
        File dir = profileDir(rootDir, id);
        writeAtomic(new File(dir, ADOPTION_PENDING_NAME), id + "\n");
        syncDir(liveDir, dir);
        clearAdoptionPending(dir);
    }

    private static boolean adoptionPending(File profileDir) {
        return new File(profileDir, ADOPTION_PENDING_NAME).isFile();
    }

    private static void clearAdoptionPending(File profileDir)
            throws IOException {
        File sentinel = new File(profileDir, ADOPTION_PENDING_NAME);
        if (sentinel.exists() && !sentinel.delete())
            throw new IOException("could not clear adoption marker: "
                    + sentinel.getAbsolutePath());
        syncDirEntry(profileDir);
    }

    // -------------------------------------------------------- switch

    private static void recoverSwitch(File liveDir, File rootDir, State st)
            throws IOException {
        File journal = new File(rootDir, JOURNAL_NAME);
        String[] parts = readText(journal).trim().split("\n");
        if (parts.length < 3)
            throw new IOException("corrupt save-profile journal: "
                    + journal.getAbsolutePath());
        String phase = parts[0].trim();
        String from = parts[1].trim();
        String to = parts[2].trim();
        if (st.byId(to) == null)
            throw new IOException("save-profile switch target is missing: "
                    + to + " (journal kept for manual recovery)");
        if (!"done".equals(phase) && st.byId(from) == null)
            throw new IOException("save-profile switch source is missing: "
                    + from + " (journal kept for manual recovery)");
        runSwitch(liveDir, rootDir, st, from, to, phase);
    }

    private static void runSwitch(File liveDir, File rootDir, State st,
                                  String from, String to, String phase)
            throws IOException {
        if ("snapshot".equals(phase)) {
            // Preflight BOTH phases COMBINED before journaling:
            // running out of space mid-switch would strand a
            // journal (PLAY blocked until space is freed), while
            // failing here leaves the profiles untouched and
            // playable. Combined, not per phase: the snapshot's
            // retained growth is still on the volume when the load
            // copies, so two individually-fitting phases can still
            // overflow together.
            checkCombinedSyncSpace(
                    Arrays.asList(liveDir, profileDir(rootDir, to)),
                    Arrays.asList(profileDir(rootDir, from), liveDir));
            writeJournal(rootDir, "snapshot", from, to);
            // Isolate the previous profile BEFORE the live folder is
            // touched: after this line the previous profile's saves
            // survive whatever happens to the live folder.
            syncDir(liveDir, profileDir(rootDir, from));
            phase = "load";
        }
        if ("load".equals(phase)) {
            writeJournal(rootDir, "load", from, to);
            syncDir(profileDir(rootDir, to), liveDir);
            writeMarker(liveDir, to);
            phase = "done";
        }
        if ("done".equals(phase)) {
            writeJournal(rootDir, "done", from, to);
            st.activeId = to;
            writeMeta(rootDir, st);
            writeMarker(liveDir, to);
            File journal = new File(rootDir, JOURNAL_NAME);
            if (journal.exists() && !journal.delete())
                throw new IOException("could not clear save-profile journal: "
                        + journal.getAbsolutePath());
            syncDirEntry(rootDir);
            return;
        }
        throw new IOException("unknown save-profile journal phase: " + phase);
    }

    // ---------------------------------------------------------- sync

    /** Makes dst's managed flat files exactly src's, verified per
     *  file. src is never mutated. Obsolete managed files and stale
     *  "*.tmp" files in dst are deleted only after every copy has
     *  verified, so an interrupted sync leaves dst as a superset that
     *  a redo converges. */
    static void syncDir(File src, File dst) throws IOException {
        mkdirsChecked(dst);
        if (src.getCanonicalPath().equals(dst.getCanonicalPath()))
            throw new IOException("save profile source and destination "
                    + "are the same folder: " + src.getAbsolutePath());
        List<File> files = managedFiles(src);
        checkSyncSpaceFiles(files, dst);
        cleanTemps(dst);
        Set<String> keep = new HashSet<>();
        for (File f : files) {
            keep.add(f.getName());
            copyVerified(f, new File(dst, f.getName()));
        }
        File[] existing = dst.listFiles();
        if (existing != null) {
            for (File f : existing) {
                if (!f.isFile()) continue;
                String n = f.getName();
                boolean obsolete = isManagedName(n) && !keep.contains(n);
                boolean staleTmp = n.endsWith(".tmp");
                if ((obsolete || staleTmp) && !f.delete())
                    throw new IOException("could not remove obsolete save "
                            + "file: " + f.getAbsolutePath());
            }
        }
        cleanTemps(dst);
    }

    /** Space plan for one syncDir: {@code peak} is the most extra
     *  space used at any instant, {@code net} is the extra space
     *  still retained after the sync finishes (negative when the
     *  sync frees space). Sequential syncs on one volume (switch
     *  snapshot then load, migration profile after profile) must
     *  be preflighted combined: a later sync's peak sits on top of
     *  every earlier sync's retained net. */
    private static final class SyncPlan {
        final long peak;
        final long net;
        SyncPlan(long peak, long net) {
            this.peak = peak;
            this.net = net;
        }
    }

    /** Copies land one file at a time via a temp sibling, so the
     *  peak extra space is not the largest file (first-run adoption
     *  into an empty profile needs the whole total) and not always
     *  the total either (replacing same-size copies only needs one
     *  temp). Peak over the copy order: bytes already grown by
     *  finished files + the temp of the file being copied.
     *  Obsolete-file deletions happen after all copies, so they do
     *  not reduce the peak -- but they do reduce the retained net. */
    private static SyncPlan syncPlan(List<File> files, File dst) {
        long grown = 0L;
        long peak = 0L;
        Set<String> keep = new HashSet<>();
        for (File f : files) {
            keep.add(f.getName());
            peak = Math.max(peak, grown + f.length());
            File existing = new File(dst, f.getName());
            long old = existing.isFile() ? existing.length() : 0L;
            grown += f.length() - old;
        }
        long freedAfter = 0L;
        File[] existing = dst.listFiles();
        if (existing != null) {
            for (File f : existing) {
                if (!f.isFile()) continue;
                String n = f.getName();
                if ((isManagedName(n) && !keep.contains(n))
                        || n.endsWith(".tmp"))
                    freedAfter += f.length();
            }
        }
        return new SyncPlan(peak, grown - freedAfter);
    }

    static long syncPeakExtraBytes(List<File> files, File dst) {
        return syncPlan(files, dst).peak;
    }

    /** Combined peak of sequential syncs sharing one volume: each
     *  sync's peak on top of the retained net of all syncs before
     *  it. Two phases that each fit alone can overflow together
     *  (snapshot retains +200, load peaks +100: combined 300). */
    private static long combinedPeakExtraBytes(List<SyncPlan> plans) {
        long retained = 0L;
        long peak = 0L;
        for (SyncPlan plan : plans) {
            peak = Math.max(peak, retained + plan.peak);
            retained += plan.net;
        }
        return peak;
    }

    static long combinedSyncPeakExtraBytes(List<File> srcs,
                                           List<File> dsts) {
        List<SyncPlan> plans = new ArrayList<>();
        for (int i = 0; i < srcs.size(); i++)
            plans.add(syncPlan(managedFiles(srcs.get(i)), dsts.get(i)));
        return combinedPeakExtraBytes(plans);
    }

    private static void validateSyncFiles(List<File> files)
            throws IOException {
        for (File f : files) {
            if (Files.isSymbolicLink(f.toPath()))
                throw new IOException("refusing to sync symlinked save "
                        + "file: " + f.getAbsolutePath());
        }
        long total = 0L;
        for (File f : files) total += f.length();
        if (files.size() > MAX_FILES)
            throw new IOException("too many save files: " + files.size());
        if (total > MAX_TOTAL_BYTES)
            throw new IOException("saves too large: " + (total >> 20)
                    + " MiB");
    }

    /** Preflight for a sequence of syncs that must all fit before
     *  the first one starts (switch phases before journaling,
     *  migration before copying): validates every source, then
     *  checks the COMBINED peak plus margin against the tightest
     *  destination volume. */
    private static void checkCombinedSyncSpace(List<File> srcs,
                                               List<File> dsts)
            throws IOException {
        List<SyncPlan> plans = new ArrayList<>();
        long usable = Long.MAX_VALUE;
        for (int i = 0; i < srcs.size(); i++) {
            mkdirsChecked(dsts.get(i));
            List<File> files = managedFiles(srcs.get(i));
            validateSyncFiles(files);
            plans.add(syncPlan(files, dsts.get(i)));
            long free = dsts.get(i).getUsableSpace();
            if (free > 0L) usable = Math.min(usable, free);
        }
        long needed = combinedPeakExtraBytes(plans)
                + SPACE_MARGIN_BYTES;
        if (usable != Long.MAX_VALUE && usable < needed)
            throw new IOException("not enough free space to sync save "
                    + "profile (need " + (needed >> 20) + " MiB, "
                    + (usable >> 20) + " MiB free)");
    }

    private static void checkSyncSpaceFiles(List<File> files, File dst)
            throws IOException {
        validateSyncFiles(files);
        long usable = dst.getUsableSpace();
        long needed = syncPeakExtraBytes(files, dst) + SPACE_MARGIN_BYTES;
        if (usable > 0L && usable < needed)
            throw new IOException("not enough free space to sync save "
                    + "profile (need " + (needed >> 20) + " MiB, "
                    + (usable >> 20) + " MiB free)");
    }

    private static List<File> managedFiles(File dir) {
        List<File> out = new ArrayList<>();
        File[] list = dir != null ? dir.listFiles() : null;
        if (list != null) {
            Arrays.sort(list, (a, b) -> a.getName().compareTo(b.getName()));
            for (File f : list) {
                if (f.isFile() && isManagedName(f.getName())) out.add(f);
            }
        }
        return out;
    }

    /** Copies one file via a temp sibling + fsync + SHA-256 verify +
     *  rename, preserving mtime. The destination only ever changes by
     *  rename of a fully verified temp file. */
    private static void copyVerified(File src, File dst) throws IOException {
        if (src.getCanonicalPath().equals(dst.getCanonicalPath())) return;
        File parent = dst.getParentFile();
        mkdirsChecked(parent);
        long srcSize = src.length();
        long srcMtime = src.lastModified();
        File tmp = new File(parent, TEMP_PREFIX
                + UUID.randomUUID().toString().replace("-", ""));
        MessageDigest srcDigest = newDigest();
        try (FileInputStream in = new FileInputStream(src);
             FileOutputStream out = new FileOutputStream(tmp)) {
            byte[] buf = new byte[65536];
            int n;
            while ((n = in.read(buf)) > 0) {
                out.write(buf, 0, n);
                srcDigest.update(buf, 0, n);
            }
            out.flush();
            out.getFD().sync();
        } catch (IOException e) {
            tmp.delete();
            throw e;
        }
        if (src.length() != srcSize || src.lastModified() != srcMtime) {
            tmp.delete();
            throw new IOException("save file changed while copying: "
                    + src.getAbsolutePath());
        }
        if (tmp.length() != srcSize
                || !Arrays.equals(srcDigest.digest(), digestOf(tmp))) {
            tmp.delete();
            throw new IOException("save copy verification failed: "
                    + src.getAbsolutePath());
        }
        if (srcMtime > 0L) tmp.setLastModified(srcMtime);
        if (!tmp.renameTo(dst)) {
            // Some FUSE volumes refuse rename-over-existing; the temp
            // is verified, so dropping the old file first is the only
            // remaining window and the journal redo covers it.
            if (dst.exists() && !dst.delete()) {
                tmp.delete();
                throw new IOException("could not replace save file: "
                        + dst.getAbsolutePath());
            }
            if (!tmp.renameTo(dst)) {
                tmp.delete();
                throw new IOException("could not move save file into "
                        + "place: " + dst.getAbsolutePath());
            }
        }
        syncDirEntry(parent);
    }

    private static MessageDigest newDigest() throws IOException {
        try {
            return MessageDigest.getInstance("SHA-256");
        } catch (Exception e) {
            throw new IOException("SHA-256 unavailable", e);
        }
    }

    private static byte[] digestOf(File f) throws IOException {
        MessageDigest d = newDigest();
        try (FileInputStream in = new FileInputStream(f)) {
            byte[] buf = new byte[65536];
            int n;
            while ((n = in.read(buf)) > 0) d.update(buf, 0, n);
        }
        return d.digest();
    }

    private static void cleanTemps(File dir) {
        File[] list = dir.listFiles();
        if (list == null) return;
        for (File f : list) {
            if (f.isFile() && f.getName().startsWith(TEMP_PREFIX)) f.delete();
        }
    }

    // ------------------------------------------------------ metadata

    private static File profileDir(File rootDir, String id) {
        return new File(rootDir, id);
    }

    private static State readMeta(File rootDir) throws IOException {
        File meta = new File(rootDir, META_NAME);
        if (!meta.isFile()) return null;
        State st = new State();
        for (String line : readText(meta).split("\n")) {
            line = line.trim();
            if (line.isEmpty() || "v1".equals(line)) continue;
            String[] f = line.split("\t", -1);
            if (f.length == 2 && "active".equals(f[0])) {
                st.activeId = f[1];
            } else if (f.length == 4 && "profile".equals(f[0])
                    && isValidId(f[1])) {
                long created;
                try { created = Long.parseLong(f[2]); }
                catch (NumberFormatException e) { created = 0L; }
                String name;
                try {
                    name = new String(Base64.getUrlDecoder().decode(f[3]),
                            StandardCharsets.UTF_8);
                } catch (IllegalArgumentException e) {
                    name = f[1];
                }
                if (st.byId(f[1]) == null)
                    st.profiles.add(new Profile(f[1],
                            cleanName(name, f[1]), created));
            }
        }
        if (st.profiles.isEmpty())
            throw new IOException("corrupt save-profile metadata: "
                    + meta.getAbsolutePath());
        return st;
    }

    private static void writeMeta(File rootDir, State st) throws IOException {
        StringBuilder sb = new StringBuilder("v1\n");
        sb.append("active\t").append(st.activeId).append('\n');
        for (Profile p : st.profiles) {
            sb.append("profile\t").append(p.id).append('\t')
                    .append(p.createdMs).append('\t')
                    .append(Base64.getUrlEncoder().withoutPadding()
                            .encodeToString(p.name.getBytes(
                                    StandardCharsets.UTF_8)))
                    .append('\n');
        }
        writeAtomic(new File(rootDir, META_NAME), sb.toString());
    }

    private static void writeJournal(File rootDir, String phase,
                                     String from, String to)
            throws IOException {
        writeAtomic(new File(rootDir, JOURNAL_NAME),
                phase + "\n" + from + "\n" + to + "\n");
    }

    private static void writeMarker(File liveDir, String id)
            throws IOException {
        writeAtomic(new File(liveDir, MARKER_NAME), id + "\n");
    }

    private static String readMarker(File liveDir) {
        File marker = new File(liveDir, MARKER_NAME);
        if (!marker.isFile()) return null;
        try {
            String id = readText(marker).trim();
            return isValidId(id) ? id : null;
        } catch (IOException e) {
            return null;
        }
    }

    private static void writeNameFile(File rootDir, Profile p)
            throws IOException {
        writeAtomic(new File(profileDir(rootDir, p.id), NAME_FILE),
                Base64.getUrlEncoder().withoutPadding().encodeToString(
                        p.name.getBytes(StandardCharsets.UTF_8)) + "\n");
    }

    private static String readNameFile(File dir) {
        File f = new File(dir, NAME_FILE);
        if (!f.isFile()) return null;
        try {
            String name = new String(Base64.getUrlDecoder().decode(
                    readText(f).trim()), StandardCharsets.UTF_8);
            return cleanName(name, null);
        } catch (Exception e) {
            return null;
        }
    }

    /** Best-effort fsync of a directory so a rename/delete inside
     *  it survives power loss, not just process crash. Without it
     *  the journal phase rename (snapshot -> load) could revert
     *  while the loaded files persist, and recovery would redo
     *  the snapshot over the wrong profile. FUSE/media mounts may
     *  refuse directory fsync; that failure is ignored (the
     *  logical ordering still holds for process crashes). */
    private static void syncDirEntry(File dir) {
        if (dir == null) return;
        try (java.io.FileInputStream in = new java.io.FileInputStream(dir)) {
            in.getFD().sync();
        } catch (Exception ignored) { }
    }

    private static void writeAtomic(File dst, String text) throws IOException {
        File parent = dst.getParentFile();
        mkdirsChecked(parent);
        File tmp = new File(parent, TEMP_PREFIX
                + UUID.randomUUID().toString().replace("-", ""));
        try (FileOutputStream out = new FileOutputStream(tmp)) {
            out.write(text.getBytes(StandardCharsets.UTF_8));
            out.flush();
            out.getFD().sync();
        } catch (IOException e) {
            tmp.delete();
            throw e;
        }
        if (!tmp.renameTo(dst)) {
            if (dst.exists() && !dst.delete()) {
                tmp.delete();
                throw new IOException("could not replace file: "
                        + dst.getAbsolutePath());
            }
            if (!tmp.renameTo(dst)) {
                tmp.delete();
                throw new IOException("could not move file into place: "
                        + dst.getAbsolutePath());
            }
        }
        syncDirEntry(parent);
    }

    private static String readText(File f) throws IOException {
        try (FileInputStream in = new FileInputStream(f)) {
            ByteArrayOutputStream out = new ByteArrayOutputStream();
            byte[] buf = new byte[8192];
            int n;
            while ((n = in.read(buf)) > 0) {
                out.write(buf, 0, n);
                if (out.size() > 1024 * 1024)
                    throw new IOException("file too large: "
                            + f.getAbsolutePath());
            }
            return new String(out.toByteArray(), StandardCharsets.UTF_8);
        }
    }

    // ------------------------------------------------------- orphans

    /** Metadata lost: rebuild from profile folders that carry a name
     *  file (created by this class), restoring any trash folder left
     *  by an interrupted delete first. Unknown folders are left
     *  alone. */
    private static State adoptOrphans(File rootDir) throws IOException {
        File[] list = rootDir.listFiles();
        if (list != null) {
            for (File f : list) {
                if (!f.isDirectory()
                        || !f.getName().startsWith(TRASH_PREFIX)) continue;
                String rest = f.getName().substring(TRASH_PREFIX.length());
                int cut = rest.lastIndexOf('-');
                if (cut <= 0) continue;
                String id = rest.substring(0, cut);
                File dir = profileDir(rootDir, id);
                if (isValidId(id) && !dir.exists()) f.renameTo(dir);
            }
        }
        State st = new State();
        adoptOrphansInto(rootDir, st);
        return st;
    }

    private static void adoptOrphansInto(File rootDir, State st)
            throws IOException {
        File[] list = rootDir.listFiles();
        if (list == null) return;
        Arrays.sort(list, (a, b) -> a.getName().compareTo(b.getName()));
        boolean changed = false;
        for (File f : list) {
            if (!f.isDirectory() || !isValidId(f.getName())) continue;
            if (st.byId(f.getName()) != null) continue;
            String name = readNameFile(f);
            if (name == null) continue;
            if (st.profiles.size() >= MAX_PROFILES) break;
            // Orphan adoption must not resurrect a duplicate name.
            String unique = name;
            int suffix = 2;
            while (nameTaken(st, unique, null))
                unique = name + " (" + (suffix++) + ")";
            st.profiles.add(new Profile(f.getName(), unique,
                    f.lastModified()));
            changed = true;
        }
        if (changed && st.activeId != null
                && new File(rootDir, META_NAME).isFile())
            writeMeta(rootDir, st);
    }

    private static void recoverTrash(File rootDir, State st) {
        File[] list = rootDir.listFiles();
        if (list == null) return;
        for (File f : list) {
            if (!f.isDirectory()
                    || !f.getName().startsWith(TRASH_PREFIX)) continue;
            String rest = f.getName().substring(TRASH_PREFIX.length());
            int cut = rest.lastIndexOf('-');
            String id = cut > 0 ? rest.substring(0, cut) : rest;
            File dir = profileDir(rootDir, id);
            if (st.byId(id) != null && !dir.exists()) {
                // Delete crashed before the metadata dropped the
                // entry: the profile still exists, restore it.
                f.renameTo(dir);
            } else if (st.byId(id) == null) {
                // Metadata already dropped it: finish the delete.
                deleteRecursive(f);
            }
        }
    }

    // --------------------------------------------------------- misc

    private static State finish(File liveDir, File rootDir, State st) {
        for (Profile p : st.profiles) {
            // The active profile's truth is the live folder (it may
            // be newer than its isolated snapshot until the next
            // switch); inactive profiles report their isolated copy.
            File dir = p.id.equals(st.activeId)
                    ? liveDir : profileDir(rootDir, p.id);
            List<File> files = managedFiles(dir);
            p.fileCount = files.size();
            p.bytes = 0L;
            p.lastModifiedMs = 0L;
            for (File f : files) {
                p.bytes += f.length();
                p.lastModifiedMs = Math.max(p.lastModifiedMs,
                        f.lastModified());
            }
        }
        return st;
    }

    private static Profile require(State st, String id) throws IOException {
        Profile p = st.byId(id);
        if (p == null) throw new IOException("unknown save profile: " + id);
        return p;
    }

    private static String validateName(String name) throws IOException {
        String clean = cleanName(name, null);
        if (clean == null)
            throw new IOException("profile name must be 1-"
                    + MAX_NAME_CHARS + " characters");
        return clean;
    }

    private static String cleanName(String name, String fallback) {
        if (name == null) return fallback;
        StringBuilder sb = new StringBuilder();
        for (int i = 0; i < name.length(); i++) {
            char c = name.charAt(i);
            if (Character.isISOControl(c)) continue;
            sb.append(c);
        }
        String clean = sb.toString().trim().replaceAll("\\s+", " ");
        if (clean.isEmpty() || clean.length() > MAX_NAME_CHARS)
            return fallback;
        return clean;
    }

    private static boolean nameTaken(State st, String name, String exceptId) {
        for (Profile p : st.profiles) {
            if (exceptId != null && exceptId.equals(p.id)) continue;
            if (p.name.equalsIgnoreCase(name)) return true;
        }
        return false;
    }

    private static void checkDuplicate(State st, String name, String exceptId)
            throws IOException {
        if (nameTaken(st, name, exceptId))
            throw new IOException("a save profile named \"" + name
                    + "\" already exists");
    }

    private static boolean isValidId(String id) {
        if (id == null || id.isEmpty() || id.length() > 64) return false;
        for (int i = 0; i < id.length(); i++) {
            char c = id.charAt(i);
            boolean ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')
                    || c == '-' || c == '_';
            if (!ok) return false;
            if (i == 0 && (c == '-' || c == '_')) return false;
        }
        return true;
    }

    private static String newId(File rootDir, State st, String name) {
        String slug = name.toLowerCase(Locale.ROOT)
                .replaceAll("[^a-z0-9]+", "-")
                .replaceAll("^-+|-+$", "");
        if (slug.length() > 24) slug = slug.substring(0, 24)
                .replaceAll("-+$", "");
        if (slug.isEmpty()) slug = "profile";
        for (int attempt = 0; attempt < 100; attempt++) {
            String id = slug + "-"
                    + Long.toString(System.currentTimeMillis(), 36)
                    + Integer.toHexString(
                            (int) (Math.random() * 0xFFFF));
            if (isValidId(id) && st.byId(id) == null
                    && !profileDir(rootDir, id).exists()) return id;
        }
        return "profile-" + UUID.randomUUID().toString().replace("-", "")
                .substring(0, 16);
    }

    private static void mkdirsChecked(File dir) throws IOException {
        if (dir == null) throw new IOException("missing directory");
        if (!dir.isDirectory() && !dir.mkdirs() && !dir.isDirectory())
            throw new IOException("could not create directory: "
                    + dir.getAbsolutePath());
    }

    private static void deleteRecursive(File f) {
        if (f == null || !f.exists()) return;
        if (Files.isSymbolicLink(f.toPath())) { f.delete(); return; }
        File[] list = f.listFiles();
        if (list != null) for (File c : list) deleteRecursive(c);
        f.delete();
    }
}
