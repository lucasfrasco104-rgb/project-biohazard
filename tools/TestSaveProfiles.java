package ch.plum.re7recomp;

import java.io.File;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.Comparator;

/**
 * Host-JVM tests for SaveProfiles (pure java.io core).
 * Run: javac -d /tmp/sp-test \
 *   android/app/src/main/java/ch/plum/re7recomp/SaveProfiles.java \
 *   tools/TestSaveProfiles.java
 *      java -cp /tmp/sp-test ch.plum.re7recomp.TestSaveProfiles
 */
public final class TestSaveProfiles {
    private static int checks;

    public static void main(String[] args) throws Exception {
        adoptAndSwitch();
        renameDeleteGuards();
        journalRecovery();
        metadataLoss();
        trashRecovery();
        migration();
        failureClassification();
        partialAdoption();
        spacePeak();
        combinedSpace();
        runtimeClassification();
        externalWipeRestore();
        System.out.println("TestSaveProfiles: " + checks + " checks OK");
    }

    private static void adoptAndSwitch() throws Exception {
        Path base = Files.createTempDirectory("sp-adopt");
        File live = base.resolve("saves").toFile();
        File root = base.resolve("save_profiles").toFile();
        write(live, "win64_save_data000.bin", "campaign-A");
        write(live, "data00-1.bin", "extra-A");
        write(live, "win64_save_data000.bin.tmp", "in-flight");
        File sub = new File(live, "user-folder");
        write(sub, "keep.txt", "not a save");

        SaveProfiles.State st = SaveProfiles.ensure(live, root, "Principal");
        eq("default", st.activeId, "default profile is active");
        eq(1, st.profiles.size(), "one profile after adoption");
        eq("campaign-A", read(new File(root, "default/win64_save_data000.bin")),
                "existing save adopted into default profile");
        eq("campaign-A", read(new File(live, "win64_save_data000.bin")),
                "live save untouched by adoption");
        check(new File(live, SaveProfiles.MARKER_NAME).isFile(),
                "active marker written");
        eq(2, st.active().fileCount, "active stats count live files");

        st = SaveProfiles.create(live, root, "Principal", "Novo Jogo +");
        eq(2, st.profiles.size(), "empty profile created");
        String emptyId = st.profiles.get(1).id;
        eq(0, st.byId(emptyId).fileCount, "new profile starts empty");

        st = SaveProfiles.switchTo(live, root, "Principal", emptyId);
        eq(emptyId, st.activeId, "switched to empty profile");
        check(!new File(live, "win64_save_data000.bin").exists(),
                "live cleared for empty profile");
        check(!new File(live, "win64_save_data000.bin.tmp").exists(),
                "stale .tmp removed on switch");
        eq("keep.txt", read(new File(sub, "keep.txt")).equals("not a save")
                ? "keep.txt" : "?", "subdirectory preserved");
        eq("campaign-A", read(new File(root, "default/win64_save_data000.bin")),
                "previous profile isolated before load");

        write(live, "win64_save_data000.bin", "campaign-B");
        write(live, "win64_save_data001.bin.bak", "backup-B");
        // ensure() must never load the isolated snapshot over newer
        // live progress (return-from-game path).
        SaveProfiles.ensure(live, root, "Principal");
        eq("campaign-B", read(new File(live, "win64_save_data000.bin")),
                "ensure keeps live progress");
        check(!new File(root, emptyId + "/win64_save_data000.bin").exists(),
                "isolated snapshot stays stale until switch");
        st = SaveProfiles.switchTo(live, root, "Principal", "default");
        eq("campaign-A", read(new File(live, "win64_save_data000.bin")),
                "default restored");
        check(!new File(live, "win64_save_data001.bin.bak").exists(),
                "other profile's .bak not leaked into live");
        eq("campaign-B", read(new File(root, emptyId
                + "/win64_save_data000.bin")), "B isolated on switch away");

        write(live, "win64_save_data000.bin", "campaign-A2");
        st = SaveProfiles.switchTo(live, root, "Principal", emptyId);
        eq("campaign-B", read(new File(live, "win64_save_data000.bin")),
                "B restored");
        eq("campaign-A2", read(new File(root,
                "default/win64_save_data000.bin")),
                "A progress snapshot before load");
        cleanup(base);
    }

