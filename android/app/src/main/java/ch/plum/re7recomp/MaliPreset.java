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
 * themselves: the Mali profile is shown only while every value the
 * preset writes still matches, Balanced only while every value it
 * writes matches, and anything else is Custom. A manual choice
 * therefore always wins outside the preset tap, and the interface
 * never claims a profile that is not in effect.
 *
 * The winning Mali combination (validated on the owner's
 * Helio G99 / Mali-G57): res_mode 540 + aspect full is the 960-wide
 * surface (960x432 on his 2400x1080 display; Re7Activity derives
 * the height from the display ratio), Interlaced on, TBDR Safe on,
 * FPS cap 30, HUD on, VRAM 1800. samplerAnisotropy=1,
 * samplerLodBias=0.00 and useEarlyDiscard=False have no launcher
 * preference: they are emitted by the native Mali + DXVK 2.6.9
 * block in android_main.c, which is why DXVK_VER 2.6.9 is part of
 * the match. (GPL stays off in that same native block even though
 * DXVK_ASYNC reads "gpl_async": async compile on, GPL forced off
 * on Mali.)
 *
 * Pure Java, no Android types, host-testable
 * (tools/TestMaliPreset.java).
 */
final class MaliPreset {
    private MaliPreset() { }

    static final String PROFILE_MALI = "mali_g99";
    static final String PROFILE_BALANCED = "balanced";
    static final String PROFILE_CUSTOM = "custom";

    /* Mali Helio G99 one-tap preset: every preference it writes. */
    static final String GFX_PRESET = "low";
    static final String RES = "540";           // 960-wide surface
    static final String ASPECT = "full";       // 960x432 on 2400x1080
    static final String INTERLACED = "on";
    static final String DXVK_VER = "2.6.9";    // gates the native
                                               // aniso/lodBias/
                                               // earlyDiscard block
    static final String DXVK_ASYNC = "gpl_async";
    static final boolean TBDR_SAFE = true;
    static final int FPS = 30;
    static final String SHADER_THREADS = "2";
    static final String VRAM_MB = "1800";
    static final boolean FPS_HUD = true;
    static final boolean RES_IDX_FIX = true;

    /* Balanced profile: the subset of preferences it writes. The
     * values it does not write (aspect, async, TBDR, HUD, res-idx)
     * are not part of its match, so changing them does not knock
     * the label to Custom. */
    static final String B_GFX_PRESET = "balanced";
    static final String B_RES = "720";
    static final String B_INTERLACED = "auto";
    static final String B_DXVK_VER = "2.6.9";
    static final int B_FPS = 48;
    static final String B_SHADER_THREADS = "2";
    static final String B_VRAM_MB = "2048";

    /** True only while every value the Mali preset writes is still
     *  in effect. Nulls (a pref stored as null) never match. */
    static boolean matchesMali(String gfxPreset, String res,
            String aspect, String interlaced, String dxvkVer,
            String dxvkAsync, boolean tbdrSafe, int fps,
            String shaderThreads, String vramMb, boolean fpsHud,
            boolean resIdxFix) {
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
                && resIdxFix == RES_IDX_FIX;
    }

    /** True only while every value the Balanced profile writes is
     *  still in effect. */
    static boolean matchesBalanced(String gfxPreset, String res,
            String interlaced, String dxvkVer, int fps,
            String shaderThreads, String vramMb) {
        return B_GFX_PRESET.equals(gfxPreset)
                && B_RES.equals(res)
                && B_INTERLACED.equals(interlaced)
                && B_DXVK_VER.equals(dxvkVer)
                && fps == B_FPS
                && B_SHADER_THREADS.equals(shaderThreads)
                && B_VRAM_MB.equals(vramMb);
    }

    /** The profile the interface may claim as active, derived from
     *  the real values -- never from the stored hero_profile label
     *  alone. Mali wins a (currently impossible) double match. */
    static String effectiveProfile(boolean matchesMali,
            boolean matchesBalanced) {
        if (matchesMali) return PROFILE_MALI;
        if (matchesBalanced) return PROFILE_BALANCED;
        return PROFILE_CUSTOM;
    }

    /** Hero profile tap cycle, from the effective profile: tapping
     *  while diverged (Custom) applies the Mali preset in one tap
     *  instead of first landing on Balanced. The Custom step writes
     *  no values (it only records the label), so while Balanced
     *  values are in effect with the Custom label already stored,
     *  the next tap must move on to Mali -- otherwise the cycle
     *  would be stuck re-selecting Custom forever. */
    static String nextProfile(String effective, String stored) {
        if (PROFILE_MALI.equals(effective)) return PROFILE_BALANCED;
        if (PROFILE_BALANCED.equals(effective)) {
            return PROFILE_CUSTOM.equals(stored)
                    ? PROFILE_MALI : PROFILE_CUSTOM;
        }
        return PROFILE_MALI;
    }
}
