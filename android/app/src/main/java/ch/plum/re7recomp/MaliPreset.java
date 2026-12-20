package ch.plum.re7recomp;

/**
 * Single definition of the hero profiles' preference values, shared
 * by the one-tap apply paths and by the "which profile is actually
 * active" display in the Launcher.
 *
 * Before this, the stored hero_profile preference alone drove the
 * label: it defaults to "mali_g99", so a fresh install (or any
 * manual change after applying the preset, e.g. VRAM 1800 -> 2048)
 * still showed "✓ Mali Helio G99" while the real preferences were
 * something else. The label now derives from the stored values
 * themselves: each of the three Mali levels (low / mid = proven G99 / high)
 * is shown only while every value it writes still matches, and
 * anything else is Custom. A manual choice
 * therefore always wins outside the preset tap, and the interface
 * never claims a profile that is not in effect.
 *
 * The winning Mali combination (validated on the owner's
 * Helio G99 / Mali-G57): res_mode 540 + aspect full is the 960-wide
 * surface (960x432 on his 2400x1080 display; Re7Activity derives
 * the height from the display ratio), Interlaced on, TBDR Safe on,
 * FPS cap 30, HUD on, VRAM 1800. Since 6.0.4 (owner order after
 * the proven 6.0.3 session) the preset's DXVK is 3.2.1, paired
 * with the bundled PanVK FristOneRR v4.0.1 as the Auto driver;
 * 2.6.9 + faux123 rc17 remain selectable and are the automatic
 * fallback. samplerAnisotropy=1 and samplerLodBias=0.00 have no
 * launcher preference: they are emitted by the native Mali block
 * in android_main.c for both 3.2.1 and 2.6.9 (useEarlyDiscard=
 * False exists only on 2.6.9; the key does not exist upstream in
 * 3.2.1). GPL stays off in that native block even though
 * DXVK_ASYNC reads "gpl_async".
 *
 * Pure Java, no Android types, host-testable
 * (tools/TestMaliPreset.java).
 */
final class MaliPreset {
    private MaliPreset() { }

    /* 1.0.0 three Mali levels. PROFILE_MALI keeps its stored id
     * ("mali_g99") so existing installs keep matching: it is the
     * mid-range level and its values are the proven G99 config,
     * unchanged. Low/high are new one-tap levels built only from
     * existing preferences; only the G99 was ever phone-tested. */
    static final String PROFILE_LOW = "mali_low";
    static final String PROFILE_MALI = "mali_g99";
    static final String PROFILE_HIGH = "mali_high";
    static final String PROFILE_CUSTOM = "custom";

    /* Mid-range (Celular intermediario): the proven Helio G99 /
     * Mali-G57 combination, every preference it writes. */
    static final String GFX_PRESET = "low";
    static final String RES = "540";           // 960-wide surface
    static final String ASPECT = "full";       // 960x432 on 2400x1080
    static final String INTERLACED = "on";
    static final String DXVK_VER = "3.2.1";    // 6.0.4 definitive
                                               // (2.6.9 = fallback/
                                               // selectable option)
    static final String DXVK_ASYNC = "gpl_async";
    static final boolean TBDR_SAFE = true;
    static final int FPS = 30;
    static final String SHADER_THREADS = "3"; // 6.0.4: 3 compiler threads
    static final String VRAM_MB = "1800";
    static final boolean FPS_HUD = true;
    static final boolean RES_IDX_FIX = true;
    /* Proven session had thermal-adaptive OFF and frame queue 1;
     * the mid preset writes them explicitly so coming from the
     * low level (thermal on) or high level (queue 2) cannot keep
     * a divergent value under the "tested" label. Driver Auto
     * resolves to bundled FristOneRR on Mali (proven pairing);
     * all three levels write it, so a manual driver choice moves
     * the label to Custom instead of riding under a preset. */
    static final boolean THERMAL = false;
    static final int FRAME_QUEUE = 1;
    static final String DRIVER = "auto";

