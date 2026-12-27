package ch.plum.re7recomp;

import android.content.Context;
import android.content.SharedPreferences;
import android.database.Cursor;
import android.net.Uri;
import android.provider.OpenableColumns;
import android.util.Base64;
import android.util.Base64InputStream;
import android.util.Log;

import org.json.JSONObject;

import java.io.File;
import java.io.FileOutputStream;
import java.io.InputStream;
import java.io.SequenceInputStream;
import java.nio.charset.StandardCharsets;
import java.security.MessageDigest;
import java.util.ArrayList;
import java.util.Collections;
import java.util.List;
import java.util.Locale;
import java.util.zip.ZipEntry;
import java.util.zip.ZipInputStream;

/**
 * Manages user-imported custom Vulkan drivers (standard Adrenotools .zip with meta.json + .so,
 * or raw .so files) stored inside app-private filesDir/drivers/, plus the bundled
 * PanVK drivers: FristOneRR v4.0.1 (Auto default on Mali since 6.0.4) and
 * faux123 rc17 (automatic fallback + explicit option). Adreno options
 * (1.0.13): bundled Turnip v27.0.0-R3 + v26.0.0 R8 Gmem (Mesa, native
 * jniLibs, Adreno-only) and Qualcomm v886.6 / v891.17 as IMPORT-ONLY
 * slots -- those are proprietary Qualcomm binaries extracted from device
 * firmware with no redistribution licence found, so they are never
 * bundled; the slot only activates a matching user-imported package.
 * 1.0.15 adds three more explicit-only bundled options, fetched in CI
 * from pinned direct release URLs with fatal hash/meta validation
 * (tools/fetch_deps.sh + tools/fetch_driver_pkg.py), never committed:
 * Turnip Gen8 V39 (Adreno 8xx), PanVK JimVulkan mali-panvk r11 (Mali)
 * and ValkyrieVK 0.2.0 malisx2 (experimental Mali-G57, never the
 * default). Auto: Gen8 V39 chain on Adreno 8xx (proven SM-S936B),
 * Turnip v26 on Adreno 6xx / 7xx <Vk1.3, FristOneRR on Mali.
 */
final class VulkanDriverManager {
    static final String PREF_DRIVER_MODE = "vk_driver";        // auto | turnipgen8 | turnip27 | turnip (v26 R8) | qualcomm886 | qualcomm891 (import-only) | system | bundled:fristonerr-v4.0.1 | bundled:fristonerr-v3.7.0-test | bundled:panvk-faux123-rc17 | panvk-jim-r11 | malisx2-valkyrie | custom:<id>
    /** Bundled Turnip v27.0.0-R3 (StevenMXZ v40, Mesa 27.0.0, Adreno
     *  6xx/7xx/8xx unified). Explicit selection, plus Auto fallback
     *  behind Gen8 V39 on Adreno 8xx (Auto on 6xx/legacy 7xx stays
     *  on the proven v26.0.0 R8 Gmem below). Native gates it to Adreno
     *  (vendor 0x5143); on Mali it falls back, logged, to the Mali
     *  chain (FristOneRR > rc17 > System). */
    static final String MODE_TURNIP27 = "turnip27";
    /** Bundled Turnip v26.0.0 R8 Gmem (K11MCH1, Mesa 26.0.0-devel):
     *  the long-standing "turnip" mode / Adreno Auto driver, kept
     *  under its exact name from 1.0.13 so the two Turnips are
     *  distinguishable. Saved "turnip" prefs keep meaning this. */
    static final String MODE_TURNIP26 = "turnip";
    /** Qualcomm proprietary v886.6 (Adreno 7xx): IMPORT-ONLY slot.
     *  No binary is bundled (no redistribution licence); selecting
     *  it activates a user-imported package whose name/source file
     *  matches 886.6, otherwise launch falls back, logged. */
    static final String MODE_QUALCOMM_886 = "qualcomm886";
    /** Qualcomm proprietary v891.17 (Adreno 8xx): import-only, as above. */
    static final String MODE_QUALCOMM_891 = "qualcomm891";
    /** Bundled Turnip Gen8 V39 (StevenMXZ v39, Mesa v27-R2 build,
     *  Vulkan 1.4.367, Adreno 8xx/Gen8 only). Explicit selection AND
     *  the Adreno 8xx Auto default (native vk_driver.cpp); native
     *  gates it to Adreno (vendor 0x5143) and falls back, logged, to
     *  bundled Turnip v27 > v26 > System on load/probe failure, or to
     *  the Mali FristOneRR chain on a non-Adreno GPU. */
    static final String MODE_TURNIP_GEN8 = "turnipgen8";
    /** Bundled PanVK JimVulkan mali-panvk r11 (release v1.7.0, Mesa
     *  27.0.0-devel kbase port, Mali Bifrost/Valhall incl. G57).
     *  Explicit only, never the Auto default (FristOneRR v4.0.1 stays
     *  default, rc17 fallback); native gates it to Mali (vendor
     *  0x13B5) and falls back, logged, to FristOneRR > rc17 > System
     *  on load/probe failure, or to Auto on a non-Mali GPU. */
    static final String MODE_PANVK_JIM = "panvk-jim-r11";
    /** Bundled ValkyrieVK 0.2.0 (malisx2 0.7.1 + Valhall fix,
     *  experimental, Mali-G57). Explicit only, NEVER the default:
     *  malisx2 has no VK_EXT_map_memory_placed and may draw nothing
     *  in apps that do not supply guest-address memory, and upstream
     *  tested it on one phone / one game. Native gates it to Mali
     *  (vendor 0x13B5) with the same logged FristOneRR fallback. */
    static final String MODE_MALISX2_VALKYRIE = "malisx2-valkyrie";

