package org.mp2native;

import android.content.Context;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.RectF;
import android.view.MotionEvent;
import android.view.View;

import java.util.ArrayList;
import java.util.List;

// On-screen controls drawn over the game. Two modes, switched by the corner button:
//  - game: left half is a floating move stick (W A S D), the rest of the screen aims (relative mouse), round buttons
//    send the game's default keys (DirectInput scan codes) and mouse buttons;
//  - cursor (menus): a finger is the mouse cursor, a tap clicks (the old behaviour).
// Every finger is tracked on its own, so moving, aiming and shooting work together.
public class TouchControls extends View {
    // DirectInput scan codes of the game's default bindings
    static final int DIK_ESC = 0x01, DIK_W = 0x11, DIK_S = 0x1f, DIK_A = 0x1e, DIK_D = 0x20, DIK_R = 0x13, DIK_E = 0x12,
            DIK_SPACE = 0x39, DIK_C = 0x2e, DIK_LSHIFT = 0x2a, DIK_TAB = 0x0f, DIK_ENTER = 0x1c, DIK_NUMPAD1 = 0x4f;
    static final int MOUSE = 0x1000, WHEEL_UP = 0x2000;   // pseudo codes: MOUSE + button, wheel

    static class Btn {
        String label; int code; float fx, fy, fr;   // centre as a share of the view (x of width, y of height), radius of height
        float x, y, r; int pointer = -1; boolean toggle, on;
        Btn(String l, int c, float fx, float fy, float fr) { label = l; code = c; this.fx = fx; this.fy = fy; this.fr = fr; }
    }

    private final List<Btn> buttons = new ArrayList<>();
    private final Btn modeBtn = new Btn("◎", 0, 0.035f, 0.07f, 0.05f);
    private final Paint fill = new Paint(Paint.ANTI_ALIAS_FLAG), ring = new Paint(Paint.ANTI_ALIAS_FLAG), text = new Paint(Paint.ANTI_ALIAS_FLAG);
    private boolean gameMode = false;
    private final float lookSens, sizeScale;
    private final int alpha;

    // move stick
    private int stickPointer = -1;
    private float stickX, stickY, stickDX, stickDY;
    private boolean kW, kA, kS, kD;
    // aim fingers: pointer -> last position
    private final android.util.SparseArray<float[]> aim = new android.util.SparseArray<>();
    private float aimRestX, aimRestY;
    // cursor mode
    private int cursorPointer = -1;

    public TouchControls(Context c, float lookSens, int alphaPct, float sizeScale) {
        super(c);
        this.lookSens = lookSens;
        this.alpha = Math.max(20, Math.min(255, alphaPct * 255 / 100));
        this.sizeScale = sizeScale;
        buttons.add(new Btn("FIRE", MOUSE, 0.86f, 0.70f, 0.115f));
        buttons.add(new Btn("BT", MOUSE + 1, 0.72f, 0.82f, 0.075f));
        buttons.add(new Btn("DODGE", DIK_LSHIFT, 0.95f, 0.47f, 0.07f));
        buttons.add(new Btn("JUMP", DIK_SPACE, 0.95f, 0.88f, 0.07f));
        buttons.add(new Btn("CROUCH", DIK_C, 0.81f, 0.43f, 0.06f));
        buttons.add(new Btn("RELOAD", DIK_R, 0.68f, 0.60f, 0.06f));
        buttons.add(new Btn("USE", DIK_E, 0.69f, 0.37f, 0.06f));
        buttons.add(new Btn("WPN", WHEEL_UP, 0.93f, 0.25f, 0.06f));
        buttons.add(new Btn("PILLS", DIK_TAB, 0.82f, 0.20f, 0.055f));
        buttons.add(new Btn("II", DIK_ESC, 0.965f, 0.07f, 0.045f));
        // Payne Evolution: aiming (the sniper-zoom action, key Numpad 1 in the default layout) is held to raise the
        // gun, show the crosshair and HUD; a tap switches it on and off. MELEE is the middle mouse button.
        Btn aimB = new Btn("AIM", DIK_NUMPAD1, 0.585f, 0.80f, 0.07f); aimB.toggle = true; buttons.add(aimB);
        buttons.add(new Btn("MELEE", MOUSE + 2, 0.57f, 0.55f, 0.055f));
        text.setTextAlign(Paint.Align.CENTER);
        text.setTypeface(android.graphics.Typeface.DEFAULT_BOLD);
        ring.setStyle(Paint.Style.STROKE);
    }

