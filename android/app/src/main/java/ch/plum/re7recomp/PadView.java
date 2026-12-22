package ch.plum.re7recomp;

import android.content.Context;
import android.content.SharedPreferences;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.RectF;
import android.os.Build;
import android.util.SparseArray;
import android.view.InputDevice;
import android.view.MotionEvent;
import android.view.View;

import java.util.Locale;

/**
 * RE Engine (2017) touch gamepad overlay driving XInput pad 0 (Left Stick + Right Stick + D-Pad +
 * A/B/X/Y/LB/RB/LT/RT/LS/RS/Map/Start) + empty-screen drag look + Android Pointer Capture for
 * hardware mice + drag-to-customize touch layout + live non-focus-stealing Steam-Deck-style Quick Menu.
 */
public class PadView extends View {
    static final int DPAD_UP = 0x1, DPAD_DOWN = 0x2, DPAD_LEFT = 0x4, DPAD_RIGHT = 0x8;
    static final int START = 0x10, BACK = 0x20, LS = 0x40, RS = 0x80, LB = 0x100, RB = 0x200;
    static final int A = 0x1000, B = 0x2000, X = 0x4000, Y = 0x8000;
    static final int LT = 1 << 16, RT = 1 << 17;

    private static final String PREF_LAYOUT = "touch_layout_v1";
    private static final String PREF_FPS_OVERLAY = "fps_overlay";
    private static final float[] OPACITIES = { 0.30f, 0.55f, 0.75f, 1.0f };
    private static final float[] SCALES = { 0.80f, 1.00f, 1.15f, 1.30f };
    private static final float[] SENS_STEPS = { 0.50f, 0.75f, 1.00f, 1.50f, 2.00f };

    private static final class Btn {
        final String id;
        final String label;
        final int bits;
        final RectF r = new RectF();
        final boolean round;
        float offX, offY; /* normalized (-0.8..+0.8) layout offset */

        Btn(String id, String label, int bits, boolean round) {
            this.id = id;
            this.label = label;
            this.bits = bits;
            this.round = round;
        }
    }

    private final Paint fill = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint stroke = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint text = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint smallText = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint leftText = new Paint(Paint.ANTI_ALIAS_FLAG);

    private final Btn[] btns = {
        new Btn("a", "A", A, true), new Btn("b", "B", B, true),
        new Btn("x", "X", X, true), new Btn("y", "Y", Y, true),
        new Btn("lb", "LB", LB, false), new Btn("rb", "RB", RB, false),
        new Btn("lt", "LT", LT, false), new Btn("rt", "RT", RT, false),
        new Btn("map", "Map", BACK, false), new Btn("start", "Start", START, false),
        new Btn("ls", "LS", LS, true), new Btn("rs", "RS", RS, true),
        new Btn("du", "↑", DPAD_UP, false), new Btn("dd", "↓", DPAD_DOWN, false),
        new Btn("dl", "←", DPAD_LEFT, false), new Btn("dr", "→", DPAD_RIGHT, false),
    };

    private final RectF toggle = new RectF();
    private final RectF gearBtn = new RectF();
    private final RectF editDoneBtn = new RectF();
    private int fpsCap = 30;
    private boolean precompileAll;
    /* Read-only cheat scanner row (Captures tab), only when the
     * Cheats & Mods scanner toggle was on at launch. */
    private boolean cheatScan;
    private long cacheSavedMs = 0;

    private final SharedPreferences prefs;
    private boolean shown;
    private boolean drawerOpen;
    private long exitConfirmArmedMs = 0;
    private boolean editMode;
    private boolean showFpsOverlay;
    private float touchOpacity = 0.75f;
    private float touchScale = 1.0f;
    private float mouseSens = 1.0f;
    private int rumbleMode = 3;

    private View gameSurface;
    private float lookX, lookY;
    private int lastMouseBtns;

    private final SparseArray<Integer> owner = new SparseArray<>();
    private float stickCx, stickCy, stickR, lStickOffX, lStickOffY;
    private float rStickCx, rStickCy, rStickR, rStickOffX, rStickOffY;
    private float lx, ly, rx, ry, rsX0, rsY0;
    private long rsT0;
    private boolean rsMoved;
    private int held;

    /* Layout edit drag state */
    private int dragTarget = -99; /* -1=LStick, -4=RStick, 0..btns.length-1=Btn */
    private float dragLastX, dragLastY;
    private int viewW, viewH;

    private final Runnable fpsTicker = new Runnable() {
        @Override public void run() {
            if (drawerOpen) {
                sampleFrame();
                sampleCpu();
                invalidate();
                /* 100 ms telemetry; slide-in needs finer steps only
                 * for its first 200 ms (manual clock, see qSlideOffset). */
                long sinceOpen = android.os.SystemClock.uptimeMillis()
                        - qOpenStartMs;
                postDelayed(this, sinceOpen < 220 ? 16 : 100);
            } else if (showFpsOverlay) {
                invalidate();
                postDelayed(this, 500);
            }
        }
    };

    void setGameSurface(View v) { this.gameSurface = v; }

    /* Sync the Quick Menu row with the cap Re7Activity actually
     * launched with (intent extra / launcher default), which can
     * differ from the stored pref on a fresh install. Display
     * only; the pref is written when the user taps the row. */
    void setFpsCap(int cap) { fpsCap = FpsCap.normalize(cap); }
    static final float LOOK_GAIN = 1.0f;

    private static boolean hasHardwareGamepad() {
        for (int id : InputDevice.getDeviceIds()) {
            InputDevice d = InputDevice.getDevice(id);
            if (d == null) continue;
            int src = d.getSources();
            if ((src & InputDevice.SOURCE_GAMEPAD) == InputDevice.SOURCE_GAMEPAD
                    || (src & InputDevice.SOURCE_JOYSTICK) == InputDevice.SOURCE_JOYSTICK) {
                return true;
            }
        }
        return false;
    }

    public static boolean hasHardwareMouse() {
        for (int id : InputDevice.getDeviceIds()) {
            InputDevice d = InputDevice.getDevice(id);
            if (d == null) continue;
            int src = d.getSources();
            if ((src & InputDevice.SOURCE_GAMEPAD) == InputDevice.SOURCE_GAMEPAD
                    || (src & InputDevice.SOURCE_JOYSTICK) == InputDevice.SOURCE_JOYSTICK)
                continue;
            if ((src & InputDevice.SOURCE_MOUSE) == InputDevice.SOURCE_MOUSE
                    || (src & InputDevice.SOURCE_MOUSE_RELATIVE) == InputDevice.SOURCE_MOUSE_RELATIVE) {
                return true;
            }
        }
        return false;
    }

    public void hideForGamepad() {
        if (shown && !editMode) {
            shown = false;
            release();
            invalidate();
        }
    }

    public void ensureMouseCapture() {
        if (Build.VERSION.SDK_INT >= 26 && gameSurface != null) {
            if (!gameSurface.hasFocus()) gameSurface.requestFocus();
            if (!gameSurface.hasPointerCapture()) gameSurface.requestPointerCapture();
        }
    }

    public PadView(Context c, String touchMode) {
        super(c);
        /* Keep PadView non-focusable so SDLSurface always retains Android focus for external gamepads & keyboards. */
        setFocusable(false);
        setFocusableInTouchMode(false);
        prefs = c.getSharedPreferences(Launcher.PREFS, Context.MODE_PRIVATE);

        if ("on".equals(touchMode)) shown = true;
        else if ("off".equals(touchMode)) shown = false;
        else shown = !hasHardwareGamepad();

        touchOpacity = prefs.getFloat(Launcher.PREF_TOUCH_OPACITY, 0.75f);
        touchScale = prefs.getFloat(Launcher.PREF_TOUCH_SCALE, 1.0f);
        mouseSens = prefs.getFloat(Launcher.PREF_MOUSE_SENS, 1.0f);
        rumbleMode = prefs.getInt(Launcher.PREF_RUMBLE, 3);
        showFpsOverlay = prefs.getBoolean(PREF_FPS_OVERLAY, prefs.getBoolean(Launcher.PREF_FPS_HUD, false));
        fpsCap = FpsCap.normalize(prefs.getInt(Launcher.PREF_FPS, 30));
        precompileAll = prefs.getBoolean(Launcher.PREF_JIT_PRECOMPILE_ALL, false);
        cheatScan = prefs.getBoolean(Launcher.PREF_CHEAT_SCAN, false);
        loadLayout();

        stroke.setStyle(Paint.Style.STROKE);
        stroke.setStrokeWidth(3f);
        stroke.setColor(Color.argb(170, 255, 255, 255));
        text.setColor(Color.argb(225, 255, 255, 255));
        text.setTextAlign(Paint.Align.CENTER);
        smallText.setColor(Color.argb(235, 240, 236, 232));
        smallText.setTextAlign(Paint.Align.CENTER);
        leftText.setColor(Color.argb(240, 244, 240, 236));
        leftText.setTextAlign(Paint.Align.LEFT);

        if (showFpsOverlay) postDelayed(fpsTicker, 500);
    }

    private void loadLayout() {
        String raw = prefs.getString(PREF_LAYOUT, "");
        lStickOffX = lStickOffY = rStickOffX = rStickOffY = 0f;
        for (Btn b : btns) { b.offX = 0f; b.offY = 0f; }
        if (raw == null || raw.isEmpty()) return;
        for (String tok : raw.split(";")) {
            String[] kv = tok.split("=");
            if (kv.length != 2) continue;
            String[] xy = kv[1].split(",");
            if (xy.length != 2) continue;
            try {
                float ox = Float.parseFloat(xy[0]);
                float oy = Float.parseFloat(xy[1]);
                if ("ls_stick".equals(kv[0])) { lStickOffX = ox; lStickOffY = oy; }
                else if ("rs_stick".equals(kv[0])) { rStickOffX = ox; rStickOffY = oy; }
                else {
                    for (Btn b : btns) {
                        if (b.id.equals(kv[0])) { b.offX = ox; b.offY = oy; break; }
                    }
                }
            } catch (NumberFormatException ignored) { }
        }
    }

    private void saveLayout() {
        StringBuilder sb = new StringBuilder();
        if (lStickOffX != 0f || lStickOffY != 0f)
            sb.append(String.format(Locale.US, "ls_stick=%.4f,%.4f;", lStickOffX, lStickOffY));
        if (rStickOffX != 0f || rStickOffY != 0f)
            sb.append(String.format(Locale.US, "rs_stick=%.4f,%.4f;", rStickOffX, rStickOffY));
        for (Btn b : btns) {
            if (b.offX != 0f || b.offY != 0f)
                sb.append(String.format(Locale.US, "%s=%.4f,%.4f;", b.id, b.offX, b.offY));
        }
        prefs.edit().putString(PREF_LAYOUT, sb.toString()).apply();
    }

    private void resetLayout() {
        lStickOffX = lStickOffY = rStickOffX = rStickOffY = 0f;
        for (Btn b : btns) { b.offX = 0f; b.offY = 0f; }
        touchScale = 1.0f;
        touchOpacity = 0.75f;
        prefs.edit()
            .remove(PREF_LAYOUT)
            .putFloat(Launcher.PREF_TOUCH_SCALE, touchScale)
            .putFloat(Launcher.PREF_TOUCH_OPACITY, touchOpacity)
            .apply();
        recomputeLayout();
        invalidate();
    }

    private static void shiftRect(RectF r, float dx, float dy, int w, int h) {
        float hw = r.width() * 0.5f, hh = r.height() * 0.5f;
        float cx = Math.max(hw + 4f, Math.min(w - hw - 4f, r.centerX() + dx));
        float cy = Math.max(hh + 4f, Math.min(h - hh - 4f, r.centerY() + dy));
        r.set(cx - hw, cy - hh, cx + hw, cy + hh);
    }

