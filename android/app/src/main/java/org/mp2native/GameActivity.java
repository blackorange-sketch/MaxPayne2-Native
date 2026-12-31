package org.mp2native;

import android.app.Activity;
import android.graphics.Color;
import android.graphics.Typeface;
import android.os.Bundle;
import android.os.Environment;
import android.os.Handler;
import android.os.Looper;
import android.util.DisplayMetrics;
import android.util.TypedValue;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import android.view.View;
import android.view.WindowManager;
import android.widget.FrameLayout;
import android.widget.ScrollView;
import android.widget.TextView;

import java.io.File;

// The game, in its own process (":game"): starts the runtime and shows its picture in a SurfaceView (the renderer
// presents into it from the game thread). The live log lies over it until the first frames are on screen; the back
// button shows / hides it again. When the game quits (ExitProcess) this process ends and the launcher comes back.
public class GameActivity extends Activity {
    static { System.loadLibrary("mp2native"); }
    static native boolean nativeStart(String gameRoot, String dataRoot, String logFile, int width, int height, String build);
    static native String nativePollLog();
    static native void nativeSurface(Object surface);
    static native long nativeFramesShown();
    static native void nativeTouch(int action, float x, float y, int viewW, int viewH);
    static native void nativeSettings(int renderW, int renderH, int widescreen);
    static native void nativeKey(int dik, boolean down);
    static native void nativeMouseMove(int dx, int dy);
    static native void nativeMouseButton(int button, boolean down);
    static native void nativeNote(String msg);
    static native void nativeWheel(int dz);
    static native boolean nativeCursorShown();
    private boolean lastCursor = true;
    private final Runnable modeTick = new Runnable() {
        @Override public void run() {
            // menus show the game's cursor: then a finger is the mouse; otherwise the game controls
            boolean cur = nativeCursorShown();
            if (cur != lastCursor && !controls.recentlyToggled()) {
                controls.setGameMode(!cur);
                nativeNote(cur ? "touch: the game shows its cursor, controls in cursor mode" : "touch: no cursor, game controls");
            }
            lastCursor = cur;
            handler.postDelayed(this, 150);
        }
    };

    private TouchControls controls;
    private float padSens = 1f;
    private float rsX, rsY, lsX, lsY;                 // gamepad sticks
    private boolean pW, pA, pS, pD, l2, r2;
    private final Runnable padTick = new Runnable() {
        @Override public void run() {
            // right stick aims: a steady stream of mouse motion while it is held
            float dz = 0.15f, x = Math.abs(rsX) > dz ? rsX : 0, y = Math.abs(rsY) > dz ? rsY : 0;
            if (x != 0 || y != 0) {
                float k = 28f * padSens;
                nativeMouseMove(Math.round(x * Math.abs(x) * k), Math.round(y * Math.abs(y) * k));
            }
            handler.postDelayed(this, 16);
        }
    };

    private TextView log;
    private ScrollView scroll;
    private final Handler handler = new Handler(Looper.getMainLooper());
    private boolean logHiddenOnce = false;

    @Override
    public void onBackPressed() {
        scroll.setVisibility(scroll.getVisibility() == View.VISIBLE ? View.GONE : View.VISIBLE);
    }

    // ---- gamepad, PS2 layout (DirectInput keys / mouse of the game's default bindings)
    private static int padCode(int key) {
        switch (key) {
            case android.view.KeyEvent.KEYCODE_BUTTON_R1: return TouchControls.MOUSE;          // shoot
            case android.view.KeyEvent.KEYCODE_BUTTON_L1: return TouchControls.MOUSE + 1;      // Bullet Time
            case android.view.KeyEvent.KEYCODE_BUTTON_A: return TouchControls.DIK_SPACE;       // Cross: jump
            case android.view.KeyEvent.KEYCODE_BUTTON_B: return TouchControls.DIK_C;           // Circle: crouch
            case android.view.KeyEvent.KEYCODE_BUTTON_X: return TouchControls.DIK_R;           // Square: reload
            case android.view.KeyEvent.KEYCODE_BUTTON_Y: return TouchControls.DIK_E;           // Triangle: use
            case android.view.KeyEvent.KEYCODE_DPAD_LEFT: return TouchControls.DIK_TAB;        // painkillers
            case android.view.KeyEvent.KEYCODE_BUTTON_START: return TouchControls.DIK_ESC;     // pause
            case android.view.KeyEvent.KEYCODE_BUTTON_THUMBL: return TouchControls.DIK_LSHIFT;
            case android.view.KeyEvent.KEYCODE_BUTTON_R2: return TouchControls.MOUSE;
            case android.view.KeyEvent.KEYCODE_BUTTON_L2: return TouchControls.DIK_LSHIFT;
        }
        return -1;
    }