    private static void renameDeleteGuards() throws Exception {
        Path base = Files.createTempDirectory("sp-guards");
        File live = base.resolve("saves").toFile();
        File root = base.resolve("save_profiles").toFile();
        write(live, "win64_save_data000.bin", "A");
        SaveProfiles.ensure(live, root, "Principal");
        SaveProfiles.State st = SaveProfiles.create(live, root, "Principal",
                "Teste ção 🎮");
        String id = st.profiles.get(1).id;
        st = SaveProfiles.rename(live, root, "Principal", id, "Renomeado");
        eq("Renomeado", st.byId(id).name, "rename applies");
        expectFail(() -> SaveProfiles.rename(live, root, "Principal", id,
                "principal"), "duplicate name rejected");
        expectFail(() -> SaveProfiles.create(live, root, "Principal", "  "),
                "blank name rejected");
        expectFail(() -> SaveProfiles.delete(live, root, "Principal",
                "default"), "active profile cannot be deleted");
        st = SaveProfiles.delete(live, root, "Principal", id);
        eq(1, st.profiles.size(), "inactive profile deleted");
        check(!new File(root, id).exists(), "deleted folder gone");
        expectFail(() -> SaveProfiles.delete(live, root, "Principal",
                "default"), "last profile cannot be deleted");
        expectFail(() -> SaveProfiles.switchTo(live, root, "Principal",
                "nope"), "unknown profile rejected");
        cleanup(base);
    }

    private static void journalRecovery() throws Exception {
        // Crash during snapshot phase: live still holds the previous
        // profile (with progress); recovery must snapshot it first,
        // then load the target.
        Path base = Files.createTempDirectory("sp-journal1");
        File live = base.resolve("saves").toFile();
        File root = base.resolve("save_profiles").toFile();
        write(live, "win64_save_data000.bin", "A1");
        SaveProfiles.ensure(live, root, "Principal");
        SaveProfiles.State st = SaveProfiles.create(live, root, "Principal",
                "Outro");
        String other = st.profiles.get(1).id;
        write(new File(root, other), "win64_save_data000.bin", "B1");
        write(live, "win64_save_data000.bin", "A2-progress");
        write(root, ".profiles.journal", "snapshot\ndefault\n" + other + "\n");
        st = SaveProfiles.ensure(live, root, "Principal");
        eq(other, st.activeId, "snapshot-phase recovery completes switch");
        eq("A2-progress", read(new File(root,
                "default/win64_save_data000.bin")),
                "recovery snapshots previous before load");
        eq("B1", read(new File(live, "win64_save_data000.bin")),
                "recovery loads target");
        check(!new File(root, ".profiles.journal").exists(),
                "journal cleared after recovery");
        cleanup(base);

        // Crash during load phase: live is a torn mix; recovery must
        // reload the target and must NOT snapshot the mix over the
        // previous profile.
        base = Files.createTempDirectory("sp-journal2");
        live = base.resolve("saves").toFile();
        root = base.resolve("save_profiles").toFile();
        write(live, "win64_save_data000.bin", "A1");
        SaveProfiles.ensure(live, root, "Principal");
        st = SaveProfiles.create(live, root, "Principal", "Outro");
        other = st.profiles.get(1).id;
        write(new File(root, other), "win64_save_data000.bin", "B1");
        write(live, "win64_save_data000.bin", "torn-mix");
        write(root, ".profiles.journal", "load\ndefault\n" + other + "\n");
        st = SaveProfiles.ensure(live, root, "Principal");
        eq(other, st.activeId, "load-phase recovery completes switch");
        eq("B1", read(new File(live, "win64_save_data000.bin")),
                "load-phase recovery reloads target");
        eq("A1", read(new File(root, "default/win64_save_data000.bin")),
                "torn live never snapshot over previous profile");
        cleanup(base);

        // Crash after load, before metadata/journal cleanup: live
        // already holds the target (maybe with progress); recovery
        // must not reload over it.
        base = Files.createTempDirectory("sp-journal3");
        live = base.resolve("saves").toFile();
        root = base.resolve("save_profiles").toFile();
        write(live, "win64_save_data000.bin", "A1");
        SaveProfiles.ensure(live, root, "Principal");
        st = SaveProfiles.create(live, root, "Principal", "Outro");
        other = st.profiles.get(1).id;
        write(new File(root, other), "win64_save_data000.bin", "B1");
        write(live, "win64_save_data000.bin", "B2-progress");
        write(root, ".profiles.journal", "done\ndefault\n" + other + "\n");
        st = SaveProfiles.ensure(live, root, "Principal");
        eq(other, st.activeId, "done-phase recovery fixes metadata");
        eq("B2-progress", read(new File(live, "win64_save_data000.bin")),
                "done-phase recovery keeps live progress");
        cleanup(base);
    }