    private void recomputeLayout() {
        int w = viewW, h = viewH;
        if (w <= 0 || h <= 0) return;
        float u = Math.min(w, h) / 12f;
        float sc = touchScale;

        /* Left analog stick */
        stickR = u * 1.55f * sc;
        stickCx = Math.max(stickR + 8f, Math.min(w - stickR - 8f, u * 2.3f + lStickOffX * w));
        stickCy = Math.max(stickR + 8f, Math.min(h - stickR - 8f, h - u * 2.5f + lStickOffY * h));

        /* Right analog stick */
        rStickR = u * 1.45f * sc;
        rStickCx = Math.max(rStickR + 8f, Math.min(w - rStickR - 8f, w - u * 5.9f + rStickOffX * w));
        rStickCy = Math.max(rStickR + 8f, Math.min(h - rStickR - 8f, h - u * 2.35f + rStickOffY * h));

        /* Face buttons (A/B/X/Y) */
        float cx = w - u * 2.4f, cy = h - u * 4.1f, b = u * 0.68f * sc, d = u * 1.15f * sc;
        btns[0].r.set(cx - b, cy + d - b, cx + b, cy + d + b);   // A bottom
        btns[1].r.set(cx + d - b, cy - b, cx + d + b, cy + b);   // B right
        btns[2].r.set(cx - d - b, cy - b, cx - d + b, cy + b);   // X left
        btns[3].r.set(cx - b, cy - d - b, cx + b, cy - d + b);   // Y top

        float sw = u * 2.1f * sc, sh = u * 0.9f * sc;
        btns[4].r.set(u * 0.5f, h - u * 7.5f, u * 0.5f + sw, h - u * 7.5f + sh);         // LB
        btns[6].r.set(u * 0.5f, h - u * 8.7f, u * 0.5f + sw, h - u * 8.7f + sh);         // LT
        btns[5].r.set(w - u * 0.5f - sw, h - u * 7.5f, w - u * 0.5f, h - u * 7.5f + sh); // RB
        btns[7].r.set(w - u * 0.5f - sw, h - u * 8.7f, w - u * 0.5f, h - u * 8.7f + sh); // RT

        float mw = u * 2.15f * Math.min(sc, 1.15f), mh = u * 0.8f * Math.min(sc, 1.15f);
        btns[8].r.set(w / 2f - u * 0.35f - mw, u * 0.4f, w / 2f - u * 0.35f, u * 0.4f + mh);  // Map
        btns[9].r.set(w / 2f + u * 0.35f, u * 0.4f, w / 2f + u * 0.35f + mw, u * 0.4f + mh);  // Start

        float sb = u * 0.50f * sc;
        float baseLsX = u * 2.3f + u * 1.55f * 1.25f, baseLsY = h - u * 2.5f + u * 1.55f * 0.85f;
        float baseRsX = w - u * 5.9f - u * 1.45f * 1.25f, baseRsY = h - u * 2.35f + u * 1.45f * 0.85f;
        btns[10].r.set(baseLsX - sb, baseLsY - sb, baseLsX + sb, baseLsY + sb); // LS
        btns[11].r.set(baseRsX - sb, baseRsY - sb, baseRsX + sb, baseRsY + sb); // RS

        /* D-Pad */
        float dcx = u * 2.3f + u * 3.1f, dcy = h - u * 4.7f, db = u * 0.46f * sc, dd = u * 1.02f * sc;
        btns[12].r.set(dcx - db, dcy - dd - db, dcx + db, dcy - dd + db); // Up
        btns[13].r.set(dcx - db, dcy + dd - db, dcx + db, dcy + dd + db); // Down
        btns[14].r.set(dcx - dd - db, dcy - db, dcx - dd + db, dcy + db); // Left
        btns[15].r.set(dcx + dd - db, dcy - db, dcx + dd + db, dcy + db); // Right

        for (Btn btn : btns) {
            if (btn.offX != 0f || btn.offY != 0f) {
                shiftRect(btn.r, btn.offX * w, btn.offY * h, w, h);
            }
        }

        /* Top-right controls: [⚙] [Pad] */
        toggle.set(w - u * 2.0f, u * 0.4f, w - u * 0.4f, u * 1.2f);
        gearBtn.set(w - u * 3.15f, u * 0.4f, w - u * 2.2f, u * 1.2f);
        editDoneBtn.set(w / 2f + u * 2.8f, u * 0.35f, w / 2f + u * 4.7f, u * 1.15f);

        text.setTextSize(u * 0.38f * Math.min(sc, 1.15f));
        smallText.setTextSize(u * 0.35f);
        leftText.setTextSize(u * 0.35f);
    }

    @Override protected void onSizeChanged(int w, int h, int ow, int oh) {
        viewW = w;
        viewH = h;
        recomputeLayout();
    }

    private int alpha(int base) {
        return Math.max(12, Math.min(255, Math.round(base * touchOpacity)));
    }

    private String rumbleLabel() {
        if (rumbleMode == 1) return "Gamepad";
        if (rumbleMode == 2) return "Phone";
        if (rumbleMode == 0) return "Off";
        return "Pad + Phone";
    }

    @Override protected void onDraw(Canvas cv) {
        /* Top-left compact HUD (single HUD): "29 FPS | 33.4 ms | 38°C"
         * (temperature is the real battery temperature). */
        if (showFpsOverlay) {
            readBattery();
            int fps10 = 0;
            int medianMs10 = 0;
            try {
                fps10 = Re7Activity.nativeGetFpsTenths();
                medianMs10 = Re7Activity.nativeGetFrameMedianMsTenths();
            } catch (Throwable ignored) { }
            float fps = fps10 / 10.0f;
            /* ms = median (typical) frame time, not 1000/mean:
             * loading spikes drag the mean FPS, the median is the
             * frame time actually being felt. Falls back to the
             * mean-derived value when no median is available. */
            float frameMs = medianMs10 > 0 ? medianMs10 / 10.0f
                    : (fps > 0.5f ? 1000.0f / fps : 0f);
            String label = fps > 0.5f
                    ? String.format(Locale.US, "%.0f FPS | %.1f ms",
                            fps, frameMs)
                    : "-- FPS | -- ms";
            if (qBatteryTempC >= 0) label += " | " + qBatteryTempC + "°C";
            float u = Math.min(viewW, viewH) / 12f;
            smallText.setTextSize(u * 0.34f);
            float tw = smallText.measureText(label);
            RectF pill = new RectF(0, 0, tw + u * 0.55f, u * 0.72f);
            fill.setColor(Color.argb(165, 8, 8, 10));
            cv.drawRect(pill, fill);
            smallText.setColor(Color.argb(242, 245, 242, 238));
            cv.drawText(label, pill.centerX(),
                    pill.centerY() + smallText.getTextSize() / 3f, smallText);
        }

        /* Top-right buttons + touch pad: hidden while the Quick Menu
         * is open. They sit under the translucent panel (and are
         * unreachable: the drawer intercepts every touch), so drawing
         * them only ghosted through the panel. State is untouched;
         * they reappear on close. The top-left HUD stays (outside
         * the panel). */
        if (!drawerOpen) {
            fill.setColor(Color.argb(105, 0, 0, 0));
            stroke.setColor(Color.argb(180, 255, 255, 255));
            cv.drawRoundRect(gearBtn, 12, 12, fill);
            cv.drawRoundRect(gearBtn, 12, 12, stroke);
            smallText.setColor(Color.argb(235, 255, 255, 255));
            cv.drawText("❚❚", gearBtn.centerX(), gearBtn.centerY() + smallText.getTextSize() / 3f, smallText);

            fill.setColor(Color.argb(105, 0, 0, 0));
            cv.drawRoundRect(toggle, 12, 12, fill);
            cv.drawRoundRect(toggle, 12, 12, stroke);
            cv.drawText(shown ? "Pad ✕" : "Pad", toggle.centerX(), toggle.centerY() + smallText.getTextSize() / 3f, smallText);
        }

        if (!drawerOpen && (shown || editMode)) {
            int sColor = editMode ? Color.argb(230, 255, 196, 64) : Color.argb(alpha(185), 255, 255, 255);
            stroke.setColor(sColor);
            text.setColor(Color.argb(alpha(235), 255, 255, 255));

            /* Left Stick */
            fill.setColor(Color.argb(alpha(64), 255, 255, 255));
            cv.drawCircle(stickCx, stickCy, stickR, fill);
            cv.drawCircle(stickCx, stickCy, stickR, stroke);
            float lkx = stickCx + lx * stickR, lky = stickCy - ly * stickR;
            fill.setColor(Color.argb(alpha(150), 255, 255, 255));
            cv.drawCircle(lkx, lky, stickR * 0.4f, fill);
            cv.drawText("L", lkx, lky + text.getTextSize() / 3f, text);

            /* Right Stick */
            fill.setColor(Color.argb(alpha(64), 255, 255, 255));
            cv.drawCircle(rStickCx, rStickCy, rStickR, fill);
            cv.drawCircle(rStickCx, rStickCy, rStickR, stroke);
            float rkx = rStickCx + rx * rStickR, rky = rStickCy - ry * rStickR;
            fill.setColor(Color.argb(alpha(150), 255, 255, 255));
            cv.drawCircle(rkx, rky, rStickR * 0.4f, fill);
            cv.drawText("R", rkx, rky + text.getTextSize() / 3f, text);

            for (int i = 0; i < btns.length; i++) {
                Btn b = btns[i];
                boolean down = !editMode && (held & b.bits) != 0;
                boolean dragging = editMode && dragTarget == i;
                fill.setColor(dragging ? Color.argb(190, 255, 165, 32)
                        : down ? Color.argb(alpha(190), 245, 197, 24)
                        : Color.argb(alpha(85), 0, 0, 0));
                if (b.round) { cv.drawOval(b.r, fill); cv.drawOval(b.r, stroke); }
                else { cv.drawRoundRect(b.r, 14, 14, fill); cv.drawRoundRect(b.r, 14, 14, stroke); }
                cv.drawText(b.label, b.r.centerX(), b.r.centerY() + text.getTextSize() / 3f, text);
            }
        }

        if (!drawerOpen && editMode) {
            float u = Math.min(viewW, viewH) / 12f;
            RectF banner = new RectF(viewW / 2f - u * 4.5f, u * 1.32f, viewW / 2f + u * 4.5f, u * 2.02f);
            fill.setColor(Color.argb(200, 28, 22, 14));
            stroke.setColor(Color.argb(235, 255, 196, 64));
            cv.drawRoundRect(banner, 14, 14, fill);
            cv.drawRoundRect(banner, 14, 14, stroke);
            smallText.setColor(Color.argb(245, 255, 214, 102));
            cv.drawText("EDIT LAYOUT — Drag any stick or button", banner.centerX(), banner.centerY() + smallText.getTextSize() / 3f, smallText);

            fill.setColor(Color.argb(235, 245, 197, 24));
            stroke.setColor(Color.argb(240, 255, 255, 255));
            cv.drawRoundRect(editDoneBtn, 12, 12, fill);
            cv.drawRoundRect(editDoneBtn, 12, 12, stroke);
            smallText.setColor(Color.rgb(23, 18, 4));
            cv.drawText("Done", editDoneBtn.centerX(), editDoneBtn.centerY() + smallText.getTextSize() / 3f, smallText);
        }

        if (drawerOpen) {
            drawQuickMenu(cv);
        }
    }