    @Override
    public boolean dispatchKeyEvent(android.view.KeyEvent e) {
        int src = e.getSource();
        boolean pad = (src & android.view.InputDevice.SOURCE_GAMEPAD) == android.view.InputDevice.SOURCE_GAMEPAD
                || (src & android.view.InputDevice.SOURCE_JOYSTICK) == android.view.InputDevice.SOURCE_JOYSTICK
                || (src & android.view.InputDevice.SOURCE_DPAD) == android.view.InputDevice.SOURCE_DPAD;
        int k = e.getKeyCode();
        if (!pad || k == android.view.KeyEvent.KEYCODE_BACK) return super.dispatchKeyEvent(e);
        boolean down = e.getAction() == android.view.KeyEvent.ACTION_DOWN;
        if (e.getAction() == android.view.KeyEvent.ACTION_MULTIPLE) return true;
        if (down && e.getRepeatCount() > 0) return true;
        if (k == android.view.KeyEvent.KEYCODE_BUTTON_SELECT) { if (down) controls.setGameMode(!controls.gameMode()); return true; }
        if (k == android.view.KeyEvent.KEYCODE_DPAD_UP) { if (down) nativeWheel(120); return true; }
        if (k == android.view.KeyEvent.KEYCODE_DPAD_DOWN) { if (down) nativeWheel(-120); return true; }
        // in the menus the face buttons act as Enter / Esc and the d-pad as arrows
        if (!controls.gameMode()) {
            if (k == android.view.KeyEvent.KEYCODE_BUTTON_A) { nativeKey(TouchControls.DIK_ENTER, down); return true; }
            if (k == android.view.KeyEvent.KEYCODE_BUTTON_B) { nativeKey(TouchControls.DIK_ESC, down); return true; }
        }
        int c = padCode(k);
        if (c >= 0) { if (down) controls.setGameMode(true); TouchControls.press(c, down); return true; }
        return true;
    }

    @Override
    public boolean dispatchGenericMotionEvent(android.view.MotionEvent e) {
        if ((e.getSource() & android.view.InputDevice.SOURCE_JOYSTICK) != android.view.InputDevice.SOURCE_JOYSTICK
                || e.getAction() != android.view.MotionEvent.ACTION_MOVE) return super.dispatchGenericMotionEvent(e);
        lsX = e.getAxisValue(android.view.MotionEvent.AXIS_X); lsY = e.getAxisValue(android.view.MotionEvent.AXIS_Y);
        rsX = e.getAxisValue(android.view.MotionEvent.AXIS_Z); rsY = e.getAxisValue(android.view.MotionEvent.AXIS_RZ);
        float t = 0.45f;
        boolean w = lsY < -t, s = lsY > t, a = lsX < -t, d = lsX > t;
        if (w != pW) { pW = w; nativeKey(TouchControls.DIK_W, w); }
        if (s != pS) { pS = s; nativeKey(TouchControls.DIK_S, s); }
        if (a != pA) { pA = a; nativeKey(TouchControls.DIK_A, a); }
        if (d != pD) { pD = d; nativeKey(TouchControls.DIK_D, d); }
        // analogue triggers (pads that report them only as axes)
        float lt = Math.max(e.getAxisValue(android.view.MotionEvent.AXIS_LTRIGGER), e.getAxisValue(android.view.MotionEvent.AXIS_BRAKE));
        float rt = Math.max(e.getAxisValue(android.view.MotionEvent.AXIS_RTRIGGER), e.getAxisValue(android.view.MotionEvent.AXIS_GAS));
        if ((lt > 0.5f) != l2) { l2 = lt > 0.5f; nativeKey(TouchControls.DIK_LSHIFT, l2); }
        if ((rt > 0.5f) != r2) { r2 = rt > 0.5f; nativeMouseButton(0, r2); }
        if (w || s || a || d || Math.abs(rsX) > 0.3f || Math.abs(rsY) > 0.3f) controls.setGameMode(true);
        return true;
    }

