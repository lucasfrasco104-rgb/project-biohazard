package ch.plum.re7recomp;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.RandomAccessFile;
import java.nio.charset.StandardCharsets;
import java.nio.file.FileAlreadyExistsException;
import java.nio.file.Files;
import java.text.SimpleDateFormat;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Comparator;
import java.util.Date;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Locale;
import java.util.Set;
import java.util.TimeZone;
import java.util.zip.ZipEntry;
import java.util.zip.ZipOutputStream;

/**
 * Item 4 da fila local: pacote de diagnóstico .zip em Tools.
 *
 * Pure Java (java.io / java.nio.file, API 26+ <= minSdk 29), no Android
 * imports, host-testable with plain javac -- same pattern as LogSummary,
 * LogTags (item 3) and ActiveConfigSummary (item 2).
 *
 * One tap in Tools writes ONE zip the owner can send as-is, instead of
 * hunting log + crash file + settings separately:
 *   MANIFEST.txt        what is inside, what is missing, truncations
 *   config_snapshot.txt diagnostic header + prefs snapshot (Launcher)
 *   resumo.txt          last-session summary parsed from runtime.log
 *   runtime.log         raw tail (capped), when present
 *   mali_crash_log.txt  raw tail (capped), when present
 *                       (stderr.log under its own name as fallback,
 *                       same rule as Copy/Export Log)
 *   etiquetas.txt       log tags, ONLY when there are any (item 3:
 *                       saved_logs/*.tags sidecars and/or the
 *                       log_tags_last / log_tags_filter prefs)
 *   hp_hotfirst.txt     DXVK 3.2.1 recorded shader list from
 *                       user/dxvk321_cache/ (head-capped), when
 *                       present -- the input a master catalog is
 *                       curated from, so the owner never has to
 *                       hunt it down by hand. The installed master
 *                       catalog (hp_hotfirst_master.txt) is NOT
 *                       included: it is already known on this side.
 *
 * Read-only on the sources: no save, cache, game file or setting is
 * touched, and nothing is deleted to make room. Entry names are fixed
 * constants (no user input ever becomes a zip path). Sources that are
 * symlinks are refused and noted in the manifest instead of followed.
 * The zip is written to an unpredictable temp file in the destination
 * folder, fsynced, then renamed to a unique final name, so a killed
 * write never leaves a half zip with the final name.
 */
final class DiagnosticPackage {
    static final long MAX_RUNTIME_BYTES = 8L * 1024L * 1024L;
    static final long MAX_CRASH_BYTES = 1024L * 1024L;
    /** DXVK caps the recording at 16384 entries of "<name> <sec>"
     *  of short stage+hash names, so 1 MiB holds a full real
     *  recording whole; the cap only guards against a corrupt or
     *  planted oversized file. */
    static final long MAX_HOTFIRST_BYTES = 1024L * 1024L;
    /** Head of mali_crash_log.txt kept beside the tail: the driver
     *  prints its boot lines (e.g. "[FristOneRR] ... kraid mask=0x0")
     *  at the very top, which the tail cap drops once the log grows. */
    static final long MAX_CRASH_HEAD_BYTES = 16L * 1024L;
    static final int MAX_TEXT_BYTES = 256 * 1024;
    /** Resumo parses at most this much of the runtime tail (the same
     *  bound the session-summary dialog uses). */
    static final int MAX_RESUMO_PARSE_BYTES = 4 * 1024 * 1024;
    static final int MAX_TAG_FILES = 50;
    static final int MAX_TAG_FILE_BYTES = 4096;

    static final String ENTRY_MANIFEST = "MANIFEST.txt";
    static final String ENTRY_CONFIG = "config_snapshot.txt";
    static final String ENTRY_RESUMO = "resumo.txt";
    static final String ENTRY_RUNTIME = "runtime.log";
    static final String ENTRY_ETIQUETAS = "etiquetas.txt";
    static final String ENTRY_HOTFIRST = "hp_hotfirst.txt";
    static final String ENTRY_PREV_RUNTIME = "logs/runtime_prev.log";
    static final String ENTRY_CRASH_HEAD = "mali_crash_log_head.txt";

    private DiagnosticPackage() { }