    static boolean isAdrenoMode(String mode) {
        return MODE_TURNIP_GEN8.equals(mode) || MODE_TURNIP27.equals(mode)
                || MODE_TURNIP26.equals(mode)
                || MODE_QUALCOMM_886.equals(mode) || MODE_QUALCOMM_891.equals(mode);
    }

    /** Explicit bundled Mali-only modes (1.0.15): native-gated to ARM
     *  vendor 0x13B5; on any other GPU they fall back, logged, to
     *  Auto and are never loaded. */
    static boolean isMaliMode(String mode) {
        return MODE_PANVK_JIM.equals(mode)
                || MODE_MALISX2_VALKYRIE.equals(mode);
    }

    /** True when an imported driver's name/library/source file marks
     *  it as a Mali (PanVK/Panfrost/malisx2) package: such a selection
     *  must never be handed to a non-Mali GPU. */
    static boolean isMaliDriver(CustomDriver d) {
        if (d == null) return false;
        String s = (d.name + " " + d.libName + " " + d.sourceName)
                .toLowerCase(Locale.ROOT);
        return s.contains("panvk") || s.contains("panfrost")
                || s.contains("malisx2") || s.contains("mali");
    }

    /** True when an imported driver's name/library/source file marks
     *  it as an Adreno (Turnip/Qualcomm/freedreno) package: such a
     *  selection must never be handed to a Mali GPU. */
    static boolean isAdrenoDriver(CustomDriver d) {
        if (d == null) return false;
        String s = (d.name + " " + d.libName + " " + d.sourceName)
                .toLowerCase(Locale.ROOT);
        return s.contains("turnip") || s.contains("qualcomm")
                || s.contains("adreno") || s.contains("freedreno");
    }

    private static String alnum(String s) {
        return s.toLowerCase(Locale.ROOT).replaceAll("[^a-z0-9]", "");
    }

    /** User-imported package matching a Qualcomm slot version
     *  ("8866" / "89117" after stripping punctuation, so v886.6,
     *  886_6 and Qualcomm_886.6 all match), or null. */
    static CustomDriver findImportedQualcomm(Context ctx, String mode) {
        String needle = MODE_QUALCOMM_886.equals(mode) ? "8866"
                : MODE_QUALCOMM_891.equals(mode) ? "89117" : null;
        if (needle == null) return null;
        for (CustomDriver d : list(ctx)) {
            if (alnum(d.name + " " + d.libName + " " + d.sourceName).contains(needle))
                return d;
        }
        return null;
    }
    /** Explicit mode for the bundled FristOneRR PanVK driver below.
     *  Since 6.0.4 it is also what Auto resolves to on Mali (with
     *  faux123 rc17 as automatic fallback); the explicit mode pins
     *  it even when an imported driver exists. */
    static final String MODE_BUNDLED_FRIST = "bundled:fristonerr-v4.0.1";
    /** Explicit TEST mode for the bundled FristOneRR v3.7.0 driver
     *  below (owner order 2026-12-27: "Coloca a 3.7 entao como
     *  teste" + "corrija o kfail se ele ainda existir nela").
     *  v3.7.0 predates the Kraid shader compiler (introduced in
     *  v4.0.0), so the kfail470 Kraid panic class cannot occur in
     *  it; it exists to A/B whether leaving Kraid behind is worth
     *  losing the new compiler. Explicit only, never Auto, never
     *  the fallback: Auto/default stay v4.0.1, fallback rc17. */
    static final String MODE_BUNDLED_FRIST370 = "bundled:fristonerr-v3.7.0-test";
    /** Explicit mode for the bundled faux123 rc17 driver: the
     *  pre-6.0.4 Mali default, kept selectable and as the Auto /
     *  FristOneRR fallback. */
    static final String MODE_BUNDLED_RC17 = "bundled:panvk-faux123-rc17";
    private static final String META_FILE = "driver_info.json";

