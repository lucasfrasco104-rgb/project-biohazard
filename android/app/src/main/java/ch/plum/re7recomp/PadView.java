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
 * hardware mice + drag-to-customize touch layout + live non-focus-stealing Quick Settings Drawer.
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
    private final RectF drawerRect = new RectF();
    private final RectF drawerClose = new RectF();
    private final RectF[] drawerRows = new RectF[15];
    private int fpsCap = 30;
    private boolean precompileAll;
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
            if (showFpsOverlay || drawerOpen) {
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
        for (int i = 0; i < drawerRows.length; i++) drawerRows[i] = new RectF();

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

        /* Quick Menu card (centered frosted-glass card, photo layout).
         * Overlay only: the SDL surface below is never resized. */
        float dw = Math.min(w * 0.52f, u * 10.5f);
        float dh = Math.min(h - u * 0.8f, u * 11.2f);
        float dl = (w - dw) / 2f;
        float dt = (h - dh) / 2f;
        drawerRect.set(dl, dt, dl + dw, dt + dh);
        drawerClose.set(drawerRect.right - u * 1.1f, drawerRect.top + u * 0.2f,
                        drawerRect.right - u * 0.25f, drawerRect.top + u * 0.95f);
        float headerH = u * 1.45f;
        float pad = u * 0.22f;
        float rowH = (dh - headerH - pad * (drawerRows.length + 1)) / drawerRows.length;
        for (int i = 0; i < drawerRows.length; i++) {
            float ry0 = dt + headerH + pad + i * (rowH + pad);
            drawerRows[i].set(dl + u * 0.35f, ry0, dl + dw - u * 0.35f, ry0 + rowH);
        }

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
        /* Top-left live FPS + DXVK pill */
        if (showFpsOverlay) {
            int fps10 = 0;
            String dxvk = "";
            try {
                fps10 = Re7Activity.nativeGetFpsTenths();
                dxvk = Re7Activity.nativeGetDxvkName();
            } catch (Throwable ignored) { }
            float fps = fps10 / 10.0f;
            String label = fps > 0.5f
                    ? String.format(Locale.US, "●  %.0f FPS  |  %.1f ms", fps, 1000.0f / fps)
                    : "●  -- FPS  |  -- ms";
            float tw = smallText.measureText(label);
            float u = Math.min(viewW, viewH) / 12f;
            RectF pill = new RectF(u * 0.4f, u * 0.38f, u * 0.95f + tw, u * 1.10f);
            fill.setColor(Color.argb(153, 8, 8, 10));
            stroke.setColor(Color.argb(90, 255, 255, 255));
            cv.drawRoundRect(pill, 12, 12, fill);
            cv.drawRoundRect(pill, 12, 12, stroke);
            smallText.setColor(Color.argb(240, 245, 242, 238));
            cv.drawText(label, pill.centerX(), pill.centerY() + smallText.getTextSize() / 3f, smallText);
        }

        /* Top-right buttons: [⚙] [Pad] */
        fill.setColor(drawerOpen ? Color.argb(190, 218, 56, 58) : Color.argb(105, 0, 0, 0));
        stroke.setColor(Color.argb(180, 255, 255, 255));
        cv.drawRoundRect(gearBtn, 12, 12, fill);
        cv.drawRoundRect(gearBtn, 12, 12, stroke);
        smallText.setColor(Color.argb(235, 255, 255, 255));
        cv.drawText(drawerOpen ? "✕" : "❚❚", gearBtn.centerX(), gearBtn.centerY() + smallText.getTextSize() / 3f, smallText);

        fill.setColor(Color.argb(105, 0, 0, 0));
        cv.drawRoundRect(toggle, 12, 12, fill);
        cv.drawRoundRect(toggle, 12, 12, stroke);
        cv.drawText(shown ? "Pad ✕" : "Pad", toggle.centerX(), toggle.centerY() + smallText.getTextSize() / 3f, smallText);

        if (shown || editMode) {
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
                        : down ? Color.argb(alpha(190), 218, 56, 58)
                        : Color.argb(alpha(85), 0, 0, 0));
                if (b.round) { cv.drawOval(b.r, fill); cv.drawOval(b.r, stroke); }
                else { cv.drawRoundRect(b.r, 14, 14, fill); cv.drawRoundRect(b.r, 14, 14, stroke); }
                cv.drawText(b.label, b.r.centerX(), b.r.centerY() + text.getTextSize() / 3f, text);
            }
        }

        if (editMode) {
            float u = Math.min(viewW, viewH) / 12f;
            RectF banner = new RectF(viewW / 2f - u * 4.5f, u * 1.32f, viewW / 2f + u * 4.5f, u * 2.02f);
            fill.setColor(Color.argb(200, 28, 22, 14));
            stroke.setColor(Color.argb(235, 255, 196, 64));
            cv.drawRoundRect(banner, 14, 14, fill);
            cv.drawRoundRect(banner, 14, 14, stroke);
            smallText.setColor(Color.argb(245, 255, 214, 102));
            cv.drawText("EDIT LAYOUT — Drag any stick or button", banner.centerX(), banner.centerY() + smallText.getTextSize() / 3f, smallText);

            fill.setColor(Color.argb(220, 48, 168, 84));
            stroke.setColor(Color.argb(240, 255, 255, 255));
            cv.drawRoundRect(editDoneBtn, 12, 12, fill);
            cv.drawRoundRect(editDoneBtn, 12, 12, stroke);
            smallText.setColor(Color.WHITE);
            cv.drawText("Done", editDoneBtn.centerX(), editDoneBtn.centerY() + smallText.getTextSize() / 3f, smallText);
        }

        if (drawerOpen) {
            drawQuickDrawer(cv);
        }
    }

    private String onOff(boolean v) {
        return getContext().getString(v ? R.string.quick_on : R.string.quick_off);
    }

    private void drawQuickDrawer(Canvas cv) {
        float u = Math.min(viewW, viewH) / 12f;
        /* Dim backdrop + centered frosted graphite card, red-amber accents. */
        fill.setColor(Color.argb(120, 0, 0, 0));
        cv.drawRect(0, 0, viewW, viewH, fill);
        fill.setColor(Color.argb(238, 22, 20, 24));
        stroke.setColor(Color.argb(200, 201, 58, 34));
        cv.drawRoundRect(drawerRect, 24, 24, fill);
        cv.drawRoundRect(drawerRect, 24, 24, stroke);

        leftText.setColor(Color.rgb(245, 240, 236));
        leftText.setTextSize(u * 0.42f);
        cv.drawText(getContext().getString(R.string.quick_title),
                drawerRect.left + u * 0.45f, drawerRect.top + u * 0.62f, leftText);
        leftText.setTextSize(u * 0.30f);
        leftText.setColor(Color.rgb(190, 160, 150));
        String ver = "";
        try { ver = BuildConfig.VERSION_NAME; } catch (Throwable ignored) { }
        cv.drawText(getContext().getString(R.string.quick_subtitle, ver),
                drawerRect.left + u * 0.45f, drawerRect.top + u * 1.08f, leftText);
        leftText.setTextSize(u * 0.35f);

        fill.setColor(Color.argb(150, 60, 54, 58));
        stroke.setColor(Color.argb(170, 255, 255, 255));
        cv.drawRoundRect(drawerClose, 10, 10, fill);
        cv.drawRoundRect(drawerClose, 10, 10, stroke);
        smallText.setColor(Color.WHITE);
        cv.drawText("✕", drawerClose.centerX(), drawerClose.centerY() + smallText.getTextSize() / 3f, smallText);

        boolean saved = cacheSavedMs != 0
                && android.os.SystemClock.uptimeMillis() - cacheSavedMs <= 2500;
        String[] labels = {
            getContext().getString(R.string.quick_touch) + "        " + onOff(shown),
            getContext().getString(R.string.quick_hud) + "        " + onOff(showFpsOverlay),
            getContext().getString(R.string.quick_pdata) + "        " + onOff(precompileAll),
            getContext().getString(R.string.quick_fps_cap) + "        "
                    + (fpsCap == 30 ? "[ 30 ]" : "30") + "  |  "
                    + (fpsCap == 40 ? "[ 40 ]" : "40") + "  |  "
                    + (fpsCap == 48 ? "[ 48 ]" : "48") + "  |  "
                    + (fpsCap == 60 ? "[ 60 ]" : "60"),
            getContext().getString(saved ? R.string.quick_cache_saved : R.string.quick_save_cache),
            getContext().getString(R.string.quick_export_log),
            getContext().getString(R.string.quick_edit_layout),
            getContext().getString(R.string.quick_reset_layout),
            getContext().getString(R.string.quick_opacity, Math.round(touchOpacity * 100f)),
            getContext().getString(R.string.quick_scale,
                    String.format(Locale.US, "%.2f", touchScale)),
            getContext().getString(R.string.quick_sens,
                    String.format(Locale.US, "%.2f", mouseSens)),
            getContext().getString(R.string.quick_rumble, rumbleLabel()),
            getContext().getString(R.string.quick_screenshot),
            getContext().getString(exitConfirmArmed()
                    ? R.string.quick_exit_confirm : R.string.quick_exit_to_launcher),
            getContext().getString(R.string.quick_resume),
        };
        for (int i = 0; i < drawerRows.length; i++) {
            RectF rr = drawerRows[i];
            boolean toggleOn = (i == 0 && shown) || (i == 1 && showFpsOverlay)
                    || (i == 2 && precompileAll);
            fill.setColor(i == 13 ? Color.argb(225, 150, 32, 22)
                    : i == 14 ? Color.argb(220, 52, 48, 54)
                    : toggleOn ? Color.argb(190, 96, 36, 28)
                    : Color.argb(165, 42, 38, 44));
            stroke.setColor(i == 14 ? Color.argb(220, 255, 177, 153)
                    : Color.argb(110, 255, 255, 255));
            cv.drawRoundRect(rr, 12, 12, fill);
            cv.drawRoundRect(rr, 12, 12, stroke);
            if (i >= 13) {
                smallText.setColor(Color.WHITE);
                cv.drawText(labels[i], rr.centerX(),
                        rr.centerY() + smallText.getTextSize() / 3f, smallText);
            } else {
                leftText.setColor(Color.rgb(242, 238, 234));
                cv.drawText(labels[i], rr.left + u * 0.35f,
                        rr.centerY() + leftText.getTextSize() / 3f, leftText);
            }
        }
    }

    private float nextStep(float cur, float[] steps) {
        int best = 0;
        float bestD = 999f;
        for (int i = 0; i < steps.length; i++) {
            float d = Math.abs(cur - steps[i]);
            if (d < bestD) { bestD = d; best = i; }
        }
        return steps[(best + 1) % steps.length];
    }

    private boolean exitConfirmArmed() {
        return exitConfirmArmedMs != 0
                && android.os.SystemClock.uptimeMillis() - exitConfirmArmedMs <= 3000;
    }

    private void closeDrawer() {
        drawerOpen = false;
        exitConfirmArmedMs = 0;
        if (gameSurface != null) gameSurface.requestFocus();
        invalidate();
    }

    private void handleDrawerTap(float x, float y) {
        if (!drawerRect.contains(x, y) || drawerClose.contains(x, y)) {
            closeDrawer();
            return;
        }
        for (int i = 0; i < drawerRows.length; i++) {
            if (!drawerRows[i].contains(x, y)) continue;
            switch (i) {
            case 0: /* Touch controls show/hide */
                shown = !shown;
                if (!shown) release();
                break;
            case 1: /* FPS HUD pill */
                showFpsOverlay = !showFpsOverlay;
                prefs.edit().putBoolean(PREF_FPS_OVERLAY, showFpsOverlay)
                        .putBoolean(Launcher.PREF_FPS_HUD, showFpsOverlay).apply();
                removeCallbacks(fpsTicker);
                postDelayed(fpsTicker, 250);
                break;
            case 2: /* Background .pdata precompile: pref for next launch;
                     * turning off also drops the cancel file the running
                     * sweep polls, so it stops in this session too. */
                precompileAll = !precompileAll;
                prefs.edit().putBoolean(Launcher.PREF_JIT_PRECOMPILE_ALL, precompileAll).apply();
                try {
                    java.io.File cancel = new java.io.File(
                            Launcher.jitCacheDir((android.app.Activity) getContext()),
                            "precompile_all.cancel");
                    if (!precompileAll) {
                        cancel.getParentFile().mkdirs();
                        new java.io.FileOutputStream(cancel).close();
                    } else if (cancel.exists()) {
                        cancel.delete();
                    }
                } catch (Throwable ignored) { }
                break;
            case 3: /* FPS cap 30 -> 40 -> 48 -> 60, applied live to the pacer */
                fpsCap = FpsCap.next(fpsCap);
                prefs.edit().putInt(Launcher.PREF_FPS, fpsCap).apply();
                /* Route through the activity so an opt-in thermal
                 * ceiling (A2) still bounds a live cap raise. */
                try {
                    if (getContext() instanceof Re7Activity) ((Re7Activity) getContext()).onUserFpsCap(fpsCap);
                    else Re7Activity.nativeSetFpsCap(fpsCap);
                } catch (Throwable ignored) { }
                break;
            case 4: /* Save JIT + pipeline caches now, with feedback */
                try { Re7Activity.nativeSyncCaches(); } catch (Throwable ignored) { }
                cacheSavedMs = android.os.SystemClock.uptimeMillis();
                break;
            case 5: /* Export log via document picker */
                if (getContext() instanceof Re7Activity) {
                    ((Re7Activity) getContext()).exportLogFromGame();
                }
                break;
            case 6: /* Edit Layout */
                editMode = !editMode;
                if (editMode) { shown = true; drawerOpen = false; release(); }
                break;
            case 7: /* Reset Layout */
                resetLayout();
                break;
            case 8: /* Opacity */
                touchOpacity = nextStep(touchOpacity, OPACITIES);
                prefs.edit().putFloat(Launcher.PREF_TOUCH_OPACITY, touchOpacity).apply();
                break;
            case 9: /* Scale */
                touchScale = nextStep(touchScale, SCALES);
                prefs.edit().putFloat(Launcher.PREF_TOUCH_SCALE, touchScale).apply();
                recomputeLayout();
                break;
            case 10: /* Mouse / Look Sensitivity */
                mouseSens = nextStep(mouseSens, SENS_STEPS);
                prefs.edit().putFloat(Launcher.PREF_MOUSE_SENS, mouseSens).apply();
                try { Re7Activity.nativeSetMouseSens(mouseSens); } catch (Throwable ignored) { }
                break;
            case 11: /* Rumble Mode */
                rumbleMode = (rumbleMode == 3) ? 1 : (rumbleMode == 1) ? 2 : (rumbleMode == 2) ? 0 : 3;
                prefs.edit().putInt(Launcher.PREF_RUMBLE, rumbleMode).apply();
                try { Re7Activity.nativeSetRumbleMode(rumbleMode); } catch (Throwable ignored) { }
                break;
            case 12: /* Screenshot: PixelCopy of the game surface only
                      * (this overlay is not in it); close first so the
                      * toast/scene are visible. Saves to
                      * Pictures/RE7Recomp via MediaStore. */
                closeDrawer();
                if (getContext() instanceof Re7Activity) {
                    ((Re7Activity) getContext()).captureScreenshot();
                }
                return;
            case 13: /* Exit to Launcher: first tap arms, second within 3 s
                      * exits; onDestroy syncs caches before the kill. */
                if (exitConfirmArmed()) {
                    exitConfirmArmedMs = 0;
                    drawerOpen = false;
                    release();
                    if (getContext() instanceof Re7Activity) {
                        ((Re7Activity) getContext()).exitToLauncher();
                    }
                } else {
                    exitConfirmArmedMs = android.os.SystemClock.uptimeMillis();
                }
                break;
            case 14: /* Resume game */
                closeDrawer();
                return;
            }
            invalidate();
            return;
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
            if (a == MotionEvent.ACTION_DOWN) {
                if (gearBtn.contains(e.getX(), e.getY())) {
                    drawerOpen = !drawerOpen;
                    exitConfirmArmedMs = 0;
                    if (drawerOpen) { removeCallbacks(fpsTicker); postDelayed(fpsTicker, 250); }
                    invalidate();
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
            if (a == MotionEvent.ACTION_DOWN) {
                if (gearBtn.contains(e.getX(idx), e.getY(idx))) {
                    drawerOpen = false;
                    exitConfirmArmedMs = 0;
                    if (gameSurface != null) gameSurface.requestFocus();
                    invalidate();
                } else {
                    handleDrawerTap(e.getX(idx), e.getY(idx));
                }
            }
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
                    drawerOpen = true;
                    dragTarget = -99;
                    saveLayout();
                    removeCallbacks(fpsTicker);
                    postDelayed(fpsTicker, 250);
                    invalidate();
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
                drawerOpen = true;
                release();
                removeCallbacks(fpsTicker);
                postDelayed(fpsTicker, 250);
                invalidate();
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
