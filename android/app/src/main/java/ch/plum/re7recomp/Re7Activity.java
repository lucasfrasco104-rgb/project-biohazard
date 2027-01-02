package ch.plum.re7recomp;

import android.content.Context;
import android.content.Intent;
import android.content.SharedPreferences;
import android.graphics.Color;
import android.os.Build;
import android.os.Bundle;
import android.os.PowerManager;
import android.os.Process;
import android.os.SystemClock;
import android.os.VibrationEffect;
import android.os.Vibrator;
import android.os.VibratorManager;
import android.util.DisplayMetrics;
import android.util.Log;
import android.view.InputDevice;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.Gravity;
import android.view.View;
import android.view.ViewGroup;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.ProgressBar;
import android.widget.RelativeLayout;
import android.widget.TextView;
import android.widget.Toast;
import android.window.OnBackInvokedCallback;
import android.window.OnBackInvokedDispatcher;

import org.libsdl.app.SDLActivity;

import java.io.File;
import java.io.FileOutputStream;
import java.io.BufferedReader;
import java.io.FileReader;
import java.io.InputStream;

/**
 * Runs RE Engine (2017) via Clean-Room Cranelift Lazy JIT:
 * SDL3 hosts the Vulkan surface, input and audio; libmain.so hosts the Win64 runtime,
 * Cranelift ARM64 JIT, WASAPI audio sink, libadrenotools Vulkan loader, and Direct3D 11 via DXVK Native.
 */
public class Re7Activity extends SDLActivity {
    @Override protected void attachBaseContext(Context base) {
        super.attachBaseContext(AppLocale.wrap(base));
    }

    private PadView padView;
    private long lastBackMs = 0;
    private long lastBackHandledMs = 0;
    private boolean exitToLauncherStarted;
    private OnBackInvokedCallback backCallback;
    private String touchMode = "auto";
    /* Loading overlay: native Views above the SDL surface (surface size and
     * swapchain untouched), removed on the first real DXGI present. */
    private LinearLayout loadingOverlay;
    private TextView loadingStatus;
    private TextView loadingElapsed;
    private ProgressBar loadingBar;
    private android.os.Handler loadingHandler;
    private long loadingStartMs;
    private File loadingProgressFile;
    /* Opt-in "wait for full precompile" (default off): the loading
     * overlay stays up after the first present until the .pdata sweep
     * reports tag=complete in precompile_all.progress, the user taps
     * "cancel wait and enter game" (sweep keeps running in the
     * background at its normal half duty), the sweep ends incomplete
     * (tag=end), or progress stalls past the safety limits below --
     * never a soft-lock. The game itself boots normally behind the
     * overlay; only entry (seeing/touching it) is held. While held,
     * precompile_wait.hold exists in jit_cache and the native sweep
     * runs at full duty with extra all-core boost workers (total
     * capped at 6) instead of the base little-core pair at half
     * duty; boost workers park once the hold is released. */
    /* Initial grace is armed only once boot reaches stage >= 3 (game
     * entry running: Vulkan/DXVK load, executable mapping and the JIT
     * cache load -- inside which the sweep is spawned -- are done), so
     * a slow cache load cannot consume the window meant for the sweep
     * itself to start reporting. Stage 100 (first present) also arms
     * it via the same >= 3 test if polls skip stage 3. */
    private static final long WAIT_INITIAL_GRACE_MS = 180_000L;
    private static final long WAIT_STALL_MS = 120_000L;
    private boolean waitForPrecompile;
    private boolean waitReleased;
    private boolean activityResumed;
    private int lastBootStage;
    private long waitStartMs;
    private long waitStartWallMs;
    private long waitLastProgressChangeMs;
    private long waitLastProgressMtime;
    private long waitLastProcessed = -1;
    private boolean waitSawFreshProgress;
    private File waitHoldFile;
    private TextView loadingWaitDetail;
    private Button loadingWaitSkipBtn;
    private static volatile Vibrator sVibrator;
    /* A2 thermal: policy + listener (see ThermalPolicy). Telemetry is
     * always on (initial status + changes logged to runtime.log via
     * nativeThermalEvent); the adaptive cap only acts when the user
     * opted in in the Launcher (default off). appliedCap tracks what
     * the native pacer was last told, starting at the user's cap from
     * W64_FPS_CAP, so we never set the live override unnecessarily
     * (that would defeat an HP_FPS_LIMIT env override). */
    private ThermalPolicy thermalPolicy;
    private PowerManager.OnThermalStatusChangedListener thermalListener;
    private android.os.Handler thermalHandler;
    private int appliedCap = -1;
    private int lastLoggedThermalStatus = -1;

    @SuppressWarnings("deprecation")
    private void initVibrator() {
        try {
            if (Build.VERSION.SDK_INT >= 31) {
                VibratorManager vm = (VibratorManager) getSystemService(Context.VIBRATOR_MANAGER_SERVICE);
                if (vm != null) sVibrator = vm.getDefaultVibrator();
            }
            if (sVibrator == null) {
                sVibrator = (Vibrator) getSystemService(Context.VIBRATOR_SERVICE);
            }
            if (sVibrator != null && !sVibrator.hasVibrator()) sVibrator = null;
        } catch (Throwable ignored) {
            sVibrator = null;
        }
    }

    /** Called from native XInputSetState() thread when Phone rumble is enabled. */
    @SuppressWarnings("deprecation")
    public static void onNativeRumble(int left, int right) {
        Vibrator v = sVibrator;
        if (v == null) return;
        try {
            int l = Math.max(0, Math.min(65535, left));
            int r = Math.max(0, Math.min(65535, right));
            int strength = Math.max(Math.max(l, r), (l * 3 + r * 2) / 5);
            if (strength < 1500) {
                v.cancel();
                return;
            }
            if (Build.VERSION.SDK_INT >= 26) {
                int amp = Math.max(24, Math.min(255, (strength * 255) / 65535));
                v.vibrate(VibrationEffect.createOneShot(180, amp));
            } else {
                v.vibrate(180);
            }
        } catch (Throwable ignored) { }
    }

    @Override protected String[] getLibraries() {
        return new String[] { "SDL3", "main" };
    }

    static boolean hasBundledAot(android.content.Context ctx) {
        try {
            String[] list = ctx.getAssets().list("aot");
            if (list != null) {
                for (String f : list) {
                    if (f != null && f.endsWith(".bin")) return true;
                }
            }
        } catch (Throwable ignored) { }
        return false;
    }

    static void seedBundledAotCache(android.content.Context ctx, File cacheDir) {
        if (ctx == null || cacheDir == null) return;
        try {
            String[] list = ctx.getAssets().list("aot");
            if (list == null || list.length == 0) return;
            if (!cacheDir.exists()) cacheDir.mkdirs();
            byte[] buf = new byte[262144];
            for (String name : list) {
                if (name == null || !name.endsWith(".bin")) continue;
                File out = new File(cacheDir, name);
                long assetLen = -1;
                try (android.content.res.AssetFileDescriptor afd = ctx.getAssets().openFd("aot/" + name)) {
                    assetLen = afd.getLength();
                } catch (Throwable ignored) { }
                if (out.exists() && assetLen > 0 && out.length() >= assetLen) continue;
                File tmp = new File(cacheDir, name + ".tmp");
                try (InputStream is = ctx.getAssets().open("aot/" + name);
                     FileOutputStream fos = new FileOutputStream(tmp)) {
                    int n;
                    while ((n = is.read(buf)) > 0) fos.write(buf, 0, n);
                }
                if (out.exists()) out.delete();
                if (tmp.renameTo(out)) {
                    Log.i("RE7Recomp", "Seeded bundled ARM64 AOT bundle: " + out.getName() + " (" + (out.length() >> 20) + " MiB)");
                }
            }
        } catch (Throwable t) {
            Log.w("RE7Recomp", "seedBundledAotCache failed: " + t);
        }
    }

    @Override protected String[] getArguments() {
        Intent in = Launcher.normalizeIntent(getIntent());
        String g = in.getStringExtra("game_dir");
        String u = in.getStringExtra("user_dir");
        String userPath = u != null ? u : Launcher.userDir(this).getAbsolutePath();
        seedBundledAotCache(this, new File(userPath, "jit_cache"));
        return new String[] {
            g != null ? g : Launcher.gameDir(this).getAbsolutePath(),
            userPath
        };
    }

    static native void nativeSetPad(int buttons, int lt, int rt, int lx, int ly, int rx, int ry);
    static native void nativeTap(float x, float y);
    static native void nativeLook(float dx, float dy);
    static native void nativeKey(int vk, boolean down);
    static native void nativeMouseMove(float x, float y, boolean relative);
    static native void nativeMouseButton(int btn, boolean down);
    static native void nativeMouseWheel(int wheel);
    static native boolean nativeCursorShown();
    static native void nativeBindHost();
    static native void nativeSetRumbleMode(int mode);
    static native void nativeSetMouseSens(float sens);
    static native int nativeGetFpsTenths();
    static native int nativeGetFrameMedianMsTenths();
    static native String nativeGetDxvkName();
    static native void nativeSyncCaches();
    static native void nativeSetFpsCap(int cap);
    static native void nativeThermalEvent(int status, int headroomMilli, int userCap, int effectiveCap, boolean adaptive);
    static native void nativeThermalHeadroom(int headroomMilli);
    static native void nativeMemoryEvent(int trimLevel, long availMb, long thresholdMb, boolean lowMemory);
    static native int nativeGetBootStage();
    /* Read-only cheat-profile scanner (hp_scan.c). Mark returns the
     * HP_SCAN_* state; status packs state|marks<<8|candidates<<16. */
    static native int nativeScanMark();
    static native long nativeScanStatus();

    @Override protected void onCreate(Bundle b) {
        /* Normalize before super/SDL: SDLActivity.onCreate reads
         * getIntent().getData(), and every extra read below goes
         * through this intent. b == null stays as-is (fresh-start
         * contract; SDL/Activity handle it, we never read b). */
        setIntent(Launcher.normalizeIntent(getIntent()));
        super.onCreate(b);
        // Shared marker for the Launcher (other process): its pid. The
        // return-from-game backup polls /proc/<pid> until this process
        // is gone (onDestroy ends with Process.killProcess), so it
        // never reads saves while the game is still closing them.
        try {
            File pidFile = new File(Launcher.userDir(this), Launcher.GAME_PID_FILE);
            File pidParent = pidFile.getParentFile();
            if (pidParent != null) pidParent.mkdirs();
            try (FileOutputStream fo = new FileOutputStream(pidFile)) {
                fo.write(Integer.toString(Process.myPid()).getBytes());
            }
        } catch (Throwable ignored) { }
        /* Predictive back (Android 13+/16 gesture): with
         * enableOnBackInvokedCallback in the manifest, the system routes
         * gesture back here instead of onBackPressed/KEYCODE_BACK. Register
         * before any early return so back always has a way out. */
        if (Build.VERSION.SDK_INT >= 33 && backCallback == null) {
            backCallback = this::handleBack;
            getOnBackInvokedDispatcher().registerOnBackInvokedCallback(
                    OnBackInvokedDispatcher.PRIORITY_DEFAULT, backCallback);
        }
        if (mSurface == null) return;
        initVibrator();
        try { nativeBindHost(); } catch (Throwable ignored) { }
        android.content.Intent in = Launcher.normalizeIntent(getIntent());
        SharedPreferences prefs = getSharedPreferences(Launcher.PREFS, MODE_PRIVATE);
        touchMode = (in != null && in.hasExtra("touch_mode")) ? in.getStringExtra("touch_mode") : prefs.getString(Launcher.PREF_TOUCH, "auto");
        if (mLayout != null) {
            mLayout.setBackgroundColor(Color.BLACK);
            padView = new PadView(this, touchMode);
            padView.setGameSurface(mSurface);
            if (android.os.Build.VERSION.SDK_INT >= 26) {
                mSurface.setOnCapturedPointerListener((v, ev) -> padView != null && padView.handleCapturedPointerEvent(ev));
            }
            mLayout.addView(padView,
                    new RelativeLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));
            mSurface.requestFocus();
            showLoadingOverlay();
        }

        /* Accessible saves in Android/media/<pkg>/saves */
        String saveDir = (in != null && in.hasExtra("save_dir")) ? in.getStringExtra("save_dir") : Launcher.saveDir(this).getAbsolutePath();
        nativeSetenv("W64_SAVEDIR", saveDir);