    private static void metadataLoss() throws Exception {
        Path base = Files.createTempDirectory("sp-meta");
        File live = base.resolve("saves").toFile();
        File root = base.resolve("save_profiles").toFile();
        write(live, "win64_save_data000.bin", "A1");
        SaveProfiles.ensure(live, root, "Principal");
        SaveProfiles.State st = SaveProfiles.create(live, root, "Principal",
                "Segundo");
        String second = st.profiles.get(1).id;
        SaveProfiles.switchTo(live, root, "Principal", second);
        write(live, "win64_save_data000.bin", "B1");
        Files.delete(new File(root, "profiles.meta").toPath());
        st = SaveProfiles.ensure(live, root, "Principal");
        eq(second, st.activeId, "marker identifies active after meta loss");
        eq("Segundo", st.byId(second).name, "name rebuilt from name file");
        eq("Principal", st.byId("default").name, "default name rebuilt");
        eq("B1", read(new File(live, "win64_save_data000.bin")),
                "live untouched by metadata rebuild");

        // Metadata AND marker lost: live origin unknown, so it is
        // adopted into a fresh profile; orphans stay untouched.
        Files.delete(new File(root, "profiles.meta").toPath());
        Files.delete(new File(live, SaveProfiles.MARKER_NAME).toPath());
        st = SaveProfiles.ensure(live, root, "Principal");
        eq(3, st.profiles.size(), "recovered profile created");
        eq("B1", read(new File(root, st.activeId
                + "/win64_save_data000.bin")), "live adopted into recovered");
        eq("A1", read(new File(root, "default/win64_save_data000.bin")),
                "orphan default untouched");
        cleanup(base);
    }

    private static void trashRecovery() throws Exception {
        Path base = Files.createTempDirectory("sp-trash");
        File live = base.resolve("saves").toFile();
        File root = base.resolve("save_profiles").toFile();
        write(live, "win64_save_data000.bin", "A1");
        SaveProfiles.ensure(live, root, "Principal");
        SaveProfiles.State st = SaveProfiles.create(live, root, "Principal",
                "Vitima");
        String id = st.profiles.get(1).id;
        write(new File(root, id), "win64_save_data000.bin", "keep-me");
        // Delete crashed after the rename, before metadata update.
        File trash = new File(root, ".trash-" + id + "-0123456789abcdef");
        check(new File(root, id).renameTo(trash), "trash rename simulated");
        st = SaveProfiles.ensure(live, root, "Principal");
        check(st.byId(id) != null, "profile still listed after trash crash");
        eq("keep-me", read(new File(root, id + "/win64_save_data000.bin")),
                "trash restored while metadata lists the profile");
        // Delete completed in metadata but trash removal crashed.
        SaveProfiles.delete(live, root, "Principal", id);
        write(new File(root, ".trash-" + id + "-fedcba9876543210"),
                "win64_save_data000.bin", "gone");
        SaveProfiles.ensure(live, root, "Principal");
        check(!new File(root, ".trash-" + id + "-fedcba9876543210").exists(),
                "orphan trash cleaned once metadata dropped the profile");
        cleanup(base);
    }