    static final class Result {
        File file;
        long bytes;
        final List<String> entries = new ArrayList<>();
        boolean hasRuntime;
        boolean hasCrash;
        boolean hasTags;
        boolean hasHotFirst;
    }

    private static final class Payload {
        final String name;
        final byte[] data;
        Payload(String name, byte[] data) { this.name = name; this.data = data; }
    }

    private static final class Tail {
        byte[] data = new byte[0];
        long originalBytes = -1; // -1 = absent/refused
        String note = "";        // manifest note when absent/refused
        String name = "";        // zip entry name when it differs (logs/runtime_*.log)
        boolean truncated() { return originalBytes > data.length; }
    }

    /**
     * Builds the package in {@code outDir} and returns where it landed.
     * {@code configSnapshot} and {@code tagsText} come from the Launcher
     * (header/prefs and collectTagsText); empty tagsText means "no tags"
     * and no etiquetas.txt entry is written. Missing log/crash files do
     * not fail the package: the manifest says they are missing.
     */
    static Result create(File outDir, File userDir, String configSnapshot,
                         String tagsText, String appLabel, long nowMs)
            throws IOException {
        if (outDir == null) throw new IOException("no destination folder");
        if (Files.isSymbolicLink(outDir.toPath()))
            throw new IOException("destination folder is a symlink: " + outDir);
        if (!outDir.isDirectory() && !outDir.mkdirs() && !outDir.isDirectory())
            throw new IOException("cannot create folder: " + outDir);
        if (Files.isSymbolicLink(outDir.toPath()))
            throw new IOException("destination folder is a symlink: " + outDir);

        Tail runtime = readTail(userDir == null ? null
                : new File(userDir, ENTRY_RUNTIME), MAX_RUNTIME_BYTES);
        Tail crash = readTail(userDir == null ? null
                : new File(userDir, "mali_crash_log.txt"), MAX_CRASH_BYTES);
        String crashName = "mali_crash_log.txt";
        File crashFile = userDir == null ? null
                : new File(userDir, "mali_crash_log.txt");
        if (crash.originalBytes < 0 && userDir != null) {
            Tail stderr = readTail(new File(userDir, "stderr.log"), MAX_CRASH_BYTES);
            if (stderr.originalBytes >= 0) {
                crash = stderr;
                crashName = "stderr.log";
                crashFile = new File(userDir, "stderr.log");
            }
        }
        // Boot head of the crash log, only when the tail had to drop
        // the beginning (small logs already ship whole).
        Tail crashHead = new Tail();
        if (crashFile != null && crash.originalBytes >= 0
                && crash.truncated()) {
            crashHead = readBounded(crashFile, MAX_CRASH_HEAD_BYTES, false);
            if (crashHead.originalBytes < 0) crashHead.data = new byte[0];
        }
        /* archive_prev_log() in android_main.c moves the previous session's
         * runtime.log into logs/runtime_YYYYMMDD_HHMMSS.log at each app
         * start; without the newest one the package only carries the
         * short session that started after the one that matters. */
        Tail prevRuntime = readPrevRuntime(userDir);
        String prevRuntimeName = prevRuntime.name.isEmpty()
                ? ENTRY_PREV_RUNTIME : prevRuntime.name;
        Tail hotFirst = readHotFirst(userDir);

        List<Payload> payloads = new ArrayList<>();
        payloads.add(new Payload(ENTRY_CONFIG,
                capText(configSnapshot == null ? "" : configSnapshot)));
        payloads.add(new Payload(ENTRY_RESUMO, capText(resumoText(runtime))));
        boolean hasTags = tagsText != null && !tagsText.trim().isEmpty();
        if (hasTags) payloads.add(new Payload(ENTRY_ETIQUETAS, capText(tagsText)));
        if (runtime.originalBytes >= 0)
            payloads.add(new Payload(ENTRY_RUNTIME, runtime.data));
        if (prevRuntime.originalBytes >= 0)
            payloads.add(new Payload(prevRuntimeName, prevRuntime.data));
        if (crash.originalBytes >= 0)
            payloads.add(new Payload(crashName, crash.data));
        if (crashHead.data.length > 0)
            payloads.add(new Payload(ENTRY_CRASH_HEAD, crashHead.data));
        if (hotFirst.originalBytes >= 0)
            payloads.add(new Payload(ENTRY_HOTFIRST, hotFirst.data));

        String manifest = manifestText(appLabel, nowMs, payloads,
                runtime, crash, crashName, hasTags, hotFirst, prevRuntime,
                prevRuntimeName, crashHead);
        List<Payload> all = new ArrayList<>();
        all.add(new Payload(ENTRY_MANIFEST,
                manifest.getBytes(StandardCharsets.UTF_8)));
        all.addAll(payloads);

        File tmp = Files.createTempFile(outDir.toPath(), ".diag-", ".part").toFile();
        boolean done = false;
        try {
            try (FileOutputStream fos = new FileOutputStream(tmp);
                 ZipOutputStream zos = new ZipOutputStream(fos)) {
                for (Payload p : all) {
                    ZipEntry e = new ZipEntry(p.name);
                    e.setTime(nowMs);
                    zos.putNextEntry(e);
                    zos.write(p.data);
                    zos.closeEntry();
                }
                zos.finish();
                fos.getChannel().force(true);
            }
            String stamp = new SimpleDateFormat("yyyyMMdd-HHmmss", Locale.US)
                    .format(new Date(nowMs));
            File dest = null;
            for (int n = 1; n <= 999 && dest == null; n++) {
                String name = "re7-diagnostico-" + stamp
                        + (n == 1 ? "" : "-" + n) + ".zip";
                File candidate = new File(outDir, name);
                try {
                    Files.move(tmp.toPath(), candidate.toPath());
                    dest = candidate;
                } catch (FileAlreadyExistsException exists) {
                    // Same-second second package: try the next suffix.
                }
            }
            if (dest == null) throw new IOException("no free package name in " + outDir);
            done = true;
            Result r = new Result();
            r.file = dest;
            r.bytes = dest.length();
            for (Payload p : all) r.entries.add(p.name);
            r.hasRuntime = runtime.originalBytes >= 0;
            r.hasCrash = crash.originalBytes >= 0;
            r.hasTags = hasTags;
            r.hasHotFirst = hotFirst.originalBytes >= 0;
            return r;
        } finally {
            if (!done) {
                try { Files.deleteIfExists(tmp.toPath()); } catch (IOException ignored) { }
            }
        }
    }

