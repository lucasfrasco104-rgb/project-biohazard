package ch.plum.re7recomp;

import android.app.Activity;
import android.content.ClipData;
import android.content.ClipboardManager;
import android.content.Intent;
import android.content.SharedPreferences;
import android.graphics.Color;
import android.graphics.Typeface;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.os.Environment;
import android.os.Handler;
import android.os.Looper;
import android.util.TypedValue;
import android.view.View;
import android.view.ViewGroup;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.ProgressBar;
import android.widget.ScrollView;
import android.widget.TextView;

import java.io.BufferedReader;
import java.io.File;
import java.io.FileInputStream;
import java.io.InputStreamReader;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.List;
import java.util.Locale;

/**
 * Start screen for Project Biohazard (RE Engine 2017): locates or imports PC game data
 * (including removable SD cards via getExternalFilesDirs), manages Vulkan drivers
 * (Auto / Bundled Turnip / System / Custom .zip/.so), saves, presets, and launches the game.
 */
public class Launcher extends Activity {
    private static final int PICK_FOLDER = 1, PICK_PACK = 2, PICK_DRIVER = 3, EXPORT_LOG = 4;
    static final String PREFS = "re7recomp";
    static final String PREF_RES = "res_mode";     // 360 | 480 | 540 | 720 | 900 | 1080 | native
    static final String PREF_PRESET = "gfx_preset"; // low | balanced | high
    static final String PREF_FPS = "fps_cap";      // 30 | 48 | 60
    static final String PREF_TOUCH = "touch_mode"; // auto | on | off
    static final String PREF_FPS_HUD = "fps_hud";
    static final String PREF_ADRENO_TURBO = "adreno_turbo";
    static final String PREF_PERF_LOG = "perf_log";
    static final String PREF_CPU_CORES = "cpu_cores";         // auto | 6 | 4 | 8
    static final String PREF_SHADER_THREADS = "shader_threads"; // 2 | 4
    static final String PREF_ASPECT = "aspect_mode";          // full | 16_9 | 16_10 | 4_3
    static final String PREF_INTERLACED = "interlaced_mode";  // auto | on | off
    static final String PREF_GPU_PROF = "gpu_prof";
    static final String PREF_FRAME_QUEUE = "frame_queue";     // 1 | 2 | 3
    static final String PREF_TBDR_SAFE = "tbdr_safe";         // true | false
    static final String PREF_DXVK_VER = "dxvk_ver";           // 1.9.2 | 2.6.9
    static final String PREF_DXVK_ASYNC = "dxvk_async";       // gpl_async | async | off
    static final String PREF_DXVK_GPL = "dxvk_gpl";           // auto | off
    static final String PREF_VRAM_MB = "vram_mb";             // auto | 2048 | 3072 | 4096 | 6144
    static final String PREF_RUMBLE = "rumble_mode";          // 3=both | 1=gamepad | 2=phone | 0=off
    static final String PREF_MOUSE_SENS = "mouse_sens";       // float 0.5..2.0
    static final String PREF_TOUCH_OPACITY = "touch_opacity"; // float 0.3..1.0
    static final String PREF_TOUCH_SCALE = "touch_scale";     // float 0.8..1.3

    private TextView status, helpView, lastRunView;
    private ProgressBar bar;
    private Button play, importBtn, packBtn, cancelBtn;
    private Button presetBtn, resBtn, fpsBtn, touchBtn, drvBtn, importDrvBtn, removeDrvBtn, clearJitBtn, copyLogBtn, exportLogBtn;
    private Button hudBtn, turboBtn, perfLogBtn, cpuBtn, shaderBtn, aspectBtn, interlacedBtn, gpuProfBtn, frameQueueBtn, tbdrSafeBtn;
    private Button dxvkBtn, asyncBtn, vramBtn, rumbleBtn, gplBtn;
    private android.os.ParcelFileDescriptor packFd;
    private GameImporter importer;
    private final Handler ui = new Handler(Looper.getMainLooper());

    /** All mounted app-specific game directories (internal + removable SD cards). */
    static List<File> allImportDirs(Activity a) {
        List<File> out = new ArrayList<>();
        File[] ext = a.getExternalFilesDirs(null);
        if (ext != null) {
            for (File f : ext) {
                if (f != null && Environment.MEDIA_MOUNTED.equals(Environment.getExternalStorageState(f))) {
                    out.add(new File(f, "game"));
                }
            }
        }
        if (out.isEmpty()) {
            File def = a.getExternalFilesDir(null);
            if (def != null) out.add(new File(def, "game"));
        }
        return out;
    }

    /** All mounted OBB directories (internal + removable SD cards). */
    static List<File> allObbDirs(Activity a) {
        List<File> out = new ArrayList<>();
        File[] obbs = a.getObbDirs();
        if (obbs != null) {
            for (File f : obbs) {
                if (f != null && Environment.MEDIA_MOUNTED.equals(Environment.getExternalStorageState(f))) {
                    out.add(f);
                }
            }
        }
        return out;
    }

    /** Preferred import destination: mounted volume with the most free space (prefers SD card for 23.5 GB PAK). */
    static File bestImportDir(Activity a) {
        List<File> dirs = allImportDirs(a);
        File best = dirs.get(0);
        long bestFree = GameImporter.freeBytes(best);
        for (int i = 1; i < dirs.size(); i++) {
            File cand = dirs.get(i);
            long free = GameImporter.freeBytes(cand);
            if (free > bestFree) { best = cand; bestFree = free; }
        }
        return best;
    }

    static boolean isSdCard(Activity a, File dir) {
        File[] ext = a.getExternalFilesDirs(null);
        if (ext != null && ext.length > 1) {
            String p = dir.getAbsolutePath();
            for (int i = 1; i < ext.length; i++) {
                if (ext[i] != null && p.startsWith(ext[i].getAbsolutePath())) return true;
            }
        }
        return false;
    }

    /** Locates installed game data across internal storage, removable SD card, and OBB dirs. */
    static File gameDir(Activity a) {
        for (File d : allImportDirs(a)) {
            if (GameImporter.installed(d)) return d;
        }
        for (File o : allObbDirs(a)) {
            if (GameImporter.installed(o)) return o;
        }
        File[] media = a.getExternalMediaDirs();
        if (media != null) {
            for (File m : media) {
                if (m != null) {
                    File mg = new File(m, "game");
                    if (GameImporter.installed(mg)) return mg;
                }
            }
        }
        return bestImportDir(a);
    }

    /** Accessible save directory in Android/media/<pkg>/saves with .nomedia (falls back to userDir/steam_saves). */
    @SuppressWarnings("deprecation")
    static File saveDir(Activity a) {
        File[] media = a.getExternalMediaDirs();
        if (media != null && media.length > 0 && media[0] != null
                && Environment.MEDIA_MOUNTED.equals(Environment.getExternalStorageState(media[0]))) {
            File s = new File(media[0], "saves");
            s.mkdirs();
            try { new File(media[0], ".nomedia").createNewFile(); } catch (Exception ignored) { }
            return s;
        }
        File fallback = new File(userDir(a), "steam_saves");
        fallback.mkdirs();
        return fallback;
    }

    static File userDir(Activity a) { return new File(a.getExternalFilesDir(null), "user"); }
    static File jitCacheDir(Activity a) { return new File(userDir(a), "jit_cache"); }

    private int dp(int v) { return (int) TypedValue.applyDimension(TypedValue.COMPLEX_UNIT_DIP, v, getResources().getDisplayMetrics()); }