    /* ================= Quick Menu (Steam Deck style) =================
     * Right-side sliding panel drawn by this overlay View only: no new
     * Activity, the SDL SurfaceView below is never resized, paused or
     * reparented (VK_ERROR_SURFACE_LOST_KHR guard). Slide-in is timed
     * manually from SystemClock, so Android's animation scale (zeroed
     * by gamer mode) cannot kill it. Telemetry is real where a source
     * exists (native FPS, process CPU, ActivityManager RAM, battery
     * level/temp, PowerManager thermal status); GPU % has no source
     * on Mali/PanVK in this build and is shown as "--", never invented.
     * CAS sharpening has no DXVK path in this build: its switch is
     * drawn disabled and labelled unavailable instead of faking a JNI.
     * "Limpar RAM (memshed)": the native memshed shed is automatic
     * (low MemAvailable, android_main.c) with no manual JNI trigger;
     * the button runs a real Java GC and reports measured free RAM. */
    /* Amarelo slim AAA: one accent only, Baker Lantern yellow. */
    private static final int QM_AMBER = Color.rgb(0xF5, 0xC5, 0x18);
    private static final int QM_TAB_PERF = 0, QM_TAB_CAPTURES = 1,
            QM_TAB_CONTROLS = 2, QM_TAB_POWER = 3;
    private static final int QM_ID_TAB = 100; /* + tab index */
    private static final int QM_HUD = 1, QM_CAS = 2, QM_CAP = 3,
            QM_MEMSHED = 4, QM_CAPTURE = 5, QM_EXPORT = 6, QM_TOUCH = 7,
            QM_EDIT = 8, QM_RESET = 9, QM_OPACITY = 10, QM_SCALE = 11,
            QM_SENS = 12, QM_RUMBLE = 13, QM_BACKUP = 14, QM_PAUSE = 15,
            QM_SAVECACHE = 16, QM_PDATA = 17, QM_EXIT = 18, QM_RESUME = 19,
            QM_CLOSE = 20, QM_GEAR = 21, QM_SCAN = 22;

    private static final class QItem {
        final int id;
        final RectF r = new RectF();
        QItem(int id) { this.id = id; }
    }

    private final java.util.ArrayList<QItem> qItems = new java.util.ArrayList<>();
    private final RectF qPanel = new RectF();
    private final RectF[] qCapPills = new RectF[4];
    private final int[] qCapValues = new int[4];
    private int qCapPillCount;
    private int qTab = QM_TAB_PERF;
    private int qFocusId = QM_HUD;
    private long qOpenStartMs;
    private final float[] qFrameMs = new float[60];
    private int qFrameCount;
    private int qCpuPct = -1;
    private long qLastCpuTicks = -1, qLastCpuMs;
    private int qBatteryPct = -1, qBatteryTempC = -1;
    private long qBatteryReadMs;
    private boolean qMemshedBusy;
    private final java.util.ArrayList<android.graphics.Bitmap> qThumbs =
            new java.util.ArrayList<>();
    private boolean qThumbsLoading;
    private int qAxisDirX, qAxisDirY;
    private long qAxisLastMs;

    boolean isQuickMenuOpen() { return drawerOpen; }
    private boolean exitConfirmArmed() {
        return exitConfirmArmedMs != 0
                && android.os.SystemClock.uptimeMillis() - exitConfirmArmedMs <= 3000;
    }

    private void closeDrawer() {
        drawerOpen = false;
        exitConfirmArmedMs = 0;
        if (gameSurface != null) gameSurface.requestFocus();
        removeCallbacks(fpsTicker);
        if (showFpsOverlay) postDelayed(fpsTicker, 250);
        invalidate();
    }


    private void openDrawer() {
        drawerOpen = true;
        exitConfirmArmedMs = 0;
        qOpenStartMs = android.os.SystemClock.uptimeMillis();
        qFocusId = firstContentId(qTab);
        release();
        syncMouseButtons(0); /* no held mouse button behind the menu */
        removeCallbacks(fpsTicker);
        postDelayed(fpsTicker, 16);
        if (qTab == QM_TAB_CAPTURES) loadThumbsAsync();
        invalidate();
    }

    private int firstContentId(int tab) {
        switch (tab) {
            case QM_TAB_CAPTURES: return QM_CAPTURE;
            case QM_TAB_CONTROLS: return QM_TOUCH;
            case QM_TAB_POWER: return QM_BACKUP;
            default: return QM_HUD;
        }
    }

    private void setQTab(int tab) {
        qTab = Math.max(0, Math.min(3, tab));
        qFocusId = firstContentId(qTab);
        if (qTab == QM_TAB_CAPTURES) loadThumbsAsync();
        invalidate();
    }

    /* Panel + item rects, deterministic from view size; called from
     * onDraw and from tap/nav handling so hit rects never go stale
     * after a tab switch. Slide offset only shifts drawing/hit x. */
    private float qSlideOffset() {
        if (!drawerOpen) return 0f;
        float t = (android.os.SystemClock.uptimeMillis() - qOpenStartMs) / 200f;
        if (t >= 1f) return 0f;
        float e = 1f - (1f - t) * (1f - t); /* ease-out, manual clock */
        return (1f - e) * qPanel.width();
    }

    private void layoutQuickMenu() {
        int w = viewW, h = viewH;
        if (w <= 0 || h <= 0) return;
        float panelW = Math.min(w * 0.46f, h * 1.08f);
        qPanel.set(w - panelW, 0, w, h);
        qItems.clear();
        float pad = panelW * 0.045f;
        float x0 = qPanel.left + pad, x1 = qPanel.right - pad;
        float headerH = h * 0.075f, tabsH = h * 0.115f;
        /* header close + gear */
        addQItem(QM_CLOSE, qPanel.right - pad - h * 0.055f, h * 0.012f,
                qPanel.right - pad * 0.4f, headerH - h * 0.012f);
        addQItem(QM_GEAR, qPanel.right - pad - h * 0.30f, h * 0.012f,
                qPanel.right - pad - h * 0.24f, headerH - h * 0.012f);
        float tabW = (x1 - x0) / 4f;
        for (int i = 0; i < 4; i++)
            addQItem(QM_ID_TAB + i, x0 + i * tabW, headerH,
                    x0 + (i + 1) * tabW, headerH + tabsH);
        float y = headerH + tabsH;
        float gap = h * 0.012f;
        switch (qTab) {
            case QM_TAB_PERF: {
                /* Heights sum with header/tabs/footer to < 0.93h so
                 * the memshed button never overlaps the footer. */
                y += h * 0.040f + gap;              /* telemetry label */
                y += h * 0.105f + gap;              /* frame-time card */
                y += h * 0.095f + gap;              /* cpu/ram cards */
                y += h * 0.040f + gap;              /* quick adjust label */
                y = addQRow(QM_HUD, x0, x1, y, h * 0.062f) + gap;
                y = addQRow(QM_CAS, x0, x1, y, h * 0.078f) + gap;
                float capY = y;
                y = addQRow(QM_CAP, x0, x1, y, h * 0.062f) + gap;
                layoutCapPills(x0, x1, capY, h * 0.062f);
                y += h * 0.040f + gap;              /* memory label */
                addQRow(QM_MEMSHED, x0, x1, y, h * 0.095f);
                break;
            }
            case QM_TAB_CAPTURES: {
                y += gap * 2;
                y = addQRow(QM_CAPTURE, x0, x1, y, h * 0.11f) + gap * 2;
                y = addQRow(QM_EXPORT, x0, x1, y, h * 0.08f) + gap * 2;
                if (cheatScan)
                    y = addQRow(QM_SCAN, x0, x1, y, h * 0.08f) + gap * 2;
                /* thumbnails grid below (drawn, not focusable) */
                break;
            }
            case QM_TAB_CONTROLS: {
                y += gap * 2;
                int[] ids = { QM_TOUCH, QM_SENS, QM_RUMBLE, QM_OPACITY,
                        QM_SCALE, QM_EDIT, QM_RESET };
                for (int id : ids)
                    y = addQRow(id, x0, x1, y, h * 0.085f) + gap;
                break;
            }
            default: { /* power */
                y += gap * 2;
                y += h * 0.105f + gap;              /* battery info card */
                int[] ids = { QM_BACKUP, QM_SAVECACHE, QM_PDATA, QM_PAUSE,
                        QM_EXIT, QM_RESUME };
                for (int id : ids)
                    y = addQRow(id, x0, x1, y, h * 0.082f) + gap;
                break;
            }
        }
    }

    private void addQItem(int id, float l, float t, float r, float b) {
        QItem it = new QItem(id);
        it.r.set(l, t, r, b);
        qItems.add(it);
    }

    private float addQRow(int id, float x0, float x1, float y, float rowH) {
        addQItem(id, x0, y, x1, y + rowH);
        return y + rowH;
    }

    private void layoutCapPills(float x0, float x1, float y, float rowH) {
        /* Reference pills 30 | 40 | Livre; a current 48/60 (Launcher
         * choice) gets its own pill so the real cap is never hidden. */
        int[] vals = (fpsCap == 48 || fpsCap == 60)
                ? new int[] { 30, 40, fpsCap, 0 } : new int[] { 30, 40, 0 };
        qCapPillCount = vals.length;
        float pw = (x1 - x0) * 0.155f, ph = rowH * 0.72f;
        float total = pw * qCapPillCount + pw * 0.18f * (qCapPillCount - 1);
        float px = x1 - total, py = y + (rowH - ph) / 2f;
        for (int i = 0; i < qCapPillCount; i++) {
            if (qCapPills[i] == null) qCapPills[i] = new RectF();
            qCapValues[i] = vals[i];
            qCapPills[i].set(px, py, px + pw, py + ph);
            px += pw * 1.18f;
        }
    }

    private QItem qItem(int id) {
        for (QItem it : qItems) if (it.id == id) return it;
        return null;
    }

    /* ---- telemetry (real sources only) ---- */
    private void readBattery() {
        long now = android.os.SystemClock.uptimeMillis();
        if (now - qBatteryReadMs < 5000 && qBatteryPct >= 0) return;
        qBatteryReadMs = now;
        try {
            android.content.Intent i = getContext().registerReceiver(null,
                    new android.content.IntentFilter(
                            android.content.Intent.ACTION_BATTERY_CHANGED));
            if (i == null) return;
            int level = i.getIntExtra(android.os.BatteryManager.EXTRA_LEVEL, -1);
            int scale = i.getIntExtra(android.os.BatteryManager.EXTRA_SCALE, -1);
            if (level >= 0 && scale > 0) qBatteryPct = level * 100 / scale;
            int temp = i.getIntExtra(
                    android.os.BatteryManager.EXTRA_TEMPERATURE, -1);
            if (temp > 0) qBatteryTempC = Math.round(temp / 10f);
        } catch (Throwable ignored) { }
    }

    private int ramFreePct() {
        try {
            android.app.ActivityManager am = (android.app.ActivityManager)
                    getContext().getSystemService(Context.ACTIVITY_SERVICE);
            if (am == null) return -1;
            android.app.ActivityManager.MemoryInfo mi =
                    new android.app.ActivityManager.MemoryInfo();
            am.getMemoryInfo(mi);
            if (mi.totalMem <= 0) return -1;
            return (int) Math.round(mi.availMem * 100.0 / mi.totalMem);
        } catch (Throwable t) { return -1; }
    }

    private String thermalLabel() {
        int status = 0;
        try {
            android.os.PowerManager pm = (android.os.PowerManager)
                    getContext().getSystemService(Context.POWER_SERVICE);
            if (pm != null) status = pm.getCurrentThermalStatus();
        } catch (Throwable ignored) { }
        int res = status >= 3 ? R.string.qm_thermal_hot
                : status == 2 ? R.string.qm_thermal_warm
                : R.string.qm_thermal_stable;
        return getContext().getString(res);
    }