    /* Bundled fallback driver: PanVK faux123 universal v2.0.0-rc17 (Mesa
     * 26.3.0-devel, meta.json minApi 29, Mali G52/G57/G610/G615/G710/G77),
     * the exact .adpkg the owner supplied. It ships as base64 asset parts
     * (the project's pattern for embedded binaries: audit_clean_tree
     * forbids tracked .so files and any file over 2 MiB, and there is no
     * stable upstream URL for rc17 to fetch in CI) and is extracted once
     * into filesDir/drivers_bundled/, OUTSIDE driversRoot, so it never
     * appears as an imported driver and can never shadow one: in auto
     * mode on Mali the native chain is imported > FristOneRR > this
     * rc17 > System, so it is the fallback when the primary fails to
     * load/probe (or lacks the DXVK 3.2.1 requirements). Explicit
     * system/turnip/custom selections never reach it. Extraction
     * verifies the library sha256 pinned below before the driver is
     * handed to native code. */
    static final String BUNDLED_PANVK_NAME = "PanVK-faux123-universal-v2.0.0-rc17 (bundled)";
    private static final String BUNDLED_PANVK_ID = "panvk-faux123-v2.0.0-rc17";
    private static final String BUNDLED_PANVK_LIB = "libvulkan_panfrost.so";
    private static final long BUNDLED_PANVK_LIB_BYTES = 24596344L;
    private static final String BUNDLED_PANVK_LIB_SHA256 =
            "4cca266d6dc5b6025128f28f15a2e34cc128f0234c997d354fa6bc32579c19a4";
    private static final String[] BUNDLED_PANVK_ASSETS = {
            "panvk_rc17.adpkg.zip.b64.part01", "panvk_rc17.adpkg.zip.b64.part02",
            "panvk_rc17.adpkg.zip.b64.part03", "panvk_rc17.adpkg.zip.b64.part04",
            "panvk_rc17.adpkg.zip.b64.part05" };

    /* Bundled DEFAULT driver (6.0.4): PanVK FristOneRR v4.0.1 (Mesa
     * 27.0.0 per its meta.json, minApi 28, author FristOneRR), the
     * exact .zip the owner supplied (sha256
     * d047e424f2a12662e35e74d8c6c680756b6dafe163107ab9485e303be743f4a5).
     * Same base64-asset-parts pattern as rc17; its LICENSE-Mesa.txt
     * (MIT, Mesa + FristOneRR) is extracted next to the library.
     * History, honestly: earlier FristOneRR builds did NOT work on
     * the owner's phone; this v4.0.1 proved itself in his 6.0.3
     * session (DXVK 3.2.1 + FristOneRR, ~5.7 min gameplay, no
     * crash), so on his order it became the Auto default on Mali
     * in 6.0.4, with rc17 as automatic fallback if it fails to
     * load/probe or lacks the DXVK 3.2.1 requirements. It lives
     * outside driversRoot like rc17. */
    static final String BUNDLED_FRIST_NAME = "PanVK FristOneRR v4.0.1 (Mesa 27.0.0, bundled)";
    private static final String BUNDLED_FRIST_ID = "panvk-fristonerr-v4.0.1";
    private static final long BUNDLED_FRIST_LIB_BYTES = 30216920L;
    private static final String BUNDLED_FRIST_LIB_SHA256 =
            "a2ac19c6e57bcafb2b7b4c879ccf5cadebc9249249515d2c5fd111823423caf0";
    private static final String[] BUNDLED_FRIST_ASSETS = {
            "panvk_frist401.adpkg.zip.b64.part01", "panvk_frist401.adpkg.zip.b64.part02",
            "panvk_frist401.adpkg.zip.b64.part03", "panvk_frist401.adpkg.zip.b64.part04",
            "panvk_frist401.adpkg.zip.b64.part05", "panvk_frist401.adpkg.zip.b64.part06",
            "panvk_frist401.adpkg.zip.b64.part07" };