    public boolean gameMode() { return gameMode; }
    private long toggledAt = 0;
    // a mode the player picked with the corner button wins over the automatic switch for a few seconds
    public boolean recentlyToggled() { return android.os.SystemClock.uptimeMillis() - toggledAt < 4000; }
    public void setGameMode(boolean g) { if (gameMode != g) { releaseAll(); gameMode = g; invalidate(); } }

    private void layoutButtons() {
        float w = getWidth(), h = getHeight();
        for (Btn b : buttons) { b.x = b.fx * w; b.y = b.fy * h; b.r = b.fr * h * sizeScale; }
        modeBtn.x = modeBtn.fx * w; modeBtn.y = modeBtn.fy * h; modeBtn.r = modeBtn.fr * h * sizeScale;
    }

    @Override protected void onSizeChanged(int w, int h, int ow, int oh) { layoutButtons(); }

    @Override protected void onDraw(Canvas c) {
        drawBtn(c, modeBtn, gameMode ? "🖱" : "🎮", false);
        if (!gameMode) return;
        for (Btn b : buttons) drawBtn(c, b, b.label, b.pointer >= 0 || b.on);
        if (stickPointer >= 0) {
            float R = getHeight() * 0.16f * sizeScale;
            ring.setColor(Color.argb(alpha, 255, 255, 255));
            ring.setStrokeWidth(3);
            c.drawCircle(stickX, stickY, R, ring);
            fill.setColor(Color.argb(alpha, 217, 166, 58));
            c.drawCircle(stickX + stickDX * R, stickY + stickDY * R, R * 0.4f, fill);
        }
    }

    private void drawBtn(Canvas c, Btn b, String label, boolean pressed) {
        fill.setColor(pressed ? Color.argb(alpha, 217, 166, 58) : Color.argb(alpha * 2 / 3, 20, 26, 36));
        c.drawCircle(b.x, b.y, b.r, fill);
        ring.setColor(Color.argb(alpha, 230, 233, 238));
        ring.setStrokeWidth(2.5f);
        c.drawCircle(b.x, b.y, b.r, ring);
        text.setColor(Color.argb(Math.min(255, alpha + 60), 240, 240, 240));
        text.setTextSize(b.r * (label.length() > 4 ? 0.34f : 0.45f));
        c.drawText(label, b.x, b.y + text.getTextSize() * 0.35f, text);
    }

    private Btn hit(float x, float y) {
        if (Math.hypot(x - modeBtn.x, y - modeBtn.y) <= modeBtn.r * 1.2f) return modeBtn;
        if (!gameMode) return null;
        for (Btn b : buttons) if (Math.hypot(x - b.x, y - b.y) <= b.r * 1.1f) return b;
        return null;
    }

    static void press(int code, boolean down) {
        if (code == WHEEL_UP) { if (down) GameActivity.nativeWheel(120); return; }
        if (code >= MOUSE) { GameActivity.nativeMouseButton(code - MOUSE, down); return; }
        GameActivity.nativeKey(code, down);
    }

    private void setStick(float dx, float dy) {
        stickDX = dx; stickDY = dy;
        boolean w = dy < -0.35f, s = dy > 0.35f, a = dx < -0.35f, d = dx > 0.35f;
        if (w != kW) { kW = w; press(DIK_W, w); }
        if (s != kS) { kS = s; press(DIK_S, s); }
        if (a != kA) { kA = a; press(DIK_A, a); }
        if (d != kD) { kD = d; press(DIK_D, d); }
    }