    /* Process CPU % of total capacity from /proc/self/stat
     * (utime+stime, CLK_TCK=100 on Android). -1 until two samples. */
    private void sampleCpu() {
        try {
            java.io.BufferedReader br = new java.io.BufferedReader(
                    new java.io.FileReader("/proc/self/stat"));
            String line = br.readLine();
            br.close();
            if (line == null) return;
            int close = line.lastIndexOf(')');
            String[] f = line.substring(close + 2).split(" ");
            /* f[0]=state(field3); utime=field14 -> f[11], stime -> f[12] */
            long ticks = Long.parseLong(f[11]) + Long.parseLong(f[12]);
            long now = android.os.SystemClock.uptimeMillis();
            if (qLastCpuTicks >= 0 && now > qLastCpuMs) {
                double cpuSec = (ticks - qLastCpuTicks) / 100.0;
                double wallSec = (now - qLastCpuMs) / 1000.0;
                int cores = Math.max(1,
                        Runtime.getRuntime().availableProcessors());
                qCpuPct = (int) Math.max(0, Math.min(100,
                        Math.round(cpuSec / wallSec / cores * 100.0)));
            }
            qLastCpuTicks = ticks;
            qLastCpuMs = now;
        } catch (Throwable ignored) { }
    }

    private void sampleFrame() {
        try {
            int fps10 = Re7Activity.nativeGetFpsTenths();
            if (fps10 <= 5) return;
            float ms = 10000f / fps10;
            if (qFrameCount < qFrameMs.length) {
                qFrameMs[qFrameCount++] = ms;
            } else {
                System.arraycopy(qFrameMs, 1, qFrameMs, 0,
                        qFrameMs.length - 1);
                qFrameMs[qFrameMs.length - 1] = ms;
            }
        } catch (Throwable ignored) { }
    }

    /* ---- drawing ---- */
    private String qs(int res) { return getContext().getString(res); }
    private String qs(int res, Object... args) {
        return getContext().getString(res, args);
    }

    private void qCard(Canvas cv, RectF r, boolean focused, boolean amber) {
        fill.setColor(Color.argb(165, 38, 34, 36));
        cv.drawRoundRect(r, 14, 14, fill);
        stroke.setStrokeWidth(focused ? 3.5f : 1.6f);
        stroke.setColor(focused || amber ? QM_AMBER
                : Color.argb(70, 255, 255, 255));
        cv.drawRoundRect(r, 14, 14, stroke);
        stroke.setStrokeWidth(3f);
    }

    private void qSwitch(Canvas cv, float cx, float cy, float w,
                         boolean on, boolean enabled) {
        RectF r = new RectF(cx - w / 2f, cy - w * 0.27f,
                cx + w / 2f, cy + w * 0.27f);
        fill.setColor(!enabled ? Color.argb(120, 90, 86, 84)
                : on ? QM_AMBER : Color.argb(200, 80, 76, 78));
        cv.drawRoundRect(r, w * 0.27f, w * 0.27f, fill);
        float kx = on && enabled ? r.right - w * 0.27f : r.left + w * 0.27f;
        fill.setColor(enabled ? Color.WHITE : Color.argb(170, 200, 198, 196));
        cv.drawCircle(kx, cy, w * 0.21f, fill);
    }

    private void qSection(Canvas cv, float x, float y, float size, int res) {
        leftText.setTextSize(size);
        leftText.setColor(Color.argb(215, 205, 198, 192));
        cv.drawText(qs(res), x, y, leftText);
    }

    private void drawQuickMenu(Canvas cv) {
        layoutQuickMenu();
        readBattery();
        int w = viewW, h = viewH;
        float off = qSlideOffset();
        cv.save();
        cv.translate(off, 0);
        /* Panel: dark ~85% opaque, rounded left corners (right edge
         * runs off-screen so only left corners read as rounded). */
        RectF panel = new RectF(qPanel.left, -24, qPanel.right + 48, h + 24);
        fill.setColor(Color.argb(217, 19, 17, 19));
        cv.drawRoundRect(panel, 28, 28, fill);
        stroke.setStrokeWidth(1.6f);
        stroke.setColor(Color.argb(90, 255, 255, 255));
        cv.drawRoundRect(panel, 28, 28, stroke);
        stroke.setStrokeWidth(3f);

        float pad = qPanel.width() * 0.045f;
        float x0 = qPanel.left + pad, x1 = qPanel.right - pad;
        float headerH = h * 0.075f, tabsH = h * 0.115f;

        /* Header: title · gear · battery % · clock · close */
        leftText.setTextSize(h * 0.030f);
        leftText.setColor(Color.rgb(238, 234, 230));
        cv.drawText(qs(R.string.qm_title), x0, headerH * 0.62f, leftText);
        String clock = new java.text.SimpleDateFormat("HH:mm",
                java.util.Locale.getDefault()).format(new java.util.Date());
        smallText.setTextSize(h * 0.030f);
        smallText.setColor(Color.rgb(238, 234, 230));
        QItem closeIt = qItem(QM_CLOSE);
        if (closeIt != null)
            cv.drawText("✕", closeIt.r.centerX(),
                    closeIt.r.centerY() + smallText.getTextSize() / 3f, smallText);
        float clockW = smallText.measureText(clock);
        float clockX = (closeIt != null ? closeIt.r.left : x1) - clockW / 2f - pad * 0.4f;
        cv.drawText(clock, clockX, headerH * 0.62f, smallText);
        String batt = qBatteryPct >= 0 ? qBatteryPct + "%" : "--%";
        float battW = smallText.measureText(batt);
        float battX = clockX - clockW / 2f - battW / 2f - h * 0.045f;
        cv.drawText(batt, battX, headerH * 0.62f, smallText);
        /* battery outline */
        RectF bat = new RectF(battX + battW / 2f + 4, headerH * 0.34f,
                battX + battW / 2f + h * 0.038f, headerH * 0.62f);
        stroke.setStrokeWidth(1.8f);
        stroke.setColor(Color.argb(200, 255, 255, 255));
        cv.drawRoundRect(bat, 3, 3, stroke);
        if (qBatteryPct > 0) {
            fill.setColor(Color.rgb(235, 232, 228));
            RectF lvl = new RectF(bat.left + 2, bat.top + 2,
                    bat.left + 2 + (bat.width() - 4) * qBatteryPct / 100f,
                    bat.bottom - 2);
            cv.drawRect(lvl, fill);
        }
        stroke.setStrokeWidth(3f);
        QItem gearIt = qItem(QM_GEAR);
        if (gearIt != null) {
            smallText.setTextSize(h * 0.034f);
            cv.drawText("⚙", gearIt.r.centerX(),
                    gearIt.r.centerY() + smallText.getTextSize() / 3f, smallText);
        }

        /* Tabs */
        int[] tabLabels = { R.string.qm_tab_perf, R.string.qm_tab_captures,
                R.string.qm_tab_controls, R.string.qm_tab_power };
        float tabW = (x1 - x0) / 4f;
        for (int i = 0; i < 4; i++) {
            float cx = x0 + tabW * (i + 0.5f);
            boolean sel = i == qTab;
            if (sel) {
                fill.setColor(Color.argb(46, 0xF5, 0xC5, 0x18));
                cv.drawRect(x0 + i * tabW, headerH,
                        x0 + (i + 1) * tabW, headerH + tabsH, fill);
            }
            drawTabIcon(cv, i, cx, headerH + tabsH * 0.36f, h * 0.026f,
                    sel ? QM_AMBER : Color.argb(210, 220, 214, 208));
            smallText.setTextSize(h * 0.027f);
            smallText.setColor(sel ? Color.WHITE
                    : Color.argb(205, 214, 208, 202));
            cv.drawText(qs(tabLabels[i]), cx, headerH + tabsH * 0.80f, smallText);
            if (sel) {
                fill.setColor(QM_AMBER);
                cv.drawRect(x0 + i * tabW, headerH + tabsH - 4,
                        x0 + (i + 1) * tabW, headerH + tabsH, fill);
            }
            if (qFocusId == QM_ID_TAB + i) {
                stroke.setStrokeWidth(2.5f);
                stroke.setColor(QM_AMBER);
                cv.drawRoundRect(new RectF(x0 + i * tabW + 3, headerH + 3,
                        x0 + (i + 1) * tabW - 3, headerH + tabsH - 6),
                        10, 10, stroke);
                stroke.setStrokeWidth(3f);
            }
        }
        fill.setColor(Color.argb(60, 255, 255, 255));
        cv.drawRect(qPanel.left, headerH + tabsH, qPanel.right,
                headerH + tabsH + 1.5f, fill);

        float y = headerH + tabsH;
        float gap = h * 0.012f;
        float secSize = h * 0.025f, rowSize = h * 0.029f, subSize = h * 0.023f;
        switch (qTab) {
            case QM_TAB_PERF: drawPerfTab(cv, x0, x1, y, gap, secSize,
                    rowSize, subSize); break;
            case QM_TAB_CAPTURES: drawCapturesTab(cv, x0, x1, y, gap,
                    secSize, rowSize, subSize); break;
            case QM_TAB_CONTROLS: drawControlsTab(cv, x0, x1, y, gap,
                    rowSize, subSize); break;
            default: drawPowerTab(cv, x0, x1, y, gap, rowSize, subSize); break;
        }

        /* Footer */
        float footerH = h * 0.055f;
        fill.setColor(Color.argb(70, 255, 255, 255));
        cv.drawRect(qPanel.left, h - footerH, qPanel.right,
                h - footerH + 1.5f, fill);
        smallText.setTextSize(h * 0.023f);
        smallText.setColor(Color.argb(200, 208, 202, 196));
        cv.drawText(qs(R.string.qm_footer), qPanel.centerX(),
                h - footerH * 0.38f, smallText);
        cv.restore();
    }

    private void drawTabIcon(Canvas cv, int tab, float cx, float cy,
                             float s, int color) {
        stroke.setStrokeWidth(2.6f);
        stroke.setColor(color);
        fill.setColor(color);
        switch (tab) {
            case 0: { /* gauge */
                RectF arc = new RectF(cx - s, cy - s * 0.7f, cx + s, cy + s * 1.1f);
                cv.drawArc(arc, 180, 180, false, stroke);
                cv.drawLine(cx, cy + s * 0.2f, cx + s * 0.55f,
                        cy - s * 0.45f, stroke);
                cv.drawCircle(cx, cy + s * 0.2f, 3f, fill);
                break;
            }
            case 1: { /* camera */
                RectF body = new RectF(cx - s, cy - s * 0.62f,
                        cx + s, cy + s * 0.72f);
                cv.drawRoundRect(body, 5, 5, stroke);
                cv.drawCircle(cx, cy + s * 0.05f, s * 0.34f, stroke);
                cv.drawRect(cx - s * 0.35f, cy - s * 0.95f,
                        cx + s * 0.35f, cy - s * 0.62f, fill);
                break;
            }
            case 2: { /* gamepad */
                RectF body = new RectF(cx - s * 1.15f, cy - s * 0.55f,
                        cx + s * 1.15f, cy + s * 0.65f);
                cv.drawRoundRect(body, s * 0.55f, s * 0.55f, stroke);
                cv.drawLine(cx - s * 0.62f, cy, cx - s * 0.28f, cy, stroke);
                cv.drawLine(cx - s * 0.45f, cy - s * 0.18f,
                        cx - s * 0.45f, cy + s * 0.18f, stroke);
                cv.drawCircle(cx + s * 0.45f, cy - s * 0.16f, 3.2f, fill);
                cv.drawCircle(cx + s * 0.72f, cy + s * 0.14f, 3.2f, fill);
                break;
            }
            default: { /* bolt */
                android.graphics.Path p = new android.graphics.Path();
                p.moveTo(cx + s * 0.25f, cy - s);
                p.lineTo(cx - s * 0.45f, cy + s * 0.15f);
                p.lineTo(cx - s * 0.02f, cy + s * 0.15f);
                p.lineTo(cx - s * 0.25f, cy + s);
                p.lineTo(cx + s * 0.45f, cy - s * 0.15f);
                p.lineTo(cx + s * 0.02f, cy - s * 0.15f);
                p.close();
                cv.drawPath(p, fill);
                break;
            }
        }
        stroke.setStrokeWidth(3f);
    }