    private static void migration() throws Exception {
        Path base = Files.createTempDirectory("sp-migrate");
        File live = base.resolve("saves").toFile();
        File fallbackRoot = base.resolve("user/save_profiles").toFile();
        File mediaRoot = base.resolve("media/save_profiles").toFile();
        write(live, "win64_save_data000.bin", "A1");
        SaveProfiles.ensure(live, fallbackRoot, "Principal");
        SaveProfiles.create(live, fallbackRoot, "Principal", "Fallback");
        SaveProfiles.migrateRootIfNeeded(fallbackRoot, mediaRoot);
        SaveProfiles.State st = SaveProfiles.ensure(live, mediaRoot,
                "Principal");
        eq(2, st.profiles.size(), "fallback profiles migrated to media");
        eq("A1", read(new File(mediaRoot,
                "default/win64_save_data000.bin")), "migrated saves copied");
        check(new File(fallbackRoot, "profiles.meta").isFile(),
                "fallback root kept as backup");
        // Second migration is a no-op once destination has metadata.
        SaveProfiles.create(live, fallbackRoot, "Principal", "Tarde");
        SaveProfiles.migrateRootIfNeeded(fallbackRoot, mediaRoot);
        st = SaveProfiles.ensure(live, mediaRoot, "Principal");
        eq(2, st.profiles.size(), "existing destination never overwritten");
        cleanup(base);
    }

    /** Reviewer blocker: only journal recovery may block PLAY.
     *  Adoption/migration failures without a journal are plain
     *  IOExceptions (launcher degrades, PLAY allowed); failures with
     *  a journal are JournalRecoveryException (PLAY blocked). */
    private static void failureClassification() throws Exception {
        // Adoption fails (symlinked save refused), no journal:
        // plain failure, live saves untouched, retry succeeds.
        Path base = Files.createTempDirectory("sp-degrade");
        File live = base.resolve("saves").toFile();
        File root = base.resolve("save_profiles").toFile();
        write(live, "win64_save_data000.bin", "A1");
        File outside = base.resolve("outside.bin").toFile();
        Files.write(outside.toPath(), "x".getBytes(StandardCharsets.UTF_8));
        Files.createSymbolicLink(new File(live, "linked.bin").toPath(),
                outside.toPath());
        final File live1 = live, root1 = root;
        expectPlainFail(() -> SaveProfiles.ensure(live1, root1, "Principal"),
                "adoption failure without journal is not blocking");
        check(!SaveProfiles.hasJournal(root),
                "failed adoption leaves no journal");
        eq("A1", read(new File(live, "win64_save_data000.bin")),
                "live save untouched by failed adoption");
        Files.delete(new File(live, "linked.bin").toPath());
        SaveProfiles.State st = SaveProfiles.ensure(live, root, "Principal");
        eq("default", st.activeId, "adoption retry succeeds degraded-free");
        cleanup(base);

        // Journal pointing at a missing profile: blocking.
        base = Files.createTempDirectory("sp-block");
        live = base.resolve("saves").toFile();
        root = base.resolve("save_profiles").toFile();
        write(live, "win64_save_data000.bin", "A1");
        SaveProfiles.ensure(live, root, "Principal");
        write(root, ".profiles.journal", "load\ndefault\nghost\n");
        final File live2 = live, root2 = root;
        expectJournalFail(() -> SaveProfiles.ensure(live2, root2, "Principal"),
                "journal recovery failure blocks");
        check(SaveProfiles.hasJournal(root),
                "failed journal recovery keeps the journal");
        // Journal without metadata: identity unknown, blocking
        // instead of guessing/adopting over the torn live folder.
        Files.delete(new File(root, "profiles.meta").toPath());
        expectJournalFail(() -> SaveProfiles.ensure(live2, root2, "Principal"),
                "journal without metadata blocks");
        cleanup(base);

        // Migration failure without journal: plain. With a journal
        // in the fallback root: blocking.
        base = Files.createTempDirectory("sp-migfail");
        live = base.resolve("saves").toFile();
        File fallbackRoot = base.resolve("user/save_profiles").toFile();
        File blocker = base.resolve("blocker").toFile();
        Files.write(blocker.toPath(), "x".getBytes(StandardCharsets.UTF_8));
        File mediaRoot = new File(blocker, "save_profiles");
        write(live, "win64_save_data000.bin", "A1");
        SaveProfiles.ensure(live, fallbackRoot, "Principal");
        expectPlainFail(
                () -> SaveProfiles.migrateRootIfNeeded(fallbackRoot, mediaRoot),
                "migration failure without journal is not blocking");
        write(fallbackRoot, ".profiles.journal",
                "load\ndefault\ndefault\n");
        expectJournalFail(
                () -> SaveProfiles.migrateRootIfNeeded(fallbackRoot, mediaRoot),
                "migration failure with journal blocks");
        cleanup(base);
    }

