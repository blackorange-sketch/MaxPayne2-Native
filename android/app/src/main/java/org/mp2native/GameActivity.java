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

    private TextView log;
    private ScrollView scroll;
    private final Handler handler = new Handler(Looper.getMainLooper());
    private boolean logHiddenOnce = false;

    @Override
    public void onBackPressed() {
        scroll.setVisibility(scroll.getVisibility() == View.VISIBLE ? View.GONE : View.VISIBLE);
    }

    @Override
    protected void onCreate(Bundle b) {
        super.onCreate(b);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_FULLSCREEN | WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        getWindow().getDecorView().setSystemUiVisibility(View.SYSTEM_UI_FLAG_HIDE_NAVIGATION | View.SYSTEM_UI_FLAG_FULLSCREEN | View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY);
        FrameLayout root = new FrameLayout(this);
        root.setBackgroundColor(Color.BLACK);
        SurfaceView view = new SurfaceView(this);
        view.getHolder().addCallback(new SurfaceHolder.Callback() {
            @Override public void surfaceCreated(SurfaceHolder h) { nativeSurface(h.getSurface()); }
            @Override public void surfaceChanged(SurfaceHolder h, int format, int w, int hh) { nativeSurface(h.getSurface()); }
            @Override public void surfaceDestroyed(SurfaceHolder h) { nativeSurface(null); }
        });
        view.setOnTouchListener((v, e) -> {
            int a = e.getActionMasked();
            int act = a == android.view.MotionEvent.ACTION_DOWN ? 0 : (a == android.view.MotionEvent.ACTION_UP || a == android.view.MotionEvent.ACTION_CANCEL) ? 1 : 2;
            nativeTouch(act, e.getX(), e.getY(), v.getWidth(), v.getHeight());
            return true;
        });
        root.addView(view, new FrameLayout.LayoutParams(FrameLayout.LayoutParams.MATCH_PARENT, FrameLayout.LayoutParams.MATCH_PARENT));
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
        nativeStart(game, getFilesDir().getAbsolutePath() + "/data", logFile.getAbsolutePath(), w, h, BuildConfig.BUILD_ID);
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