    private void drawPerfTab(Canvas cv, float x0, float x1, float y,
                             float gap, float secSize, float rowSize,
                             float subSize) {
        int h = viewH;
        y += gap;
        qSection(cv, x0, y + h * 0.034f, secSize, R.string.qm_telemetry);
        y += h * 0.040f + gap;
        /* Frame-time card + sparkline of the last 60 samples */
        RectF ft = new RectF(x0, y, x1, y + h * 0.095f);
        qCard(cv, ft, false, false);
        leftText.setTextSize(rowSize);
        leftText.setColor(Color.rgb(240, 236, 232));
        cv.drawText(qs(R.string.qm_frame_time), ft.left + pad2(),
                ft.top + h * 0.040f, leftText);
        float curMs = qFrameCount > 0 ? qFrameMs[qFrameCount - 1] : -1f;
        smallText.setTextSize(rowSize);
        smallText.setColor(QM_AMBER);
        String msLabel = curMs > 0
                ? String.format(Locale.US, "%.1f ms", curMs) : "-- ms";
        cv.drawText(msLabel, ft.right - pad2()
                        - smallText.measureText(msLabel) / 2f,
                ft.top + h * 0.040f, smallText);
        if (qFrameCount > 1) {
            float maxMs = 50f;
            for (int i = 0; i < qFrameCount; i++)
                maxMs = Math.max(maxMs, qFrameMs[i]);
            float gx0 = ft.left + pad2(), gx1 = ft.right - pad2();
            float gy1 = ft.bottom - h * 0.016f, gy0 = ft.top + h * 0.052f;
            android.graphics.Path p = new android.graphics.Path();
            for (int i = 0; i < qFrameCount; i++) {
                float px = gx0 + (gx1 - gx0) * i / (qFrameMs.length - 1f);
                float py = gy1 - (gy1 - gy0)
                        * Math.min(1f, qFrameMs[i] / maxMs);
                if (i == 0) p.moveTo(px, py); else p.lineTo(px, py);
            }
            stroke.setStrokeWidth(2.6f);
            stroke.setColor(QM_AMBER);
            cv.drawPath(p, stroke);
            stroke.setStrokeWidth(3f);
        }
        y += h * 0.105f + gap;
        /* CPU/GPU + RAM/thermal cards */
        float cardW = (x1 - x0 - gap) / 2f;
        RectF c1 = new RectF(x0, y, x0 + cardW, y + h * 0.095f);
        RectF c2 = new RectF(x0 + cardW + gap, y, x1, y + h * 0.095f);
        qCard(cv, c1, false, false);
        qCard(cv, c2, false, false);
        leftText.setTextSize(rowSize * 0.92f);
        leftText.setColor(Color.rgb(240, 236, 232));
        cv.drawText(qCpuPct >= 0 ? qs(R.string.qm_cpu_gpu, qCpuPct)
                        : qs(R.string.qm_cpu_gpu_na),
                c1.left + pad2(), c1.top + h * 0.042f, leftText);
        leftText.setTextSize(subSize);
        leftText.setColor(Color.argb(200, 205, 198, 192));
        cv.drawText(qs(R.string.qm_cpu_gpu_sub), c1.left + pad2(),
                c1.top + h * 0.080f, leftText);
        int ram = ramFreePct();
        leftText.setTextSize(rowSize * 0.92f);
        leftText.setColor(Color.rgb(240, 236, 232));
        cv.drawText(qs(R.string.qm_ram_thermal,
                        ram >= 0 ? ram + "%" : "--%",
                        qBatteryTempC >= 0 ? qBatteryTempC + "°C" : "--°C"),
                c2.left + pad2(), c2.top + h * 0.042f, leftText);
        leftText.setTextSize(subSize);
        leftText.setColor(Color.argb(200, 205, 198, 192));
        cv.drawText(qs(R.string.qm_ram_thermal_sub, thermalLabel()),
                c2.left + pad2(), c2.top + h * 0.080f, leftText);
        y += h * 0.095f + gap;
        qSection(cv, x0, y + h * 0.034f, secSize, R.string.qm_quick_adjust);
        y += h * 0.040f + gap;
        /* HUD switch */
        QItem hud = qItem(QM_HUD);
        if (hud != null) {
            if (qFocusId == QM_HUD) qCard(cv, hud.r, true, false);
            leftText.setTextSize(rowSize);
            leftText.setColor(Color.rgb(240, 236, 232));
            cv.drawText(qs(R.string.qm_hud_compact), x0 + pad2() * 0.4f,
                    hud.r.top + hud.r.height() * 0.42f, leftText);
            qCaption(cv, R.string.qcap_hud, x0 + pad2() * 0.4f,
                    hud.r.top + hud.r.height() * 0.80f,
                    hud.r.width() - h * 0.11f, false);
            qSwitch(cv, x1 - h * 0.045f, hud.r.centerY(), h * 0.075f,
                    showFpsOverlay, true);
        }
        /* CAS switch: disabled, no real path in this build */
        QItem cas = qItem(QM_CAS);
        if (cas != null) {
            if (qFocusId == QM_CAS) qCard(cv, cas.r, true, false);
            leftText.setTextSize(rowSize);
            leftText.setColor(Color.argb(165, 225, 220, 215));
            cv.drawText(qs(R.string.qm_cas), x0 + pad2() * 0.4f,
                    cas.r.top + h * 0.040f, leftText);
            leftText.setTextSize(subSize);
            leftText.setColor(Color.argb(150, 200, 194, 188));
            cv.drawText(qs(R.string.qm_cas_unavail), x0 + pad2() * 0.4f,
                    cas.r.top + h * 0.072f, leftText);
            qSwitch(cv, x1 - h * 0.045f, cas.r.top + h * 0.034f,
                    h * 0.075f, false, false);
        }
        /* FPS cap pills */
        QItem cap = qItem(QM_CAP);
        if (cap != null) {
            if (qFocusId == QM_CAP) qCard(cv, cap.r, true, false);
            leftText.setTextSize(rowSize);
            leftText.setColor(Color.rgb(240, 236, 232));
            cv.drawText(qs(R.string.quick_fps_cap), x0 + pad2() * 0.4f,
                    cap.r.top + cap.r.height() * 0.42f, leftText);
            qCaption(cv, R.string.qcap_fps, x0 + pad2() * 0.4f,
                    cap.r.top + cap.r.height() * 0.80f,
                    (qCapPillCount > 0 && qCapPills[0] != null
                            ? qCapPills[0].left - x0 - pad2()
                            : cap.r.width() * 0.4f), false);
            for (int i = 0; i < qCapPillCount; i++) {
                RectF pr = qCapPills[i];
                boolean sel = qCapValues[i] == fpsCap;
                fill.setColor(sel ? Color.argb(70, 0xF5, 0xC5, 0x18)
                        : Color.argb(150, 52, 48, 50));
                cv.drawRoundRect(pr, pr.height() / 2f, pr.height() / 2f, fill);
                stroke.setStrokeWidth(sel ? 2.6f : 1.6f);
                stroke.setColor(sel ? QM_AMBER
                        : Color.argb(90, 255, 255, 255));
                cv.drawRoundRect(pr, pr.height() / 2f, pr.height() / 2f, stroke);
                smallText.setTextSize(subSize * 1.05f);
                smallText.setColor(sel ? QM_AMBER : Color.rgb(232, 228, 224));
                String label = qCapValues[i] == 0 ? qs(R.string.qm_fps_free)
                        : qCapValues[i] + " FPS";
                cv.drawText(label, pr.centerX(),
                        pr.centerY() + smallText.getTextSize() / 3f, smallText);
            }
            stroke.setStrokeWidth(3f);
        }
        /* Memory actions */
        QItem mem = qItem(QM_MEMSHED);
        if (mem != null) {
            float labelY = mem.r.top - gap - h * 0.011f;
            qSection(cv, x0, labelY, secSize, R.string.qm_memory_actions);
            qCard(cv, mem.r, qFocusId == QM_MEMSHED, true);
            smallText.setTextSize(rowSize);
            smallText.setColor(Color.rgb(245, 240, 236));
            cv.drawText(qMemshedBusy ? qs(R.string.qm_memshed_busy)
                            : "🧹  " + qs(R.string.qm_memshed),
                    mem.r.centerX(), mem.r.top + h * 0.046f, smallText);
            smallText.setTextSize(subSize);
            smallText.setColor(Color.argb(200, 208, 202, 196));
            cv.drawText(qs(R.string.qm_memshed_sub), mem.r.centerX(),
                    mem.r.top + h * 0.082f, smallText);
        }
    }

    private float pad2() { return qPanel.width() * 0.035f; }

    /** Short explanation under a quick-menu label, clipped to the
     *  free width so it never runs under a switch/pill. */
    private void qCaption(Canvas cv, int captionRes, float x, float y,
                          float maxW, boolean centered) {
        if (captionRes == 0) return;
        String s = qs(captionRes);
        leftText.setTextSize(viewH * 0.021f);
        leftText.setColor(Color.argb(205, 207, 201, 187));
        int n = leftText.breakText(s, true, Math.max(10f, maxW), null);
        if (n < s.length()) s = s.substring(0, Math.max(0, n - 1)) + "…";
        float drawX = centered ? x - leftText.measureText(s) / 2f : x;
        cv.drawText(s, drawX, y, leftText);
    }

    private void qRowButton(Canvas cv, int id, String label,
                            boolean amber, boolean enabled) {
        qRowButton(cv, id, label, amber, enabled, 0);
    }

    private void qRowButton(Canvas cv, int id, String label,
                            boolean amber, boolean enabled, int captionRes) {
        QItem it = qItem(id);
        if (it == null) return;
        qCard(cv, it.r, qFocusId == id, amber);
        // Slim yellow left bar on every row.
        fill.setColor(QM_AMBER);
        cv.drawRect(it.r.left, it.r.top + 6, it.r.left + 4,
                it.r.bottom - 6, fill);
        smallText.setTextSize(viewH * 0.028f);
        smallText.setColor(enabled ? Color.rgb(242, 238, 234)
                : Color.argb(150, 210, 205, 200));
        float labelY = captionRes == 0
                ? it.r.centerY() + smallText.getTextSize() / 3f
                : it.r.top + it.r.height() * 0.42f;
        cv.drawText(label, it.r.centerX(), labelY, smallText);
        qCaption(cv, captionRes, it.r.centerX(),
                it.r.top + it.r.height() * 0.78f,
                it.r.width() - pad2() * 2f, true);
    }

    private void qRowSwitch(Canvas cv, int id, String label, boolean on) {
        qRowSwitch(cv, id, label, on, 0);
    }

    private void qRowSwitch(Canvas cv, int id, String label, boolean on,
                            int captionRes) {
        QItem it = qItem(id);
        if (it == null) return;
        if (qFocusId == id) qCard(cv, it.r, true, false);
        fill.setColor(QM_AMBER);
        cv.drawRect(it.r.left, it.r.top + 6, it.r.left + 4,
                it.r.bottom - 6, fill);
        leftText.setTextSize(viewH * 0.029f);
        leftText.setColor(Color.rgb(240, 236, 232));
        float labelY = captionRes == 0
                ? it.r.centerY() + leftText.getTextSize() / 3f
                : it.r.top + it.r.height() * 0.42f;
        cv.drawText(label, it.r.left + pad2() * 0.4f, labelY, leftText);
        qCaption(cv, captionRes, it.r.left + pad2() * 0.4f,
                it.r.top + it.r.height() * 0.78f,
                it.r.width() - viewH * 0.11f, false);
        qSwitch(cv, it.r.right - viewH * 0.045f, it.r.centerY(),
                viewH * 0.075f, on, true);
    }