    /** Space preflight counts the copy peak, not just the largest
     *  file: adoption into an empty profile needs the total, while
     *  replacing same-size copies needs one temp. */
    private static void spacePeak() throws Exception {
        Path base = Files.createTempDirectory("sp-space");
        File src = base.resolve("src").toFile();
        File dst = base.resolve("dst").toFile();
        writeBytes(src, "a.bin", 100);
        writeBytes(src, "b.bin", 100);
        java.util.List<File> files = java.util.Arrays.asList(
                new File(src, "a.bin"), new File(src, "b.bin"));
        eq(200L, SaveProfiles.syncPeakExtraBytes(files, dst),
                "empty destination peak is the total");
        writeBytes(dst, "a.bin", 100);
        writeBytes(dst, "b.bin", 100);
        eq(100L, SaveProfiles.syncPeakExtraBytes(files, dst),
                "same-size replacement peak is one temp");
        writeBytes(dst, "a.bin", 40);
        eq(160L, SaveProfiles.syncPeakExtraBytes(files, dst),
                "growth plus temp counts toward the peak");
        cleanup(base);
    }

    /** Reviewer hole: adoption that fails/crashes part-way leaves a
     *  NON-EMPTY isolated copy; the retry must redo the sync (the
     *  adoption-pending sentinel marks it partial) instead of
     *  mistaking it for a complete snapshot. A complete snapshot
     *  without the sentinel (metadata-loss rebuild) must still
     *  never be overwritten from live. */
    private static void partialAdoption() throws Exception {
        // Crash state of a first adoption: marker + name file +
        // sentinel + only the first file copied, no metadata.
        Path base = Files.createTempDirectory("sp-partial");
        File live = base.resolve("saves").toFile();
        File root = base.resolve("save_profiles").toFile();
        write(live, "a.bin", "A1");
        write(live, "b.bin", "B1");
        write(live, SaveProfiles.MARKER_NAME, "default\n");
        File def = new File(root, "default");
        writeName(def, "Principal");
        write(def, "a.bin", "A1");
        write(def, SaveProfiles.ADOPTION_PENDING_NAME, "default\n");
        SaveProfiles.State st = SaveProfiles.ensure(live, root, "Principal");
        eq("default", st.activeId, "partial adoption retry keeps profile");
        eq(1, st.profiles.size(), "partial adoption retry no duplicate");
        eq("B1", read(new File(def, "b.bin")),
                "partial adoption retry completes the sync");
        check(!new File(def, SaveProfiles.ADOPTION_PENDING_NAME).exists(),
                "adoption sentinel cleared after retry completes");
        eq("A1", read(new File(live, "a.bin")),
                "live untouched by adoption retry");
        cleanup(base);

        // Same hole with metadata present: adoption of the marker
        // profile failed before the metadata caught up, so the
        // folder arrives as an orphan with a partial copy.
        base = Files.createTempDirectory("sp-partial2");
        live = base.resolve("saves").toFile();
        root = base.resolve("save_profiles").toFile();
        write(live, "win64_save_data000.bin", "A1");
        SaveProfiles.ensure(live, root, "Principal");
        st = SaveProfiles.create(live, root, "Principal", "Segundo");
        String second = st.profiles.get(1).id;
        write(live, "a.bin", "A2");
        write(live, "b.bin", "B2");
        write(live, SaveProfiles.MARKER_NAME, second + "\n");
        File secondDir = new File(root, second);
        write(secondDir, "a.bin", "A2");
        write(secondDir, SaveProfiles.ADOPTION_PENDING_NAME, second + "\n");
        st = SaveProfiles.ensure(live, root, "Principal");
        eq(second, st.activeId, "marker profile becomes active on retry");
        eq("B2", read(new File(secondDir, "b.bin")),
                "partial adoption with metadata completes the sync");
        check(!new File(secondDir,
                SaveProfiles.ADOPTION_PENDING_NAME).exists(),
                "sentinel cleared in metadata-present retry");
        cleanup(base);

        // No sentinel + non-empty isolated copy = complete snapshot
        // (metadata loss): never overwritten/deleted from live.
        base = Files.createTempDirectory("sp-partial3");
        live = base.resolve("saves").toFile();
        root = base.resolve("save_profiles").toFile();
        write(live, "win64_save_data000.bin", "A1");
        SaveProfiles.ensure(live, root, "Principal");
        st = SaveProfiles.create(live, root, "Principal", "Segundo");
        second = st.profiles.get(1).id;
        SaveProfiles.switchTo(live, root, "Principal", second);
        write(live, "win64_save_data000.bin", "B1");
        write(new File(root, second), "isolated-only.bin", "keep-me");
        Files.delete(new File(root, "profiles.meta").toPath());
        st = SaveProfiles.ensure(live, root, "Principal");
        eq(second, st.activeId, "metadata rebuild keeps marker profile");
        eq("keep-me", read(new File(root, second + "/isolated-only.bin")),
                "complete snapshot not overwritten from live");
        eq("B1", read(new File(live, "win64_save_data000.bin")),
                "live untouched by metadata rebuild");
        cleanup(base);
    }