    /** The recorded shader list, read from the HEAD: file order is
     *  the compile-miss ranking (first entries get the High slots),
     *  so truncating the tail keeps the part that matters, unlike
     *  the logs where the end is what matters. A symlinked
     *  dxvk321_cache folder is refused whole, same rule as the
     *  saved_logs folder in collectTagsText. */
    private static Tail readHotFirst(File userDir) {
        if (userDir == null) return readBounded(null, MAX_HOTFIRST_BYTES, false);
        File dir = new File(userDir, "dxvk321_cache");
        if (Files.isSymbolicLink(dir.toPath())) {
            Tail t = new Tail();
            t.note = "dxvk321_cache é um link simbólico (não seguido)";
            return t;
        }
        return readBounded(new File(dir, ENTRY_HOTFIRST),
                MAX_HOTFIRST_BYTES, false);
    }

    /** Newest archived session log (logs/runtime_*.log), read from the
     *  tail like runtime.log. name carries "logs/<file>" for the zip
     *  entry and the manifest; absent when there is none. */
    private static Tail readPrevRuntime(File userDir) {
        Tail none = new Tail();
        none.note = "nenhuma sessão arquivada em logs/";
        if (userDir == null) { none.note = "sem pasta de usuário"; return none; }
        File dir = new File(userDir, "logs");
        if (Files.isSymbolicLink(dir.toPath())) { none.note = "logs/ é symlink (recusado)"; return none; }
        File[] list = dir.isDirectory() ? dir.listFiles() : null;
        if (list == null) return none;
        File best = null;
        for (File f : list) {
            String n = f.getName();
            if (!n.startsWith("runtime_") || !n.endsWith(".log")) continue;
            if (Files.isSymbolicLink(f.toPath()) || !f.isFile() || f.length() <= 0L) continue;
            if (best == null || f.lastModified() > best.lastModified()
                    || (f.lastModified() == best.lastModified() && n.compareTo(best.getName()) > 0))
                best = f;
        }
        if (best == null) return none;
        Tail t = readTail(best, MAX_RUNTIME_BYTES);
        if (t.originalBytes >= 0) t.name = "logs/" + best.getName();
        return t;
    }
    private static Tail readTail(File f, long maxBytes) {
        return readBounded(f, maxBytes, true);
    }