    /** One bundled driver package (FristOneRR default or rc17 fallback). */
    private static final class BundledSpec {
        final String id, name, lib, sha256, logTag;
        final long libBytes;
        final String[] assets;
        BundledSpec(String id, String name, String lib, long libBytes,
                    String sha256, String[] assets, String logTag) {
            this.id = id; this.name = name; this.lib = lib;
            this.libBytes = libBytes; this.sha256 = sha256;
            this.assets = assets; this.logTag = logTag;
        }
    }
    private static final BundledSpec SPEC_PANVK_RC17 = new BundledSpec(
            BUNDLED_PANVK_ID, BUNDLED_PANVK_NAME, BUNDLED_PANVK_LIB,
            BUNDLED_PANVK_LIB_BYTES, BUNDLED_PANVK_LIB_SHA256,
            BUNDLED_PANVK_ASSETS, "bundled PanVK rc17");
    /* Bundled TEST driver (owner order 2026-12-27): PanVK
     * FristOneRR v3.7.0, the exact official release zip
     * PanVK-FristOneRR-V.3.7.0.zip from
     * FristOneRR/FristOneRR-Panvk-Driver tag v3.7.0 (zip sha256
     * 6e9129a3b9db5204c315df2ba5836fb88dea063686a0d11426de992e9e2409c5,
     * verified against the published hash before embedding;
     * meta.json: Mesa 27, minApi 28, libraryName
     * libvulkan_panfrost.so, Valhall G57 main target). Same
     * base64-asset-parts pattern as v4.0.1/rc17; its
     * LICENSE-Mesa.txt (MIT) is extracted next to the library.
     * Why: v4.0.0 introduced the Kraid shader compiler and the
     * kfail470 panic is a Kraid failure (the v4.0.1 library
     * literally contains the "kfail470: NIR value" / "Kraid
     * failed" strings); the v3.7.0 library contains no Kraid
     * code at all (zero "kraid" strings vs 84 in v4.0.1), so
     * that panic class does not exist here -- it uses the older
     * Panfrost/Bifrost compiler. The app-side guard still
     * applies unchanged: the effective-driver name contains
     * "FristOneRR", so android_main.c keeps the
     * R11G11B10->RGBA16F remap (HP_R11G11B10_RGBA16F=1) active
     * on Mali + DXVK 3.2.1/3.1.1/3.2.0/3.1.0 exactly as with
     * v4.0.1, so the packed format that triggered kfail470
     * never reaches either compiler and the A/B stays fair
     * (same remap cost on both). The author's "wrapper 3.1.0"
     * requirement is Winlator-only; this app loads the driver
     * directly (adrenotools-style custom driver, no wrapper),
     * the same path v4.0.1/rc17 already use. Explicit
     * selection only; extraction/load failure falls back,
     * logged, to rc17 (never silently to v4.0.1, so a test log
     * can never be mistaken for a v3.7.0 run). Its Mesa shader
     * cache is a separate dir (Re7Activity), so Kraid-compiled
     * and pre-Kraid-compiled binaries never share a cache. */
    static final String BUNDLED_FRIST370_NAME =
            "PanVK FristOneRR v3.7.0 (teste, sem Kraid, bundled)";
    private static final String BUNDLED_FRIST370_ID = "panvk-fristonerr-v3.7.0";
    private static final long BUNDLED_FRIST370_LIB_BYTES = 24195096L;
    private static final String BUNDLED_FRIST370_LIB_SHA256 =
            "e6e92930cc70f3fae6d7157c5de71598f27b4b1fdfce89504f6c8b6aeda12801";
    private static final String[] BUNDLED_FRIST370_ASSETS = {
            "panvk_frist370.adpkg.zip.b64.part01", "panvk_frist370.adpkg.zip.b64.part02",
            "panvk_frist370.adpkg.zip.b64.part03", "panvk_frist370.adpkg.zip.b64.part04",
            "panvk_frist370.adpkg.zip.b64.part05" };