    /** Combined preflight: sequential syncs share one volume, so a
     *  later phase's peak sits on top of the retained growth of the
     *  phases before it. Per-phase checks would pass both cases
     *  below with only 200 (resp. 100) free. */
    private static void combinedSpace() throws Exception {
        Path base = Files.createTempDirectory("sp-combined");
        File src1 = base.resolve("src1").toFile();
        File dst1 = base.resolve("dst1").toFile();
        File src2 = base.resolve("src2").toFile();
        File dst2 = base.resolve("dst2").toFile();
        writeBytes(src1, "a.bin", 100);
        writeBytes(src1, "b.bin", 100);
        writeBytes(src2, "c.bin", 100);
        // Snapshot into empty profile: peak 200, retains 200.
        // Load into empty live: peak 100 on top of the retained
        // 200 -> combined 300, not max(200, 100).
        eq(300L, SaveProfiles.combinedSyncPeakExtraBytes(
                java.util.Arrays.asList(src1, src2),
                java.util.Arrays.asList(dst1, dst2)),
                "combined peak stacks load on retained snapshot growth");
        // Snapshot replacing same-size + deleting a 150-byte
        // obsolete file: peak 100, net -150 (frees space), so the
        // load peak no longer stacks: combined stays 100.
        writeBytes(dst1, "a.bin", 100);
        writeBytes(dst1, "b.bin", 100);
        writeBytes(dst1, "obsolete.bin", 150);
        eq(100L, SaveProfiles.combinedSyncPeakExtraBytes(
                java.util.Arrays.asList(src1, src2),
                java.util.Arrays.asList(dst1, dst2)),
                "combined peak credits space freed by obsolete deletes");
        cleanup(base);
    }

