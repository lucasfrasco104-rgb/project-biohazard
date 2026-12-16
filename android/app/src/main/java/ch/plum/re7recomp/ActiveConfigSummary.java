package ch.plum.re7recomp;

/**
 * Formats the live "active configuration" summary shown at the top
 * of the settings sheet. Pure formatting, no Android types, so it
 * is unit-testable on the host (tools/TestActiveConfigSummary.java).
 *
 * The Launcher feeds it the current text of the option-row buttons
 * themselves (already localized "Label: value"), grouped by theme.
 * Reading the rows instead of re-deriving labels from preferences
 * guarantees the summary can never disagree with what the options
 * below it show, and it refreshes on every tap because every
 * option listener already calls updateSettingButtons().
 */
final class ActiveConfigSummary {
    private ActiveConfigSummary() { }

    /**
     * One line per group, entries joined with " · ". Null/blank
     * entries and empty groups are dropped, so a button that does
     * not exist in this build variant simply leaves no hole.
     */
    static String format(String[][] groups) {
        if (groups == null) return "";
        StringBuilder out = new StringBuilder();
        for (String[] group : groups) {
            if (group == null) continue;
            StringBuilder line = new StringBuilder();
            for (String entry : group) {
                if (entry == null) continue;
                String e = entry.trim();
                if (e.isEmpty()) continue;
                if (line.length() > 0) line.append("  ·  ");
                line.append(e);
            }
            if (line.length() == 0) continue;
            if (out.length() > 0) out.append('\n');
            out.append(line);
        }
        return out.toString();
    }
}