    private static final BundledSpec SPEC_FRIST = new BundledSpec(
            BUNDLED_FRIST_ID, BUNDLED_FRIST_NAME, BUNDLED_PANVK_LIB,
            BUNDLED_FRIST_LIB_BYTES, BUNDLED_FRIST_LIB_SHA256,
            BUNDLED_FRIST_ASSETS, "bundled PanVK FristOneRR v4.0.1");
    private static final BundledSpec SPEC_FRIST370 = new BundledSpec(
            BUNDLED_FRIST370_ID, BUNDLED_FRIST370_NAME, BUNDLED_PANVK_LIB,
            BUNDLED_FRIST370_LIB_BYTES, BUNDLED_FRIST370_LIB_SHA256,
            BUNDLED_FRIST370_ASSETS, "bundled PanVK FristOneRR v3.7.0 (teste)");

    static final class CustomDriver {
        final String id;
        final String name;
        final String dirPath;
        final String libName;
        /** Original imported file name ("" for bundled drivers):
         *  Qualcomm/Turnip packs often carry a generic meta.json
         *  name, so the source file is what identifies the version
         *  for the import-only Qualcomm slots. */
        final String sourceName;

        CustomDriver(String id, String name, String dirPath, String libName) {
            this(id, name, dirPath, libName, "");
        }

        CustomDriver(String id, String name, String dirPath, String libName,
                     String sourceName) {
            this.id = id;
            this.name = name;
            this.dirPath = dirPath;
            this.libName = libName;
            this.sourceName = sourceName != null ? sourceName : "";
        }
    }

    static File driversRoot(Context ctx) {
        File f = new File(ctx.getFilesDir(), "drivers");
        f.mkdirs();
        return f;
    }

    static List<CustomDriver> list(Context ctx) {
        List<CustomDriver> out = new ArrayList<>();
        File[] dirs = driversRoot(ctx).listFiles();
        if (dirs == null) return out;
        for (File d : dirs) {
            if (!d.isDirectory()) continue;
            File mf = new File(d, META_FILE);
            if (!mf.isFile()) continue;
            try (InputStream in = new java.io.FileInputStream(mf)) {
                byte[] b = new byte[(int) Math.min(mf.length(), 65536)];
                int n = in.read(b);
                if (n <= 0) continue;
                JSONObject j = new JSONObject(new String(b, 0, n, StandardCharsets.UTF_8));
                String name = j.optString("name", d.getName());
                String lib = j.optString("libraryName", "");
                if (!lib.isEmpty() && new File(d, lib).isFile()) {
                    out.add(new CustomDriver(d.getName(), name, d.getAbsolutePath(), lib,
                            j.optString("sourceName", "")));
                }
            } catch (Exception ignored) {
            }
        }
        out.sort((a, b) -> a.name.compareToIgnoreCase(b.name));
        return out;
    }

    static CustomDriver findSelected(Context ctx, SharedPreferences prefs) {
        String mode = prefs.getString(PREF_DRIVER_MODE, "auto");
        if (!mode.startsWith("custom:")) return null;
        String want = mode.substring("custom:".length());
        for (CustomDriver d : list(ctx)) {
            if (d.id.equals(want)) return d;
        }
        return null;
    }

    static CustomDriver findPanVk(Context ctx) {
        for (CustomDriver d : list(ctx)) {
            String s = (d.name + " " + d.libName).toLowerCase(Locale.ROOT);
            if (s.contains("panvk") || s.contains("panfrost") || s.contains("mali")) return d;
        }
        return null;
    }

    /** Any user-imported driver at all. In auto mode an imported driver
     *  (PanVK preferred, else the first) always wins over the bundled
     *  default, matching the native auto-pick order. */
    static boolean hasImportedDriver(Context ctx) {
        return !list(ctx).isEmpty();
    }

    private static File bundledDir(Context ctx, BundledSpec spec) {
        return new File(new File(ctx.getFilesDir(), "drivers_bundled"), spec.id);
    }

    /* A failed extraction is retried at most once per cooldown window
     * instead of on every launch: a corrupt asset would otherwise
     * re-decode/re-inflate ~30 MB on the main thread each start. The
     * marker is keyed by driver id, so a future bundled version gets a
     * fresh attempt immediately. */
    private static final long BUNDLED_FAIL_COOLDOWN_MS = 24L * 60L * 60L * 1000L;