    private static long dirSize(File f) {
        if (f == null || !f.exists()) return 0L;
        if (f.isFile()) return f.length();
        File[] list = f.listFiles();
        if (list == null) return 0L;
        long s = 0L;
        for (File c : list) s += dirSize(c);
        return s;
    }

    private static void deleteRecursive(File f) {
        if (f == null || !f.exists()) return;
        File[] list = f.listFiles();
        if (list != null) for (File c : list) deleteRecursive(c);
        f.delete();
    }

    private String driverLabel(SharedPreferences p) {
        String mode = p.getString(VulkanDriverManager.PREF_DRIVER_MODE, "auto");
        if ("turnip".equals(mode)) return getString(R.string.drv_turnip);
        if ("system".equals(mode)) return getString(R.string.drv_system);
        VulkanDriverManager.CustomDriver cd = VulkanDriverManager.findSelected(this, p);
        if (cd != null) return getString(R.string.drv_custom, cd.name);
        if ("auto".equals(mode)) {
            VulkanDriverManager.CustomDriver mali = maliAutoDriver();
            if (mali != null) return getString(R.string.drv_auto_mali, mali.name);
        }
        return getString(R.string.drv_auto);
    }

    /** True when this device has a Mali GPU (MediaTek/Exynos/Tensor/Kirin SoC, or the
     * GPU line of the last session). Mali is the only family where the stock Vulkan
     * driver does not run the game, so auto mode picks an installed PanVK instead. */
    private boolean isMaliDevice() {
        String soc = "";
        if (android.os.Build.VERSION.SDK_INT >= 31 && android.os.Build.SOC_MODEL != null)
            soc = android.os.Build.SOC_MODEL.toLowerCase(Locale.US);
        String hw = android.os.Build.HARDWARE != null ? android.os.Build.HARDWARE.toLowerCase(Locale.US) : "";
        if (soc.contains("helio") || soc.contains("dimensity") || soc.contains("tensor")
                || soc.contains("exynos") || soc.contains("kirin") || soc.contains("mali")
                || hw.startsWith("mt")) return true;
        String lastDiag = readSmallFile(new File(userDir(this), "last_diag.txt"));
        return lastDiag.toLowerCase(Locale.US).contains("mali");
    }

    private boolean isAdrenoDevice() {
        String soc = "";
        if (android.os.Build.VERSION.SDK_INT >= 31 && android.os.Build.SOC_MODEL != null)
            soc = android.os.Build.SOC_MODEL.toLowerCase(Locale.US);
        String hw = android.os.Build.HARDWARE != null ? android.os.Build.HARDWARE.toLowerCase(Locale.US) : "";
        if (soc.contains("snapdragon") || soc.contains("qualcomm") || soc.contains("adreno")
                || hw.startsWith("sm") || hw.startsWith("qcom")) return true;
        String lastDiag = readSmallFile(new File(userDir(this), "last_diag.txt"));
        if (lastDiag.toLowerCase(Locale.US).contains("adreno")) return true;
        return !isMaliDevice(); // unknown GPU: keep Turbo visible (current behavior)
    }

    /** The custom driver auto mode would pick on this Mali device (PanVK preferred),
     * or null when there is none / the device is not Mali. Mirrors the native pick. */
    private VulkanDriverManager.CustomDriver maliAutoDriver() {
        if (!isMaliDevice()) return null;
        List<VulkanDriverManager.CustomDriver> all = VulkanDriverManager.list(this);
        if (all.isEmpty()) return null;
        for (VulkanDriverManager.CustomDriver d : all) {
            String n = d.name.toLowerCase(Locale.US);
            if (n.contains("panvk") || n.contains("panfrost") || n.contains("mali")) return d;
        }
        return all.get(0);
    }

    private boolean isLowRamDevice() {
        android.app.ActivityManager am = (android.app.ActivityManager) getSystemService(ACTIVITY_SERVICE);
        if (am == null) return false;
        android.app.ActivityManager.MemoryInfo mi = new android.app.ActivityManager.MemoryInfo();
        am.getMemoryInfo(mi);
        return mi.totalMem > 0L && mi.totalMem <= (9L << 30);
    }

    private String defaultPreset() { return "balanced"; }
    private int defaultFps() { return isLowRamDevice() ? 30 : 60; }
    private String defaultRes() {
        if (!isLowRamDevice()) return "720";
        android.util.DisplayMetrics dm = new android.util.DisplayMetrics();
        getWindowManager().getDefaultDisplay().getRealMetrics(dm);
        int maxDim = Math.max(dm.widthPixels, dm.heightPixels);
        if (maxDim >= 2400) return "1080";
        if (maxDim >= 1600) return "900";
        return "720";
    }

    private void updateSettingButtons() {
        SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);

        String preset = p.getString(PREF_PRESET, defaultPreset());
        int pStr = R.string.preset_low;
        if ("balanced".equals(preset)) pStr = R.string.preset_balanced;
        else if ("high".equals(preset)) pStr = R.string.preset_high;
        presetBtn.setText(getString(R.string.setting_preset, getString(pStr)));

        String res = p.getString(PREF_RES, defaultRes());
        int resStr = R.string.res_720p;
        if ("540".equals(res)) resStr = R.string.res_540p;
        else if ("480".equals(res)) resStr = R.string.res_480p;
        else if ("360".equals(res)) resStr = R.string.res_360p;
        else if ("900".equals(res)) resStr = R.string.res_900p;
        else if ("1080".equals(res)) resStr = R.string.res_1080p;
        else if ("native".equals(res)) resStr = R.string.res_native;
        resBtn.setText(getString(R.string.setting_res, getString(resStr)));

        int fps = p.getInt(PREF_FPS, defaultFps());
        int fpsStr = (fps == 30) ? R.string.fps_30 : (fps == 48) ? R.string.fps_48 : R.string.fps_60;
        fpsBtn.setText(getString(R.string.setting_fps, getString(fpsStr)));

        String touch = p.getString(PREF_TOUCH, "auto");
        int tStr = R.string.touch_auto;
        if ("on".equals(touch)) tStr = R.string.touch_on;
        else if ("off".equals(touch)) tStr = R.string.touch_off;
        touchBtn.setText(getString(R.string.setting_touch, getString(tStr)));

        drvBtn.setText(getString(R.string.setting_driver, driverLabel(p)));
        VulkanDriverManager.CustomDriver selCustom = VulkanDriverManager.findSelected(this, p);
        removeDrvBtn.setVisibility(selCustom != null ? View.VISIBLE : View.GONE);

        boolean hud = p.getBoolean(PREF_FPS_HUD, false);
        hudBtn.setText(getString(R.string.setting_fps_hud, getString(hud ? R.string.opt_on : R.string.opt_off)));
        boolean turbo = p.getBoolean(PREF_ADRENO_TURBO, false);
        turboBtn.setText(getString(R.string.setting_turbo, getString(turbo ? R.string.opt_on : R.string.opt_off)));
        turboBtn.setVisibility(isAdrenoDevice() ? View.VISIBLE : View.GONE);
        boolean perf = p.getBoolean(PREF_PERF_LOG, true);
        perfLogBtn.setText(getString(R.string.setting_perf_log, getString(perf ? R.string.opt_on : R.string.opt_off)));