    private void qRowValue(Canvas cv, int id, String label) {
        qRowValue(cv, id, label, 0);
    }

    private void qRowValue(Canvas cv, int id, String label, int captionRes) {
        QItem it = qItem(id);
        if (it == null) return;
        if (qFocusId == id) qCard(cv, it.r, true, false);
        fill.setColor(QM_AMBER);
        cv.drawRect(it.r.left, it.r.top + 6, it.r.left + 4,
                it.r.bottom - 6, fill);
        leftText.setTextSize(viewH * 0.029f);
        leftText.setColor(Color.rgb(240, 236, 232));
        float labelY = captionRes == 0
                ? it.r.centerY() + leftText.getTextSize() / 3f
                : it.r.top + it.r.height() * 0.42f;
        cv.drawText(label, it.r.left + pad2() * 0.4f, labelY, leftText);
        qCaption(cv, captionRes, it.r.left + pad2() * 0.4f,
                it.r.top + it.r.height() * 0.78f,
                it.r.width() - viewH * 0.11f, false);
        smallText.setTextSize(viewH * 0.030f);
        smallText.setColor(QM_AMBER);
        cv.drawText("‹  ›", it.r.right - viewH * 0.045f,
                it.r.centerY() + smallText.getTextSize() / 3f, smallText);
    }

    private void drawCapturesTab(Canvas cv, float x0, float x1, float y,
                                 float gap, float secSize, float rowSize,
                                 float subSize) {
        int h = viewH;
        qRowButton(cv, QM_CAPTURE, "📷  " + qs(R.string.qm_capture_png),
                true, true, R.string.qcap_capture);
        qRowButton(cv, QM_EXPORT, qs(R.string.quick_export_log), false, true,
                R.string.qcap_export);
        if (cheatScan) drawScanRow(cv);
        QItem exp = qItem(cheatScan ? QM_SCAN : QM_EXPORT);
        float gy = (exp != null ? exp.r.bottom : y) + gap * 3;
        qSection(cv, x0, gy + h * 0.030f, secSize, R.string.qm_captures_recent);
        gy += h * 0.045f + gap;
        if (qThumbs.isEmpty()) {
            leftText.setTextSize(subSize);
            leftText.setColor(Color.argb(180, 205, 198, 192));
            cv.drawText(qs(R.string.qm_captures_empty), x0,
                    gy + h * 0.035f, leftText);
            return;
        }
        float tw = (x1 - x0 - gap * 2) / 3f, th = tw * 9f / 16f;
        for (int i = 0; i < qThumbs.size() && i < 6; i++) {
            float tx = x0 + (i % 3) * (tw + gap);
            float ty = gy + (i / 3) * (th + gap);
            RectF dst = new RectF(tx, ty, tx + tw, ty + th);
            try {
                cv.drawBitmap(qThumbs.get(i), null, dst, null);
            } catch (Throwable ignored) { }
            stroke.setStrokeWidth(1.6f);
            stroke.setColor(Color.argb(90, 255, 255, 255));
            cv.drawRoundRect(dst, 8, 8, stroke);
        }
        stroke.setStrokeWidth(3f);
    }

    /* Scanner mark row: label/caption follow the native state
     * (hp_scan.c), polled on each drawer redraw. States mirror
     * HP_SCAN_*: 0 off, 1 ready, 2 busy, 3 done, 4 error. */
    private void drawScanRow(Canvas cv) {
        long st = 0;
        try { st = Re7Activity.nativeScanStatus(); }
        catch (Throwable ignored) { }
        int state = (int) (st & 0xFF);
        int marks = (int) ((st >> 8) & 0xFF);
        long cand = (st >> 16) & 0xFFFFFFFFL;
        String label;
        int caption;
        if (state == 2) {
            label = qs(R.string.qm_scan_busy, marks + 1);
            caption = R.string.qcap_scan_busy;
        } else if (state == 3) {
            label = qs(R.string.qm_scan_done, cand);
            caption = R.string.qcap_scan_done;
        } else if (state == 4 || state == 0) {
            label = qs(R.string.qm_scan_error);
            caption = R.string.qcap_scan_error;
        } else {
            int next = marks + 1;
            label = marks == 0 ? qs(R.string.qm_scan_mark, next)
                    : qs(R.string.qm_scan_mark_cand, next, cand);
            caption = next == 1 ? R.string.qcap_scan_1
                    : next == 2 ? R.string.qcap_scan_2
                    : next == 3 ? R.string.qcap_scan_3
                    : (next % 2 == 0) ? R.string.qcap_scan_2
                    : R.string.qcap_scan_3;
        }
        qRowButton(cv, QM_SCAN, label, true, state == 1 || state == 4, caption);
    }

    private void drawControlsTab(Canvas cv, float x0, float x1, float y,
                                 float gap, float rowSize, float subSize) {
        qRowSwitch(cv, QM_TOUCH, qs(R.string.quick_touch), shown,
                R.string.qcap_touch);
        qRowValue(cv, QM_SENS, qs(R.string.quick_sens,
                String.format(Locale.US, "%.2f", mouseSens)),
                R.string.qcap_sens);
        qRowValue(cv, QM_RUMBLE, qs(R.string.quick_rumble, rumbleLabel()),
                R.string.qcap_rumble);
        qRowValue(cv, QM_OPACITY,
                qs(R.string.quick_opacity, Math.round(touchOpacity * 100f)),
                R.string.qcap_opacity);
        qRowValue(cv, QM_SCALE, qs(R.string.quick_scale,
                String.format(Locale.US, "%.2f", touchScale)),
                R.string.qcap_scale);
        qRowButton(cv, QM_EDIT, qs(R.string.quick_edit_layout), false, true,
                R.string.qcap_edit);
        qRowButton(cv, QM_RESET, qs(R.string.quick_reset_layout), false, true,
                R.string.qcap_reset);
    }

    private void drawPowerTab(Canvas cv, float x0, float x1, float y,
                              float gap, float rowSize, float subSize) {
        int h = viewH;
        RectF info = new RectF(x0, y + gap * 2, x1,
                y + gap * 2 + h * 0.105f);
        qCard(cv, info, false, false);
        leftText.setTextSize(rowSize * 0.92f);
        leftText.setColor(Color.rgb(240, 236, 232));
        cv.drawText(qs(R.string.qm_power_info,
                        qBatteryPct >= 0 ? qBatteryPct + "%" : "--%",
                        qBatteryTempC >= 0 ? qBatteryTempC + "°C" : "--°C"),
                info.left + pad2(), info.top + h * 0.042f, leftText);
        leftText.setTextSize(subSize);
        leftText.setColor(Color.argb(200, 205, 198, 192));
        cv.drawText(qs(R.string.qcap_power) + " · "
                        + qs(R.string.qm_ram_thermal_sub, thermalLabel()),
                info.left + pad2(), info.top + h * 0.080f, leftText);
        qRowButton(cv, QM_BACKUP, qs(R.string.qm_backup_save), true, true,
                R.string.qcap_backup);
        boolean saved = cacheSavedMs != 0
                && android.os.SystemClock.uptimeMillis() - cacheSavedMs <= 2500;
        qRowButton(cv, QM_SAVECACHE,
                qs(saved ? R.string.quick_cache_saved
                        : R.string.quick_save_cache), false, true,
                R.string.qcap_savecache);
        qRowSwitch(cv, QM_PDATA, qs(R.string.quick_pdata), precompileAll,
                R.string.qcap_pdata);
        /* No user pause path exists (menu must not pause the surface);
         * drawn disabled and labelled, never faked. */
        QItem pause = qItem(QM_PAUSE);
        if (pause != null) {
            if (qFocusId == QM_PAUSE) qCard(cv, pause.r, true, false);
            leftText.setTextSize(rowSize);
            leftText.setColor(Color.argb(150, 220, 215, 210));
            cv.drawText(qs(R.string.qm_pause), pause.r.left + pad2() * 0.4f,
                    pause.r.top + h * 0.038f, leftText);
            leftText.setTextSize(subSize);
            leftText.setColor(Color.argb(140, 200, 194, 188));
            cv.drawText(qs(R.string.qm_pause_unavail),
                    pause.r.left + pad2() * 0.4f,
                    pause.r.top + h * 0.068f, leftText);
        }
        qRowButton(cv, QM_EXIT,
                qs(exitConfirmArmed() ? R.string.quick_exit_confirm
                        : R.string.quick_exit_to_launcher), false, true,
                R.string.qcap_exit);
        qRowButton(cv, QM_RESUME, qs(R.string.quick_resume), false, true,
                R.string.qcap_resume);
    }

    /* ---- actions (existing paths only) ---- */
    private void qSetCap(int cap) {
        fpsCap = FpsCap.normalize(cap);
        prefs.edit().putInt(Launcher.PREF_FPS, fpsCap).apply();
        try {
            if (getContext() instanceof Re7Activity)
                ((Re7Activity) getContext()).onUserFpsCap(fpsCap);
            else Re7Activity.nativeSetFpsCap(fpsCap);
        } catch (Throwable ignored) { }
        invalidate();
    }

    private void qCycleCap(int dir) {
        int idx = 0;
        for (int i = 0; i < qCapPillCount; i++)
            if (qCapValues[i] == fpsCap) idx = i;
        int n = qCapPillCount > 0 ? qCapPillCount : 1;
        qSetCap(qCapValues[(idx + dir + n) % n]);
    }

    private float qStepValue(float cur, float[] steps, int dir) {
        int best = 0;
        float bestD = 999f;
        for (int i = 0; i < steps.length; i++) {
            float d = Math.abs(cur - steps[i]);
            if (d < bestD) { bestD = d; best = i; }
        }
        int n = steps.length;
        return steps[dir == 0 ? (best + 1) % n
                : (best + dir + n) % n];
    }