        /* Graphics preset, FPS cap, and performance tuning switches */
        String preset = (in != null && in.hasExtra("gfx_preset")) ? in.getStringExtra("gfx_preset") : prefs.getString(Launcher.PREF_PRESET, "balanced");
        int fpsCap = FpsCap.normalize((in != null && in.hasExtra("fps_cap")) ? in.getIntExtra("fps_cap", 60) : prefs.getInt(Launcher.PREF_FPS, 60));
        if (padView != null) padView.setFpsCap(fpsCap);
        boolean thermalAdaptive = (in != null && in.hasExtra("thermal_adaptive")) ? in.getBooleanExtra("thermal_adaptive", false) : prefs.getBoolean(Launcher.PREF_THERMAL_ADAPTIVE, false);
        boolean topoAdapt = (in != null && in.hasExtra("topo_adapt")) ? in.getBooleanExtra("topo_adapt", true) : prefs.getBoolean(Launcher.PREF_TOPO_ADAPT, true);
        boolean tsoFast = (in != null && in.hasExtra("tso_fast")) ? in.getBooleanExtra("tso_fast", true) : prefs.getBoolean(Launcher.PREF_TSO_FAST, true);
        boolean workerYield = (in != null && in.hasExtra("worker_yield")) ? in.getBooleanExtra("worker_yield", false) : prefs.getBoolean(Launcher.PREF_WORKER_YIELD, false);
        boolean jitL1Secpu = (in != null && in.hasExtra("jit_l1_secpu")) ? in.getBooleanExtra("jit_l1_secpu", true) : prefs.getBoolean(Launcher.PREF_JIT_L1_SECPU, true);
        boolean jitL1Once = (in != null && in.hasExtra("jit_l1_once")) ? in.getBooleanExtra("jit_l1_once", true) : prefs.getBoolean(Launcher.PREF_JIT_L1_ONCE, true);
        boolean jitL1Early = (in != null && in.hasExtra("jit_l1_early")) ? in.getBooleanExtra("jit_l1_early", false) : prefs.getBoolean(Launcher.PREF_JIT_L1_EARLY, false);
        boolean jitL1Probe = (in != null && in.hasExtra("jit_l1_probe")) ? in.getBooleanExtra("jit_l1_probe", false) : prefs.getBoolean(Launcher.PREF_JIT_L1_PROBE, false);
        boolean jitGpr32 = (in != null && in.hasExtra("jit_gpr32")) ? in.getBooleanExtra("jit_gpr32", false) : prefs.getBoolean(Launcher.PREF_JIT_GPR32, false);
        boolean jitPause = (in != null && in.hasExtra("jit_pause")) ? in.getBooleanExtra("jit_pause", true) : prefs.getBoolean(Launcher.PREF_JIT_PAUSE, true);
        boolean jitFlags = (in != null && in.hasExtra("jit_flags")) ? in.getBooleanExtra("jit_flags", true) : prefs.getBoolean(Launcher.PREF_JIT_FLAGS, true);
        boolean jitTsoRmw = (in != null && in.hasExtra("jit_tso_rmw")) ? in.getBooleanExtra("jit_tso_rmw", true) : prefs.getBoolean(Launcher.PREF_JIT_TSO_RMW, true);
        boolean yieldFutex = (in != null && in.hasExtra("yield_futex")) ? in.getBooleanExtra("yield_futex", true) : prefs.getBoolean(Launcher.PREF_YIELD_FUTEX, true);
        boolean presentProbe = (in != null && in.hasExtra("present_probe")) ? in.getBooleanExtra("present_probe", true) : prefs.getBoolean(Launcher.PREF_PRESENT_PROBE, true);
        boolean slBatch = (in != null && in.hasExtra("sl_batch")) ? in.getBooleanExtra("sl_batch", false) : prefs.getBoolean(Launcher.PREF_SL_BATCH, false);
        boolean xaNoYield = (in != null && in.hasExtra("xa_no_yield")) ? in.getBooleanExtra("xa_no_yield", false) : prefs.getBoolean(Launcher.PREF_XA_NO_YIELD, false);
        boolean xaMixerLow = (in != null && in.hasExtra("xa_mixer_low")) ? in.getBooleanExtra("xa_mixer_low", false) : prefs.getBoolean(Launcher.PREF_XA_MIXER_LOW, false);
        boolean cpusetFollow = (in != null && in.hasExtra("cpuset_follow")) ? in.getBooleanExtra("cpuset_follow", true) : prefs.getBoolean(Launcher.PREF_CPUSET_FOLLOW, true);
        boolean cpusetFollowLittle = (in != null && in.hasExtra("cpuset_follow_little")) ? in.getBooleanExtra("cpuset_follow_little", false) : prefs.getBoolean(Launcher.PREF_CPUSET_FOLLOW_LITTLE, false);
        boolean cpusetFollowDxvk = (in != null && in.hasExtra("cpuset_follow_dxvk")) ? in.getBooleanExtra("cpuset_follow_dxvk", false) : prefs.getBoolean(Launcher.PREF_CPUSET_FOLLOW_DXVK, false);
        // Kraid off (FristOneRR v4.0.1): opt-in, default OFF. The
        // launcher button in Mais opções is the only way to set it
        // (owner does not edit env files). The driver reads
        // FRR_KRAID once at process boot; "0" disables the Kraid
        // pass (mask 0x0). FRR_LOG=1 rides the same switch so the
        // log prints "[FristOneRR] ... kraid mask=0x0" as proof for
        // the A/B (it is not enabled on normal runs: the driver has
        // many [FristOneRR] diagnostics). debug.re7recomp.env still
        // wins natively (env_from_property runs after this).
        boolean kraidOff = (in != null && in.hasExtra("kraid_off")) ? in.getBooleanExtra("kraid_off", false) : prefs.getBoolean(Launcher.PREF_KRAID_OFF, false);
        boolean fpsHud = (in != null && in.hasExtra("fps_hud")) ? in.getBooleanExtra("fps_hud", false) : prefs.getBoolean(Launcher.PREF_FPS_HUD, false);
        boolean adrenoTurbo = (in != null && in.hasExtra("adreno_turbo")) ? in.getBooleanExtra("adreno_turbo", false) : prefs.getBoolean(Launcher.PREF_ADRENO_TURBO, false);
        /* The 250 Hz sampling profiler (W64_PROF) is opt-in (default off
         * since 0.4.4): it costs heat/jitter in long sessions. A stored
         * perf_log preference (or explicit intent extra) is always respected.
         * HP_STUTTER is separate and born on below: its capped summary/spike
         * lines are the frame-time evidence every log needs. */
        boolean perfLog = (in != null && in.hasExtra("perf_log")) ? in.getBooleanExtra("perf_log", false) : prefs.getBoolean(Launcher.PREF_PERF_LOG, false);
        boolean jitCompat = (in != null && in.hasExtra("jit_compat")) ? in.getBooleanExtra("jit_compat", false) : prefs.getBoolean(Launcher.PREF_JIT_COMPAT, false);
        boolean jitPrecompile = (in != null && in.hasExtra("jit_precompile")) ? in.getBooleanExtra("jit_precompile", true) : prefs.getBoolean(Launcher.PREF_JIT_PRECOMPILE, true);
        boolean jitPrecompileAll = (in != null && in.hasExtra("jit_precompile_all")) ? in.getBooleanExtra("jit_precompile_all", false) : prefs.getBoolean(Launcher.PREF_JIT_PRECOMPILE_ALL, false);
        boolean jitPrecompileWait = (in != null && in.hasExtra("jit_precompile_wait")) ? in.getBooleanExtra("jit_precompile_wait", false) : prefs.getBoolean(Launcher.PREF_JIT_PRECOMPILE_WAIT, false);
        // Waiting implies the full .pdata sweep; JIT Compat forces all
        // precompilation off, so the wait cannot be honored there and
        // the game simply starts (with a warning toast, never a hold).
        boolean waitRequested = jitPrecompileWait && !jitCompat;
        if (waitRequested) jitPrecompileAll = true;
        boolean resIdxFix = (in != null && in.hasExtra("res_idx_fix")) ? in.getBooleanExtra("res_idx_fix", true) : prefs.getBoolean(Launcher.PREF_RES_IDX_FIX, true);
        String cpuCores = (in != null && in.hasExtra("cpu_cores")) ? in.getStringExtra("cpu_cores") : prefs.getString(Launcher.PREF_CPU_CORES, "auto");
        String shaderThreads = (in != null && in.hasExtra("shader_threads")) ? in.getStringExtra("shader_threads") : prefs.getString(Launcher.PREF_SHADER_THREADS, "3");
        boolean shaderWarmup = (in != null && in.hasExtra("shader_warmup")) ? in.getBooleanExtra("shader_warmup", true) : prefs.getBoolean(Launcher.PREF_SHADER_WARMUP, true);
        String aspectMode = (in != null && in.hasExtra("aspect_mode")) ? in.getStringExtra("aspect_mode") : prefs.getString(Launcher.PREF_ASPECT, "full");
        String interlacedMode = (in != null && in.hasExtra("interlaced_mode")) ? in.getStringExtra("interlaced_mode") : prefs.getString(Launcher.PREF_INTERLACED, "auto");
        boolean gpuProf = (in != null && in.hasExtra("gpu_prof")) ? in.getBooleanExtra("gpu_prof", false) : prefs.getBoolean(Launcher.PREF_GPU_PROF, false);
        int frameQueue = (in != null && in.hasExtra("frame_queue")) ? in.getIntExtra("frame_queue", 1) : prefs.getInt(Launcher.PREF_FRAME_QUEUE, 1);
        boolean tbdrSafe = (in != null && in.hasExtra("tbdr_safe")) ? in.getBooleanExtra("tbdr_safe", true) : prefs.getBoolean(Launcher.PREF_TBDR_SAFE, true);
        String dxvkVer = (in != null && in.hasExtra("dxvk_ver")) ? in.getStringExtra("dxvk_ver") : prefs.getString(Launcher.PREF_DXVK_VER, "3.2.1");
        String dxvkAsync = (in != null && in.hasExtra("dxvk_async")) ? in.getStringExtra("dxvk_async") : prefs.getString(Launcher.PREF_DXVK_ASYNC, "gpl_async");
        String vramMb = (in != null && in.hasExtra("vram_mb")) ? in.getStringExtra("vram_mb") : prefs.getString(Launcher.PREF_VRAM_MB, MaliPreset.VRAM_MB);
        int rumbleMode = (in != null && in.hasExtra("rumble_mode")) ? in.getIntExtra("rumble_mode", 3) : prefs.getInt(Launcher.PREF_RUMBLE, 3);
        float mouseSens = (in != null && in.hasExtra("mouse_sens")) ? in.getFloatExtra("mouse_sens", 1.0f) : prefs.getFloat(Launcher.PREF_MOUSE_SENS, 1.0f);
        // Cheats & Mods: default OFF; extra wins, pref is the
        // fallback (direct/autostart launches). Exported as
        // HP_CHEAT_* below; the runtime records the request and
        // writes nothing without a verified memory profile.
        boolean cheatHealth = (in != null && in.hasExtra("cheat_health")) ? in.getBooleanExtra("cheat_health", false) : prefs.getBoolean(Launcher.PREF_CHEAT_HEALTH, false);
        boolean cheatAmmo = (in != null && in.hasExtra("cheat_ammo")) ? in.getBooleanExtra("cheat_ammo", false) : prefs.getBoolean(Launcher.PREF_CHEAT_AMMO, false);
        boolean cheatNoReload = (in != null && in.hasExtra("cheat_no_reload")) ? in.getBooleanExtra("cheat_no_reload", false) : prefs.getBoolean(Launcher.PREF_CHEAT_NO_RELOAD, false);
        boolean cheatItems = (in != null && in.hasExtra("cheat_items")) ? in.getBooleanExtra("cheat_items", false) : prefs.getBoolean(Launcher.PREF_CHEAT_ITEMS, false);
        boolean cheatHighDamage = (in != null && in.hasExtra("cheat_high_damage")) ? in.getBooleanExtra("cheat_high_damage", false) : prefs.getBoolean(Launcher.PREF_CHEAT_HIGH_DAMAGE, false);
        boolean cheatScan = (in != null && in.hasExtra("cheat_scan")) ? in.getBooleanExtra("cheat_scan", false) : prefs.getBoolean(Launcher.PREF_CHEAT_SCAN, false);