        String cpus = p.getString(PREF_CPU_CORES, "auto");
        cpuBtn.setText(getString(R.string.setting_cpu_cores, "auto".equals(cpus) ? "Auto" : cpus));
        String sh = p.getString(PREF_SHADER_THREADS, "2");
        shaderBtn.setText(getString(R.string.setting_shader_threads, sh));
        String asp = p.getString(PREF_ASPECT, "full");
        int aspStr = R.string.aspect_full;
        if ("16_9".equals(asp)) aspStr = R.string.aspect_16_9;
        else if ("16_10".equals(asp)) aspStr = R.string.aspect_16_10;
        else if ("4_3".equals(asp)) aspStr = R.string.aspect_4_3;
        aspectBtn.setText(getString(R.string.setting_aspect, getString(aspStr)));

        String il = p.getString(PREF_INTERLACED, "auto");
        int ilStr = R.string.opt_auto;
        if ("on".equals(il)) ilStr = R.string.opt_on;
        else if ("off".equals(il)) ilStr = R.string.opt_off;
        interlacedBtn.setText(getString(R.string.setting_interlaced, getString(ilStr)));

        boolean gprof = p.getBoolean(PREF_GPU_PROF, false);
        gpuProfBtn.setText(getString(R.string.setting_gpu_prof, getString(gprof ? R.string.opt_on : R.string.opt_off)));

        int fq = p.getInt(PREF_FRAME_QUEUE, 1);
        int fqStr = (fq == 2) ? R.string.fq_2 : (fq == 3) ? R.string.fq_3 : R.string.fq_1;
        frameQueueBtn.setText(getString(R.string.setting_frame_queue, getString(fqStr)));

        boolean tbdrSafe = p.getBoolean(PREF_TBDR_SAFE, true);
        tbdrSafeBtn.setText(getString(R.string.setting_tbdr_safe, getString(tbdrSafe ? R.string.opt_on : R.string.opt_off)));

        String dxvkVer = p.getString(PREF_DXVK_VER, "1.9.2");
        int dxvkStr = R.string.dxvk_192;
        if ("2.4.1".equals(dxvkVer)) dxvkStr = R.string.dxvk_241;
        else if ("2.6.9".equals(dxvkVer)) dxvkStr = R.string.dxvk_269;
        dxvkBtn.setText(getString(R.string.setting_dxvk, getString(dxvkStr)));

        boolean gplOff = "off".equals(p.getString(PREF_DXVK_GPL, "auto"));
        gplBtn.setText(getString(R.string.setting_dxvk_gpl, getString(gplOff ? R.string.opt_off : R.string.opt_auto)));

        String asyncMode = p.getString(PREF_DXVK_ASYNC, "gpl_async");
        int aStr = R.string.async_gpl;
        if ("async".equals(asyncMode)) aStr = R.string.async_only;
        else if ("off".equals(asyncMode)) aStr = R.string.async_off;
        asyncBtn.setText(getString(R.string.setting_async, getString(aStr)));

        String vram = p.getString(PREF_VRAM_MB, "auto");
        int vStr = R.string.vram_auto;
        if ("2048".equals(vram)) vStr = R.string.vram_2g;
        else if ("3072".equals(vram)) vStr = R.string.vram_3g;
        else if ("4096".equals(vram)) vStr = R.string.vram_4g;
        else if ("6144".equals(vram)) vStr = R.string.vram_6g;
        vramBtn.setText(getString(R.string.setting_vram, getString(vStr)));