    private static File bundledFailMarker(File dir, BundledSpec spec) {
        return new File(dir.getParentFile(), spec.id + ".failed");
    }

    private static void markBundledFailed(File dir, BundledSpec spec) {
        try {
            File parent = dir.getParentFile();
            if (parent != null) parent.mkdirs();
            File marker = bundledFailMarker(dir, spec);
            try (FileOutputStream out = new FileOutputStream(marker)) {
                out.write(Long.toString(System.currentTimeMillis())
                        .getBytes(StandardCharsets.UTF_8));
            }
        } catch (Exception ignored) {
        }
    }

    /** Fast path: library present at the pinned size and the marker
     *  records the pinned sha256 + library name. The marker is written
     *  only after the extracted library's sha256 verified, into the
     *  temp dir that is renamed into place, so checking the recorded
     *  hash is cheap and sound; re-hashing 24.6 MB on every launch
     *  (main thread) is not. Same-size corruption after extraction is
     *  still caught by the native load/probe fallback to System. */
    private static boolean bundledMarkerValid(File dir, File lib, BundledSpec spec) {
        if (!lib.isFile() || lib.length() != spec.libBytes) return false;
        File marker = new File(dir, META_FILE);
        if (!marker.isFile() || marker.length() > 65536) return false;
        try (InputStream in = new java.io.FileInputStream(marker)) {
            byte[] b = new byte[(int) marker.length()];
            int n = in.read(b);
            if (n <= 0) return false;
            JSONObject j = new JSONObject(new String(b, 0, n, StandardCharsets.UTF_8));
            return spec.sha256.equals(j.optString("sha256", ""))
                    && spec.lib.equals(j.optString("libraryName", ""));
        } catch (Exception e) {
            return false;
        }
    }

    /** Extract (once) and return the bundled PanVK default driver, or
     *  null when extraction/verification fails -- the caller then simply
     *  does not offer it to native code and auto mode falls back exactly
     *  as before this driver was bundled. Synchronous: first call
     *  decodes ~6 MB of base64 and inflates the 24.6 MB library, so the
     *  Launcher pre-warms it on a background thread and the game-start
     *  call normally hits the marker fast path; later calls are a
     *  marker-sha + size check. Synchronized so the pre-warm and a
     *  game start can never extract into the same temp dir at once.
     *  Written to a temp dir and renamed, so a killed extraction never
     *  leaves a half driver that later looks valid. Failures leave a
     *  cooldown marker (see above) instead of retrying every launch. */
    static synchronized CustomDriver ensureBundledPanVk(Context ctx) {
        return ensureBundled(ctx, SPEC_PANVK_RC17);
    }

    /** Extract (once, only when explicitly selected) and return the
     *  bundled FristOneRR v4.0.1 test driver, or null on failure --
     *  the caller then falls back to auto (rc17 chain). */
    static synchronized CustomDriver ensureBundledFristOneRR(Context ctx) {
        return ensureBundled(ctx, SPEC_FRIST);
    }

    /** Extract (once, only when explicitly selected as the test
     *  driver) and return the bundled FristOneRR v3.7.0, or null
     *  on failure -- the caller then falls back, logged, to
     *  rc17. Never called by Auto. */
    static synchronized CustomDriver ensureBundledFrist370(Context ctx) {
        return ensureBundled(ctx, SPEC_FRIST370);
    }