    /* dir: -1 left, 0 tap/A, +1 right (steppers and pills use it). */
    private void qActivate(int id, int dir) {
        switch (id) {
            case QM_CLOSE: closeDrawer(); return;
            case QM_GEAR: setQTab(QM_TAB_CONTROLS); return;
            case QM_HUD:
                showFpsOverlay = !showFpsOverlay;
                prefs.edit().putBoolean(PREF_FPS_OVERLAY, showFpsOverlay)
                        .putBoolean(Launcher.PREF_FPS_HUD, showFpsOverlay)
                        .apply();
                break;
            case QM_CAS: /* disabled: no CAS path in this build */ break;
            case QM_CAP: qCycleCap(dir == 0 ? 1 : dir); return;
            case QM_MEMSHED: runMemshed(); break;
            case QM_CAPTURE:
                closeDrawer();
                if (getContext() instanceof Re7Activity)
                    ((Re7Activity) getContext()).captureScreenshot();
                return;
            case QM_EXPORT:
                if (getContext() instanceof Re7Activity)
                    ((Re7Activity) getContext()).exportLogFromGame();
                break;
            case QM_SCAN: {
                int state = 0;
                try { state = Re7Activity.nativeScanMark(); }
                catch (Throwable ignored) { }
                if (state == 2)
                    android.widget.Toast.makeText(getContext(),
                            qs(R.string.qm_scan_started),
                            android.widget.Toast.LENGTH_LONG).show();
                else if (state == 3)
                    android.widget.Toast.makeText(getContext(),
                            qs(R.string.qcap_scan_done),
                            android.widget.Toast.LENGTH_LONG).show();
                else /* off/error: never swallow the tap silently */
                    android.widget.Toast.makeText(getContext(),
                            qs(R.string.qm_scan_error),
                            android.widget.Toast.LENGTH_LONG).show();
                break;
            }
            case QM_TOUCH:
                shown = !shown;
                if (!shown) release();
                break;
            case QM_EDIT:
                editMode = true;
                shown = true;
                drawerOpen = false;
                release();
                break;
            case QM_RESET: resetLayout(); break;
            case QM_OPACITY:
                touchOpacity = qStepValue(touchOpacity, OPACITIES, dir);
                prefs.edit().putFloat(Launcher.PREF_TOUCH_OPACITY,
                        touchOpacity).apply();
                break;
            case QM_SCALE:
                touchScale = qStepValue(touchScale, SCALES, dir);
                prefs.edit().putFloat(Launcher.PREF_TOUCH_SCALE,
                        touchScale).apply();
                recomputeLayout();
                break;
            case QM_SENS:
                mouseSens = qStepValue(mouseSens, SENS_STEPS, dir);
                prefs.edit().putFloat(Launcher.PREF_MOUSE_SENS, mouseSens)
                        .apply();
                try { Re7Activity.nativeSetMouseSens(mouseSens); }
                catch (Throwable ignored) { }
                break;
            case QM_RUMBLE: {
                int[] order = { 3, 1, 2, 0 };
                int idx = 0;
                for (int i = 0; i < order.length; i++)
                    if (order[i] == rumbleMode) idx = i;
                int n = order.length;
                rumbleMode = order[dir == 0 ? (idx + 1) % n
                        : (idx + dir + n) % n];
                prefs.edit().putInt(Launcher.PREF_RUMBLE, rumbleMode).apply();
                try { Re7Activity.nativeSetRumbleMode(rumbleMode); }
                catch (Throwable ignored) { }
                break;
            }
            case QM_BACKUP:
                if (getContext() instanceof Re7Activity)
                    ((Re7Activity) getContext()).backupSaveFromGame();
                break;
            case QM_PAUSE: /* disabled, see drawPowerTab */ break;
            case QM_SAVECACHE:
                try { Re7Activity.nativeSyncCaches(); }
                catch (Throwable ignored) { }
                cacheSavedMs = android.os.SystemClock.uptimeMillis();
                break;
            case QM_PDATA:
                precompileAll = !precompileAll;
                prefs.edit().putBoolean(Launcher.PREF_JIT_PRECOMPILE_ALL,
                        precompileAll).apply();
                try {
                    java.io.File cancel = new java.io.File(
                            Launcher.jitCacheDir(
                                    (android.app.Activity) getContext()),
                            "precompile_all.cancel");
                    if (!precompileAll) {
                        cancel.getParentFile().mkdirs();
                        new java.io.FileOutputStream(cancel).close();
                    } else if (cancel.exists()) {
                        cancel.delete();
                    }
                } catch (Throwable ignored) { }
                break;
            case QM_EXIT:
                if (exitConfirmArmed()) {
                    exitConfirmArmedMs = 0;
                    drawerOpen = false;
                    release();
                    if (getContext() instanceof Re7Activity)
                        ((Re7Activity) getContext()).exitToLauncher();
                } else {
                    exitConfirmArmedMs =
                            android.os.SystemClock.uptimeMillis();
                }
                break;
            case QM_RESUME: closeDrawer(); return;
            default:
                if (id >= QM_ID_TAB && id < QM_ID_TAB + 4) {
                    setQTab(id - QM_ID_TAB);
                    return;
                }
                break;
        }
        invalidate();
    }

    private void runMemshed() {
        if (qMemshedBusy) return;
        qMemshedBusy = true;
        invalidate();
        new Thread(() -> {
            /* Real Java-heap GC only; native memshed stays automatic.
             * Report measured free RAM after, not a promised delta. */
            try {
                System.gc();
                Thread.sleep(200);
            } catch (Throwable ignored) { }
            final int free = ramFreePct();
            post(() -> {
                qMemshedBusy = false;
                android.widget.Toast.makeText(getContext(),
                        qs(R.string.qm_memshed_done,
                                free >= 0 ? free : 0),
                        android.widget.Toast.LENGTH_SHORT).show();
                invalidate();
            });
        }, "quick-memshed").start();
    }

    private void loadThumbsAsync() {
        if (qThumbsLoading) return;
        qThumbsLoading = true;
        new Thread(() -> {
            java.util.ArrayList<android.graphics.Bitmap> out =
                    new java.util.ArrayList<>();
            try {
                android.content.ContentResolver cr =
                        getContext().getContentResolver();
                String[] proj = {
                        android.provider.MediaStore.Images.Media._ID };
                String sel = android.provider.MediaStore.Images.Media
                        .RELATIVE_PATH + " LIKE ?";
                String[] args = { "Pictures/RE7Recomp%" };
                try (android.database.Cursor c = cr.query(
                        android.provider.MediaStore.Images.Media
                                .EXTERNAL_CONTENT_URI, proj, sel, args,
                        android.provider.MediaStore.Images.Media
                                .DATE_ADDED + " DESC")) {
                    while (c != null && c.moveToNext() && out.size() < 6) {
                        long id = c.getLong(0);
                        android.net.Uri uri = android.content
                                .ContentUris.withAppendedId(
                                android.provider.MediaStore.Images.Media
                                        .EXTERNAL_CONTENT_URI, id);
                        try {
                            android.graphics.Bitmap b = cr.loadThumbnail(
                                    uri, new android.util.Size(320, 180),
                                    null);
                            if (b != null) out.add(b);
                        } catch (Throwable ignored) { }
                    }
                }
            } catch (Throwable ignored) { }
            post(() -> {
                for (android.graphics.Bitmap b : qThumbs) {
                    try { b.recycle(); } catch (Throwable ignored) { }
                }
                qThumbs.clear();
                qThumbs.addAll(out);
                qThumbsLoading = false;
                if (drawerOpen) invalidate();
            });
        }, "quick-thumbs").start();
    }

    private void handleDrawerTap(float x, float y) {
        layoutQuickMenu();
        float lx = x - qSlideOffset();
        if (lx < qPanel.left) { closeDrawer(); return; }
        if (qTab == QM_TAB_PERF) {
            for (int i = 0; i < qCapPillCount; i++) {
                if (qCapPills[i] != null && qCapPills[i].contains(lx, y)) {
                    qFocusId = QM_CAP;
                    qSetCap(qCapValues[i]);
                    return;
                }
            }
        }
        for (QItem it : qItems) {
            if (it.r.contains(lx, y)) {
                qFocusId = it.id;
                qActivate(it.id, 0);
                return;
            }
        }
    }

    /* Gamepad navigation, called by Re7Activity.dispatchKeyEvent
     * while the menu is open; every key is consumed there so nothing
     * reaches the game. Returns true when handled. */
    boolean handleNavKey(int keyCode) {
        if (!drawerOpen) return false;
        layoutQuickMenu();
        switch (keyCode) {
            case android.view.KeyEvent.KEYCODE_DPAD_UP:
                qMoveFocus(-1); return true;
            case android.view.KeyEvent.KEYCODE_DPAD_DOWN:
                qMoveFocus(1); return true;
            case android.view.KeyEvent.KEYCODE_DPAD_LEFT:
                qNavHorizontal(-1); return true;
            case android.view.KeyEvent.KEYCODE_DPAD_RIGHT:
                qNavHorizontal(1); return true;
            case android.view.KeyEvent.KEYCODE_BUTTON_L1:
                setQTab((qTab + 3) % 4); return true;
            case android.view.KeyEvent.KEYCODE_BUTTON_R1:
                setQTab((qTab + 1) % 4); return true;
            case android.view.KeyEvent.KEYCODE_BUTTON_A:
            case android.view.KeyEvent.KEYCODE_ENTER:
            case android.view.KeyEvent.KEYCODE_DPAD_CENTER:
                qActivate(qFocusId, 0); return true;
            case android.view.KeyEvent.KEYCODE_BUTTON_B:
            case android.view.KeyEvent.KEYCODE_BACK:
            case android.view.KeyEvent.KEYCODE_BUTTON_X:
                closeDrawer(); return true;
            default:
                return true; /* swallow the rest: no game input */
        }
    }

    /* Analog stick / hat navigation with edge trigger + repeat. */
    void handleNavAxis(float ax, float ay) {
        if (!drawerOpen) return;
        int dx = ax > 0.6f ? 1 : ax < -0.6f ? -1 : 0;
        int dy = ay > 0.6f ? 1 : ay < -0.6f ? -1 : 0;
        long now = android.os.SystemClock.uptimeMillis();
        if (dx == 0 && dy == 0) { qAxisDirX = qAxisDirY = 0; return; }
        boolean fresh = dx != qAxisDirX || dy != qAxisDirY;
        if (!fresh && now - qAxisLastMs < 240) return;
        qAxisDirX = dx;
        qAxisDirY = dy;
        qAxisLastMs = now;
        layoutQuickMenu();
        if (dy != 0) qMoveFocus(dy);
        else if (dx != 0) qNavHorizontal(dx);
    }

    private void qMoveFocus(int dir) {
        /* Up from the first row lands on the current tab; down from
         * a tab lands on the first row (Steam Deck feel). */
        if (dir < 0 && qFocusId == firstContentId(qTab)) {
            qFocusId = QM_ID_TAB + qTab;
            invalidate();
            return;
        }
        if (dir > 0 && qFocusId >= QM_ID_TAB && qFocusId < QM_ID_TAB + 4) {
            qFocusId = firstContentId(qTab);
            invalidate();
            return;
        }
        java.util.ArrayList<Integer> ids = new java.util.ArrayList<>();
        for (QItem it : qItems) {
            if (it.id == QM_CLOSE || it.id == QM_GEAR) continue;
            ids.add(it.id);
        }
        if (ids.isEmpty()) return;
        int idx = ids.indexOf(qFocusId);
        if (idx < 0) idx = 0;
        else idx = (idx + dir + ids.size()) % ids.size();
        qFocusId = ids.get(idx);
        invalidate();
    }

    private void qNavHorizontal(int dir) {
        if (qFocusId >= QM_ID_TAB && qFocusId < QM_ID_TAB + 4) {
            setQTab((qTab + dir + 4) % 4);
            qFocusId = QM_ID_TAB + qTab;
            invalidate();
            return;
        }
        switch (qFocusId) {
            case QM_CAP: case QM_OPACITY: case QM_SCALE:
            case QM_SENS: case QM_RUMBLE:
                qActivate(qFocusId, dir);
                break;
            case QM_HUD: case QM_TOUCH: case QM_PDATA:
                qActivate(qFocusId, 0);
                break;
            default:
                qMoveFocus(dir);
                break;
        }
    }

    private int hit(float x, float y) {
        if (gearBtn.contains(x, y)) return -5;
        if (toggle.contains(x, y)) return -3;
        if (!shown && !editMode) return -2;
        float dx = x - stickCx, dy = y - stickCy;
        if (dx * dx + dy * dy < stickR * stickR * (editMode ? 1.25f : 1.9f)) return -1;
        float rdx = x - rStickCx, rdy = y - rStickCy;
        if (rdx * rdx + rdy * rdy < rStickR * rStickR * (editMode ? 1.25f : 1.9f)) return -4;
        for (int i = 0; i < btns.length; i++) {
            RectF r = new RectF(btns[i].r);
            r.inset(-r.width() * 0.14f, -r.height() * 0.14f);
            if (r.contains(x, y)) return i;
        }
        return -2;
    }

    private static boolean isMouseEvent(MotionEvent e) {
        int src = e.getSource();
        if ((src & InputDevice.SOURCE_GAMEPAD) == InputDevice.SOURCE_GAMEPAD
                || (src & InputDevice.SOURCE_JOYSTICK) == InputDevice.SOURCE_JOYSTICK)
            return false;
        if ((src & InputDevice.SOURCE_MOUSE) == InputDevice.SOURCE_MOUSE
                || (src & InputDevice.SOURCE_MOUSE_RELATIVE) == InputDevice.SOURCE_MOUSE_RELATIVE)
            return true;
        return e.getPointerCount() > 0 && e.getToolType(0) == MotionEvent.TOOL_TYPE_MOUSE;
    }