    /** Reviewer hole: a RuntimeException during journal recovery
     *  must classify as blocking (JournalRecoveryException), not
     *  slip past as a degradable failure with PLAY allowed on a
     *  torn live folder. Without a journal it degrades as a plain
     *  IOException. */
    private static void runtimeClassification() throws Exception {
        Path base = Files.createTempDirectory("sp-runtime");
        File live = base.resolve("saves").toFile();
        File root = base.resolve("save_profiles").toFile();
        write(live, "win64_save_data000.bin", "A1");
        SaveProfiles.ensure(live, root, "Principal");
        // Live dir whose listing blows up with a RuntimeException
        // (SecurityException stands in for the whole family).
        File badLive = new File(live.getPath()) {
            @Override public File[] listFiles() {
                throw new SecurityException("listing denied");
            }
        };
        final File rootF = root;
        expectPlainFail(() -> SaveProfiles.ensure(badLive, rootF, "Principal"),
                "runtime failure without journal degrades plain");
        write(root, ".profiles.journal", "load\ndefault\ndefault\n");
        expectJournalFail(
                () -> SaveProfiles.ensure(badLive, rootF, "Principal"),
                "runtime failure with journal blocks");
        check(SaveProfiles.hasJournal(root),
                "journal kept after runtime recovery failure");
        cleanup(base);

        // Migration: same classification on both sides.
        base = Files.createTempDirectory("sp-runtime-mig");
        live = base.resolve("saves").toFile();
        File fallbackRoot = base.resolve("user/save_profiles").toFile();
        File mediaRoot = base.resolve("media/save_profiles").toFile();
        write(live, "win64_save_data000.bin", "A1");
        SaveProfiles.ensure(live, fallbackRoot, "Principal");
        File badFrom = new File(fallbackRoot.getPath()) {
            @Override public String getCanonicalPath() {
                throw new SecurityException("canonical denied");
            }
        };
        final File mediaF = mediaRoot;
        expectPlainFail(
                () -> SaveProfiles.migrateRootIfNeeded(badFrom, mediaF),
                "migration runtime failure without journal degrades");
        write(fallbackRoot, ".profiles.journal",
                "load\ndefault\ndefault\n");
        expectJournalFail(
                () -> SaveProfiles.migrateRootIfNeeded(badFrom, mediaF),
                "migration runtime failure with journal blocks");
        cleanup(base);
    }

    private static void writeName(File profileDir, String name)
            throws IOException {
        write(profileDir, ".profile-name",
                java.util.Base64.getUrlEncoder().withoutPadding()
                        .encodeToString(name.getBytes(
                                StandardCharsets.UTF_8)) + "\n");
    }

    // ---------------------------------------------------------- util

    private interface Throwing { void run() throws Exception; }

    private static void expectFail(Throwing t, String label) {
        checks++;
        try {
            t.run();
        } catch (IOException expected) {
            return;
        } catch (Exception e) {
            throw new AssertionError(label + ": wrong exception " + e);
        }
        throw new AssertionError(label + ": expected IOException");
    }

    private static void expectPlainFail(Throwing t, String label) {
        checks++;
        try {
            t.run();
        } catch (SaveProfiles.JournalRecoveryException e) {
            throw new AssertionError(label
                    + ": must not be a journal (blocking) failure");
        } catch (IOException expected) {
            return;
        } catch (Exception e) {
            throw new AssertionError(label + ": wrong exception " + e);
        }
        throw new AssertionError(label + ": expected IOException");
    }