    /** Bounded raw head/tail of a regular, non-symlink file. Absent,
     *  empty, directory and symlink sources all read as "not
     *  included" with a manifest note -- never followed, never
     *  fatal. An empty file is still included (0 bytes) so "it
     *  existed but was empty" is visible. */
    private static Tail readBounded(File f, long maxBytes, boolean keepTail) {
        Tail t = new Tail();
        if (f == null) { t.note = "sem pasta de dados"; return t; }
        if (Files.isSymbolicLink(f.toPath())) {
            t.note = f.getName() + " é um link simbólico (não seguido)";
            return t;
        }
        if (!f.isFile()) { t.note = f.getName() + " não encontrado"; return t; }
        long len = f.length();
        t.originalBytes = len;
        int cap = (int) Math.min(len, maxBytes);
        byte[] buf = new byte[cap];
        if (cap > 0) {
            try (RandomAccessFile raf = new RandomAccessFile(f, "r")) {
                if (keepTail && len > cap) raf.seek(len - cap);
                raf.readFully(buf);
            } catch (IOException e) {
                t.originalBytes = -1;
                t.data = new byte[0];
                t.note = f.getName() + " ilegível: " + e.getMessage();
                return t;
            }
        }
        t.data = buf;
        return t;
    }

    private static byte[] capText(String text) {
        byte[] b = text.getBytes(StandardCharsets.UTF_8);
        if (b.length <= MAX_TEXT_BYTES) return b;
        byte[] cut = Arrays.copyOf(b, MAX_TEXT_BYTES);
        byte[] note = "\n[truncado no pacote]\n".getBytes(StandardCharsets.UTF_8);
        byte[] out = Arrays.copyOf(cut, cut.length + note.length);
        System.arraycopy(note, 0, out, cut.length, note.length);
        return out;
    }

    /**
     * Etiquetas text, or "" when there are none. Sources, in order:
     * item 3 sidecars {@code <userDir>/saved_logs/*.tags} (direct
     * children only, regular non-symlink files, bounded count/size;
     * a symlinked saved_logs folder is not read at all), then the
     * {@code log_tags_last} / {@code log_tags_filter} prefs the
     * Launcher passes in (they exist only once item 3 is used).
     * Sidecar content is treated as data, never as a path.
     */
    static String collectTagsText(File userDir, String lastTags, String filter) {
        StringBuilder sb = new StringBuilder();
        Set<String> all = new LinkedHashSet<>();
        File dir = userDir == null ? null : new File(userDir, "saved_logs");
        if (dir != null && dir.isDirectory()
                && !Files.isSymbolicLink(dir.toPath())) {
            File[] files = dir.listFiles((d, name) ->
                    name.toLowerCase(Locale.US).endsWith(".tags"));
            if (files != null) {
                Arrays.sort(files, Comparator.comparing(File::getName));
                int read = 0;
                for (File f : files) {
                    if (read >= MAX_TAG_FILES) break;
                    if (!f.isFile() || Files.isSymbolicLink(f.toPath())) continue;
                    List<String> tags = readTagLines(f);
                    if (tags.isEmpty()) continue;
                    read++;
                    all.addAll(tags);
                    String base = f.getName();
                    base = base.substring(0, base.length() - ".tags".length());
                    sb.append("- ").append(base).append(".txt: ")
                      .append(join(tags)).append('\n');
                }
            }
        }
        String last = lastTags == null ? "" : lastTags.trim();
        String filt = filter == null ? "" : filter.trim();
        if (sb.length() == 0 && last.isEmpty() && filt.isEmpty()) return "";
        StringBuilder out = new StringBuilder("Etiquetas dos logs salvos\n");
        if (sb.length() > 0) {
            out.append("\nPor log salvo:\n").append(sb);
            out.append("\nTodas: ").append(join(new ArrayList<>(all))).append('\n');
        }
        if (!last.isEmpty())
            out.append("\nÚltimas etiquetas usadas: ").append(last).append('\n');
        if (!filt.isEmpty())
            out.append("Filtro atual: ").append(filt).append('\n');
        return out.toString();
    }