    private void releaseAll() {
        for (Btn b : buttons) {
            if (b.pointer >= 0 && !b.toggle) press(b.code, false);
            if (b.on) { press(b.code, false); b.on = false; }
            b.pointer = -1;
        }
        stickPointer = -1; setStick(0, 0);
        aim.clear();
        if (cursorPointer >= 0) { GameActivity.nativeTouch(1, 0, 0, getWidth(), getHeight()); cursorPointer = -1; }
    }

    @Override public boolean onTouchEvent(MotionEvent e) {
        int a = e.getActionMasked(), idx = e.getActionIndex();
        switch (a) {
            case MotionEvent.ACTION_DOWN: case MotionEvent.ACTION_POINTER_DOWN: down(e.getPointerId(idx), e.getX(idx), e.getY(idx)); break;
            case MotionEvent.ACTION_MOVE:
                for (int i = 0; i < e.getPointerCount(); i++) move(e.getPointerId(i), e.getX(i), e.getY(i));
                break;
            case MotionEvent.ACTION_UP: case MotionEvent.ACTION_POINTER_UP: up(e.getPointerId(idx), e.getX(idx), e.getY(idx)); break;
            case MotionEvent.ACTION_CANCEL: releaseAll(); break;
        }
        invalidate();
        return true;
    }

    private void down(int id, float x, float y) {
        Btn b = hit(x, y);
        if (b == modeBtn) { setGameMode(!gameMode); toggledAt = android.os.SystemClock.uptimeMillis(); return; }
        if (!gameMode) {
            if (cursorPointer < 0) { cursorPointer = id; GameActivity.nativeTouch(0, x, y, getWidth(), getHeight()); }
            return;
        }
        if (b != null && b.toggle) { b.on = !b.on; press(b.code, b.on); return; }
        if (b != null) {
            b.pointer = id;
            press(b.code, true);
            if (b.code == MOUSE) aim.put(id, new float[]{x, y});   // the fire button aims too while held
            return;
        }
        if (x < getWidth() * 0.4f && stickPointer < 0) { stickPointer = id; stickX = x; stickY = y; setStick(0, 0); return; }
        aim.put(id, new float[]{x, y});
    }

    private void move(int id, float x, float y) {
        if (!gameMode) { if (id == cursorPointer) GameActivity.nativeTouch(2, x, y, getWidth(), getHeight()); return; }
        if (id == stickPointer) {
            float R = getHeight() * 0.16f * sizeScale;
            float dx = (x - stickX) / R, dy = (y - stickY) / R, l = (float) Math.hypot(dx, dy);
            if (l > 1) { stickX += (dx / l) * (l - 1) * R; stickY += (dy / l) * (l - 1) * R; dx /= l; dy /= l; }   // the stick follows the finger
            setStick(dx, dy);
            return;
        }
        float[] p = aim.get(id);
        if (p != null) {
            // screen pixels -> mouse counts: a full screen width is about a half turn at 100 %
            float k = 1.6f * lookSens * 1920f / Math.max(1, getWidth());
            int mx = Math.round((x - p[0]) * k), my = Math.round((y - p[1]) * k);
            if (mx != 0 || my != 0) { GameActivity.nativeMouseMove(mx, my); p[0] += mx / k; p[1] += my / k; }
        }
    }

    private void up(int id, float x, float y) {
        if (!gameMode) { if (id == cursorPointer) { GameActivity.nativeTouch(1, x, y, getWidth(), getHeight()); cursorPointer = -1; } return; }
        for (Btn b : buttons) if (b.pointer == id && !b.toggle) { press(b.code, false); b.pointer = -1; }
        if (id == stickPointer) { stickPointer = -1; setStick(0, 0); }
        aim.remove(id);
    }
}