    private static void expectJournalFail(Throwing t, String label) {
        checks++;
        try {
            t.run();
        } catch (SaveProfiles.JournalRecoveryException expected) {
            return;
        } catch (Exception e) {
            throw new AssertionError(label
                    + ": expected JournalRecoveryException, got " + e);
        }
        throw new AssertionError(label + ": expected journal failure");
    }


    /** Review blocker 2: live folder emptied from outside (saves +
     *  marker gone) must restore the isolated snapshot, with and
     *  without metadata; marker present + live empty (deliberate
     *  in-game delete) must NOT resurrect. */
    private static void externalWipeRestore() throws Exception {
        // Meta present, marker + saves wiped.
        Path base = Files.createTempDirectory("sp-wipe-meta");
        File live = base.resolve("saves").toFile();
        File root = base.resolve("save_profiles").toFile();
        write(live, "win64_save_data000.bin", "A1");
        SaveProfiles.ensure(live, root, "Principal");
        new File(live, "win64_save_data000.bin").delete();
        new File(live, SaveProfiles.MARKER_NAME).delete();
        SaveProfiles.State st = SaveProfiles.ensure(live, root, "Principal");
        eq("A1", read(new File(live, "win64_save_data000.bin")),
                "wipe with meta: isolated snapshot restored to live");
        eq("A1", read(new File(root, "default/win64_save_data000.bin")),
                "wipe with meta: isolated copy intact");
        check(new File(live, SaveProfiles.MARKER_NAME).isFile(),
                "wipe with meta: marker rewritten");
        cleanup(base);

        // Meta + marker + saves wiped (orphan folders only).
        base = Files.createTempDirectory("sp-wipe-orphan");
        live = base.resolve("saves").toFile();
        root = base.resolve("save_profiles").toFile();
        write(live, "win64_save_data000.bin", "A1");
        SaveProfiles.ensure(live, root, "Principal");
        new File(live, "win64_save_data000.bin").delete();
        new File(live, SaveProfiles.MARKER_NAME).delete();
        for (File f : root.listFiles())
            if (f.isFile()) f.delete(); // profiles.meta gone
        st = SaveProfiles.ensure(live, root, "Principal");
        eq("A1", read(new File(live, "win64_save_data000.bin")),
                "wipe without meta: isolated snapshot restored");
        eq("A1", read(new File(root,
                        st.activeId + "/win64_save_data000.bin")),
                "wipe without meta: isolated copy intact");
        cleanup(base);

        // Marker present, save deleted in game: no resurrection.
        base = Files.createTempDirectory("sp-delete-ingame");
        live = base.resolve("saves").toFile();
        root = base.resolve("save_profiles").toFile();
        write(live, "win64_save_data000.bin", "A1");
        SaveProfiles.ensure(live, root, "Principal");
        new File(live, "win64_save_data000.bin").delete();
        SaveProfiles.ensure(live, root, "Principal");
        check(!new File(live, "win64_save_data000.bin").exists(),
                "in-game delete (marker kept) is not resurrected");
        cleanup(base);
    }

    private static void check(boolean ok, String label) {
        checks++;
        if (!ok) throw new AssertionError(label);
    }

    private static void eq(Object want, Object got, String label) {
        checks++;
        if (want == null ? got != null : !want.equals(got))
            throw new AssertionError(label + ": want <" + want
                    + "> got <" + got + ">");
    }

    private static void write(File dir, String name, String text)
            throws IOException {
        Files.createDirectories(dir.toPath());
        Files.write(new File(dir, name).toPath(),
                text.getBytes(StandardCharsets.UTF_8));
    }

    private static void writeBytes(File dir, String name, int size)
            throws IOException {
        Files.createDirectories(dir.toPath());
        Files.write(new File(dir, name).toPath(), new byte[size]);
    }

    private static String read(File f) throws IOException {
        return new String(Files.readAllBytes(f.toPath()),
                StandardCharsets.UTF_8);
    }

    private static void cleanup(Path base) throws IOException {
        Files.walk(base).sorted(Comparator.reverseOrder())
                .forEach(p -> p.toFile().delete());
    }
}