    private static List<String> readTagLines(File f) {
        List<String> tags = new ArrayList<>();
        try {
            byte[] buf = new byte[(int) Math.min(f.length(), MAX_TAG_FILE_BYTES)];
            try (RandomAccessFile raf = new RandomAccessFile(f, "r")) {
                raf.readFully(buf);
            }
            for (String line : new String(buf, StandardCharsets.UTF_8).split("\n")) {
                String tag = line.trim();
                if (!tag.isEmpty() && !tags.contains(tag)) tags.add(tag);
            }
        } catch (IOException ignored) {
            // Unreadable sidecar: no tags from it, package still builds.
        }
        return tags;
    }

    private static String join(List<String> items) {
        StringBuilder sb = new StringBuilder();
        for (String s : items) {
            if (sb.length() > 0) sb.append(", ");
            sb.append(s);
        }
        return sb.toString();
    }

    /** Plain-language last-session summary (resumo.txt), parsed from
     *  the same runtime tail that ships in the zip. Only sections the
     *  log actually recorded are shown; no performance claim is made. */
    static String resumoText(Tail runtime) {
        StringBuilder sb = new StringBuilder("Resumo da última sessão\n");
        if (runtime.originalBytes < 0) {
            sb.append("\nSem runtime.log ainda (")
              .append(runtime.note).append("). ")
              .append("Jogue uma vez e gere o pacote de novo.\n");
            return sb.toString();
        }
        byte[] data = runtime.data;
        int from = Math.max(0, data.length - MAX_RESUMO_PARSE_BYTES);
        String text = new String(data, from, data.length - from,
                StandardCharsets.UTF_8);
        if (from > 0) {
            int nl = text.indexOf('\n');
            if (nl >= 0) text = text.substring(nl + 1);
        }
        LogSummary sum = LogSummary.parse(text);
        if (!sum.hasAnything()) {
            sb.append("\nO runtime.log não registrou uma sessão ainda ")
              .append("(sem duração/presents/erros reconhecidos).\n");
        } else {
            sb.append('\n');
            if (sum.sessionMs >= 0)
                sb.append(String.format(Locale.US,
                        "Duração registrada: %.1f min\n", sum.sessionMs / 60000.0));
            if (!sum.diagLine.isEmpty())
                sb.append("Render: ").append(sum.diagLine).append('\n');
            if (sum.presents >= 0 || sum.lastFps >= 0)
                sb.append("Presents: ").append(Math.max(0L, sum.presents))
                  .append(" · último FPS registrado: ")
                  .append(sum.lastFps >= 0
                          ? String.format(Locale.US, "%.1f", sum.lastFps) : "-")
                  .append('\n');
            if (sum.stutterWindows > 0)
                sb.append(String.format(Locale.US,
                        "Janelas de travamento: %d (pior p99 %.1f ms, pior máximo %.1f ms, último p99 %.1f ms)\n",
                        sum.stutterWindows, sum.worstP99Ms, sum.worstMaxMs,
                        sum.lastP99Ms));
            if (sum.spikes > 0)
                sb.append(String.format(Locale.US,
                        "Spikes de frame: %d (pior %.0f ms)\n",
                        sum.spikes, sum.worstSpikeMs));
            if (sum.thermalMaxStatus >= 0)
                sb.append("Térmica máxima: ").append(sum.thermalMaxStatus)
                  .append(" (").append(sum.thermalMaxName).append(")")
                  .append(" · teto efetivo: ").append(sum.thermalLastEffectiveCap)
                  .append(" · adaptativo: ")
                  .append(sum.thermalAdaptiveSeen ? "ligado" : "desligado")
                  .append('\n');
            if (sum.memoryTrims > 0)
                sb.append("Pressão de memória: ").append(sum.memoryTrims)
                  .append(" trims, ").append(sum.memoryLowEvents)
                  .append(" eventos low-memory\n");
            if (sum.jitCachedFunctions >= 0)
                sb.append("Funções no cache JIT: ")
                  .append(sum.jitCachedFunctions).append('\n');
            if (sum.fatalMarkers > 0) {
                sb.append("Marcadores fatais: ").append(sum.fatalMarkers).append('\n');
                for (String ex : sum.fatalExamples)
                    sb.append("• ").append(ex).append('\n');
            }
        }
        if (runtime.truncated() || from > 0)
            sb.append("\n(Resumo feito da cauda do log; o começo ficou fora do pacote.)\n");
        return sb.toString();
    }