        boolean waitEffective = configurePrecompileWait(waitRequested,
                jitPrecompileWait && jitCompat);
        nativeSetenv("W64_GFX_PRESET", preset);
        nativeSetenv("W64_FPS_CAP", String.valueOf(fpsCap));
        initThermal(fpsCap, thermalAdaptive);
        /* One FPS counter only: PadView already draws the Android HUD
         * from this same preference (and can toggle it live in the
         * Quick Menu), so DXVK's own HUD stays off -- with both on,
         * 0.5.17 showed the DXVK counter under the Android pill.
         * HP_FPS_HUD_ANDROID only feeds the [diag] log line.
         * debug.re7recomp.env DXVK_HUD=fps still re-enables the DXVK
         * counter for bisect (env_from_property runs after this). */
        nativeSetenv("DXVK_HUD", "");
        nativeSetenv("HP_FPS_HUD_ANDROID", fpsHud ? "1" : "0");
        nativeSetenv("RE2_ADRENO_TURBO", adrenoTurbo ? "1" : "0");
        nativeSetenv("RE2_SHADER_WARMUP", shaderWarmup ? "1" : "0");
        nativeSetenv("W64_PROF", perfLog ? "1" : "0");
        // Guest-function sampling profiler (top-30 by .pdata function
        // per 150f window) rides the same opt-in perf_log toggle:
        // default off, and debug.re7recomp.env HP_GUEST_SAMPLE=0
        // still wins (env_from_property overwrites after this).
        nativeSetenv("HP_GUEST_SAMPLE", perfLog ? "1" : "0");
        // Super log (boundary/COM/JIT/mem/thermal/thread-role
        // measurement per 150f window) rides the same perf_log
        // opt-in; debug.re7recomp.env HP_SUPERLOG=0 still wins.
        // HP_APP_VERSION feeds its session header line.
        nativeSetenv("HP_SUPERLOG", perfLog ? "1" : "0");
        nativeSetenv("HP_APP_VERSION",
                BuildConfig.VERSION_NAME + "/" + BuildConfig.VERSION_CODE);
        // 0.4.4 JIT kill-switches: compat mode restores pre-0.4.4 behavior
        nativeSetenv("W64_JIT_FULL_RELOAD", jitCompat ? "1" : "0");
        nativeSetenv("W64_JIT_STAGING", jitCompat ? "0" : "1");
        // 0.4.6 background precompile: default on, forced off in JIT Compat.
        nativeSetenv("W64_JIT_PRECOMPILE", ((jitPrecompile || jitPrecompileAll) && !jitCompat) ? "1" : "0");
        // Explicit full .pdata sweep: resumable, little cores, progress/cancel
        // files in jit_cache. Cache cap raised only for this opt-in mode.
        nativeSetenv("W64_JIT_PRECOMPILE_ALL", (jitPrecompileAll && !jitCompat) ? "1" : "0");
        nativeSetenv("W64_JIT_PRECOMPILE_WAIT", waitEffective ? "1" : "0");
        // Floor 512 (not 256): the complete cache is ~382-400 MiB, so a
        // 256 cap stranded it above its own limit once precompile-all was
        // turned off ("cache full (256 MiB), append disabled", 0.5.13-exp
        // log) and new functions were never persisted. The Rust side also
        // raises the cap above an existing file (hard ceiling 1024 MiB).
        nativeSetenv("W64_JIT_CACHE_MAX_MB", (jitPrecompileAll && !jitCompat) ? "1024" : "512");
        nativeSetenv("HP_RES_IDX_FIX", resIdxFix ? "1" : "0");
        nativeSetenv("HP_STUTTER", "1");
        nativeSetenv("HP_GPU_PROF", gpuProf ? "1" : "0");
        nativeSetenv("HP_MAX_FRAME_LATENCY", String.valueOf(frameQueue));
        nativeSetenv("HP_TBDR_SAFE", tbdrSafe ? "1" : "0");
        // HP_TOPO_ADAPT (default ON since 1.0.0; saved choice wins): exported once at game-process
        // boot; toggling in the launcher applies next game start.
        // debug.re7recomp.env HP_TOPO_ADAPT=1/0 still wins natively.
        nativeSetenv("HP_TOPO_ADAPT", topoAdapt ? "1" : "0");
        // TSO mode 4 (default ON since 10116, owner order 2026-12-31;
        // the launcher toggle can turn it OFF): SE64_JIT_TSO=4 emits
        // LDAPR/STLR (FEAT_LRCPC, hwcap-gated in the JIT with
        // automatic fallback to mode 3 and its own -t4- cache).
        // Off exports explicit 3, the proven LDAR/STLR default
        // (also clears a stale 4 if the :game process is reused).
        // debug.re7recomp.env SE64_JIT_TSO=... still wins natively
        // (env_from_property runs after this). Applies next start.
        nativeSetenv("SE64_JIT_TSO", tsoFast ? "4" : "3");
        // Lock-dispute measurement (10110, item 1 of the weeks
        // plan): per-lock CS/SRW entries/contended/wait-time dump
        // ([cs-stats]) rides the same perf_log opt-in, default
        // OFF; debug.re7recomp.env HP_CS_STATS=0/1 still wins
        // natively (env_from_property runs after this). Pure
        // telemetry: guest lock semantics never change.
        nativeSetenv("HP_CS_STATS", perfLog ? "1" : "0");
        // Worker busy-wait nap (10111, weeks-plan item 2):
        // HP_WORKER_YIELD=1 replaces every 32nd consecutive tight
        // sched_yield in Sleep(0)/SwitchToThread poll loops with
        // a bounded 100 us nap (hp_worker_yield.h). Opt-in,
        // default OFF; off exports explicit 0, the proven
        // behaviour. debug.re7recomp.env HP_WORKER_YIELD=0/1
        // still wins natively (env_from_property runs after
        // this), same contract as HP_CS_STATS above. Applies
        // next game start; measure frame ms, no FPS claim.
        nativeSetenv("HP_WORKER_YIELD", workerYield ? "1" : "0");
        // New opt-ins of the 10113/10114 wave (owner order 2026-12-31:
        // a launcher button for each, Mais opções). Default ON since
        // 10116 (he tested them ON in 10115 and said it clearly
        // improved); off exports an explicit value that the parser
        // rejects (0), the proven default. debug.re7recomp.env still
        // wins natively (env_from_property runs after this). Applies
        // next game start.
        // HP_JIT_L1_SECPU: 2 = SeCpu L1 with the 64-byte aligned
        // SeCpu (10112+); 0 = TLS L1 (proven 10104 default).
        nativeSetenv("HP_JIT_L1_SECPU", jitL1Secpu ? "2" : "0");
        // HP_JIT_L1_ONCE: 1 = reuse the bump() ThreadL1 in the CALL
        // lookup (one pthread_getspecific less); 0 = off.
        nativeSetenv("HP_JIT_L1_ONCE", jitL1Once ? "1" : "0");
        // HP_JIT_L1_EARLY: 1 = A/B experiment, load the ThreadL1 entry
        // early in se_jit_call_nt_direct; 0 = off (default). Applies on
        // next game start.
        nativeSetenv("HP_JIT_L1_EARLY", jitL1Early ? "1" : "0");
        // HP_JIT_L1_PROBE=1: diagnostic only, default OFF. Classifies the
        // ThreadL1 misses (conflict/empty/recent victim/gen) on the miss
        // path only and reports them in [sys] l1p=. Next game start only.
        nativeSetenv("HP_JIT_L1_PROBE", jitL1Probe ? "1" : "0");
        // HP_JIT_GPR32: 1 = A/B experiment, 32-bit ALU lowered to native I32 (add w); 0 = off (default). Recompiles the JIT cache on first run. Applies on next game start.
        nativeSetenv("HP_JIT_GPR32", jitGpr32 ? "1" : "0");
        // HP_JIT_PAUSE=nop: PAUSE without DMB ISH; uses the AOT -p1-
        // bundle if present, otherwise compiles lazy. Any other value
        // (0) = proven default (DMB ISH kept).
        nativeSetenv("HP_JIT_PAUSE", jitPause ? "nop" : "0");
        // HP_JIT_FLAGS=live: extended dead-flag gating only; AOT
        // -f1-/-p1f1- bundle if present, otherwise lazy. 0 = off.
        nativeSetenv("HP_JIT_FLAGS", jitFlags ? "live" : "0");
        // HP_JIT_TSO_RMW=merge: one alignment check per non-LOCK
        // memory RMW in TSO 3/4; AOT -m1- bundle if present,
        // otherwise lazy. 0 = off (two checks, proven default).
        nativeSetenv("HP_JIT_TSO_RMW", jitTsoRmw ? "merge" : "0");
        // HP_YIELD_FUTEX=1: tight worker yield (gap <= 2 ms) waits on
        // a private futex up to 200 us instead of sched_yield. 0 = off.
        nativeSetenv("HP_YIELD_FUTEX", yieldFutex ? "1" : "0");
        // HP_DXVK_PRESENT_PROBE=1: measurement only (DXVK 3.2.1 logs
        // present phase avg/max ms every 150 presents). 0 = off.
        nativeSetenv("HP_DXVK_PRESENT_PROBE", presentProbe ? "1" : "0");
        // HP_SL_BATCH=1: superlog producer batching (only matters
        // with telemetry ON). 0 = per-call atomics. Default 0.
        nativeSetenv("HP_SL_BATCH", slBatch ? "1" : "0");
        // HP_XA_SLICE_YIELD=0: mixer skips the sched_yield between
        // slices (unlock/relock stays). 1 = current behaviour.
        nativeSetenv("HP_XA_SLICE_YIELD", xaNoYield ? "0" : "1");
        // HP_XA_MIXER_NICE=-6: mixer nice -16 -> -6 (below game-main
        // -12 and workers -8). 0 = off (HP_AUDIO_PRIO ladder, -16).
        nativeSetenv("HP_XA_MIXER_NICE", xaMixerLow ? "-6" : "0");
        // HP_CPUSET_FOLLOW=1: threads follow the system top-app cpuset
        // (full mask, kernel keeps it inside the cpuset); game-main
        // and present-submit stay pinned to the SoC big cores. 0 = off
        // (frozen boot mask, pre-10118 behaviour). Default ON since
        // 10118 (owner order); the button turns it off. Next game start only.
        nativeSetenv("HP_CPUSET_FOLLOW", cpusetFollow ? "1" : "0");
        // HP_CPUSET_FOLLOW_LITTLE=1: opt-in A/B, default OFF. With
        // HP_CPUSET_FOLLOW=1 the guest worker keeps the little-only
        // class (A55 2-5) even with the adapt session on; on a closed
        // cpuset (0xc0) nothing changes. 0 = off (today's 0xfc).
        // Next game start only.
        nativeSetenv("HP_CPUSET_FOLLOW_LITTLE", cpusetFollowLittle ? "1" : "0");
        // HP_CPUSET_FOLLOW_DXVK=1: opt-in A/B, default OFF. With
        // HP_CPUSET_FOLLOW=1 the DXVK plugin threads (dxvk-submit,
        // dxvk-queue, dxvk-cs) get the worker class mask via
        // sched_setaffinity(tid), always inside the cpuset. 0 = off
        // (nothing runs). Next game start only.
        nativeSetenv("HP_CPUSET_FOLLOW_DXVK", cpusetFollowDxvk ? "1" : "0");
        if (kraidOff) {
            nativeSetenv("FRR_KRAID", "0");
            nativeSetenv("FRR_LOG", "1");
        }
        nativeSetenv("HP_CHEAT_HEALTH", cheatHealth ? "1" : "0");
        nativeSetenv("HP_CHEAT_AMMO", cheatAmmo ? "1" : "0");
        nativeSetenv("HP_CHEAT_NO_RELOAD", cheatNoReload ? "1" : "0");
        nativeSetenv("HP_CHEAT_ITEMS", cheatItems ? "1" : "0");
        nativeSetenv("HP_CHEAT_HIGH_DAMAGE", cheatHighDamage ? "1" : "0");
        nativeSetenv("HP_CHEAT_SCAN", cheatScan ? "1" : "0");
        nativeSetenv("RE2_DXVK_BACKEND", dxvkVer != null ? dxvkVer : "3.2.1");
        nativeSetenv("RE2_DXVK_ASYNC", dxvkAsync != null ? dxvkAsync : "gpl_async");
        if (vramMb != null && !vramMb.isEmpty() && !"auto".equals(vramMb)) nativeSetenv("W64_VRAM_MB", vramMb);
        else nativeSetenv("W64_VRAM_MB", "");
        nativeSetenv("RE2_RUMBLE_MODE", String.valueOf(rumbleMode));
        nativeSetenv("RE2_MOUSE_SENS", String.format(java.util.Locale.US, "%.2f", mouseSens));
        try {
            nativeSetRumbleMode(rumbleMode);
            nativeSetMouseSens(mouseSens);
        } catch (Throwable ignored) { }
        if ("on".equals(interlacedMode)) nativeSetenv("HP_RE2_INTERLACED", "1");
        else if ("off".equals(interlacedMode)) nativeSetenv("HP_RE2_INTERLACED", "0");
        else nativeSetenv("HP_RE2_INTERLACED", "");
        if (cpuCores != null && !cpuCores.isEmpty() && !"auto".equals(cpuCores)) nativeSetenv("W64_NCPU", cpuCores);
        else nativeSetenv("W64_NCPU", "");
        if (shaderThreads != null && !shaderThreads.isEmpty()) nativeSetenv("HP_DXVK_ASYNC_THREADS", shaderThreads);
        android.view.WindowManager.LayoutParams lp = getWindow().getAttributes();
        /* fpsCap 0 = Livre: preferredRefreshRate 0 = no preference. */
        float prefHz = (float) fpsCap;
        if (fpsCap == 48 && android.os.Build.VERSION.SDK_INT >= 23) {
            try {
                android.view.Display d = getWindowManager().getDefaultDisplay();
                if (d != null) {
                    float exactMul = 0f, maxHz = 0f;
                    for (android.view.Display.Mode m : d.getSupportedModes()) {
                        float hz = m.getRefreshRate();
                        if (hz > maxHz) maxHz = hz;
                        int r = Math.round(hz);
                        if (r >= 48 && (r % 48 == 0)) {
                            if (exactMul == 0f || hz < exactMul) exactMul = hz;
                        }
                    }
                    if (exactMul > 0f) prefHz = exactMul;
                    else if (maxHz >= 90f) prefHz = maxHz;
                }
            } catch (Throwable ignored) {}
        }
        lp.preferredRefreshRate = prefHz;
        getWindow().setAttributes(lp);