        int rumble = p.getInt(PREF_RUMBLE, 3);
        int rStr = R.string.rumble_both;
        if (rumble == 1) rStr = R.string.rumble_pad;
        else if (rumble == 2) rStr = R.string.rumble_phone;
        else if (rumble == 0) rStr = R.string.rumble_off;
        rumbleBtn.setText(getString(R.string.setting_rumble, getString(rStr)));
    }

    private void cycleDriver() {
        SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
        List<String> modes = new ArrayList<>();
        modes.add("auto");
        modes.add("turnip");
        modes.add("system");
        for (VulkanDriverManager.CustomDriver d : VulkanDriverManager.list(this)) {
            modes.add("custom:" + d.id);
        }
        String cur = p.getString(VulkanDriverManager.PREF_DRIVER_MODE, "auto");
        int idx = modes.indexOf(cur);
        String next = modes.get((idx + 1) % modes.size());
        p.edit().putString(VulkanDriverManager.PREF_DRIVER_MODE, next).apply();
        updateSettingButtons();
    }

    private void updateJitCacheButton() {
        if (clearJitBtn == null) return;
        File u = userDir(this);
        long bytes = dirSize(jitCacheDir(this))
                + dirSize(new File(u, "dxvk_cache"))
                + dirSize(new File(u, "dxvk269_cache"))
                + dirSize(new File(u, "dxvk241_cache"))
                + dirSize(new File(u, "mesa_cache"))
                + dirSize(new File(getCacheDir(), "mesa_cache"))
                + dirSize(new File(u, "app_process64.dxvk-cache"))
                + dirSize(new File(u, "vk_pipeline.cache"));
        String sz = bytes <= 0L
                ? getString(R.string.status_jit_cache_empty)
                : String.format(Locale.ROOT, "%.1f MB", bytes / (1024.0 * 1024.0));
        clearJitBtn.setText(getString(R.string.btn_clear_jit_cache, sz));
        clearJitBtn.setEnabled(bytes > 0L);
    }

    /** Shows what the last session actually ran (DXVK backend + Vulkan driver from
     * last_diag.txt), or a warning when the custom driver failed to load. */
    private void updateLastRunInfo() {
        if (lastRunView == null) return;
        File marker = new File(new File(getCacheDir(), "adrenotools"), "driver_failed.txt");
        String failReason = readSmallFile(marker);
        File bcMarker = new File(new File(getCacheDir(), "adrenotools"), "bc_missing.txt");
        String bcReason = readSmallFile(bcMarker);
        String lastDiag = readSmallFile(new File(userDir(this), "last_diag.txt"));
        String drvLine = "", dxvkLine = "";
        if (!lastDiag.isEmpty()) {
            for (String line : lastDiag.split("\n")) {
                if (line.startsWith("Vulkan driver:")) drvLine = line.trim();
                else if (line.startsWith("DXVK:")) dxvkLine = line.trim();
            }
        }
        if (!failReason.isEmpty()) {
            lastRunView.setText(getString(R.string.drv_failed_warn, failReason));
            lastRunView.setTextColor(Color.rgb(255, 120, 110));
            lastRunView.setVisibility(View.VISIBLE);
        } else if (!bcReason.isEmpty()) {
            lastRunView.setText(getString(R.string.bc_missing_warn, bcReason));
            lastRunView.setTextColor(Color.rgb(255, 120, 110));
            lastRunView.setVisibility(View.VISIBLE);
        } else if (!drvLine.isEmpty() || !dxvkLine.isEmpty()) {
            lastRunView.setText(getString(R.string.last_run,
                    dxvkLine.isEmpty() ? "?" : dxvkLine, drvLine.isEmpty() ? "?" : drvLine));
            lastRunView.setTextColor(Color.rgb(164, 156, 154));
            lastRunView.setVisibility(View.VISIBLE);
        } else {
            lastRunView.setVisibility(View.GONE);
        }
    }

    private String readSmallFile(File f) {
        if (!f.isFile()) return "";
        try (FileInputStream fis = new FileInputStream(f)) {
            byte[] b = new byte[(int) Math.min(f.length(), 4096)];
            int n = fis.read(b);
            return n > 0 ? new String(b, 0, n, StandardCharsets.UTF_8).trim() : "";
        } catch (Exception e) {
            return "";
        }
    }

    private void appendDiagnosticHeader(StringBuilder sb) {
        SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
        sb.append("=== Resident Evil 7: Biohazard (Project Biohazard) Diagnostic Header ===\n");
        boolean hasAot = Re7Activity.hasBundledAot(this);
        sb.append("App: v").append(BuildConfig.VERSION_NAME)
          .append(" (code ").append(BuildConfig.VERSION_CODE)
          .append(hasAot ? ", ARM64 AOT + Lazy JIT re2jit-v4" : (BuildConfig.LAZY_JIT ? ", Lazy JIT re2jit-v4" : ", AOT")).append(")\n");
        sb.append("Device: ").append(Build.MANUFACTURER).append(' ').append(Build.MODEL)
          .append(" (Android ").append(Build.VERSION.RELEASE).append(" / API ").append(Build.VERSION.SDK_INT);
        if (Build.VERSION.SDK_INT >= 31 && Build.SOC_MODEL != null && !Build.SOC_MODEL.isEmpty()) {
            sb.append(" / SoC ").append(Build.SOC_MODEL);
        }
        sb.append(")\n");
        sb.append("Launcher Settings: res=").append(p.getString(PREF_RES, defaultRes()))
          .append(" aspect=").append(p.getString(PREF_ASPECT, "full"))
          .append(" interlaced=").append(p.getString(PREF_INTERLACED, "auto"))
          .append(" gpuprof=").append(p.getBoolean(PREF_GPU_PROF, false))
          .append(" fq=").append(p.getInt(PREF_FRAME_QUEUE, 1))
          .append(" tbdrSafe=").append(p.getBoolean(PREF_TBDR_SAFE, true))
          .append(" dxvk=").append(p.getString(PREF_DXVK_VER, "1.9.2"))
          .append(" async=").append(p.getString(PREF_DXVK_ASYNC, "gpl_async"))
          .append(" gpl=").append(p.getString(PREF_DXVK_GPL, "auto"))
          .append(" vram=").append(p.getString(PREF_VRAM_MB, "auto"))
          .append(" rumble=").append(p.getInt(PREF_RUMBLE, 3))
          .append(" preset=").append(p.getString(PREF_PRESET, defaultPreset()))
          .append(" fps=").append(p.getInt(PREF_FPS, defaultFps()))
          .append(" driver=").append(p.getString(VulkanDriverManager.PREF_DRIVER_MODE, "auto"))
          .append(" touch=").append(p.getString(PREF_TOUCH, "auto"))
          .append(" hud=").append(p.getBoolean(PREF_FPS_HUD, false))
          .append(" turbo=").append(p.getBoolean(PREF_ADRENO_TURBO, false))
          .append(" perf=").append(p.getBoolean(PREF_PERF_LOG, true))
          .append(" cpu=").append(p.getString(PREF_CPU_CORES, "6"))
          .append(" shaders=").append(p.getString(PREF_SHADER_THREADS, "2")).append('\n');
        VulkanDriverManager.CustomDriver cd = VulkanDriverManager.findSelected(this, p);
        if (cd != null) {
            sb.append("Custom Vulkan Driver: ").append(cd.name).append(" (").append(cd.dirPath).append('/').append(cd.libName).append(")\n");
        }
        String lastDiag = readSmallFile(new File(userDir(this), "last_diag.txt"));
        if (!lastDiag.isEmpty()) {
            sb.append(lastDiag).append('\n');
        } else {
            String gpuModel = readSmallFile(new File("/sys/class/kgsl/kgsl-3d0/gpu_model"));
            if (!gpuModel.isEmpty()) sb.append("GPU: ").append(gpuModel).append('\n');
        }
        sb.append("GameDir: ").append(gameDir(this).getAbsolutePath()).append('\n');
        File jitDir = new File(userDir(this), "jit_cache");
        File[] jfs = jitDir.listFiles();
        if (jfs != null && jfs.length > 0) {
            long aotBytes = 0, ovlBytes = 0;
            for (File jf : jfs) {
                if (jf == null || !jf.isFile()) continue;
                if (jf.getName().contains("-aot-")) aotBytes += jf.length();
                else if (jf.getName().endsWith(".bin")) ovlBytes += jf.length();
            }
            sb.append("JIT Cache: AOT=").append(aotBytes / (1024 * 1024)).append(" MiB, Overlay=")
              .append(ovlBytes >= 1024 * 1024 ? (ovlBytes / (1024 * 1024)) + " MiB" : (ovlBytes / 1024) + " KiB").append('\n');
        }
        sb.append("=================================================\n");
    }

    private void appendTailFiltered(StringBuilder sb, File f, long maxBytes, String tag) {
        if (!f.isFile()) { sb.append("(not present)\n"); return; }
        long len = f.length();
        if (len <= 0L) { sb.append("(empty)\n"); return; }
        try (java.io.RandomAccessFile raf = new java.io.RandomAccessFile(f, "r")) {
            int cap = (int) Math.min(len, maxBytes);
            if (len > cap) {
                raf.seek(len - cap);
                sb.append("[").append(tag).append("] truncated first ").append((len - cap) / 1024L).append(" KB of ").append(f.getName()).append('\n');
            }
            byte[] buf = new byte[cap];
            raf.readFully(buf);
            String text = new String(buf, StandardCharsets.UTF_8);
            String[] lines = text.split("\n");
            int start = len > cap && lines.length > 1 ? 1 : 0;
            int suppressed = 0;
            for (int i = start; i < lines.length; i++) {
                String line = lines[i];
                /* Collapse repetitive teardown/DXGI query spam so real errors stay visible */
                if (line.contains("Unknown interface query") || line.contains("DeleteCriticalSection")
                        || line.contains("VirtualFree") || line.startsWith("warn:  hp: fence sync")) {
                    suppressed++;
                    continue;
                }
                sb.append(line).append('\n');
            }
            if (suppressed > 0) sb.append("[").append(tag).append("] filtered ").append(suppressed).append(" noisy lines\n");
        } catch (Exception e) {
            sb.append("[").append(tag).append("] read error (").append(f.getName()).append("): ").append(e.getMessage()).append('\n');
        }
    }

    private void copyRuntimeLog() {
        StringBuilder sb = new StringBuilder();
        appendDiagnosticHeader(sb);
        File logFile = new File(userDir(this), "runtime.log");
        boolean hasLog = logFile.isFile() && logFile.length() > 0L;
        if (hasLog) {
            appendTailFiltered(sb, logFile, 256L * 1024L, "copy-log");
        }
        File errFile = new File(userDir(this), "stderr.log");
        if (errFile.isFile() && errFile.length() > 0L) {
            String errTail = readSmallFile(errFile);
            if (!errTail.isEmpty()) {
                sb.append("\n--- stderr / JIT ---\n").append(errTail).append('\n');
            }
        }
        String out = sb.toString();
        ClipboardManager cm = (ClipboardManager) getSystemService(CLIPBOARD_SERVICE);
        if (cm != null) {
            cm.setPrimaryClip(ClipData.newPlainText("re7-runtime.log", out));
            if (hasLog) status.setText(getString(R.string.status_log_copied, Math.max(1, out.length() / 1024)));
            else status.setText(R.string.status_log_empty);
        }
    }

    private String buildExportLog() {
        StringBuilder sb = new StringBuilder(65536);
        appendDiagnosticHeader(sb);
        File u = userDir(this);
        sb.append("\n=== runtime.log ===\n");
        appendTailFiltered(sb, new File(u, "runtime.log"), 2L * 1024L * 1024L, "export-log");

        File errFile = new File(u, "stderr.log");
        if (errFile.isFile() && errFile.length() > 0L) {
            sb.append("\n=== stderr.log ===\n");
            appendTailFiltered(sb, errFile, 512L * 1024L, "export-log");
        }

        File[] extras = u.listFiles((dir, name) -> {
            String lo = name.toLowerCase(Locale.US);
            return lo.startsWith("crash") || lo.startsWith("stopdump") || lo.startsWith("port-last-trap")
                    || lo.endsWith("_d3d11.log") || lo.endsWith(".dmp.txt");
        });
        if (extras != null && extras.length > 0) {
            java.util.Arrays.sort(extras, (a, b) -> Long.compare(b.lastModified(), a.lastModified()));
            int count = Math.min(extras.length, 4);
            for (int i = 0; i < count; i++) {
                if (!extras[i].isFile() || extras[i].length() <= 0L) continue;
                sb.append("\n=== ").append(extras[i].getName()).append(" ===\n");
                appendTailFiltered(sb, extras[i], 256L * 1024L, "export-log");
            }
        }

        sb.append("\n=== logcat (recent process lines) ===\n");
        try {
            Process proc = new ProcessBuilder("logcat", "-d", "-t", "200", "--pid=" + android.os.Process.myPid())
                    .redirectErrorStream(true).start();
            try (BufferedReader br = new BufferedReader(new InputStreamReader(proc.getInputStream(), StandardCharsets.UTF_8))) {
                String line;
                int totalChars = 0;
                while ((line = br.readLine()) != null && totalChars < 65536) {
                    sb.append(line).append('\n');
                    totalChars += line.length() + 1;
                }
            }
            proc.destroy();
        } catch (Exception e) {
            sb.append("(logcat unavailable: ").append(e.getMessage()).append(")\n");
        }
        return sb.toString();
    }

    private void exportRuntimeLog() {
        String ts = new java.text.SimpleDateFormat("yyyyMMdd-HHmmss", Locale.US).format(new java.util.Date());
        Intent i = new Intent(Intent.ACTION_CREATE_DOCUMENT);
        i.addCategory(Intent.CATEGORY_OPENABLE);
        i.setType("text/plain");
        i.putExtra(Intent.EXTRA_TITLE, "re7-log-" + ts + ".txt");
        try {
            startActivityForResult(i, EXPORT_LOG);
        } catch (Exception e) {
            status.setText(getString(R.string.status_log_export_failed, String.valueOf(e.getMessage())));
        }
    }

    @Override protected void onCreate(Bundle b) {
        super.onCreate(b);
        if (!isTaskRoot() && Intent.ACTION_MAIN.equals(getIntent().getAction())
                && getIntent().hasCategory(Intent.CATEGORY_LAUNCHER)) {
            finish();
            return;
        }
        for (File d : allImportDirs(this)) d.mkdirs();
        userDir(this).mkdirs();
        saveDir(this);

        LinearLayout col = new LinearLayout(this);
        col.setOrientation(LinearLayout.VERTICAL);
        col.setPadding(dp(28), dp(22), dp(28), dp(22));
        col.setBackgroundColor(Color.rgb(18, 14, 16));

        TextView title = new TextView(this);
        title.setText(R.string.app_name);
        title.setTextColor(Color.rgb(218, 56, 58));
        title.setTextSize(TypedValue.COMPLEX_UNIT_SP, 32);
        title.setTypeface(Typeface.DEFAULT_BOLD);
        col.addView(title);

        TextView credit = new TextView(this);
        credit.setText("Modified and Enhanced by XHYN_PH");
        credit.setTextColor(Color.rgb(236, 132, 134));
        credit.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13);
        credit.setPaintFlags(credit.getPaintFlags() | android.graphics.Paint.UNDERLINE_TEXT_FLAG);
        credit.setPadding(0, dp(2), 0, dp(4));
        credit.setOnClickListener(v -> {
            try { startActivity(new Intent(Intent.ACTION_VIEW, Uri.parse("https://youtube.com/@xhyn_ph"))); }
            catch (Throwable ignored) { }
        });
        col.addView(credit);

        TextView sub = new TextView(this);
        sub.setText(getString((!BuildConfig.LAZY_JIT || Re7Activity.hasBundledAot(this)) ? R.string.subtitle_aot : R.string.subtitle_lazy, BuildConfig.VERSION_NAME));
        sub.setTextColor(Color.rgb(182, 174, 170));
        sub.setPadding(0, 0, 0, dp(14));
        col.addView(sub);

        status = new TextView(this);
        status.setTextColor(Color.rgb(236, 232, 228));
        status.setTextSize(TypedValue.COMPLEX_UNIT_SP, 15);
        status.setPadding(0, 0, 0, dp(8));
        col.addView(status);

        lastRunView = new TextView(this);
        lastRunView.setTextColor(Color.rgb(164, 156, 154));
        lastRunView.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13);
        lastRunView.setPadding(0, 0, 0, dp(8));
        lastRunView.setVisibility(View.GONE);
        col.addView(lastRunView);

        bar = new ProgressBar(this, null, android.R.attr.progressBarStyleHorizontal);
        bar.setMax(1000);
        bar.setVisibility(View.GONE);
        col.addView(bar, new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, dp(14)));

        LinearLayout.LayoutParams wp = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.MATCH_PARENT, 1f);

        LinearLayout row = new LinearLayout(this);
        row.setOrientation(LinearLayout.HORIZONTAL);
        row.setPadding(0, dp(8), 0, 0);
        play = new Button(this);
        play.setText(R.string.btn_play);
        play.setOnClickListener(v -> startGame());
        importBtn = new Button(this);
        importBtn.setText(R.string.btn_import_folder);
        importBtn.setOnClickListener(v -> pickFolder());
        packBtn = new Button(this);
        packBtn.setText(R.string.btn_import_pack);
        packBtn.setOnClickListener(v -> pickPack());
        cancelBtn = new Button(this);
        cancelBtn.setText(R.string.btn_cancel);
        cancelBtn.setVisibility(View.GONE);
        cancelBtn.setOnClickListener(v -> { if (importer != null) importer.cancel(); });
        row.addView(play, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.MATCH_PARENT, 0.8f));
        row.addView(importBtn, wp);
        row.addView(packBtn, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.MATCH_PARENT, 1.2f));
        row.addView(cancelBtn, new LinearLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.MATCH_PARENT));
        col.addView(row);

        LinearLayout settingsRow1 = new LinearLayout(this);
        settingsRow1.setOrientation(LinearLayout.HORIZONTAL);
        settingsRow1.setPadding(0, dp(8), 0, 0);
        presetBtn = new Button(this);
        presetBtn.setOnClickListener(v -> {
            SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
            String cur = p.getString(PREF_PRESET, defaultPreset());
            String next = "low".equals(cur) ? "balanced" : "balanced".equals(cur) ? "high" : "low";
            p.edit().putString(PREF_PRESET, next).apply();
            updateSettingButtons();
        });
        resBtn = new Button(this);
        resBtn.setOnClickListener(v -> {
            SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
            String cur = p.getString(PREF_RES, defaultRes());
            String next = "720".equals(cur) ? "900" : "900".equals(cur) ? "1080" : "1080".equals(cur) ? "native" : "native".equals(cur) ? "540" : "540".equals(cur) ? "480" : "480".equals(cur) ? "360" : "720";
            p.edit().putString(PREF_RES, next).apply();
            updateSettingButtons();
        });
        fpsBtn = new Button(this);
        fpsBtn.setOnClickListener(v -> {
            SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
            int cur = p.getInt(PREF_FPS, defaultFps());
            int next = (cur == 60) ? 48 : (cur == 48) ? 30 : 60;
            p.edit().putInt(PREF_FPS, next).apply();
            updateSettingButtons();
        });
        settingsRow1.addView(presetBtn, wp);
        settingsRow1.addView(resBtn, wp);
        settingsRow1.addView(fpsBtn, wp);
        col.addView(settingsRow1);

        LinearLayout settingsRow2 = new LinearLayout(this);
        settingsRow2.setOrientation(LinearLayout.HORIZONTAL);
        settingsRow2.setPadding(0, dp(6), 0, 0);
        drvBtn = new Button(this);
        drvBtn.setOnClickListener(v -> cycleDriver());
        importDrvBtn = new Button(this);
        importDrvBtn.setText(R.string.btn_import_driver);
        importDrvBtn.setOnClickListener(v -> pickDriver());
        removeDrvBtn = new Button(this);
        removeDrvBtn.setText(R.string.btn_remove_driver);
        removeDrvBtn.setOnClickListener(v -> {
            SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
            VulkanDriverManager.CustomDriver cd = VulkanDriverManager.findSelected(this, p);
            if (cd != null) {
                VulkanDriverManager.remove(this, cd.id);
                p.edit().putString(VulkanDriverManager.PREF_DRIVER_MODE, "auto").apply();
                updateSettingButtons();
                status.setText(R.string.drv_removed);
            }
        });
        touchBtn = new Button(this);
        touchBtn.setOnClickListener(v -> {
            SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
            String cur = p.getString(PREF_TOUCH, "auto");
            String next = "auto".equals(cur) ? "on" : "on".equals(cur) ? "off" : "auto";
            p.edit().putString(PREF_TOUCH, next).apply();
            updateSettingButtons();
        });
        settingsRow2.addView(drvBtn, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.MATCH_PARENT, 1.3f));
        settingsRow2.addView(importDrvBtn, wp);
        settingsRow2.addView(removeDrvBtn, new LinearLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.MATCH_PARENT));
        settingsRow2.addView(touchBtn, wp);
        col.addView(settingsRow2);

        LinearLayout settingsRow3 = new LinearLayout(this);
        settingsRow3.setOrientation(LinearLayout.HORIZONTAL);
        settingsRow3.setPadding(0, dp(6), 0, 0);
        hudBtn = new Button(this);
        hudBtn.setOnClickListener(v -> {
            SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
            p.edit().putBoolean(PREF_FPS_HUD, !p.getBoolean(PREF_FPS_HUD, false)).apply();
            updateSettingButtons();
        });
        turboBtn = new Button(this);
        turboBtn.setOnClickListener(v -> {
            SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
            p.edit().putBoolean(PREF_ADRENO_TURBO, !p.getBoolean(PREF_ADRENO_TURBO, false)).apply();
            updateSettingButtons();
        });
        perfLogBtn = new Button(this);
        perfLogBtn.setOnClickListener(v -> {
            SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
            p.edit().putBoolean(PREF_PERF_LOG, !p.getBoolean(PREF_PERF_LOG, true)).apply();
            updateSettingButtons();
        });
        settingsRow3.addView(hudBtn, wp);
        settingsRow3.addView(turboBtn, wp);
        settingsRow3.addView(perfLogBtn, wp);
        col.addView(settingsRow3);

        LinearLayout settingsRow4 = new LinearLayout(this);
        settingsRow4.setOrientation(LinearLayout.HORIZONTAL);
        settingsRow4.setPadding(0, dp(6), 0, 0);
        cpuBtn = new Button(this);
        cpuBtn.setOnClickListener(v -> {
            SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
            String cur = p.getString(PREF_CPU_CORES, "auto");
            String next = "auto".equals(cur) ? "6" : "6".equals(cur) ? "4" : "4".equals(cur) ? "8" : "auto";
            p.edit().putString(PREF_CPU_CORES, next).apply();
            updateSettingButtons();
        });
        shaderBtn = new Button(this);
        shaderBtn.setOnClickListener(v -> {
            SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
            String cur = p.getString(PREF_SHADER_THREADS, "2");
            String next = "2".equals(cur) ? "3" : "3".equals(cur) ? "4" : "2";
            p.edit().putString(PREF_SHADER_THREADS, next).apply();
            updateSettingButtons();
        });
        aspectBtn = new Button(this);
        aspectBtn.setOnClickListener(v -> {
            SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
            String cur = p.getString(PREF_ASPECT, "full");
            String next = "full".equals(cur) ? "16_9" : "16_9".equals(cur) ? "16_10" : "16_10".equals(cur) ? "4_3" : "full";
            p.edit().putString(PREF_ASPECT, next).apply();
            updateSettingButtons();
        });
        settingsRow4.addView(cpuBtn, wp);
        settingsRow4.addView(shaderBtn, wp);
        settingsRow4.addView(aspectBtn, wp);
        col.addView(settingsRow4);

        LinearLayout settingsRow5 = new LinearLayout(this);
        settingsRow5.setOrientation(LinearLayout.HORIZONTAL);
        settingsRow5.setPadding(0, dp(6), 0, 0);
        interlacedBtn = new Button(this);
        interlacedBtn.setOnClickListener(v -> {
            SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
            String cur = p.getString(PREF_INTERLACED, "auto");
            String next = "auto".equals(cur) ? "on" : "on".equals(cur) ? "off" : "auto";
            p.edit().putString(PREF_INTERLACED, next).apply();
            updateSettingButtons();
        });
        gpuProfBtn = new Button(this);
        gpuProfBtn.setOnClickListener(v -> {
            SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
            p.edit().putBoolean(PREF_GPU_PROF, !p.getBoolean(PREF_GPU_PROF, false)).apply();
            updateSettingButtons();
        });
        settingsRow5.addView(interlacedBtn, wp);
        settingsRow5.addView(gpuProfBtn, wp);
        col.addView(settingsRow5);

        LinearLayout settingsRow6 = new LinearLayout(this);
        settingsRow6.setOrientation(LinearLayout.HORIZONTAL);
        settingsRow6.setPadding(0, dp(6), 0, 0);
        frameQueueBtn = new Button(this);
        frameQueueBtn.setOnClickListener(v -> {
            SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
            int cur = p.getInt(PREF_FRAME_QUEUE, 1);
            int next = (cur == 1) ? 2 : (cur == 2) ? 3 : 1;
            p.edit().putInt(PREF_FRAME_QUEUE, next).apply();
            updateSettingButtons();
        });
        tbdrSafeBtn = new Button(this);
        tbdrSafeBtn.setOnClickListener(v -> {
            SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
            p.edit().putBoolean(PREF_TBDR_SAFE, !p.getBoolean(PREF_TBDR_SAFE, true)).apply();
            updateSettingButtons();
        });
        settingsRow6.addView(frameQueueBtn, wp);
        settingsRow6.addView(tbdrSafeBtn, wp);
        col.addView(settingsRow6);

        LinearLayout settingsRow7 = new LinearLayout(this);
        settingsRow7.setOrientation(LinearLayout.HORIZONTAL);
        settingsRow7.setPadding(0, dp(6), 0, 0);
        dxvkBtn = new Button(this);
        dxvkBtn.setOnClickListener(v -> {
            SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
            String cur = p.getString(PREF_DXVK_VER, "1.9.2");
            String next = "1.9.2".equals(cur) ? "2.4.1" : "2.4.1".equals(cur) ? "2.6.9" : "1.9.2";
            p.edit().putString(PREF_DXVK_VER, next).apply();
            updateSettingButtons();
        });
        asyncBtn = new Button(this);
        asyncBtn.setOnClickListener(v -> {
            SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
            String cur = p.getString(PREF_DXVK_ASYNC, "gpl_async");
            String next = "gpl_async".equals(cur) ? "async" : "async".equals(cur) ? "off" : "gpl_async";
            p.edit().putString(PREF_DXVK_ASYNC, next).apply();
            updateSettingButtons();
        });
        vramBtn = new Button(this);
        vramBtn.setOnClickListener(v -> {
            SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
            String cur = p.getString(PREF_VRAM_MB, "auto");
            String next = "auto".equals(cur) ? "2048" : "2048".equals(cur) ? "3072"
                    : "3072".equals(cur) ? "4096" : "4096".equals(cur) ? "6144" : "auto";
            p.edit().putString(PREF_VRAM_MB, next).apply();
            updateSettingButtons();
        });
        rumbleBtn = new Button(this);
        rumbleBtn.setOnClickListener(v -> {
            SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
            int cur = p.getInt(PREF_RUMBLE, 3);
            int next = (cur == 3) ? 1 : (cur == 1) ? 2 : (cur == 2) ? 0 : 3;
            p.edit().putInt(PREF_RUMBLE, next).apply();
            updateSettingButtons();
        });
        settingsRow7.addView(dxvkBtn, wp);
        settingsRow7.addView(asyncBtn, wp);
        settingsRow7.addView(vramBtn, wp);
        settingsRow7.addView(rumbleBtn, wp);
        col.addView(settingsRow7);

        LinearLayout settingsRow8 = new LinearLayout(this);
        settingsRow8.setOrientation(LinearLayout.HORIZONTAL);
        settingsRow8.setPadding(0, dp(6), 0, 0);
        gplBtn = new Button(this);
        gplBtn.setOnClickListener(v -> {
            SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
            String cur = p.getString(PREF_DXVK_GPL, "auto");
            String next = "auto".equals(cur) ? "off" : "auto";
            p.edit().putString(PREF_DXVK_GPL, next).apply();
            updateSettingButtons();
        });
        settingsRow8.addView(gplBtn, wp);
        col.addView(settingsRow8);
        updateSettingButtons();

        LinearLayout toolsRow = new LinearLayout(this);
        toolsRow.setOrientation(LinearLayout.HORIZONTAL);
        toolsRow.setPadding(0, dp(6), 0, 0);
        if (BuildConfig.LAZY_JIT) {
            clearJitBtn = new Button(this);
            clearJitBtn.setOnClickListener(v -> {
                File u = userDir(this);
                deleteRecursive(jitCacheDir(this));
                deleteRecursive(new File(u, "dxvk_cache"));
                deleteRecursive(new File(u, "dxvk269_cache"));
                deleteRecursive(new File(u, "dxvk241_cache"));
                deleteRecursive(new File(u, "mesa_cache"));
                deleteRecursive(new File(getCacheDir(), "mesa_cache"));
                new File(u, "app_process64.dxvk-cache").delete();
                new File(u, "vk_pipeline.cache").delete();
                updateJitCacheButton();
                status.setText(R.string.status_jit_cache_cleared);
            });
            toolsRow.addView(clearJitBtn, wp);
            updateJitCacheButton();
        }
        copyLogBtn = new Button(this);
        copyLogBtn.setText(R.string.btn_copy_log);
        copyLogBtn.setOnClickListener(v -> copyRuntimeLog());
        toolsRow.addView(copyLogBtn, wp);
        exportLogBtn = new Button(this);
        exportLogBtn.setText(R.string.btn_export_log);
        exportLogBtn.setOnClickListener(v -> exportRuntimeLog());
        toolsRow.addView(exportLogBtn, wp);
        col.addView(toolsRow);

        helpView = new TextView(this);
        helpView.setTextColor(Color.rgb(164, 156, 154));
        helpView.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13);
        helpView.setPadding(0, dp(14), 0, 0);
        col.addView(helpView);

        ScrollView sv = new ScrollView(this);
        sv.setFillViewport(true);
        sv.setBackgroundColor(Color.rgb(18, 14, 16));
        sv.addView(col);
        setContentView(sv);
        refresh();
        updateLastRunInfo();
        if (getIntent().getBooleanExtra("autostart", false) && GameImporter.installed(gameDir(this))) {
            startGame();
        }
    }

    @Override protected void onResume() {
        super.onResume();
        updateJitCacheButton();
        updateSettingButtons();
        updateLastRunInfo();
        if (play != null && importer == null) refresh();
    }

    private void refresh() {
        File target = bestImportDir(this);
        String targetKind = getString(isSdCard(this, target) ? R.string.status_source_sdcard : R.string.status_source_internal);
        File obb = getObbDir();
        helpView.setText(getString(R.string.help_text,
                targetKind,
                GameImporter.freeBytes(target) / 1e9,
                target.getAbsolutePath(),
                obb != null ? obb.getAbsolutePath() : "Android/obb/ch.plum.re7recomp",
                saveDir(this).getAbsolutePath(),
                userDir(this).getAbsolutePath()));

        File found = gameDir(this);
        boolean ok = GameImporter.installed(found);
        List<File> packSearch = new ArrayList<>(allObbDirs(this));
        File pack = ok ? null : GameImporter.findPack(packSearch);
        if (pack != null && importer == null) { unpack(pack, pack::delete); return; }
        play.setEnabled(ok);
        if (ok) {
            String src;
            if (isSdCard(this, found)) src = getString(R.string.status_source_sdcard);
            else if (obb != null && found.getAbsolutePath().startsWith(obb.getAbsolutePath())) src = getString(R.string.status_source_hub);
            else src = getString(R.string.status_source_internal);
            status.setText(getString(R.string.status_data_found, src, found.getAbsolutePath()));
        } else {
            status.setText(R.string.status_no_data);
        }
    }

    private void setBusy(boolean busy) {
        play.setEnabled(!busy && GameImporter.installed(gameDir(this)));
        importBtn.setEnabled(!busy);
        packBtn.setEnabled(!busy);
        cancelBtn.setVisibility(busy ? View.VISIBLE : View.GONE);
        bar.setVisibility(busy ? View.VISIBLE : View.GONE);
    }

    private void unpack(File pack, Runnable afterwards) {
        setBusy(true);
        File dest = bestImportDir(this);
        importer = new GameImporter(this, dest, (file, done, total, bps) -> ui.post(() -> {
            bar.setProgress(total > 0 ? (int) (done * 1000 / total) : 0);
            String rate = bps > 0 ? String.format(Locale.ROOT, " (%.0f MB/s)", bps / 1e6) : "";
            status.setText(getString(R.string.progress_extracting, file, done / 1e9, total / 1e9, rate));
        }));
        final GameImporter imp = importer;
        final android.os.ParcelFileDescriptor pfd = packFd;
        new Thread(() -> {
            GameImporter.Result r;
            if (pfd != null) {
                try (java.io.FileInputStream fis = new java.io.FileInputStream(pfd.getFileDescriptor())) {
                    r = imp.extractPack(fis.getChannel(), afterwards);
                } catch (Exception e) {
                    r = new GameImporter.Result(false, getString(R.string.imp_extract_failed, String.valueOf(e.getMessage())));
                }
            } else {
                r = imp.extractPack(pack, afterwards);
            }
            final GameImporter.Result res = r;
            ui.post(() -> {
                importer = null;
                if (packFd != null) { try { packFd.close(); } catch (Exception ignored) { } packFd = null; }
                setBusy(false);
                refresh();
                boolean ok = GameImporter.installed(gameDir(this));
                play.setEnabled(ok);
                status.setText(ok ? getString(R.string.status_ready_to_play, res.message) : res.message);
            });
        }, "unpack").start();
    }

    private void startGame() {
        SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
        Intent i = new Intent(this, Re7Activity.class);
        i.putExtra("game_dir", gameDir(this).getAbsolutePath());
        i.putExtra("user_dir", userDir(this).getAbsolutePath());
        i.putExtra("save_dir", saveDir(this).getAbsolutePath());
        i.putExtra("res_mode", p.getString(PREF_RES, defaultRes()));
        i.putExtra("gfx_preset", p.getString(PREF_PRESET, defaultPreset()));
        i.putExtra("fps_cap", p.getInt(PREF_FPS, defaultFps()));
        i.putExtra("touch_mode", p.getString(PREF_TOUCH, "auto"));
        i.putExtra("fps_hud", p.getBoolean(PREF_FPS_HUD, false));
        i.putExtra("adreno_turbo", p.getBoolean(PREF_ADRENO_TURBO, false) && isAdrenoDevice());
        i.putExtra("perf_log", p.getBoolean(PREF_PERF_LOG, true));
        i.putExtra("cpu_cores", p.getString(PREF_CPU_CORES, "auto"));
        i.putExtra("shader_threads", p.getString(PREF_SHADER_THREADS, "2"));
        i.putExtra("aspect_mode", p.getString(PREF_ASPECT, "full"));
        i.putExtra("interlaced_mode", p.getString(PREF_INTERLACED, "auto"));
        i.putExtra("gpu_prof", p.getBoolean(PREF_GPU_PROF, false));
        i.putExtra("frame_queue", p.getInt(PREF_FRAME_QUEUE, 1));
        i.putExtra("tbdr_safe", p.getBoolean(PREF_TBDR_SAFE, true));
        String overrideDxvk = getIntent() != null ? getIntent().getStringExtra("dxvk_ver") : null;
        i.putExtra("dxvk_ver", overrideDxvk != null ? overrideDxvk : p.getString(PREF_DXVK_VER, "1.9.2"));
        i.putExtra("dxvk_async", p.getString(PREF_DXVK_ASYNC, "gpl_async"));
        i.putExtra("dxvk_gpl", p.getString(PREF_DXVK_GPL, "auto"));
        i.putExtra("vram_mb", p.getString(PREF_VRAM_MB, "auto"));
        i.putExtra("rumble_mode", p.getInt(PREF_RUMBLE, 3));
        i.putExtra("mouse_sens", p.getFloat(PREF_MOUSE_SENS, 1.0f));
        VulkanDriverManager.CustomDriver cd = VulkanDriverManager.findSelected(this, p);
        if (cd != null) {
            i.putExtra("vk_driver", "custom");
            i.putExtra("vk_dir", cd.dirPath);
            i.putExtra("vk_lib", cd.libName);
            i.putExtra("vk_name", cd.name);
        } else {
            i.putExtra("vk_driver", p.getString(VulkanDriverManager.PREF_DRIVER_MODE, "auto"));
        }
        startActivity(i);
    }

    private void pickPack() {
        Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT);
        i.addCategory(Intent.CATEGORY_OPENABLE);
        i.setType("*/*");
        // Write grant: onActivityResult deletes the source pack via
        // DocumentsContract.deleteDocument after a successful unpack; without
        // this flag ACTION_OPEN_DOCUMENT grants read-only and the delete throws
        // SecurityException (silently ignored today, so the zip is never freed).
        i.addFlags(Intent.FLAG_GRANT_WRITE_URI_PERMISSION);
        i.putExtra(Intent.EXTRA_MIME_TYPES, new String[] { "application/zip", "application/x-zip-compressed", "application/octet-stream" });
        startActivityForResult(i, PICK_PACK);
    }

    private void pickDriver() {
        Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT);
        i.addCategory(Intent.CATEGORY_OPENABLE);
        i.setType("*/*");
        startActivityForResult(i, PICK_DRIVER);
    }

    private void pickFolder() {
        Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE);
        startActivityForResult(i, PICK_FOLDER);
    }

    @Override protected void onActivityResult(int req, int res, Intent data) {
        super.onActivityResult(req, res, data);
        if (req == EXPORT_LOG && res == RESULT_OK && data != null && data.getData() != null) {
            Uri uri = data.getData();
            new Thread(() -> {
                try {
                    byte[] payload = buildExportLog().getBytes(StandardCharsets.UTF_8);
                    try (java.io.OutputStream os = getContentResolver().openOutputStream(uri, "wt")) {
                        if (os == null) throw new java.io.IOException("openOutputStream returned null");
                        os.write(payload);
                        os.flush();
                    }
                    int kb = Math.max(1, (payload.length + 1023) / 1024);
                    ui.post(() -> status.setText(getString(R.string.status_log_exported, kb)));
                } catch (Exception e) {
                    ui.post(() -> status.setText(getString(R.string.status_log_export_failed, String.valueOf(e.getMessage()))));
                }
            }, "log-export").start();
            return;
        }
        if (req == PICK_DRIVER && res == RESULT_OK && data != null && data.getData() != null) {
            Uri uri = data.getData();
            new Thread(() -> {
                try {
                    VulkanDriverManager.CustomDriver drv = VulkanDriverManager.importUri(this, uri);
                    getSharedPreferences(PREFS, MODE_PRIVATE).edit()
                            .putString(VulkanDriverManager.PREF_DRIVER_MODE, "custom:" + drv.id).apply();
                    ui.post(() -> {
                        updateSettingButtons();
                        status.setText(getString(R.string.drv_imported, drv.name));
                    });
                } catch (Exception e) {
                    ui.post(() -> status.setText(getString(R.string.drv_import_failed, String.valueOf(e.getMessage()))));
                }
            }, "drv-import").start();
            return;
        }
        if (req == PICK_PACK && res == RESULT_OK && data != null && data.getData() != null) {
            Uri doc = data.getData();
            try {
                packFd = getContentResolver().openFileDescriptor(doc, "r");
                if (packFd == null) { status.setText(R.string.status_pack_unreadable); return; }
                unpack(null, () -> {
                    try { android.provider.DocumentsContract.deleteDocument(getContentResolver(), doc); } catch (Exception ignored) { }
                });
            } catch (Exception e) {
                status.setText(getString(R.string.status_pack_unreadable_err, String.valueOf(e.getMessage())));
            }
            return;
        }
        if (req != PICK_FOLDER || res != RESULT_OK || data == null || data.getData() == null) return;
        Uri tree = data.getData();
        setBusy(true);
        File dest = bestImportDir(this);
        importer = new GameImporter(this, dest, (file, done, total, bps) -> ui.post(() -> {
            bar.setProgress(total > 0 ? (int) (done * 1000 / total) : 0);
            String rate = bps > 0 ? String.format(Locale.ROOT, " (%.0f MB/s)", bps / 1e6) : "";
            status.setText(getString(R.string.progress_copying, file, done / 1e9, total / 1e9, rate));
        }));
        new Thread(() -> {
            GameImporter.Result r = importer.importTree(tree);
            ui.post(() -> {
                importer = null;
                setBusy(false);
                refresh();
                if (!r.ok || !GameImporter.installed(gameDir(this))) status.setText(r.message);
                else status.setText(getString(R.string.status_ready_to_play, r.message));
            });
        }, "import").start();
    }
}