    /* Low-end (Celular fraco; Helio G85/G88, Dimensity 700/810
     * class): same lightest gfx/res/interlaced base as the proven
     * config (already the floor of the existing options), plus
     * gentler shader compiling (2 threads), HUD off, frame queue
     * 1 and thermal-adaptive cap on. No FPS promise: untested. */
    static final String L_GFX_PRESET = "low";
    static final String L_RES = "540";
    static final String L_ASPECT = "full";
    static final String L_INTERLACED = "on";
    static final String L_DXVK_VER = "3.2.1";
    static final String L_DXVK_ASYNC = "gpl_async";
    static final boolean L_TBDR_SAFE = true;
    static final int L_FPS = 30;
    static final String L_SHADER_THREADS = "2";
    static final String L_VRAM_MB = "1800";
    static final boolean L_FPS_HUD = false;
    static final boolean L_RES_IDX_FIX = true;
    static final boolean L_THERMAL = true;
    static final int L_FRAME_QUEUE = 1;
    static final String L_DRIVER = "auto";

    /* High-end (Celular de alto nivel; Dimensity 1300/8100/8200+
     * class): balanced gfx, 720 (1280-wide), interlaced auto,
     * 48 FPS cap, VRAM 3072, frame queue 2. Higher quality only;
     * no FPS promise: untested, CPU translation stays the
     * bottleneck. DXVK/driver defaults identical to mid. */
    static final String H_GFX_PRESET = "balanced";
    static final String H_RES = "720";
    static final String H_ASPECT = "full";
    static final String H_INTERLACED = "auto";
    static final String H_DXVK_VER = "3.2.1";
    static final String H_DXVK_ASYNC = "gpl_async";
    static final boolean H_TBDR_SAFE = true;
    static final int H_FPS = 48;
    static final String H_SHADER_THREADS = "3";
    static final String H_VRAM_MB = "3072";
    static final boolean H_FPS_HUD = true;
    static final boolean H_RES_IDX_FIX = true;
    static final boolean H_THERMAL = false;
    static final int H_FRAME_QUEUE = 2;
    static final String H_DRIVER = "auto";

    /* A/B test preset (owner order "faz todos pra testar",
     *  2026-12-20): ONLY the two variables under test -- reported
     *  CPU count 6 -> 4 (pref cpu_cores -> W64_NCPU ->
     *  w64_reported_cpus -> PEB NumberOfProcessors/GetSystemInfo,
     *  which is what the game sizes its worker pool from) and
     *  reported VRAM budget 1800 -> 1500 (pref vram_mb ->
     *  W64_VRAM_MB -> D3DKMT budget + dxgi.maxDeviceMemory; a
     *  reported cap the streaming pool sizes against, NOT a hard
     *  allocation cap, so no RAM relief is promised). 1500 over
     *  1200: a -17% step is big enough to move the pool and
     *  small enough to limit texture-thrash confound. Graphics,
     *  resolution, DXVK and driver are deliberately untouched so
     *  the A/B isolates these two variables; the proven defaults
     *  (CPU auto/6, VRAM 1800, DXVK 3.2.1 + FristOneRR) do not
     *  change. The Launcher toggle saves the previous cpu/vram
     *  prefs and restores them on the second tap. */
    static final String TEST_CPU_CORES = "4";
    static final String TEST_VRAM_MB = "1500";

    /** True only while both test-preset values are in effect. */
    static boolean matchesTestPreset(String cpuCores, String vramMb) {
        return TEST_CPU_CORES.equals(cpuCores)
                && TEST_VRAM_MB.equals(vramMb);
    }

    /** True only while every value the Mali preset writes is still
     *  in effect. Nulls (a pref stored as null) never match. */
    static boolean matchesMali(String gfxPreset, String res,
            String aspect, String interlaced, String dxvkVer,
            String dxvkAsync, boolean tbdrSafe, int fps,
            String shaderThreads, String vramMb, boolean fpsHud,
            boolean resIdxFix, boolean thermal, int frameQueue,
            String driver) {
        return GFX_PRESET.equals(gfxPreset)
                && RES.equals(res)
                && ASPECT.equals(aspect)
                && INTERLACED.equals(interlaced)
                && DXVK_VER.equals(dxvkVer)
                && DXVK_ASYNC.equals(dxvkAsync)
                && tbdrSafe == TBDR_SAFE
                && fps == FPS
                && SHADER_THREADS.equals(shaderThreads)
                && VRAM_MB.equals(vramMb)
                && fpsHud == FPS_HUD
                && resIdxFix == RES_IDX_FIX
                && thermal == THERMAL
                && frameQueue == FRAME_QUEUE
                && DRIVER.equals(driver);
    }