    @Override
    protected void onCreate(Bundle b) {
        super.onCreate(b);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_FULLSCREEN | WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        // the whole screen, the strip beside the camera cutout included
        WindowManager.LayoutParams wlp = getWindow().getAttributes();
        wlp.layoutInDisplayCutoutMode = android.os.Build.VERSION.SDK_INT >= 30 ? WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_ALWAYS
                : WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES;
        getWindow().setAttributes(wlp);
        getWindow().setBackgroundDrawable(new android.graphics.drawable.ColorDrawable(Color.BLACK));
        // LAYOUT_*: the content too, not only the window, goes under the cutout
        getWindow().getDecorView().setSystemUiVisibility(View.SYSTEM_UI_FLAG_LAYOUT_STABLE | View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN | View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION
                | View.SYSTEM_UI_FLAG_HIDE_NAVIGATION | View.SYSTEM_UI_FLAG_FULLSCREEN | View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY);
        FrameLayout root = new FrameLayout(this);
        root.setBackgroundColor(Color.BLACK);
        SurfaceView view = new SurfaceView(this);
        view.getHolder().addCallback(new SurfaceHolder.Callback() {
            @Override public void surfaceCreated(SurfaceHolder h) { nativeSurface(h.getSurface()); }
            @Override public void surfaceChanged(SurfaceHolder h, int format, int w, int hh) { nativeSurface(h.getSurface()); }
            @Override public void surfaceDestroyed(SurfaceHolder h) { nativeSurface(null); }
        });
        root.addView(view, new FrameLayout.LayoutParams(FrameLayout.LayoutParams.MATCH_PARENT, FrameLayout.LayoutParams.MATCH_PARENT));
        android.content.Intent in = getIntent();
        padSens = in.getIntExtra("padSens", 100) / 100f;
        controls = new TouchControls(this, in.getIntExtra("lookSens", 100) / 100f, in.getIntExtra("padAlpha", 55), in.getIntExtra("padSize", 100) / 100f);
        root.addView(controls, new FrameLayout.LayoutParams(FrameLayout.LayoutParams.MATCH_PARENT, FrameLayout.LayoutParams.MATCH_PARENT));
        scroll = new ScrollView(this);
        scroll.setBackgroundColor(0xcc000000);
        log = new TextView(this);
        log.setTypeface(Typeface.MONOSPACE);
        log.setTextSize(TypedValue.COMPLEX_UNIT_SP, 10);
        log.setTextColor(0xffb9c9b9);
        log.setPadding(24, 16, 24, 16);
        scroll.addView(log);
        root.addView(scroll, new FrameLayout.LayoutParams(FrameLayout.LayoutParams.MATCH_PARENT, FrameLayout.LayoutParams.MATCH_PARENT));
        setContentView(root);

        String game = getIntent().getStringExtra("game");
        File out = new File(Environment.getExternalStorageDirectory(), "MP2Native");
        out.mkdirs();
        File logFile = LauncherActivity.logFile();
        logFile.delete();
        DisplayMetrics dm = new DisplayMetrics();
        getWindowManager().getDefaultDisplay().getRealMetrics(dm);
        int w = Math.max(dm.widthPixels, dm.heightPixels), h = Math.min(dm.widthPixels, dm.heightPixels);
        // always an explicit resolution: the game falls back to 640x480 when its saved one is not offered
        int scale = getIntent().getIntExtra("scale", 100);
        // the game draws everything as if the screen were 4:3 (and splits its views into viewports on that basis),
        // so "4:3" renders at 4:3 and shows it with bars; "stretched" fills the screen
        // "widescreen" widens the 3D view to the screen (the runtime's hooks, widescreen.cpp) and keeps 2D at 4:3
        int ws = getIntent().getIntExtra("widescreen", 1);
        boolean bars = ws == 1;
        int rw = bars ? h * 4 / 3 : w;
        if (scale > 0) nativeSettings((rw * scale / 100) & ~7, (h * scale / 100) & ~7, ws);
        else nativeSettings(bars ? 1440 : (ws == 2 ? (1080 * w / h) & ~7 : 1920), 1080, ws);
        try { android.system.Os.setenv("MP2_SHOT_DIR", out.getAbsolutePath(), true); } catch (Exception ignored) { }
        nativeStart(game, getFilesDir().getAbsolutePath() + "/data", logFile.getAbsolutePath(), w, h, BuildConfig.BUILD_ID);
        handler.post(padTick);
        handler.postDelayed(modeTick, 1000);
        handler.post(new Runnable() {
            @Override public void run() {
                String s = nativePollLog();
                if (!s.isEmpty()) {
                    log.append(s);
                    scroll.post(() -> scroll.fullScroll(View.FOCUS_DOWN));
                }
                // the picture is up: take the log away (once; the back button brings it back)
                if (!logHiddenOnce && nativeFramesShown() > 30) { logHiddenOnce = true; scroll.setVisibility(View.GONE); }
                handler.postDelayed(this, 200);
            }
        });
    }
}