    private void syncMouseButtons(int cur) {
        int diff = cur ^ lastMouseBtns;
        if (diff == 0) return;
        lastMouseBtns = cur;
        if ((diff & MotionEvent.BUTTON_PRIMARY) != 0)
            Re7Activity.nativeMouseButton(1, (cur & MotionEvent.BUTTON_PRIMARY) != 0);
        if ((diff & MotionEvent.BUTTON_SECONDARY) != 0)
            Re7Activity.nativeMouseButton(2, (cur & MotionEvent.BUTTON_SECONDARY) != 0);
        if ((diff & MotionEvent.BUTTON_TERTIARY) != 0)
            Re7Activity.nativeMouseButton(3, (cur & MotionEvent.BUTTON_TERTIARY) != 0);
        if ((diff & MotionEvent.BUTTON_BACK) != 0)
            Re7Activity.nativeMouseButton(4, (cur & MotionEvent.BUTTON_BACK) != 0);
        if ((diff & MotionEvent.BUTTON_FORWARD) != 0)
            Re7Activity.nativeMouseButton(5, (cur & MotionEvent.BUTTON_FORWARD) != 0);
    }

    public boolean handleCapturedPointerEvent(MotionEvent e) {
        if (drawerOpen) { syncMouseButtons(0); return true; }
        int a = e.getActionMasked();
        switch (a) {
        case MotionEvent.ACTION_MOVE:
        case MotionEvent.ACTION_HOVER_MOVE: {
            float dx = e.getX(), dy = e.getY();
            if (dx != 0f || dy != 0f) Re7Activity.nativeMouseMove(dx, dy, true);
            syncMouseButtons(e.getButtonState());
            return true;
        }
        case MotionEvent.ACTION_BUTTON_PRESS:
        case MotionEvent.ACTION_BUTTON_RELEASE:
        case MotionEvent.ACTION_DOWN:
        case MotionEvent.ACTION_UP: {
            syncMouseButtons(e.getButtonState());
            return true;
        }
        case MotionEvent.ACTION_SCROLL: {
            float v = e.getAxisValue(MotionEvent.AXIS_VSCROLL);
            if (v != 0f) Re7Activity.nativeMouseWheel(Math.round(v * 120f));
            return true;
        }
        default:
            syncMouseButtons(e.getButtonState());
            return true;
        }
    }

    @Override public boolean onGenericMotionEvent(MotionEvent e) {
        if (drawerOpen && isMouseEvent(e)) return true;
        if (isMouseEvent(e)) {
            int a = e.getActionMasked();
            if (a == MotionEvent.ACTION_HOVER_MOVE) {
                float nx, ny;
                if (gameSurface != null && gameSurface.getWidth() > 0 && gameSurface.getHeight() > 0) {
                    nx = Math.max(0f, Math.min(1f, (e.getX() - gameSurface.getX()) / gameSurface.getWidth()));
                    ny = Math.max(0f, Math.min(1f, (e.getY() - gameSurface.getY()) / gameSurface.getHeight()));
                } else {
                    nx = e.getX() / Math.max(1, getWidth());
                    ny = e.getY() / Math.max(1, getHeight());
                }
                Re7Activity.nativeMouseMove(nx, ny, false);
                return true;
            }
            if (a == MotionEvent.ACTION_SCROLL) {
                float v = e.getAxisValue(MotionEvent.AXIS_VSCROLL);
                if (v != 0f) Re7Activity.nativeMouseWheel(Math.round(v * 120f));
                return true;
            }
            if (a == MotionEvent.ACTION_BUTTON_PRESS || a == MotionEvent.ACTION_BUTTON_RELEASE) {
                if (a == MotionEvent.ACTION_BUTTON_PRESS) ensureMouseCapture();
                syncMouseButtons(e.getButtonState());
                return true;
            }
        }
        return false;
    }

    @Override public boolean onTouchEvent(MotionEvent e) {
        if (isMouseEvent(e)) {
            int a = e.getActionMasked();
            if (drawerOpen) {
                if (a == MotionEvent.ACTION_DOWN)
                    handleDrawerTap(e.getX(), e.getY());
                return true;
            }
            if (a == MotionEvent.ACTION_DOWN) {
                if (gearBtn.contains(e.getX(), e.getY())) {
                    if (drawerOpen) closeDrawer(); else openDrawer();
                    return true;
                }
                if (drawerOpen) { handleDrawerTap(e.getX(), e.getY()); return true; }
                if (toggle.contains(e.getX(), e.getY())) {
                    shown = !shown; release(); invalidate(); return true;
                }
                ensureMouseCapture();
            }
            if (a == MotionEvent.ACTION_DOWN || a == MotionEvent.ACTION_UP
                    || a == MotionEvent.ACTION_BUTTON_PRESS || a == MotionEvent.ACTION_BUTTON_RELEASE) {
                int bs = e.getButtonState();
                if (a == MotionEvent.ACTION_DOWN && bs == 0) bs = MotionEvent.BUTTON_PRIMARY;
                syncMouseButtons(bs);
            } else if (a == MotionEvent.ACTION_MOVE) {
                float nx = e.getX() / Math.max(1, getWidth());
                float ny = e.getY() / Math.max(1, getHeight());
                Re7Activity.nativeMouseMove(nx, ny, false);
                syncMouseButtons(e.getButtonState());
            } else if (a == MotionEvent.ACTION_CANCEL) {
                syncMouseButtons(0);
            }
            return true;
        }

        int a = e.getActionMasked(), idx = e.getActionIndex(), id = e.getPointerId(idx);

        /* Quick Settings Drawer intercepts touches cleanly */
        if (drawerOpen) {
            if (a == MotionEvent.ACTION_DOWN)
                handleDrawerTap(e.getX(idx), e.getY(idx));
            return true;
        }

        /* Drag-to-reposition Layout Edit Mode */
        if (editMode) {
            float tx = e.getX(idx), ty = e.getY(idx);
            if (a == MotionEvent.ACTION_DOWN) {
                if (editDoneBtn.contains(tx, ty) || toggle.contains(tx, ty)) {
                    editMode = false;
                    dragTarget = -99;
                    saveLayout();
                    if (gameSurface != null) gameSurface.requestFocus();
                    invalidate();
                    return true;
                }
                if (gearBtn.contains(tx, ty)) {
                    dragTarget = -99;
                    saveLayout();
                    openDrawer();
                    return true;
                }
                int h = hit(tx, ty);
                if (h == -1 || h == -4 || h >= 0) {
                    dragTarget = h;
                    dragLastX = tx;
                    dragLastY = ty;
                    invalidate();
                }
            } else if (a == MotionEvent.ACTION_MOVE && dragTarget != -99 && viewW > 0 && viewH > 0) {
                float dx = (e.getX() - dragLastX) / viewW;
                float dy = (e.getY() - dragLastY) / viewH;
                dragLastX = e.getX();
                dragLastY = e.getY();
                if (dragTarget == -1) {
                    lStickOffX = Math.max(-0.85f, Math.min(0.85f, lStickOffX + dx));
                    lStickOffY = Math.max(-0.85f, Math.min(0.85f, lStickOffY + dy));
                } else if (dragTarget == -4) {
                    rStickOffX = Math.max(-0.85f, Math.min(0.85f, rStickOffX + dx));
                    rStickOffY = Math.max(-0.85f, Math.min(0.85f, rStickOffY + dy));
                } else if (dragTarget >= 0 && dragTarget < btns.length) {
                    btns[dragTarget].offX = Math.max(-0.85f, Math.min(0.85f, btns[dragTarget].offX + dx));
                    btns[dragTarget].offY = Math.max(-0.85f, Math.min(0.85f, btns[dragTarget].offY + dy));
                }
                recomputeLayout();
                invalidate();
            } else if (a == MotionEvent.ACTION_UP || a == MotionEvent.ACTION_CANCEL) {
                if (dragTarget != -99) {
                    dragTarget = -99;
                    saveLayout();
                    invalidate();
                }
            }
            return true;
        }

        switch (a) {
        case MotionEvent.ACTION_DOWN: case MotionEvent.ACTION_POINTER_DOWN: {
            int h = hit(e.getX(idx), e.getY(idx));
            if (h == -5) {
                openDrawer();
                return true;
            }
            if (h == -3) { shown = !shown; release(); invalidate(); return true; }
            owner.put(id, h);
            if (h == -2) { rsX0 = lookX = e.getX(idx); rsY0 = lookY = e.getY(idx); rsT0 = e.getEventTime(); rsMoved = false; }
            if (h >= 0) { held |= btns[h].bits; send(); }
            move(e);
            return true;
        }
        case MotionEvent.ACTION_MOVE:
            move(e);
            return true;
        case MotionEvent.ACTION_UP: case MotionEvent.ACTION_POINTER_UP: case MotionEvent.ACTION_CANCEL: {
            Integer h = owner.get(id);
            owner.remove(id);
            if (a == MotionEvent.ACTION_CANCEL || a == MotionEvent.ACTION_UP) owner.clear();
            if (h != null) {
                if (h == -1) { lx = 0; ly = 0; }
                if (h == -4) { rx = 0; ry = 0; }
                if (h == -2) {
                    if (!rsMoved && e.getEventTime() - rsT0 < 300) {
                        float tx = e.getX(idx), ty = e.getY(idx);
                        float nx, ny;
                        if (gameSurface != null && gameSurface.getWidth() > 0 && gameSurface.getHeight() > 0) {
                            nx = Math.max(0f, Math.min(1f, (tx - gameSurface.getX()) / gameSurface.getWidth()));
                            ny = Math.max(0f, Math.min(1f, (ty - gameSurface.getY()) / gameSurface.getHeight()));
                        } else {
                            nx = tx / Math.max(1, getWidth());
                            ny = ty / Math.max(1, getHeight());
                        }
                        Re7Activity.nativeTap(nx, ny);
                    }
                }
                if (h >= 0) held &= ~btns[h].bits;
            }
            if (owner.size() == 0) { held = 0; lx = ly = rx = ry = 0; }
            send();
            return true;
        }
        }
        return true;
    }

    private void move(MotionEvent e) {
        boolean padChanged = false;
        for (int i = 0; i < e.getPointerCount(); i++) {
            Integer h = owner.get(e.getPointerId(i));
            if (h == null) continue;
            float x = e.getX(i), y = e.getY(i);
            if (h == -1) {
                float dx = (x - stickCx) / stickR, dy = (y - stickCy) / stickR, m = (float) Math.hypot(dx, dy);
                if (m > 1) { dx /= m; dy /= m; }
                if (dx != lx || -dy != ly) { lx = dx; ly = -dy; padChanged = true; }
            } else if (h == -4) {
                float dx = (x - rStickCx) / rStickR, dy = (y - rStickCy) / rStickR, m = (float) Math.hypot(dx, dy);
                if (m > 1) { dx /= m; dy /= m; }
                if (dx != rx || -dy != ry) { rx = dx; ry = -dy; padChanged = true; }
            } else if (h == -2) {
                if (Math.hypot(x - rsX0, y - rsY0) > Math.max(stickR * 0.15f, 12f)) rsMoved = true;
                if (rsMoved) Re7Activity.nativeLook((x - lookX) * LOOK_GAIN / getWidth(), (y - lookY) * LOOK_GAIN / getHeight());
                lookX = x; lookY = y;
            }
        }
        if (padChanged) send();
    }

    private void release() { owner.clear(); held = 0; lx = ly = rx = ry = 0; send(); }

    private void send() {
        Re7Activity.nativeSetPad(held & 0xFFFF, (held & LT) != 0 ? 255 : 0, (held & RT) != 0 ? 255 : 0,
                (int) (lx * 32767), (int) (ly * 32767), (int) (rx * 32767), (int) (ry * 32767));
        invalidate();
    }
}