    /** True only while every value the low-end preset writes is
     *  in effect (mid set plus thermal-adaptive + frame queue). */
    static boolean matchesLow(String gfxPreset, String res,
            String aspect, String interlaced, String dxvkVer,
            String dxvkAsync, boolean tbdrSafe, int fps,
            String shaderThreads, String vramMb, boolean fpsHud,
            boolean resIdxFix, boolean thermal, int frameQueue,
            String driver) {
        return L_GFX_PRESET.equals(gfxPreset)
                && L_RES.equals(res)
                && L_ASPECT.equals(aspect)
                && L_INTERLACED.equals(interlaced)
                && L_DXVK_VER.equals(dxvkVer)
                && L_DXVK_ASYNC.equals(dxvkAsync)
                && tbdrSafe == L_TBDR_SAFE
                && fps == L_FPS
                && L_SHADER_THREADS.equals(shaderThreads)
                && L_VRAM_MB.equals(vramMb)
                && fpsHud == L_FPS_HUD
                && resIdxFix == L_RES_IDX_FIX
                && thermal == L_THERMAL
                && frameQueue == L_FRAME_QUEUE
                && L_DRIVER.equals(driver);
    }

    /** True only while every value the high-end preset writes is
     *  in effect. */
    static boolean matchesHigh(String gfxPreset, String res,
            String aspect, String interlaced, String dxvkVer,
            String dxvkAsync, boolean tbdrSafe, int fps,
            String shaderThreads, String vramMb, boolean fpsHud,
            boolean resIdxFix, boolean thermal, int frameQueue,
            String driver) {
        return H_GFX_PRESET.equals(gfxPreset)
                && H_RES.equals(res)
                && H_ASPECT.equals(aspect)
                && H_INTERLACED.equals(interlaced)
                && H_DXVK_VER.equals(dxvkVer)
                && H_DXVK_ASYNC.equals(dxvkAsync)
                && tbdrSafe == H_TBDR_SAFE
                && fps == H_FPS
                && H_SHADER_THREADS.equals(shaderThreads)
                && H_VRAM_MB.equals(vramMb)
                && fpsHud == H_FPS_HUD
                && resIdxFix == H_RES_IDX_FIX
                && thermal == H_THERMAL
                && frameQueue == H_FRAME_QUEUE
                && H_DRIVER.equals(driver);
    }

    /** The profile the interface may claim as active, derived from
     *  the real values -- never from the stored hero_profile label
     *  alone. Mid (proven) wins any double match. */
    static String effectiveProfile(boolean matchesLow,
            boolean matchesMali, boolean matchesHigh) {
        if (matchesMali) return PROFILE_MALI;
        if (matchesLow) return PROFILE_LOW;
        if (matchesHigh) return PROFILE_HIGH;
        return PROFILE_CUSTOM;
    }

    /** Hero profile tap cycle: low -> mid -> high -> custom ->
     *  low. The custom step only relabels (values stay high), so
     *  the effective profile is still high on the next tap: a
     *  stored custom label there means the custom step was
     *  already taken and the cycle moves on to low -- returning
     *  custom again would trap the button on high forever.
     *  Tapping while diverged (Custom values) applies the proven
     *  mid preset in one tap, unless the Custom step was just
     *  selected from high (stored label custom), in which case
     *  the cycle moves on to low instead of getting stuck.
     *  A stored legacy "balanced" label behaves like diverged. */
    static String nextProfile(String effective, String stored) {
        if (PROFILE_LOW.equals(effective)) return PROFILE_MALI;
        if (PROFILE_MALI.equals(effective)) return PROFILE_HIGH;
        if (PROFILE_HIGH.equals(effective)) {
            return PROFILE_CUSTOM.equals(stored)
                    ? PROFILE_LOW : PROFILE_CUSTOM;
        }
        return PROFILE_CUSTOM.equals(stored)
                ? PROFILE_LOW : PROFILE_MALI;
    }
}