        /* Vulkan driver selection (Auto / Bundled Turnip / System / Custom .zip/.so) */
        File vkTmp = new File(getCacheDir(), "adrenotools");
        vkTmp.mkdirs();
        nativeSetenv("RE2_VK_TEMP_DIR", vkTmp.getAbsolutePath());
        File mesaCache = new File(getCacheDir(), "mesa_cache");
        mesaCache.mkdirs();
        nativeSetenv("RE2_MESA_CACHE_DIR", mesaCache.getAbsolutePath());
        nativeSetenv("RE2_VK_DRIVERS_DIR", VulkanDriverManager.driversRoot(this).getAbsolutePath());
        String vkMode = (in != null && in.hasExtra("vk_driver")) ? in.getStringExtra("vk_driver") : null;
        String effectiveVkMode;
        /* Adreno-named imported package (Turnip/Qualcomm): native
         * gates it to Adreno GPUs and, on Mali, falls back to the
         * bundled PanVK chain offered below instead of handing a
         * Qualcomm driver to a Mali GPU. */
        boolean adrenoCustomSelection = false;
        boolean maliCustomSelection = false;
        if ("custom".equals(vkMode)) {
            String cn = in.getStringExtra("vk_name");
            String cl = in.getStringExtra("vk_lib");
            VulkanDriverManager.CustomDriver named =
                    new VulkanDriverManager.CustomDriver("", cn != null ? cn : "",
                            "", cl != null ? cl : "");
            adrenoCustomSelection = VulkanDriverManager.isAdrenoDriver(named);
            maliCustomSelection = VulkanDriverManager.isMaliDriver(named);
            effectiveVkMode = "custom";
            nativeSetenv("RE2_VK_DRIVER", "custom");
            nativeSetenv("RE2_VK_DRIVER_DIR", in.getStringExtra("vk_dir"));
            nativeSetenv("RE2_VK_DRIVER_LIB", in.getStringExtra("vk_lib"));
            nativeSetenv("RE2_VK_DRIVER_NAME", in.getStringExtra("vk_name"));
        } else if (vkMode != null) {
            effectiveVkMode = vkMode;
            nativeSetenv("RE2_VK_DRIVER", vkMode);
        } else {
            VulkanDriverManager.CustomDriver cd = VulkanDriverManager.findSelected(this, prefs);
            if (cd != null) {
                adrenoCustomSelection = VulkanDriverManager.isAdrenoDriver(cd);
                maliCustomSelection = VulkanDriverManager.isMaliDriver(cd);
                effectiveVkMode = "custom";
                nativeSetenv("RE2_VK_DRIVER", "custom");
                nativeSetenv("RE2_VK_DRIVER_DIR", cd.dirPath);
                nativeSetenv("RE2_VK_DRIVER_LIB", cd.libName);
                nativeSetenv("RE2_VK_DRIVER_NAME", cd.name);
            } else {
                effectiveVkMode = prefs.getString(VulkanDriverManager.PREF_DRIVER_MODE, "auto");
                nativeSetenv("RE2_VK_DRIVER", effectiveVkMode);
            }
        }
        /* Bundled PanVK drivers (6.0.4 definitive, owner order after
         * the proven 6.0.3 session): Auto on Mali resolves to the
         * bundled FristOneRR v4.0.1, with faux123 rc17 as automatic
         * fallback and System last; an imported driver still wins
         * Auto (it was installed deliberately) but its load/probe
         * failure now falls through FristOneRR -> rc17 -> System.
         * Explicit FristOneRR pins it (fallback rc17); explicit
         * rc17 pins the old default with no FristOneRR fallback
         * (choosing it usually means FristOneRR misbehaves there).
         * Extraction/verification failure never hands native a
         * half-extracted driver: FristOneRR extraction failure
         * falls to rc17, rc17 extraction failure to System, both
         * logged. A stale custom:<id> whose driver was deleted
         * normalizes to auto. Native still gates bundled drivers
         * to ARM/Mali vendor GPUs and reports the effective driver
         * + fallback in its summary log line. */
        VulkanDriverManager.CustomDriver bundledPrimary = null;
        VulkanDriverManager.CustomDriver bundledFallback = null;
        if (VulkanDriverManager.MODE_BUNDLED_FRIST.equals(effectiveVkMode)) {
            VulkanDriverManager.CustomDriver frist =
                    VulkanDriverManager.ensureBundledFristOneRR(this);
            VulkanDriverManager.CustomDriver rc17 =
                    VulkanDriverManager.ensureBundledPanVk(this);
            if (frist != null) {
                effectiveVkMode = "custom";
                nativeSetenv("RE2_VK_DRIVER", "custom");
                nativeSetenv("RE2_VK_DRIVER_DIR", frist.dirPath);
                nativeSetenv("RE2_VK_DRIVER_LIB", frist.libName);
                nativeSetenv("RE2_VK_DRIVER_NAME", frist.name);
                bundledFallback = rc17;
                Log.i("RE7Recomp", "[driver] effective driver selection: "
                        + frist.name + " (explicit; fallback="
                        + (rc17 != null ? rc17.name : "none") + ")");
            } else if (rc17 != null) {
                effectiveVkMode = "custom";
                nativeSetenv("RE2_VK_DRIVER", "custom");
                nativeSetenv("RE2_VK_DRIVER_DIR", rc17.dirPath);
                nativeSetenv("RE2_VK_DRIVER_LIB", rc17.libName);
                nativeSetenv("RE2_VK_DRIVER_NAME", rc17.name);
                Log.w("RE7Recomp", "[driver] bundled FristOneRR v4.0.1 extraction failed; fallback to "
                        + rc17.name);
            } else {
                Log.w("RE7Recomp", "[driver] bundled FristOneRR + rc17 extraction failed; falling back to system");
                effectiveVkMode = "system";
                nativeSetenv("RE2_VK_DRIVER", "system");
            }
        } else if (VulkanDriverManager.MODE_BUNDLED_FRIST370.equals(effectiveVkMode)) {
            /* Explicit TEST driver (2026-12-27): pre-Kraid
             * FristOneRR v3.7.0. Same direct-load path as
             * v4.0.1/rc17 (no Winlator wrapper). Fallback is
             * rc17, logged, never v4.0.1: a failed test must
             * not silently become a default-driver run. The
             * Mesa shader cache gets its own dir so binaries
             * compiled by the old compiler never mix with
             * Kraid-compiled ones from v4.0.1 (the DXVK
             * per-backend cache stays shared; its pipeline
             * cache is validated by driver UUID and the state
             * cache is driver-independent). */
            VulkanDriverManager.CustomDriver frist370 =
                    VulkanDriverManager.ensureBundledFrist370(this);
            VulkanDriverManager.CustomDriver rc17 =
                    VulkanDriverManager.ensureBundledPanVk(this);
            if (frist370 != null) {
                File mesa370 = new File(getCacheDir(), "mesa_cache_frist370");
                mesa370.mkdirs();
                nativeSetenv("RE2_MESA_CACHE_DIR", mesa370.getAbsolutePath());
                effectiveVkMode = "custom";
                nativeSetenv("RE2_VK_DRIVER", "custom");
                nativeSetenv("RE2_VK_DRIVER_DIR", frist370.dirPath);
                nativeSetenv("RE2_VK_DRIVER_LIB", frist370.libName);
                nativeSetenv("RE2_VK_DRIVER_NAME", frist370.name);
                bundledFallback = rc17;
                Log.i("RE7Recomp", "[driver] effective driver selection: "
                        + frist370.name + " (explicit TEST, pre-Kraid; fallback="
                        + (rc17 != null ? rc17.name : "none")
                        + "; mesa cache=mesa_cache_frist370)");
            } else if (rc17 != null) {
                effectiveVkMode = "custom";
                nativeSetenv("RE2_VK_DRIVER", "custom");
                nativeSetenv("RE2_VK_DRIVER_DIR", rc17.dirPath);
                nativeSetenv("RE2_VK_DRIVER_LIB", rc17.libName);
                nativeSetenv("RE2_VK_DRIVER_NAME", rc17.name);
                Log.w("RE7Recomp", "[driver] bundled FristOneRR v3.7.0 (teste) extraction failed; fallback to "
                        + rc17.name);
            } else {
                Log.w("RE7Recomp", "[driver] bundled FristOneRR v3.7.0 (teste) + rc17 extraction failed; falling back to system");
                effectiveVkMode = "system";
                nativeSetenv("RE2_VK_DRIVER", "system");
            }
        } else if (VulkanDriverManager.MODE_BUNDLED_RC17.equals(effectiveVkMode)) {
            VulkanDriverManager.CustomDriver rc17 =
                    VulkanDriverManager.ensureBundledPanVk(this);
            if (rc17 != null) {
                effectiveVkMode = "custom";
                nativeSetenv("RE2_VK_DRIVER", "custom");
                nativeSetenv("RE2_VK_DRIVER_DIR", rc17.dirPath);
                nativeSetenv("RE2_VK_DRIVER_LIB", rc17.libName);
                nativeSetenv("RE2_VK_DRIVER_NAME", rc17.name);
                Log.i("RE7Recomp", "[driver] effective driver selection: "
                        + rc17.name + " (explicit; no FristOneRR fallback)");
            } else {
                Log.w("RE7Recomp", "[driver] bundled faux123 rc17 extraction failed; falling back to system");
                effectiveVkMode = "system";
                nativeSetenv("RE2_VK_DRIVER", "system");
            }
        }
        if (!"auto".equals(effectiveVkMode) && !"system".equals(effectiveVkMode)
                && !"turnip".equals(effectiveVkMode) && !"custom".equals(effectiveVkMode)
                && !VulkanDriverManager.isAdrenoMode(effectiveVkMode)
                && !VulkanDriverManager.isMaliMode(effectiveVkMode)) {
            effectiveVkMode = "auto";
            nativeSetenv("RE2_VK_DRIVER", "auto");
        }
        /* Adreno selections (bundled Turnip v27/v26, import-only
         * Qualcomm slots, Adreno-named imports) also offer the
         * bundled PanVK chain: native uses it ONLY as the logged
         * fallback when the GPU is not Adreno (Mali), so a Mali
         * phone with an Adreno driver selected still boots on
         * FristOneRR > rc17 > System. On Adreno native ignores it.
         * The Mali Auto default itself is unchanged. */
        if ("auto".equals(effectiveVkMode)
                || VulkanDriverManager.isAdrenoMode(effectiveVkMode)
                || VulkanDriverManager.isMaliMode(effectiveVkMode)
                || adrenoCustomSelection || maliCustomSelection) {
            bundledPrimary = VulkanDriverManager.ensureBundledFristOneRR(this);
            bundledFallback = VulkanDriverManager.ensureBundledPanVk(this);
            Log.i("RE7Recomp", "[driver] " + effectiveVkMode + " selection: primary="
                    + (bundledPrimary != null ? bundledPrimary.name : "none")
                    + " fallback="
                    + (bundledFallback != null ? bundledFallback.name : "none")
                    + " (native chain on Mali: imported > primary > fallback > System)");
        }
        nativeSetenv("RE2_VK_BUNDLED_PANVK_DIR", bundledPrimary != null ? bundledPrimary.dirPath : "");
        nativeSetenv("RE2_VK_BUNDLED_PANVK_LIB", bundledPrimary != null ? bundledPrimary.libName : "");
        nativeSetenv("RE2_VK_BUNDLED_PANVK_NAME", bundledPrimary != null ? bundledPrimary.name : "");
        nativeSetenv("RE2_VK_FALLBACK_PANVK_DIR", bundledFallback != null ? bundledFallback.dirPath : "");
        nativeSetenv("RE2_VK_FALLBACK_PANVK_LIB", bundledFallback != null ? bundledFallback.libName : "");
        nativeSetenv("RE2_VK_FALLBACK_PANVK_NAME", bundledFallback != null ? bundledFallback.name : "");