    private static CustomDriver ensureBundled(Context ctx, BundledSpec spec) {
        File dir = bundledDir(ctx, spec);
        File lib = new File(dir, spec.lib);
        if (bundledMarkerValid(dir, lib, spec)) {
            bundledFailMarker(dir, spec).delete();
            return new CustomDriver(spec.id, spec.name,
                    dir.getAbsolutePath(), spec.lib);
        }
        File failMarker = bundledFailMarker(dir, spec);
        if (failMarker.isFile()) {
            long age = System.currentTimeMillis() - failMarker.lastModified();
            if (age >= 0 && age < BUNDLED_FAIL_COOLDOWN_MS) return null;
        }
        File tmp = new File(dir.getParentFile(), spec.id + ".tmp");
        try {
            deleteRec(tmp);
            if (!tmp.mkdirs()) {
                markBundledFailed(dir, spec);
                return null;
            }
            List<InputStream> parts = new ArrayList<>();
            for (String asset : spec.assets) {
                parts.add(new Base64InputStream(ctx.getAssets().open(asset), Base64.DEFAULT));
            }
            boolean wroteLib = false;
            String metaName = null;
            String metaLib = null;
            try (ZipInputStream zis = new ZipInputStream(
                    new SequenceInputStream(Collections.enumeration(parts)))) {
                ZipEntry e;
                byte[] buf = new byte[65536];
                while ((e = zis.getNextEntry()) != null) {
                    if (e.isDirectory()) continue;
                    String bn = new File(e.getName().replace('\\', '/')).getName();
                    if ("meta.json".equalsIgnoreCase(bn)) {
                        java.io.ByteArrayOutputStream baos = new java.io.ByteArrayOutputStream();
                        int n;
                        while ((n = zis.read(buf)) > 0) baos.write(buf, 0, n);
                        JSONObject mj = new JSONObject(baos.toString(StandardCharsets.UTF_8.name()));
                        metaName = mj.optString("name", "");
                        metaLib = new File(mj.optString("libraryName", "")
                                .replace('\\', '/')).getName();
                    } else if (bn.toLowerCase(Locale.ROOT).startsWith("license")) {
                        // Ship the package license next to the library
                        // (FristOneRR LICENSE-Mesa.txt, MIT).
                        try (FileOutputStream out = new FileOutputStream(new File(tmp, bn))) {
                            int n;
                            while ((n = zis.read(buf)) > 0) out.write(buf, 0, n);
                        }
                    } else if (spec.lib.equals(bn)) {
                        MessageDigest sha = MessageDigest.getInstance("SHA-256");
                        long total = 0L;
                        try (FileOutputStream out = new FileOutputStream(new File(tmp, bn))) {
                            int n;
                            while ((n = zis.read(buf)) > 0) {
                                out.write(buf, 0, n);
                                sha.update(buf, 0, n);
                                total += n;
                            }
                        }
                        StringBuilder hex = new StringBuilder();
                        for (byte b : sha.digest()) hex.append(String.format(Locale.ROOT, "%02x", b));
                        if (total != spec.libBytes
                                || !spec.sha256.equals(hex.toString())) {
                            Log.w("RE7Recomp", "[driver] " + spec.logTag + " sha256/size mismatch: bytes="
                                    + total + " sha256=" + hex);
                            deleteRec(tmp);
                            markBundledFailed(dir, spec);
                            return null;
                        }
                        wroteLib = true;
                    }
                }
            }
            File tmpLib = new File(tmp, spec.lib);
            if (!wroteLib || !isArm64Elf(tmpLib)
                    || (metaLib != null && !metaLib.isEmpty()
                            && !spec.lib.equals(metaLib))) {
                Log.w("RE7Recomp", "[driver] " + spec.logTag + " package invalid (meta name=" + metaName + ")");
                deleteRec(tmp);
                markBundledFailed(dir, spec);
                return null;
            }
            JSONObject info = new JSONObject();
            info.put("name", spec.name);
            info.put("libraryName", spec.lib);
            info.put("bundled", true);
            info.put("sha256", spec.sha256);
            try (FileOutputStream out = new FileOutputStream(new File(tmp, META_FILE))) {
                out.write(info.toString().getBytes(StandardCharsets.UTF_8));
            }
            deleteRec(dir);
            if (!tmp.renameTo(dir)) {
                deleteRec(tmp);
                markBundledFailed(dir, spec);
                return null;
            }
            bundledFailMarker(dir, spec).delete();
            Log.i("RE7Recomp", "[driver] " + spec.logTag + " extracted to " + dir.getAbsolutePath());
            return new CustomDriver(spec.id, spec.name,
                    dir.getAbsolutePath(), spec.lib);
        } catch (Exception e) {
            Log.w("RE7Recomp", "[driver] " + spec.logTag + " extraction failed", e);
            deleteRec(tmp);
            markBundledFailed(dir, spec);
            return null;
        }
    }

    static boolean remove(Context ctx, String id) {
        File d = new File(driversRoot(ctx), id);
        if (!d.exists()) return false;
        deleteRec(d);
        return true;
    }

    private static void deleteRec(File f) {
        File[] ch = f.listFiles();
        if (ch != null) for (File c : ch) deleteRec(c);
        f.delete();
    }

