package ch.plum.re7recomp;

import android.content.Context;
import android.content.SharedPreferences;
import android.graphics.Color;
import android.os.Build;
import android.os.Bundle;
import android.os.Process;
import android.os.VibrationEffect;
import android.os.Vibrator;
import android.os.VibratorManager;
import android.util.DisplayMetrics;
import android.util.Log;
import android.view.InputDevice;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.ViewGroup;
import android.widget.RelativeLayout;

import org.libsdl.app.SDLActivity;

import java.io.File;
import java.io.FileOutputStream;
import java.io.InputStream;

/**
 * Runs RE Engine (2017) via Clean-Room Cranelift Lazy JIT:
 * SDL3 hosts the Vulkan surface, input and audio; libmain.so hosts the Win64 runtime,
 * Cranelift ARM64 JIT, WASAPI audio sink, libadrenotools Vulkan loader, and Direct3D 11 via DXVK Native.
 */
public class Re7Activity extends SDLActivity {
    private PadView padView;
    private String touchMode = "auto";
    private static volatile Vibrator sVibrator;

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
                if (tmp.renameTo(out)) {
                    Log.i("RE7Recomp", "Seeded bundled ARM64 AOT bundle: " + out.getName() + " (" + (out.length() >> 20) + " MiB)");
                } else if (!out.exists()) {
                    Log.w("RE7Recomp", "seedBundledAotCache: rename failed for " + name);
                }
            }
        } catch (Throwable t) {
            Log.w("RE7Recomp", "seedBundledAotCache failed: " + t);
        }
    }

    @Override protected String[] getArguments() {
        String g = getIntent() != null ? getIntent().getStringExtra("game_dir") : null;
        String u = getIntent() != null ? getIntent().getStringExtra("user_dir") : null;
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
    static native String nativeGetDxvkName();

    @Override protected void onCreate(Bundle b) {
        super.onCreate(b);
        if (mSurface == null) return;
        initVibrator();
        try { nativeBindHost(); } catch (Throwable ignored) { }
        android.content.Intent in = getIntent();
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
        }

        /* Accessible saves in Android/media/<pkg>/saves */
        String saveDir = (in != null && in.hasExtra("save_dir")) ? in.getStringExtra("save_dir") : Launcher.saveDir(this).getAbsolutePath();
        nativeSetenv("W64_SAVEDIR", saveDir);

        /* Graphics preset, FPS cap, and performance tuning switches */
        String preset = (in != null && in.hasExtra("gfx_preset")) ? in.getStringExtra("gfx_preset") : prefs.getString(Launcher.PREF_PRESET, "balanced");
        int fpsCap = (in != null && in.hasExtra("fps_cap")) ? in.getIntExtra("fps_cap", 60) : prefs.getInt(Launcher.PREF_FPS, 60);
        boolean fpsHud = (in != null && in.hasExtra("fps_hud")) ? in.getBooleanExtra("fps_hud", false) : prefs.getBoolean(Launcher.PREF_FPS_HUD, false);
        boolean adrenoTurbo = (in != null && in.hasExtra("adreno_turbo")) ? in.getBooleanExtra("adreno_turbo", false) : prefs.getBoolean(Launcher.PREF_ADRENO_TURBO, false);
        boolean perfLog = (in != null && in.hasExtra("perf_log")) ? in.getBooleanExtra("perf_log", true) : prefs.getBoolean(Launcher.PREF_PERF_LOG, true);
        String cpuCores = (in != null && in.hasExtra("cpu_cores")) ? in.getStringExtra("cpu_cores") : prefs.getString(Launcher.PREF_CPU_CORES, "auto");
        String shaderThreads = (in != null && in.hasExtra("shader_threads")) ? in.getStringExtra("shader_threads") : prefs.getString(Launcher.PREF_SHADER_THREADS, "2");
        String aspectMode = (in != null && in.hasExtra("aspect_mode")) ? in.getStringExtra("aspect_mode") : prefs.getString(Launcher.PREF_ASPECT, "full");
        String interlacedMode = (in != null && in.hasExtra("interlaced_mode")) ? in.getStringExtra("interlaced_mode") : prefs.getString(Launcher.PREF_INTERLACED, "auto");
        boolean gpuProf = (in != null && in.hasExtra("gpu_prof")) ? in.getBooleanExtra("gpu_prof", false) : prefs.getBoolean(Launcher.PREF_GPU_PROF, false);
        int frameQueue = (in != null && in.hasExtra("frame_queue")) ? in.getIntExtra("frame_queue", 1) : prefs.getInt(Launcher.PREF_FRAME_QUEUE, 1);
        boolean tbdrSafe = (in != null && in.hasExtra("tbdr_safe")) ? in.getBooleanExtra("tbdr_safe", true) : prefs.getBoolean(Launcher.PREF_TBDR_SAFE, true);
        String dxvkVer = (in != null && in.hasExtra("dxvk_ver")) ? in.getStringExtra("dxvk_ver") : prefs.getString(Launcher.PREF_DXVK_VER, "1.9.2");
        String dxvkAsync = (in != null && in.hasExtra("dxvk_async")) ? in.getStringExtra("dxvk_async") : prefs.getString(Launcher.PREF_DXVK_ASYNC, "gpl_async");
        String dxvkGpl = (in != null && in.hasExtra("dxvk_gpl")) ? in.getStringExtra("dxvk_gpl") : prefs.getString(Launcher.PREF_DXVK_GPL, "auto");
        String vramMb = (in != null && in.hasExtra("vram_mb")) ? in.getStringExtra("vram_mb") : prefs.getString(Launcher.PREF_VRAM_MB, "auto");
        int rumbleMode = (in != null && in.hasExtra("rumble_mode")) ? in.getIntExtra("rumble_mode", 3) : prefs.getInt(Launcher.PREF_RUMBLE, 3);
        float mouseSens = (in != null && in.hasExtra("mouse_sens")) ? in.getFloatExtra("mouse_sens", 1.0f) : prefs.getFloat(Launcher.PREF_MOUSE_SENS, 1.0f);

        nativeSetenv("W64_GFX_PRESET", preset);
        nativeSetenv("W64_FPS_CAP", String.valueOf(fpsCap));
        nativeSetenv("DXVK_HUD", fpsHud ? "fps" : "");
        nativeSetenv("RE2_ADRENO_TURBO", adrenoTurbo ? "1" : "0");
        nativeSetenv("W64_PROF", perfLog ? "1" : "0");
        nativeSetenv("HP_STUTTER", perfLog ? "1" : "0");
        nativeSetenv("HP_GPU_PROF", gpuProf ? "1" : "0");
        nativeSetenv("HP_MAX_FRAME_LATENCY", String.valueOf(frameQueue));
        nativeSetenv("HP_TBDR_SAFE", tbdrSafe ? "1" : "0");
        nativeSetenv("RE2_DXVK_BACKEND", dxvkVer != null ? dxvkVer : "1.9.2");
        nativeSetenv("RE2_DXVK_ASYNC", dxvkAsync != null ? dxvkAsync : "gpl_async");
        nativeSetenv("HP_DXVK_GPL", "off".equals(dxvkGpl) ? "0" : "1");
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
        /* Directory with installed custom drivers, for the native Mali auto-pick. */
        nativeSetenv("RE2_VK_DRIVERS_DIR", VulkanDriverManager.driversRoot(this).getAbsolutePath());
        File mesaCache = new File(getCacheDir(), "mesa_cache");
        mesaCache.mkdirs();
        nativeSetenv("RE2_MESA_CACHE_DIR", mesaCache.getAbsolutePath());
        String vkMode = (in != null && in.hasExtra("vk_driver")) ? in.getStringExtra("vk_driver") : null;
        if ("custom".equals(vkMode)) {
            nativeSetenv("RE2_VK_DRIVER", "custom");
            nativeSetenv("RE2_VK_DRIVER_DIR", in.getStringExtra("vk_dir"));
            nativeSetenv("RE2_VK_DRIVER_LIB", in.getStringExtra("vk_lib"));
            nativeSetenv("RE2_VK_DRIVER_NAME", in.getStringExtra("vk_name"));
        } else if (vkMode != null) {
            nativeSetenv("RE2_VK_DRIVER", vkMode);
        } else {
            VulkanDriverManager.CustomDriver cd = VulkanDriverManager.findSelected(this, prefs);
            if (cd != null) {
                nativeSetenv("RE2_VK_DRIVER", "custom");
                nativeSetenv("RE2_VK_DRIVER_DIR", cd.dirPath);
                nativeSetenv("RE2_VK_DRIVER_LIB", cd.libName);
                nativeSetenv("RE2_VK_DRIVER_NAME", cd.name);
            } else {
                nativeSetenv("RE2_VK_DRIVER", prefs.getString(VulkanDriverManager.PREF_DRIVER_MODE, "auto"));
            }
        }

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
            int maxW = "540".equals(resMode) ? 960 : "480".equals(resMode) ? 852 : "360".equals(resMode) ? 640 : "900".equals(resMode) ? 1600 : "1080".equals(resMode) ? 1920 : "native".equals(resMode) ? viewW : 1280;
            if ("4_3".equals(aspectMode) && !"native".equals(resMode)) {
                maxW = "540".equals(resMode) ? 800 : "480".equals(resMode) ? 640 : "360".equals(resMode) ? 480 : "900".equals(resMode) ? 1200 : "1080".equals(resMode) ? 1440 : 960;
            }
            int sw = Math.min(viewW, maxW);
            sw = Math.max(640, (sw / 4) * 4);
            int sh = Math.max(360, Math.round((float) sw * viewH / viewW / 4f) * 4);
            if ("16_9".equals(aspectMode)) {
                if (sw == 1920) sh = 1080;
                else if (sw == 1600) sh = 900;
                else if (sw == 1280) sh = 720;
                else if (sw == 960) sh = 540;
                else if (sw == 852) sh = 480;
                else if (sw == 640) sh = 360;
            } else if ("16_10".equals(aspectMode)) {
                if (sw == 1920) sh = 1200;
                else if (sw == 1600) sh = 1000;
                else if (sw == 1280) sh = 800;
                else if (sw == 960) sh = 600;
            } else if ("4_3".equals(aspectMode)) {
                if (sw == 1440) sh = 1080;
                else if (sw == 1200) sh = 900;
                else if (sw == 960) sh = 720;
                else if (sw == 800) sh = 600;
                else if (sw == 640) sh = 480;
                else if (sw == 480) sh = 360;
            }
            Log.i("RE7Recomp", "render surface " + sw + "x" + sh + " aspect=" + aspectMode + " view=" + viewW + "x" + viewH + " (display " + dispW + "x" + dispH + ")");
            // Do NOT call setFixedSize(sw, sh): it pinned the Vulkan layer to
            // the render size, so SCALE_TO_WINDOW scaled the render buffer to
            // a layer of the same size (a no-op) and the image stayed small
            // in a corner at every resolution (0.3.10 diag: currentExtent ==
            // render). The surface must follow the VIEW size (viewW x viewH);
            // the game keeps rendering at sw x sh via W64_RENDER_SIZE and
            // the native ResizeBuffers lock, and the compositor scales the
            // buffer up to the layer.
            nativeSetenv("W64_RENDER_SIZE", sw + "x" + sh);
        }
    }

    @Override public boolean dispatchKeyEvent(KeyEvent event) {
        int kc = event.getKeyCode();
        if (kc == KeyEvent.KEYCODE_BACK) {
            if (event.getAction() == KeyEvent.ACTION_DOWN) nativeKey(0x1B /* VK_ESCAPE */, true);
            else if (event.getAction() == KeyEvent.ACTION_UP) nativeKey(0x1B /* VK_ESCAPE */, false);
            return true;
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

    @Override protected void onPause() {
        Vibrator v = sVibrator;
        if (v != null) { try { v.cancel(); } catch (Throwable ignored) { } }
        super.onPause();
    }

    @Override protected void onDestroy() {
        Vibrator v = sVibrator;
        if (v != null) { try { v.cancel(); } catch (Throwable ignored) { } }
        sVibrator = null;
        super.onDestroy();
        /* Clean native process teardown so relaunch never hits SDL single-window state */
        Process.killProcess(Process.myPid());
    }
}