        /* Internal render resolution scaling + optional letterboxed aspect ratio (Full / 16:9 / 16:10 / 4:3) */
        String resMode = (in != null && in.hasExtra("res_mode")) ? in.getStringExtra("res_mode") : prefs.getString(Launcher.PREF_RES, "720");
        int aspNum = 0, aspDen = 0;
        if ("16_9".equals(aspectMode)) { aspNum = 16; aspDen = 9; }
        else if ("16_10".equals(aspectMode)) { aspNum = 16; aspDen = 10; }
        else if ("4_3".equals(aspectMode)) { aspNum = 4; aspDen = 3; }
        boolean forceAspect = aspNum > 0;
        DisplayMetrics dm = new DisplayMetrics();
        getWindowManager().getDefaultDisplay().getRealMetrics(dm);
        int dispW = Math.max(dm.widthPixels, dm.heightPixels), dispH = Math.min(dm.widthPixels, dm.heightPixels);
        int viewW = dispW, viewH = dispH;
        if (forceAspect) {
            if (dispW * aspDen > dispH * aspNum) {
                viewH = dispH;
                viewW = Math.round((float) dispH * aspNum / (float) aspDen);
            } else if (dispW * aspDen < dispH * aspNum) {
                viewW = dispW;
                viewH = Math.round((float) dispW * aspDen / (float) aspNum);
            }
            RelativeLayout.LayoutParams slp = new RelativeLayout.LayoutParams(viewW, viewH);
            slp.addRule(RelativeLayout.CENTER_IN_PARENT);
            mSurface.setLayoutParams(slp);
        } else {
            mSurface.setLayoutParams(new RelativeLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));
        }

        if (!"native".equals(resMode) || forceAspect) {
            int maxW = "360".equals(resMode) ? 640 : "540".equals(resMode) ? 960 : "900".equals(resMode) ? 1600 : "1080".equals(resMode) ? 1920 : "native".equals(resMode) ? viewW : 1280;
            if ("4_3".equals(aspectMode) && !"native".equals(resMode)) {
                maxW = "360".equals(resMode) ? 640 : "540".equals(resMode) ? 800 : "900".equals(resMode) ? 1200 : "1080".equals(resMode) ? 1440 : 960;
            }
            int sw = Math.min(viewW, maxW);
            sw = Math.max(640, (sw / 4) * 4);
            /* Floor 240 (was 360): the 360 step is 640 wide, so full
             * aspect on a 2400x1080 phone is 640x288; a 360 floor
             * would stretch it. Existing steps are unaffected on
             * normal aspects (540 full = 960x432 already > 360). */
            int sh = Math.max(240, Math.round((float) sw * viewH / viewW / 4f) * 4);
            if ("16_9".equals(aspectMode)) {
                if (sw == 1920) sh = 1080;
                else if (sw == 1600) sh = 900;
                else if (sw == 1280) sh = 720;
                else if (sw == 960) sh = 540;
                else if (sw == 640) sh = 360;
            } else if ("16_10".equals(aspectMode)) {
                if (sw == 1920) sh = 1200;
                else if (sw == 1600) sh = 1000;
                else if (sw == 1280) sh = 800;
                else if (sw == 960) sh = 600;
                else if (sw == 640) sh = 400;
            } else if ("4_3".equals(aspectMode)) {
                if (sw == 1440) sh = 1080;
                else if (sw == 1200) sh = 900;
                else if (sw == 960) sh = 720;
                else if (sw == 800) sh = 600;
                else if (sw == 640) sh = 480;
            }
            Log.i("RE7Recomp", "render surface " + sw + "x" + sh + " aspect=" + aspectMode + " view=" + viewW + "x" + viewH + " (display " + dispW + "x" + dispH + ")");
            mSurface.getHolder().setFixedSize(sw, sh);
            nativeSetenv("W64_RENDER_SIZE", sw + "x" + sh);
        }
    }


    /* Black screen during boot looks like a hang: show title, spinner/bar,
     * current boot status and elapsed time until the first DXGI present.
     * Polls nativeGetBootStage() (atomic reads) on the UI thread; the JIT
     * precompile X/Y comes from jit_cache/precompile_all.progress when that
     * file is fresh from this session and incomplete. The overlay is not
     * clickable/focusable, so surface input and focus are untouched. */
    private void showLoadingOverlay() {
        if (mLayout == null || loadingOverlay != null) return;
        float d = getResources().getDisplayMetrics().density;
        loadingOverlay = new LinearLayout(this);
        loadingOverlay.setOrientation(LinearLayout.VERTICAL);
        loadingOverlay.setGravity(Gravity.CENTER);
        loadingOverlay.setBackgroundColor(Color.BLACK);
        loadingOverlay.setClickable(false);
        loadingOverlay.setFocusable(false);
        TextView title = new TextView(this);
        title.setText(R.string.app_name);
        title.setTextColor(Color.WHITE);
        title.setTextSize(28);
        title.setGravity(Gravity.CENTER);
        loadingOverlay.addView(title);
        loadingBar = new ProgressBar(this, null, android.R.attr.progressBarStyleHorizontal);
        loadingBar.setIndeterminate(true);
        LinearLayout.LayoutParams barLp = new LinearLayout.LayoutParams(
                (int) (420 * d), ViewGroup.LayoutParams.WRAP_CONTENT);
        barLp.topMargin = (int) (24 * d);
        loadingOverlay.addView(loadingBar, barLp);
        loadingStatus = new TextView(this);
        loadingStatus.setText(R.string.loading_starting);
        loadingStatus.setTextColor(Color.LTGRAY);
        loadingStatus.setTextSize(16);
        loadingStatus.setGravity(Gravity.CENTER);
        LinearLayout.LayoutParams stLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        stLp.topMargin = (int) (16 * d);
        loadingOverlay.addView(loadingStatus, stLp);
        loadingElapsed = new TextView(this);
        loadingElapsed.setTextColor(Color.GRAY);
        loadingElapsed.setTextSize(14);
        loadingElapsed.setGravity(Gravity.CENTER);
        LinearLayout.LayoutParams elLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        elLp.topMargin = (int) (8 * d);
        loadingOverlay.addView(loadingElapsed, elLp);
        mLayout.addView(loadingOverlay,
                new RelativeLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));
        loadingStartMs = android.os.SystemClock.uptimeMillis();
        try { loadingProgressFile = new File(Launcher.jitCacheDir(this), "precompile_all.progress"); }
        catch (Throwable ignored) { loadingProgressFile = null; }
        loadingHandler = new android.os.Handler(android.os.Looper.getMainLooper());
        loadingHandler.postDelayed(this::pollLoadingOverlay, 250);
    }

    private boolean waitActive() {
        return waitForPrecompile && !waitReleased;
    }

    /* Arm (or clean up after) the opt-in precompile wait. Returns true
     * only when the overlay will actually hold entry; every failure
     * path returns false and the game starts normally. */
    private boolean configurePrecompileWait(boolean wait, boolean compatBlocked) {
        try {
            waitHoldFile = new File(Launcher.jitCacheDir(this), "precompile_wait.hold");
        } catch (Throwable ignored) {
            waitHoldFile = null;
        }
        if (!wait) {
            deleteWaitHoldFile();
            if (compatBlocked) {
                Log.w("RE7Recomp", "[wait] requested but JIT Compat forces precompile off; entering game");
                Toast.makeText(this, R.string.loading_wait_failed, Toast.LENGTH_LONG).show();
            }
            return false;
        }
        if (loadingOverlay == null) {
            Log.w("RE7Recomp", "[wait] requested but no loading overlay; entering game");
            deleteWaitHoldFile();
            Toast.makeText(this, R.string.loading_wait_failed, Toast.LENGTH_LONG).show();
            return false;
        }
        waitForPrecompile = true;
        waitReleased = false;
        waitStartMs = android.os.SystemClock.uptimeMillis();
        waitStartWallMs = System.currentTimeMillis();
        // 0 = initial grace not armed yet; pollLoadingOverlay arms it
        // at boot stage >= 3 (or fresh progress sets it, switching the
        // limit to WAIT_STALL_MS). Counting from here would charge the
        // Vulkan/mapping/JIT-cache load against the sweep's grace.
        waitLastProgressChangeMs = 0;
        waitLastProgressMtime = 0;
        waitLastProcessed = -1;
        waitSawFreshProgress = false;
        try {
            File jitDir = Launcher.jitCacheDir(this);
            jitDir.mkdirs();
            // A leftover cancel file would stop the very sweep the
            // user asked to wait for; the wait toggle already clears
            // it in the Launcher, this is the defensive second clear.
            File cancel = new File(jitDir, "precompile_all.cancel");
            if (cancel.exists()) cancel.delete();
            if (waitHoldFile != null && !waitHoldFile.exists()) {
                waitHoldFile.createNewFile();
            }
        } catch (Throwable ignored) { }
        float d = getResources().getDisplayMetrics().density;
        // Consume touches so the touch pad behind the overlay cannot
        // drive the game while entry is held.
        loadingOverlay.setClickable(true);
        loadingWaitDetail = new TextView(this);
        loadingWaitDetail.setText(R.string.loading_wait_hint);
        loadingWaitDetail.setTextColor(Color.LTGRAY);
        loadingWaitDetail.setTextSize(14);
        loadingWaitDetail.setGravity(Gravity.CENTER);
        LinearLayout.LayoutParams detailLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        detailLp.gravity = Gravity.CENTER_HORIZONTAL;
        detailLp.topMargin = (int) (12 * d);
        detailLp.leftMargin = (int) (32 * d);
        detailLp.rightMargin = (int) (32 * d);
        loadingOverlay.addView(loadingWaitDetail, detailLp);
        loadingWaitSkipBtn = new Button(this);
        loadingWaitSkipBtn.setText(R.string.loading_wait_skip);
        loadingWaitSkipBtn.setTextColor(Color.WHITE);
        loadingWaitSkipBtn.setAllCaps(false);
        loadingWaitSkipBtn.setBackgroundColor(Color.rgb(38, 44, 38));
        loadingWaitSkipBtn.setPadding((int) (20 * d), (int) (10 * d),
                (int) (20 * d), (int) (10 * d));
        loadingWaitSkipBtn.setOnClickListener(v -> releaseWait("skip", 0));
        LinearLayout.LayoutParams skipLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        skipLp.gravity = Gravity.CENTER_HORIZONTAL;
        skipLp.topMargin = (int) (20 * d);
        loadingOverlay.addView(loadingWaitSkipBtn, skipLp);
        Log.i("RE7Recomp", "[wait] holding entry until full precompile completes");
        return true;
    }

    private void deleteWaitHoldFile() {
        try {
            if (waitHoldFile != null && waitHoldFile.exists()) waitHoldFile.delete();
        } catch (Throwable ignored) { }
    }

    /* Release the hold exactly once. The sweep is never cancelled by
     * releasing: deleting the hold file only drops it back to its
     * normal half duty while gameplay runs, and its checkpoint stays
     * valid for the next launch either way. If the first present has
     * not happened yet the overlay stays as the normal loading screen
     * and the regular poll removes it at stage >= 100. */
    private void releaseWait(String reason, int toastRes) {
        if (!waitActive()) return;
        waitReleased = true;
        deleteWaitHoldFile();
        long waitedS = (android.os.SystemClock.uptimeMillis() - waitStartMs) / 1000;
        Log.i("RE7Recomp", "[wait] released reason=" + reason
                + " waited_s=" + waitedS
                + " last_processed=" + waitLastProcessed);
        if (toastRes != 0) {
            Toast.makeText(this, toastRes, Toast.LENGTH_LONG).show();
        }
        if (loadingWaitDetail != null) loadingWaitDetail.setVisibility(View.GONE);
        if (loadingWaitSkipBtn != null) loadingWaitSkipBtn.setVisibility(View.GONE);
        if (loadingOverlay != null) loadingOverlay.setClickable(false);
        if (lastBootStage >= 100) hideLoadingOverlay();
    }

    private static String formatWaitDuration(long totalS) {
        if (totalS >= 3600) {
            return String.format(java.util.Locale.US, "%d:%02d:%02d",
                    totalS / 3600, (totalS % 3600) / 60, totalS % 60);
        }
        return String.format(java.util.Locale.US, "%d:%02d",
                totalS / 60, totalS % 60);
    }

    private void updateLoadingStatus(int stage) {
        long[] jit = readJitProgress();
        if (jit != null) {
            loadingStatus.setText(getString(R.string.loading_jit, jit[0], jit[1]));
            if (loadingBar.isIndeterminate()) {
                loadingBar.setIndeterminate(false);
                loadingBar.setMax(1000);
            }
            loadingBar.setProgress((int) (jit[1] > 0 ? jit[0] * 1000 / jit[1] : 0));
        } else {
            if (!loadingBar.isIndeterminate()) loadingBar.setIndeterminate(true);
            int res = stage >= 3 ? R.string.loading_game
                    : stage == 2 ? R.string.loading_mapping
                    : stage == 1 ? R.string.loading_vulkan
                    : R.string.loading_starting;
            loadingStatus.setText(res);
        }
    }

    private void pollLoadingOverlay() {
        if (loadingOverlay == null) return;
        int stage = 0;
        try { stage = nativeGetBootStage(); } catch (Throwable ignored) { }
        lastBootStage = stage;
        long nowMs = android.os.SystemClock.uptimeMillis();
        long elapsedS = (nowMs - loadingStartMs) / 1000;
        if (loadingElapsed != null) {
            loadingElapsed.setText(getString(R.string.loading_elapsed,
                    formatWaitDuration(elapsedS)));
        }
        if (waitActive()) {
            JitProgress jp = readJitProgressDetailed();
            if (jp != null && "all_pdata".equals(jp.mode)) {
                if (jp.mtime != waitLastProgressMtime
                        || jp.processed != waitLastProcessed) {
                    waitLastProgressMtime = jp.mtime;
                    waitLastProcessed = jp.processed;
                    waitLastProgressChangeMs = nowMs;
                    waitSawFreshProgress = true;
                }
                if ("complete".equals(jp.tag) && jp.processed >= jp.entries) {
                    releaseWait("complete", R.string.loading_wait_complete);
                } else if ("end".equals(jp.tag)) {
                    // Sweep stopped incomplete (cancelled elsewhere,
                    // cache full/write failure, checkpoint failure):
                    // enter with a warning, checkpoint resumes later.
                    releaseWait("sweep_end", R.string.loading_wait_failed);
                } else if (loadingStatus != null && loadingBar != null) {
                    if ("verify".equals(jp.phase)) {
                        // Display processed sits at entries/100% while
                        // the prefix is re-examined; that is not done
                        // until tag=complete, so show activity instead
                        // of a full bar.
                        loadingStatus.setText(R.string.loading_wait_verify);
                        if (loadingWaitDetail != null) {
                            loadingWaitDetail.setText(getString(
                                    R.string.loading_jit, jp.processed, jp.entries));
                        }
                        if (!loadingBar.isIndeterminate()) {
                            loadingBar.setIndeterminate(true);
                        }
                    } else {
                        loadingStatus.setText(getString(
                                R.string.loading_jit, jp.processed, jp.entries));
                        if (loadingWaitDetail != null) {
                            long pct = jp.entries > 0
                                    ? jp.processed * 100 / jp.entries : 0;
                            String eta = jp.etaS > 0
                                    ? formatWaitDuration(jp.etaS)
                                    : getString(R.string.loading_wait_eta_unknown);
                            loadingWaitDetail.setText(getString(
                                    R.string.loading_wait_detail, pct, eta));
                        }
                        if (loadingBar.isIndeterminate()) {
                            loadingBar.setIndeterminate(false);
                            loadingBar.setMax(1000);
                        }
                        loadingBar.setProgress((int) (jp.entries > 0
                                ? jp.processed * 1000 / jp.entries : 0));
                    }
                }
            } else if (loadingStatus != null && loadingBar != null) {
                // No fresh sweep progress yet (JIT still loading its
                // cache / spawn gate): keep the normal boot status,
                // the hint + skip button below explain the hold.
                updateLoadingStatus(stage);
            }
            if (waitActive() && activityResumed) {
                // Anti-soft-lock: a sweep that never starts (no cache,
                // no .pdata, spawn failure) or stops reporting must
                // not hold the user forever. The skip button is always
                // available well before these limits. The initial
                // grace arms at stage >= 3 (load done, sweep spawned),
                // not at onCreate, and only while resumed, so neither
                // cache-load time nor background time counts against it.
                if (!waitSawFreshProgress
                        && waitLastProgressChangeMs == 0 && stage >= 3) {
                    waitLastProgressChangeMs = nowMs;
                }
                long limitMs = waitSawFreshProgress
                        ? WAIT_STALL_MS : WAIT_INITIAL_GRACE_MS;
                if (waitLastProgressChangeMs != 0
                        && nowMs - waitLastProgressChangeMs > limitMs) {
                    releaseWait(waitSawFreshProgress ? "stall" : "no_progress",
                            R.string.loading_wait_failed);
                }
            }
            if (loadingOverlay == null) return; // released + hidden above
            if (waitActive()) {
                if (loadingHandler != null) {
                    loadingHandler.postDelayed(this::pollLoadingOverlay, 250);
                }
                return;
            }
            // Released during this poll before the first present:
            // fall through to the normal loading behavior below.
        }
        if (stage >= 100) { hideLoadingOverlay(); return; }
        if (loadingStatus != null && loadingBar != null) {
            updateLoadingStatus(stage);
        }
        if (loadingHandler != null) loadingHandler.postDelayed(this::pollLoadingOverlay, 250);
    }

    /* Parsed precompile_all.progress for the wait gate. Only a file
     * written this session counts: a stale tag=complete from a previous
     * session must not release the hold before the native sweep has
     * re-verified it (it rewrites the file when already complete). */
    private static class JitProgress {
        long processed = -1;
        long entries = -1;
        long etaS = 0;
        long mtime = 0;
        String mode = "";
        String phase = "";
        String tag = "";
    }

    private JitProgress readJitProgressDetailed() {
        File f = loadingProgressFile;
        if (f == null) return null;
        try {
            if (!f.isFile()) return null;
            long mtime = f.lastModified();
            if (mtime < waitStartWallMs - 5000) return null;
            String line;
            try (BufferedReader br = new BufferedReader(new FileReader(f))) {
                line = br.readLine();
            }
            if (line == null) return null;
            JitProgress jp = new JitProgress();
            jp.mtime = mtime;
            for (String tok : line.split(" ")) {
                int eq = tok.indexOf('=');
                if (eq <= 0) continue;
                String key = tok.substring(0, eq);
                String val = tok.substring(eq + 1);
                try {
                    switch (key) {
                        case "processed": jp.processed = Long.parseLong(val); break;
                        case "entries": jp.entries = Long.parseLong(val); break;
                        case "eta_s": jp.etaS = Long.parseLong(val); break;
                        case "mode": jp.mode = val; break;
                        case "phase": jp.phase = val; break;
                        case "tag": jp.tag = val; break;
                        default: break;
                    }
                } catch (NumberFormatException ignored) { }
            }
            if (jp.processed < 0 || jp.entries <= 0) return null;
            return jp;
        } catch (Throwable ignored) {
            return null;
        }
    }

    /* Fresh (this session) incomplete precompile progress, or null. A stale
     * file from a previous session must not claim JIT work that is not
     * running now, and a complete sweep is not boot status. */
    private long[] readJitProgress() {
        File f = loadingProgressFile;
        if (f == null) return null;
        try {
            long ageMs = System.currentTimeMillis() - f.lastModified();
            if (!f.isFile() || ageMs < -5000 || ageMs > 60000) return null;
            String line;
            try (BufferedReader br = new BufferedReader(new FileReader(f))) {
                line = br.readLine();
            }
            if (line == null) return null;
            long processed = -1, entries = -1;
            for (String tok : line.split(" ")) {
                if (tok.startsWith("processed=")) processed = Long.parseLong(tok.substring(10));
                else if (tok.startsWith("entries=")) entries = Long.parseLong(tok.substring(8));
            }
            if (processed < 0 || entries <= 0 || processed >= entries) return null;
            return new long[] { processed, entries };
        } catch (Throwable ignored) {
            return null;
        }
    }

    private void hideLoadingOverlay() {
        if (loadingHandler != null) {
            loadingHandler.removeCallbacksAndMessages(null);
            loadingHandler = null;
        }
        if (loadingOverlay != null) {
            if (mLayout != null) mLayout.removeView(loadingOverlay);
            loadingOverlay.setVisibility(View.GONE);
            loadingOverlay = null;
            loadingStatus = null;
            loadingElapsed = null;
            loadingBar = null;
            loadingWaitDetail = null;
            loadingWaitSkipBtn = null;
            deleteWaitHoldFile();
            Log.i("RE7Recomp", "loading overlay removed (first present)");
        }
    }

    /* Back: 1st press = ESC to the game (pause menu); 2nd press within 2 s
     * closes the game. Before this, BACK was consumed as ESC forever and
     * there was no way out (gesture back included: it arrives via
     * onBackPressed, not as a key event). exitToLauncher() reopens the
     * Launcher, then finish() runs SDL onDestroy -> nativeQuit and our
     * onDestroy syncs caches before killing the :game process. */
    private void handleBack() {
        long now = android.os.SystemClock.uptimeMillis();
        /* One physical press can surface through more than one path
         * (dispatchKeyEvent + OnBackInvokedCallback); collapse duplicates
         * so a single press never counts as the double press. */
        if (now - lastBackHandledMs < 300) return;
        lastBackHandledMs = now;
        if (waitActive()) {
            // Back while held = cancel the wait and enter, not ESC
            // into a game the user cannot see yet.
            releaseWait("back", 0);
            return;
        }
        if (now - lastBackMs <= 2000) {
            Log.i("RE7Recomp", "back pressed twice: exiting to launcher");
            exitToLauncher();
            return;
        }
        lastBackMs = now;
        nativeKey(0x1B /* VK_ESCAPE */, true);
        nativeKey(0x1B /* VK_ESCAPE */, false);
        Toast.makeText(this, R.string.back_again_to_close, Toast.LENGTH_SHORT).show();
    }


    /* Shared exit path for double-back and the Quick Settings drawer.
     * Start the Launcher (main process) before finish(): onDestroy then
     * syncs JIT/pipeline caches and kills only this :game process, so the
     * freshly started Launcher survives. CLEAR_TOP/SINGLE_TOP reuses the
     * existing Launcher instead of stacking a second copy. */
    private static final int EXPORT_LOG_REQ = 4711;

    /* Quick Menu export: same runtime.log the Launcher exports, via the
     * system document picker so no storage permission is needed. */
    void exportLogFromGame() {
        String ts = new java.text.SimpleDateFormat("yyyyMMdd-HHmmss", java.util.Locale.US)
                .format(new java.util.Date());
        Intent i = new Intent(Intent.ACTION_CREATE_DOCUMENT);
        i.addCategory(Intent.CATEGORY_OPENABLE);
        i.setType("text/plain");
        i.putExtra(Intent.EXTRA_TITLE, "re7-log-" + ts + ".txt");
        try {
            startActivityForResult(i, EXPORT_LOG_REQ);
        } catch (Throwable t) {
            Toast.makeText(this, getString(R.string.quick_log_export_failed,
                    String.valueOf(t.getMessage())), Toast.LENGTH_SHORT).show();
        }
    }

    private boolean screenshotInFlight;

    /* Quick Menu screenshot: PixelCopy of the SDL SurfaceView only --
     * the PadView overlay/HUD are separate Views and never enter the
     * bitmap, and the surface/swapchain are not resized or touched.
     * Saved via MediaStore to Pictures/RE7Recomp (minSdk 29, so
     * RELATIVE_PATH/IS_PENDING need no storage permission). PNG
     * encode + insert run off the UI thread; toast reports the
     * result either way. One capture at a time (double-tap guard). */
    void captureScreenshot() {
        if (screenshotInFlight) return;
        if (mSurface == null || mSurface.getWidth() <= 0 || mSurface.getHeight() <= 0) {
            Toast.makeText(this, getString(R.string.quick_screenshot_failed,
                    "surface"), Toast.LENGTH_SHORT).show();
            return;
        }
        screenshotInFlight = true;
        final android.graphics.Bitmap bmp;
        try {
            bmp = android.graphics.Bitmap.createBitmap(
                    mSurface.getWidth(), mSurface.getHeight(),
                    android.graphics.Bitmap.Config.ARGB_8888);
        } catch (Throwable t) {
            screenshotInFlight = false;
            Toast.makeText(this, getString(R.string.quick_screenshot_failed,
                    String.valueOf(t.getMessage())), Toast.LENGTH_SHORT).show();
            return;
        }
        try {
            android.view.PixelCopy.request(mSurface, bmp, result -> {
                if (result != android.view.PixelCopy.SUCCESS) {
                    screenshotInFlight = false;
                    bmp.recycle();
                    Toast.makeText(this, getString(
                            R.string.quick_screenshot_failed,
                            "PixelCopy " + result), Toast.LENGTH_SHORT).show();
                    return;
                }
                new Thread(() -> saveScreenshot(bmp), "quick-screenshot").start();
            }, new android.os.Handler(android.os.Looper.getMainLooper()));
        } catch (Throwable t) {
            screenshotInFlight = false;
            bmp.recycle();
            Toast.makeText(this, getString(R.string.quick_screenshot_failed,
                    String.valueOf(t.getMessage())), Toast.LENGTH_SHORT).show();
        }
    }

    private void saveScreenshot(android.graphics.Bitmap bmp) {
        String name = "re7-" + new java.text.SimpleDateFormat(
                "yyyyMMdd-HHmmss", java.util.Locale.US).format(new java.util.Date())
                + ".png";
        android.net.Uri uri = null;
        try {
            android.content.ContentValues cv = new android.content.ContentValues();
            cv.put(android.provider.MediaStore.Images.Media.DISPLAY_NAME, name);
            cv.put(android.provider.MediaStore.Images.Media.MIME_TYPE, "image/png");
            cv.put(android.provider.MediaStore.Images.Media.RELATIVE_PATH,
                    "Pictures/RE7Recomp");
            cv.put(android.provider.MediaStore.Images.Media.IS_PENDING, 1);
            uri = getContentResolver().insert(
                    android.provider.MediaStore.Images.Media.EXTERNAL_CONTENT_URI, cv);
            if (uri == null) throw new java.io.IOException("MediaStore insert null");
            try (java.io.OutputStream os = getContentResolver().openOutputStream(uri)) {
                if (os == null || !bmp.compress(
                        android.graphics.Bitmap.CompressFormat.PNG, 100, os)) {
                    throw new java.io.IOException("PNG encode failed");
                }
            }
            cv.clear();
            cv.put(android.provider.MediaStore.Images.Media.IS_PENDING, 0);
            getContentResolver().update(uri, cv, null, null);
            runOnUiThread(() -> Toast.makeText(this, getString(
                    R.string.quick_screenshot_saved,
                    "Pictures/RE7Recomp/" + name), Toast.LENGTH_LONG).show());
        } catch (Throwable t) {
            if (uri != null) {
                try { getContentResolver().delete(uri, null, null); }
                catch (Throwable ignored) { }
            }
            Log.w("RE7Recomp", "screenshot save failed: " + t);
            runOnUiThread(() -> Toast.makeText(this, getString(
                    R.string.quick_screenshot_failed,
                    String.valueOf(t.getMessage())), Toast.LENGTH_SHORT).show());
        } finally {
            bmp.recycle();
            runOnUiThread(() -> screenshotInFlight = false);
        }
    }

    private volatile boolean quickBackupRunning;

    /* Quick Menu (Energia): same AutoBackup path/prefs the Launcher
     * uses, on a background thread; dedup makes an unchanged save a
     * no-op. Runs in the :game process while the Launcher (main
     * process) is not open, so the per-process AutoBackup lock is
     * not contended in normal flow. */
    void backupSaveFromGame() {
        if (quickBackupRunning) {
            Toast.makeText(this, R.string.qm_backup_busy,
                    Toast.LENGTH_SHORT).show();
            return;
        }
        quickBackupRunning = true;
        Toast.makeText(this, R.string.qm_backup_busy,
                Toast.LENGTH_SHORT).show();
        new Thread(() -> {
            try {
                SharedPreferences p = getSharedPreferences(
                        Launcher.PREFS, MODE_PRIVATE);
                String last = p.getString(Launcher.PREF_AUTO_BACKUP_LAST, "");
                int cut = last.indexOf(" (");
                AutoBackup.Result r = AutoBackup.run(
                        Launcher.backupDir(this), Launcher.saveDir(this),
                        new File(Launcher.userDir(this), "steam_saves"),
                        Launcher.userDir(this), "quick-menu",
                        "v" + BuildConfig.VERSION_NAME + " ("
                                + BuildConfig.VERSION_CODE + ")",
                        p.getString(Launcher.PREF_AUTO_BACKUP_FP, ""),
                        cut > 0 ? last.substring(0, cut) : last, null,
                        false);
                p.edit().putLong(Launcher.PREF_AUTO_BACKUP_AT,
                        System.currentTimeMillis()).apply();
                final int msg;
                if (r.kind == AutoBackup.Kind.DONE) {
                    SharedPreferences.Editor e = p.edit().putString(
                            Launcher.PREF_AUTO_BACKUP_LAST,
                            r.file.getName() + " (" + (r.bytes >> 20)
                                    + " MiB)");
                    if (!r.fingerprint.isEmpty())
                        e.putString(Launcher.PREF_AUTO_BACKUP_FP,
                                r.fingerprint);
                    e.apply();
                    msg = R.string.qm_backup_done;
                } else if (r.kind == AutoBackup.Kind.SKIPPED_UNCHANGED
                        || r.kind == AutoBackup.Kind.SKIPPED_EMPTY) {
                    msg = R.string.qm_backup_unchanged;
                } else {
                    msg = R.string.qm_backup_failed;
                }
                runOnUiThread(() -> Toast.makeText(this, msg,
                        Toast.LENGTH_LONG).show());
            } catch (Throwable t) {
                Log.w("RE7Recomp", "quick backup failed: " + t);
                runOnUiThread(() -> Toast.makeText(this,
                        R.string.qm_backup_failed,
                        Toast.LENGTH_LONG).show());
            } finally {
                quickBackupRunning = false;
            }
        }, "quick-backup").start();
    }

    @Override protected void onActivityResult(int requestCode, int resultCode, Intent data) {
        /* Same guard as Launcher: the document picker can return a
         * null Intent or one with null extras, which NPEs inside
         * framework result delivery on this Xiaomi build
         * (ActivityThread deliverResultsIfNeeded, Bundle.getString on
         * null, seen in the 2026-12-16 logs). The framework catches
         * and logs it and may do so before this callback, so this
         * cannot promise to silence that line; normalize before super
         * so SDLActivity/our reads never see null data/extras. A
         * normalized empty Intent has getData() == null, so the
         * cancel path below is unchanged. */
        data = Launcher.normalizeIntent(data);
        super.onActivityResult(requestCode, resultCode, data);
        Log.i("RE7Recomp", "[npe-guard] Re7Activity.onActivityResult req=" + requestCode
                + " res=" + resultCode + " data=" + (data.getData() != null ? "uri" : "empty")
                + " extras=" + Launcher.extrasState(data));
        if (requestCode != EXPORT_LOG_REQ || resultCode != RESULT_OK
                || data == null || data.getData() == null) return;
        final android.net.Uri uri = data.getData();
        new Thread(() -> {
            try {
                File log = new File(Launcher.userDir(this), "runtime.log");
                byte[] bytes = new byte[0];
                if (log.isFile()) {
                    long len = log.length();
                    long start = Math.max(0L, len - 2L * 1024L * 1024L);
                    try (java.io.RandomAccessFile raf = new java.io.RandomAccessFile(log, "r")) {
                        raf.seek(start);
                        bytes = new byte[(int) (len - start)];
                        raf.readFully(bytes);
                    }
                }
                try (java.io.OutputStream os = getContentResolver().openOutputStream(uri)) {
                    if (os != null) os.write(bytes);
                }
            } catch (Throwable t) {
                Log.w("RE7Recomp", "quick menu log export failed: " + t);
            }
        }, "quick-log-export").start();
    }

    @Override protected void onRestoreInstanceState(Bundle savedInstanceState) {
        if (savedInstanceState == null) return;
        super.onRestoreInstanceState(savedInstanceState);
    }

    @Override protected void onSaveInstanceState(Bundle outState) {
        if (outState == null) return;
        super.onSaveInstanceState(outState);
    }

    @Override protected void onNewIntent(Intent intent) {
        /* singleTask relaunch: keep getIntent() current and
         * normalized instead of the stale first-launch intent. */
        Intent normalized = Launcher.normalizeIntent(intent);
        super.onNewIntent(normalized);
        setIntent(normalized);
    }

    void exitToLauncher() {
        if (exitToLauncherStarted || isFinishing()) return;
        exitToLauncherStarted = true;
        try {
            Intent i = new Intent(this, Launcher.class);
            i.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK
                    | Intent.FLAG_ACTIVITY_CLEAR_TOP
                    | Intent.FLAG_ACTIVITY_SINGLE_TOP);
            startActivity(i);
        } catch (Throwable t) {
            Log.w("RE7Recomp", "exitToLauncher: could not start Launcher: " + t);
        }
        finish();
    }

    @Override public void onBackPressed() {
        handleBack();
    }

    /* Key whose Quick Menu press closed the menu: its repeats/UP are
     * swallowed so holding B/X/A cannot leak into the game. */
    private int quickMenuSwallowKey = -1;

    @Override public boolean dispatchKeyEvent(KeyEvent event) {
        int kc = event.getKeyCode();
        if (quickMenuSwallowKey == kc) {
            if (event.getAction() == KeyEvent.ACTION_UP
                    || (event.getAction() == KeyEvent.ACTION_DOWN
                        && event.getRepeatCount() == 0)) {
                quickMenuSwallowKey = -1;
                if (event.getAction() == KeyEvent.ACTION_UP) return true;
            } else {
                return true;
            }
        }
        /* Quick Menu open: D-Pad/analog buttons navigate the panel and
         * nothing reaches the game (overlay only; the SDL surface and
         * its lifecycle are untouched). Volume keys still pass.
         * Only D-Pad directions may auto-repeat: a held A would
         * otherwise re-activate rows (and confirm the exit row). */
        if (padView != null && padView.isQuickMenuOpen()
                && kc != KeyEvent.KEYCODE_VOLUME_UP
                && kc != KeyEvent.KEYCODE_VOLUME_DOWN
                && kc != KeyEvent.KEYCODE_VOLUME_MUTE) {
            if (event.getAction() == KeyEvent.ACTION_DOWN
                    && (event.getRepeatCount() == 0
                        || kc == KeyEvent.KEYCODE_DPAD_UP
                        || kc == KeyEvent.KEYCODE_DPAD_DOWN
                        || kc == KeyEvent.KEYCODE_DPAD_LEFT
                        || kc == KeyEvent.KEYCODE_DPAD_RIGHT)) {
                padView.handleNavKey(kc);
                if (!padView.isQuickMenuOpen())
                    quickMenuSwallowKey = kc;
            }
            return true;
        }
        if (kc == KeyEvent.KEYCODE_BACK) {
            if (event.getAction() == KeyEvent.ACTION_DOWN && event.getRepeatCount() == 0) {
                int src = event.getSource();
                boolean fromPad = (src & InputDevice.SOURCE_GAMEPAD) == InputDevice.SOURCE_GAMEPAD
                        || (src & InputDevice.SOURCE_JOYSTICK) == InputDevice.SOURCE_JOYSTICK;
                if (fromPad) {
                    if (waitActive()) {
                        // Pad cancel while held = cancel the wait.
                        releaseWait("pad_back", 0);
                        return true;
                    }
                    /* Some Bluetooth/Xbox pads report B/back as KEYCODE_BACK:
                     * that is the game's cancel button, never an exit. ESC
                     * only, and it must not arm the double-press close. */
                    nativeKey(0x1B /* VK_ESCAPE */, true);
                    nativeKey(0x1B /* VK_ESCAPE */, false);
                } else {
                    handleBack();
                }
            }
            return true;
        }
        if (waitActive()) {
            int src = event.getSource();
            if ((src & InputDevice.SOURCE_GAMEPAD) == InputDevice.SOURCE_GAMEPAD
                    || (src & InputDevice.SOURCE_JOYSTICK) == InputDevice.SOURCE_JOYSTICK) {
                return true; // held: pad input must not drive the unseen game
            }
        }
        if ("auto".equals(touchMode) && padView != null && event.getDeviceId() > 0
                && kc != KeyEvent.KEYCODE_VOLUME_UP && kc != KeyEvent.KEYCODE_VOLUME_DOWN && kc != KeyEvent.KEYCODE_VOLUME_MUTE) {
            InputDevice d = event.getDevice();
            if (d != null && ((d.getSources() & InputDevice.SOURCE_GAMEPAD) == InputDevice.SOURCE_GAMEPAD
                    || (d.getSources() & InputDevice.SOURCE_JOYSTICK) == InputDevice.SOURCE_JOYSTICK)) {
                padView.hideForGamepad();
            }
        }
        return super.dispatchKeyEvent(event);
    }

    @Override public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        if (hasFocus && mSurface != null) {
            mSurface.requestFocus();
            if (padView != null && PadView.hasHardwareMouse()) {
                mSurface.post(() -> padView.ensureMouseCapture());
            }
        }
    }

    @Override public boolean dispatchGenericMotionEvent(MotionEvent event) {
        int src = event.getSource();
        /* Mouse hover/scroll must not drive the game behind the menu
         * either (clicks still arrive as touch events on PadView). */
        if (padView != null && padView.isQuickMenuOpen()
                && ((src & InputDevice.SOURCE_MOUSE) == InputDevice.SOURCE_MOUSE
                    || (src & InputDevice.SOURCE_MOUSE_RELATIVE)
                        == InputDevice.SOURCE_MOUSE_RELATIVE)
                && (src & InputDevice.SOURCE_GAMEPAD)
                        != InputDevice.SOURCE_GAMEPAD
                && (src & InputDevice.SOURCE_JOYSTICK)
                        != InputDevice.SOURCE_JOYSTICK) {
            return true;
        }
        if (padView != null && padView.isQuickMenuOpen()
                && ((src & InputDevice.SOURCE_JOYSTICK) == InputDevice.SOURCE_JOYSTICK
                    || (src & InputDevice.SOURCE_GAMEPAD) == InputDevice.SOURCE_GAMEPAD)) {
            float hx = event.getAxisValue(MotionEvent.AXIS_HAT_X);
            float hy = event.getAxisValue(MotionEvent.AXIS_HAT_Y);
            float ax = hx != 0f ? hx
                    : event.getAxisValue(MotionEvent.AXIS_X);
            float ay = hy != 0f ? hy
                    : event.getAxisValue(MotionEvent.AXIS_Y);
            padView.handleNavAxis(ax, ay);
            return true; // sticks must not drive the game behind the menu
        }
        if (waitActive()
                && ((src & InputDevice.SOURCE_JOYSTICK) == InputDevice.SOURCE_JOYSTICK
                    || (src & InputDevice.SOURCE_GAMEPAD) == InputDevice.SOURCE_GAMEPAD)) {
            return true; // held: sticks must not drive the unseen game
        }
        if ((src & InputDevice.SOURCE_JOYSTICK) == InputDevice.SOURCE_JOYSTICK
                || (src & InputDevice.SOURCE_GAMEPAD) == InputDevice.SOURCE_GAMEPAD) {
            if (mSurface != null && !mSurface.hasFocus()) mSurface.requestFocus();
            if ("auto".equals(touchMode) && padView != null && event.getDeviceId() > 0) {
                padView.hideForGamepad();
            }
        } else if ("auto".equals(touchMode) && padView != null && event.getDeviceId() > 0
                && (src & InputDevice.SOURCE_MOUSE) == InputDevice.SOURCE_MOUSE) {
            padView.hideForGamepad();
        }
        return super.dispatchGenericMotionEvent(event);
    }

    /* ---- A2: Android thermal status telemetry + opt-in adaptive cap ---- */

    private void initThermal(int userCap, boolean adaptive) {
        try {
            thermalPolicy = new ThermalPolicy(adaptive, userCap);
            /* Baseline is the policy's clamped cap, NOT the raw intent/
             * pref value: with a raw out-of-range cap (0 = uncapped, or
             * >240 from a stale pref) appliedCap != effectiveCap at the
             * first onStatus() and applyThermalCap would fire a spurious
             * nativeSetFpsCap at boot -- defeating an HP_FPS_LIMIT env
             * override and, for 0, capping an uncapped session. With the
             * clamped baseline the only boot-time native call is a real
             * adaptive thermal downgrade below the user's cap. */
            appliedCap = thermalPolicy.userCap();
            thermalHandler = new android.os.Handler(android.os.Looper.getMainLooper());
            PowerManager pm = (PowerManager) getSystemService(Context.POWER_SERVICE);
            if (pm == null) return;
            /* minSdk 29 = first API with thermal status; no version gate
             * needed for getCurrentThermalStatus/addThermalStatusListener. */
            int initial = pm.getCurrentThermalStatus();
            int eff = thermalPolicy.onStatus(initial, SystemClock.uptimeMillis());
            applyThermalCap(eff);
            /* Defer the initial telemetry line: w64_log has no file yet
             * (SDL_main sets W64_LOGFILE and archives/unlinks the old
             * runtime.log; opening it from here first would leave the
             * native logger writing to an unlinked inode). +5 s is well
             * past that setup, and re-reading policy.status() captures
             * any change that fired in between. */
            thermalHandler.postDelayed(() -> {
                if (thermalPolicy != null) logThermal(thermalPolicy.status(), true);
            }, 5000L);
            thermalListener = status -> {
                if (thermalPolicy == null) return;
                int e = thermalPolicy.onStatus(status, SystemClock.uptimeMillis());
                boolean changed = applyThermalCap(e);
                logThermal(status, changed);
                scheduleThermalTick();
            };
            pm.addThermalStatusListener(getMainExecutor(), thermalListener);
            scheduleThermalTick();
            /* Wave5 item 6: headroom can cross 0.85 without a thermal
             * status change, so poll it for the native aux gate (which
             * only defers our own background chores; the adaptive cap
             * policy above is unchanged). API 30+; device is API 36. */
            if (Build.VERSION.SDK_INT >= 30)
                thermalHandler.postDelayed(thermalHeadroomPoll, 15000L);
        } catch (Throwable t) {
            Log.w("RE7Recomp", "initThermal failed: " + t);
        }
    }

    /** Returns true if the native pacer cap actually changed. appliedCap
     *  only advances after the native call succeeds, so a transient JNI
     *  failure is retried on the next status/tick instead of being
     *  recorded as applied. */
    private boolean applyThermalCap(int effectiveCap) {
        if (effectiveCap == appliedCap) return false;
        try { nativeSetFpsCap(effectiveCap); } catch (Throwable t) {
            Log.w("RE7Recomp", "nativeSetFpsCap(" + effectiveCap + ") failed: " + t);
            return false;
        }
        appliedCap = effectiveCap;
        return true;
    }

    private void logThermal(int status, boolean force) {
        if (!force && status == lastLoggedThermalStatus) return;
        lastLoggedThermalStatus = status;
        int headroomMilli = -1;
        try {
            if (Build.VERSION.SDK_INT >= 30) {
                PowerManager pm = (PowerManager) getSystemService(Context.POWER_SERVICE);
                if (pm != null) {
                    float h = pm.getThermalHeadroom(0);
                    if (!Float.isNaN(h)) headroomMilli = Math.round(h * 1000f);
                }
            }
        } catch (Throwable ignored) { }
        try {
            nativeThermalEvent(status, headroomMilli,
                    thermalPolicy != null ? thermalPolicy.userCap() : appliedCap,
                    thermalPolicy != null ? thermalPolicy.effectiveCap() : appliedCap,
                    thermalPolicy != null && thermalPolicy.adaptive());
        } catch (Throwable ignored) { }
    }

    /* The listener fires only on status changes, so a pending upgrade
     * (sustained-cool hold in ThermalPolicy) needs a re-tick. Polls
     * every 5 s only while an upgrade is pending; otherwise no timer. */
    private final Runnable thermalTick = () -> {
        if (thermalPolicy == null) return;
        int e = thermalPolicy.onStatus(thermalPolicy.status(), SystemClock.uptimeMillis());
        if (applyThermalCap(e)) logThermal(thermalPolicy.status(), true);
        scheduleThermalTick();
    };

    private final Runnable thermalHeadroomPoll = new Runnable() {
        @Override public void run() {
            if (thermalPolicy == null || thermalHandler == null) return;
            try {
                PowerManager pm = (PowerManager) getSystemService(Context.POWER_SERVICE);
                if (pm != null) {
                    float h = pm.getThermalHeadroom(0);
                    if (!Float.isNaN(h))
                        nativeThermalHeadroom(Math.round(h * 1000f));
                }
            } catch (Throwable ignored) { }
            thermalHandler.postDelayed(this, 15000L);
        }
    };

    private void scheduleThermalTick() {
        if (thermalHandler == null || thermalPolicy == null) return;
        thermalHandler.removeCallbacks(thermalTick);
        if (thermalPolicy.upgradePending())
            thermalHandler.postDelayed(thermalTick, 5000L);
    }

    /** Quick-menu cap change, routed through the thermal ceiling. */
    public void onUserFpsCap(int cap) {
        if (thermalPolicy == null) {
            try { nativeSetFpsCap(cap); appliedCap = cap; } catch (Throwable ignored) { }
            return;
        }
        int e = thermalPolicy.onUserCap(cap, SystemClock.uptimeMillis());
        applyThermalCap(e);
        logThermal(thermalPolicy.status(), true);
        scheduleThermalTick();
    }

    /* Memory-pressure signal: log the trim level + system memory
     * state to runtime.log, and nativeMemoryEvent now also runs
     * the memshed own-buffer shed on critical levels (trim>=15 /
     * low_memory, rate-limited 60 s, HP_MEMSHED_TRIM=0 kills that
     * trigger). Guest/DXVK/JIT state is never dropped here. */
    @Override public void onTrimMemory(int level) {
        super.onTrimMemory(level);
        try {
            android.app.ActivityManager am =
                    (android.app.ActivityManager) getSystemService(Context.ACTIVITY_SERVICE);
            if (am == null) return;
            android.app.ActivityManager.MemoryInfo mi = new android.app.ActivityManager.MemoryInfo();
            am.getMemoryInfo(mi);
            nativeMemoryEvent(level, mi.availMem >> 20, mi.threshold >> 20, mi.lowMemory);
        } catch (Throwable ignored) { }
    }

    @Override protected void onResume() {
        super.onResume();
        activityResumed = true;
        // The sweep is parked while backgrounded, so paused time must
        // not count toward the stall/grace limits: restart the window
        // on return instead of releasing on the first poll after a
        // long background stay. An unarmed grace (0, boot still before
        // stage 3) stays unarmed; the poll arms it once resumed.
        if (waitActive() && waitLastProgressChangeMs != 0) {
            waitLastProgressChangeMs = android.os.SystemClock.uptimeMillis();
        }
    }

    @Override protected void onPause() {
        activityResumed = false;
        Vibrator v = sVibrator;
        if (v != null) { try { v.cancel(); } catch (Throwable ignored) { } }
        super.onPause();
    }

    @Override protected void onDestroy() {
        Vibrator v = sVibrator;
        if (v != null) { try { v.cancel(); } catch (Throwable ignored) { } }
        sVibrator = null;
        if (Build.VERSION.SDK_INT >= 33 && backCallback != null) {
            try { getOnBackInvokedDispatcher().unregisterOnBackInvokedCallback(backCallback); }
            catch (Throwable ignored) { }
            backCallback = null;
        }
        if (thermalHandler != null) {
            thermalHandler.removeCallbacks(thermalTick);
            thermalHandler.removeCallbacks(thermalHeadroomPoll);
        }
        if (thermalListener != null) {
            try {
                PowerManager pm = (PowerManager) getSystemService(Context.POWER_SERVICE);
                if (pm != null) pm.removeThermalStatusListener(thermalListener);
            } catch (Throwable ignored) { }
            thermalListener = null;
        }
        hideLoadingOverlay();
        /* Persist JIT + pipeline caches before the process is killed below;
         * killProcess skips every native destructor/shutdown path. */
        try { nativeSyncCaches(); } catch (Throwable ignored) { }
        super.onDestroy();
        /* Clean native process teardown so relaunch never hits SDL single-window state */
        Process.killProcess(Process.myPid());
    }
}