    private static String displayName(Context ctx, Uri uri) {
        try (Cursor c = ctx.getContentResolver().query(uri, new String[] { OpenableColumns.DISPLAY_NAME }, null, null, null)) {
            if (c != null && c.moveToFirst() && !c.isNull(0)) return c.getString(0);
        } catch (Exception ignored) {
        }
        String last = uri.getLastPathSegment();
        return last != null ? last : "custom_driver.zip";
    }

    static CustomDriver importUri(Context ctx, Uri uri) throws Exception {
        String rawName = displayName(ctx, uri);
        String lower = rawName.toLowerCase(Locale.ROOT);
        String id = "drv_" + System.currentTimeMillis();
        File dest = new File(driversRoot(ctx), id);
        dest.mkdirs();

        String niceName = rawName.replaceFirst("\\.(zip|so)$", "");
        String libName = null;

        try {
            if (lower.endsWith(".so")) {
                String base = new File(rawName).getName();
                if (base.isEmpty() || base.contains("..")) base = "libvulkan_custom.so";
                try (InputStream in = ctx.getContentResolver().openInputStream(uri);
                     FileOutputStream out = new FileOutputStream(new File(dest, base))) {
                    if (in == null) throw new Exception("cannot open stream");
                    byte[] buf = new byte[65536];
                    int n;
                    while ((n = in.read(buf)) > 0) out.write(buf, 0, n);
                }
                libName = base;
            } else {
                String metaJson = null;
                String firstSo = null;
                try (InputStream in = ctx.getContentResolver().openInputStream(uri);
                     ZipInputStream zis = new ZipInputStream(in)) {
                    if (in == null) throw new Exception("cannot open stream");
                    ZipEntry e;
                    byte[] buf = new byte[65536];
                    while ((e = zis.getNextEntry()) != null) {
                        if (e.isDirectory()) continue;
                        String bn = new File(e.getName().replace('\\', '/')).getName();
                        if (bn.isEmpty() || bn.contains("..")) continue;
                        if ("meta.json".equalsIgnoreCase(bn)) {
                            java.io.ByteArrayOutputStream baos = new java.io.ByteArrayOutputStream();
                            int n;
                            while ((n = zis.read(buf)) > 0) baos.write(buf, 0, n);
                            metaJson = baos.toString(StandardCharsets.UTF_8.name());
                        } else if (bn.toLowerCase(Locale.ROOT).endsWith(".so")) {
                            try (FileOutputStream out = new FileOutputStream(new File(dest, bn))) {
                                int n;
                                while ((n = zis.read(buf)) > 0) out.write(buf, 0, n);
                            }
                            if (firstSo == null) firstSo = bn;
                        }
                    }
                }
                if (metaJson != null) {
                    JSONObject mj = new JSONObject(metaJson);
                    String n = mj.optString("name", "");
                    String l = new File(mj.optString("libraryName", "").replace('\\', '/')).getName();
                    if (!n.isEmpty()) niceName = n;
                    if (!l.isEmpty() && new File(dest, l).isFile()) libName = l;
                }
                if (libName == null) libName = firstSo;
            }

            File soFile = libName != null ? new File(dest, libName) : null;
            if (soFile == null || !isArm64Elf(soFile)) {
                throw new Exception(ctx.getString(R.string.drv_import_no_so));
            }
            JSONObject info = new JSONObject();
            info.put("name", niceName);
            info.put("libraryName", libName);
            info.put("sourceName", rawName);
            try (FileOutputStream out = new FileOutputStream(new File(dest, META_FILE))) {
                out.write(info.toString().getBytes(StandardCharsets.UTF_8));
            }
            return new CustomDriver(id, niceName, dest.getAbsolutePath(), libName, rawName);
        } catch (Exception e) {
            deleteRec(dest);
            throw e;
        }
    }

    private static boolean isArm64Elf(File f) {
        if (!f.isFile() || f.length() < 20) return false;
        try (java.io.FileInputStream in = new java.io.FileInputStream(f)) {
            byte[] hdr = new byte[20];
            if (in.read(hdr) < 20) return false;
            int machine = (hdr[18] & 0xFF) | ((hdr[19] & 0xFF) << 8);
            return hdr[0] == 0x7F && hdr[1] == 'E' && hdr[2] == 'L' && hdr[3] == 'F'
                    && hdr[4] == 2 && hdr[5] == 1 && machine == 183;
        } catch (Exception e) {
            return false;
        }
    }
}
