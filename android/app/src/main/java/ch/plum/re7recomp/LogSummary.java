package ch.plum.re7recomp;

import java.util.ArrayList;
import java.util.List;
import java.util.Locale;

/**
 * Night-sprint B1: pure parser for the last session's runtime.log (no
 * Android imports, host-testable with plain javac). The Launcher shows
 * the result in a dialog and appends oneLine() to the diagnostic
 * header, so a copied/exported log starts with the session verdict
 * instead of forcing the reader to grep megabytes.
 *
 * Only formats that exist in the native loggers are parsed (verified
 * against the format strings, not guessed):
 *   [+MM:SS.mmm] prefix            runtime/src/core.c w64_log
 *   [stutter] 150f ... p99=%.1f max=%.1f ms   gfx/hp_d3d11.cpp
 *   [spike] f%lu dt=%.1fms                    gfx/hp_d3d11.cpp
 *   [spike-prof] 150f ... share% cpu=.. pres=.. io=.. dom45 ..  gfx/hp_d3d11.cpp
 *   [dxgi] %lu presents / [dxgi] %.1f fps      gfx/hp_d3d11.cpp
 *   [thermal] status=%d(%s) ... effective_cap=%d  android_main.c (A2)
 *   [memory] trim_level=%d ... low_memory=%s      android_main.c (A2)
 *   [jit] Lazy JIT ready (%d PE images, %llu cached functions ...)
 *   [re2] FatalAppExitW: ...                   runtime/src/re2_compat.c
 * Unknown/malformed lines are ignored; every field stays at its
 * "not recorded" sentinel (-1 / 0 count) when absent, and the UI only
 * shows sections that were actually recorded. This is a summary of
 * what the log says, never a performance claim of its own.
 */
final class LogSummary {
    long sessionMs = -1;          // last [+MM:SS.mmm] timestamp
    long presents = -1;           // last [dxgi] N presents marker
    double lastFps = -1;          // last [dxgi] X fps sample
    int stutterWindows = 0;       // [stutter] 150f windows
    double worstP50Ms = -1, worstP99Ms = -1, worstMaxMs = -1;
    double lastP99Ms = -1;
    int spikes = 0;               // [spike] lines (dt >= HP_SPIKE_MS, default 100 ms)
    int spikeProfWindows = 0;     // [spike-prof] 150f windows
    double lastCpuShare = -1, lastPresShare = -1, lastIoShare = -1;
    double lastRemoteShare = -1, lastMfShare = -1, lastPipeShare = -1;
    String lastDom45 = "";        // dominant bucket among dt>=45ms frames, last window
    double worstSpikeMs = -1;
    int thermalEvents = 0;
    int thermalMaxStatus = -1;    // 0 NONE .. 6 SHUTDOWN
    String thermalMaxName = "";
    int thermalLastEffectiveCap = -1;
    boolean thermalAdaptiveSeen = false;
    int memoryTrims = 0;
    int memoryLowEvents = 0;
    long jitCachedFunctions = -1;
    int fatalMarkers = 0;
    final List<String> fatalExamples = new ArrayList<>(); // max 3, truncated
    String diagLine = "";         // last [diag] Render: ... line, verbatim

    private LogSummary() { }

    static LogSummary parse(String text) {
        LogSummary s = new LogSummary();
        if (text == null || text.isEmpty()) return s;
        int start = 0;
        while (start < text.length()) {
            int nl = text.indexOf('\n', start);
            String line = nl < 0 ? text.substring(start) : text.substring(start, nl);
            start = nl < 0 ? text.length() : nl + 1;
            s.feed(line);
        }
        return s;
    }

    private void feed(String line) {
        if (line.isEmpty()) return;
        long ts = parseTimestampMs(line);
        if (ts > sessionMs) sessionMs = ts;
        if (line.contains("[stutter]")) {
            stutterWindows++;
            worstP50Ms = Math.max(worstP50Ms, numAfter(line, "p50="));
            double p99 = numAfter(line, "p99=");
            if (p99 >= 0) { lastP99Ms = p99; worstP99Ms = Math.max(worstP99Ms, p99); }
            worstMaxMs = Math.max(worstMaxMs, numAfter(line, "max="));
        } else if (line.contains("[spike-prof]")) {
            spikeProfWindows++;
            lastCpuShare = numAfter(line, "cpu=");
            lastPresShare = numAfter(line, "pres=");
            lastIoShare = numAfter(line, "io=");
            lastRemoteShare = numAfter(line, "remote=");
            lastMfShare = numAfter(line, "mf=");
            lastPipeShare = numAfter(line, "pipe=");
            String[] domKeys = { "cpu:", "pres:", "gate:", "io:", "remote:", "mf:", "pipe:", "susp:" };
            long best = 0;
            for (String k : domKeys) {
                long v = (long) numAfter(line, k);
                if (v > best) { best = v; lastDom45 = k.substring(0, k.length() - 1); }
            }
            if (best == 0) lastDom45 = "";
        } else if (line.contains("[spike]")) {
            spikes++;
            worstSpikeMs = Math.max(worstSpikeMs, numAfter(line, "dt="));
        } else if (line.contains("[thermal]")) {
            thermalEvents++;
            int st = (int) numAfter(line, "status=");
            if (st > thermalMaxStatus) {
                thermalMaxStatus = st;
                thermalMaxName = parenAfter(line, "status=");
            }
            int eff = (int) numAfter(line, "effective_cap=");
            if (eff >= 0) thermalLastEffectiveCap = eff;
            if (line.contains("adaptive=on")) thermalAdaptiveSeen = true;
        } else if (line.contains("[memory]")) {
            memoryTrims++;
            if (line.contains("low_memory=yes")) memoryLowEvents++;
        } else if (line.contains("[dxgi]") && line.contains(" presents")) {
            long p = longBefore(line, " presents");
            if (p >= 0) presents = p;
        } else if (line.contains("[dxgi]") && line.trim().endsWith(" fps")) {
            double f = numAfter(line, "[dxgi] ");
            if (f >= 0) lastFps = f;
        } else if (line.contains("[jit] Lazy JIT ready")) {
            long c = longBefore(line, " cached functions");
            if (c >= 0) jitCachedFunctions = c;
        } else if (line.contains("[diag] Render:")) {
            diagLine = truncate(line.substring(line.indexOf("[diag]") + 6).trim(), 200);
        }
        if (line.contains("FatalAppExitW") || line.contains("DEVICE_LOST")
                || line.contains("FATAL")) {
            fatalMarkers++;
            if (fatalExamples.size() < 3)
                fatalExamples.add(truncate(line.trim(), 140));
        }
    }