    private static String manifestText(String appLabel, long nowMs,
                                       List<Payload> payloads, Tail runtime,
                                       Tail crash, String crashName,
                                       boolean hasTags, Tail hotFirst,
                                       Tail prevRuntime, String prevRuntimeName,
                                       Tail crashHead) {
        SimpleDateFormat iso = new SimpleDateFormat(
                "yyyy-MM-dd'T'HH:mm:ssXXX", Locale.US);
        iso.setTimeZone(TimeZone.getDefault());
        StringBuilder sb = new StringBuilder();
        sb.append("Pacote de diagnóstico — Project Biohazard\n");
        sb.append("Gerado em: ").append(iso.format(new Date(nowMs))).append('\n');
        if (appLabel != null && !appLabel.isEmpty())
            sb.append("App: ").append(appLabel).append('\n');
        sb.append("\nConteúdo:\n");
        sb.append("- ").append(ENTRY_MANIFEST).append(" (este arquivo)\n");
        for (Payload p : payloads) {
            sb.append("- ").append(p.name)
              .append(" (").append(p.data.length).append(" bytes");
            if (p.name.equals(ENTRY_RUNTIME) && runtime.truncated())
                sb.append(", cauda de ").append(runtime.originalBytes)
                  .append(" bytes — começo truncado");
            if (p.name.equals(crashName) && crash.truncated())
                sb.append(", cauda de ").append(crash.originalBytes)
                  .append(" bytes — começo truncado");
            if (p.name.equals(prevRuntimeName) && prevRuntime.truncated())
                sb.append(", cauda de ").append(prevRuntime.originalBytes)
                  .append(" bytes — começo truncado");
            if (p.name.equals(ENTRY_HOTFIRST) && hotFirst.truncated())
                sb.append(", começo de ").append(hotFirst.originalBytes)
                  .append(" bytes — fim truncado");
            if (p.name.equals(ENTRY_CRASH_HEAD))
                sb.append(", começo de ").append(crashHead.originalBytes)
                  .append(" bytes — fim truncado");
            sb.append(")\n");
        }
        sb.append("\nFaltando:\n");
        boolean missing = false;
        if (runtime.originalBytes < 0) {
            sb.append("- runtime.log: ").append(runtime.note).append('\n');
            missing = true;
        }
        if (crash.originalBytes < 0) {
            sb.append("- mali_crash_log.txt: ").append(crash.note)
              .append(" (nem stderr.log utilizável)\n");
            missing = true;
        }
        if (!hasTags) {
            sb.append("- etiquetas.txt: sem etiquetas ainda ")
              .append("(nenhum log salvo etiquetado)\n");
            missing = true;
        }
        if (hotFirst.originalBytes < 0) {
            sb.append("- hp_hotfirst.txt: ").append(hotFirst.note).append('\n');
            missing = true;
        }
        if (!missing) sb.append("- nada\n");
        sb.append("\nNotas:\n");
        sb.append("- Só leitura: nenhum save, cache, arquivo do jogo ou ")
          .append("configuração foi alterado para gerar este pacote.\n");
        sb.append("- Saves, cache JIT e arquivos do jogo NÃO vão neste zip.\n");
        sb.append("- hp_hotfirst.txt, quando presente, é só a lista de ")
          .append("shaders gravada em dxvk321_cache/; os binários de ")
          .append("cache não vão.\n");
        sb.append("- config_snapshot.txt traz o cabeçalho de diagnóstico ")
          .append("e as preferências do launcher no momento da geração.\n");
        return sb.toString();
    }
}