    boolean hasAnything() {
        return sessionMs >= 0 || presents >= 0 || stutterWindows > 0
                || thermalEvents > 0 || fatalMarkers > 0;
    }

    /** One technical line for the diagnostic header (locale-independent,
     *  like the rest of the header). Empty when nothing was recorded. */
    String oneLine() {
        if (!hasAnything()) return "";
        StringBuilder sb = new StringBuilder("Last Session:");
        if (sessionMs >= 0) sb.append(String.format(Locale.US, " %.1f min", sessionMs / 60000.0));
        if (presents >= 0) sb.append(" presents>=").append(presents);
        if (stutterWindows > 0)
            sb.append(String.format(Locale.US, " windows=%d worstP99=%.1fms worstMax=%.1fms",
                    stutterWindows, worstP99Ms, worstMaxMs));
        if (spikes > 0)
            sb.append(String.format(Locale.US, " spikes=%d worstSpike=%.0fms", spikes, worstSpikeMs));
        if (spikeProfWindows > 0 && lastCpuShare >= 0)
            sb.append(String.format(Locale.US,
                    " share%% cpu=%.0f pres=%.0f io=%.0f remote=%.0f mf=%.0f pipe=%.0f",
                    lastCpuShare, lastPresShare, lastIoShare,
                    lastRemoteShare, lastMfShare, lastPipeShare));
        if (!lastDom45.isEmpty()) sb.append(" dom45=").append(lastDom45);
        if (thermalMaxStatus >= 0)
            sb.append(" thermalMax=").append(thermalMaxStatus)
              .append('(').append(thermalMaxName).append(')');
        if (memoryTrims > 0)
            sb.append(" memTrims=").append(memoryTrims).append(" lowMem=").append(memoryLowEvents);
        if (jitCachedFunctions >= 0) sb.append(" jitCached=").append(jitCachedFunctions);
        if (fatalMarkers > 0) sb.append(" FATALx").append(fatalMarkers);
        return sb.toString();
    }

    /* [+MM:SS.mmm] -> ms, or -1. Minutes may exceed 99 (%02u grows). */
    private static long parseTimestampMs(String line) {
        if (!line.startsWith("[+")) return -1;
        int colon = line.indexOf(':');
        int dot = colon < 0 ? -1 : line.indexOf('.', colon);
        int close = dot < 0 ? -1 : line.indexOf(']', dot);
        if (colon < 3 || dot < 0 || close < 0) return -1;
        try {
            long min = Long.parseLong(line.substring(2, colon));
            long sec = Long.parseLong(line.substring(colon + 1, dot));
            long ms = Long.parseLong(line.substring(dot + 1, close));
            return (min * 60 + sec) * 1000 + ms;
        } catch (NumberFormatException e) {
            return -1;
        }
    }

    /** First number right after key ("p99=33.3" -> 33.3), or -1. */
    private static double numAfter(String line, String key) {
        int i = line.indexOf(key);
        if (i < 0) return -1;
        i += key.length();
        int j = i;
        while (j < line.length()) {
            char c = line.charAt(j);
            if ((c >= '0' && c <= '9') || c == '.' || (c == '-' && j == i)) j++;
            else break;
        }
        if (j == i) return -1;
        try { return Double.parseDouble(line.substring(i, j)); }
        catch (NumberFormatException e) { return -1; }
    }

    /** Integer immediately before suffix ("1000 presents" -> 1000), or -1. */
    private static long longBefore(String line, String suffix) {
        int i = line.indexOf(suffix);
        if (i <= 0) return -1;
        int j = i;
        while (j > 0 && line.charAt(j - 1) >= '0' && line.charAt(j - 1) <= '9') j--;
        if (j == i) return -1;
        try { return Long.parseLong(line.substring(j, i)); }
        catch (NumberFormatException e) { return -1; }
    }

    /** "(NAME)" right after key's number ("status=3(SEVERE)" -> SEVERE). */
    private static String parenAfter(String line, String key) {
        int i = line.indexOf(key);
        if (i < 0) return "";
        int open = line.indexOf('(', i + key.length());
        int close = open < 0 ? -1 : line.indexOf(')', open);
        if (open < 0 || close < 0) return "";
        return line.substring(open + 1, close);
    }

    private static String truncate(String s, int max) {
        return s.length() <= max ? s : s.substring(0, max) + "...";
    }
}
