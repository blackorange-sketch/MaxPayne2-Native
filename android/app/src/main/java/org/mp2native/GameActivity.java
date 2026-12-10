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
import android.view.View;
import android.view.WindowManager;
import android.widget.ScrollView;
import android.widget.TextView;

import java.io.File;

// The game, in its own process (":game"): starts the runtime and, until the render driver exists, shows its live log.
// When the game quits (ExitProcess) this process ends and the launcher comes back.
public class GameActivity extends Activity {
    static { System.loadLibrary("mp2native"); }
    static native boolean nativeStart(String gameRoot, String dataRoot, String logFile, int width, int height, String build);
    static native String nativePollLog();

    private TextView log;
    private ScrollView scroll;
    private final Handler handler = new Handler(Looper.getMainLooper());

    @Override
    protected void onCreate(Bundle b) {
        super.onCreate(b);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_FULLSCREEN | WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        getWindow().getDecorView().setSystemUiVisibility(View.SYSTEM_UI_FLAG_HIDE_NAVIGATION | View.SYSTEM_UI_FLAG_FULLSCREEN | View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY);
        scroll = new ScrollView(this);
        scroll.setBackgroundColor(Color.BLACK);
        log = new TextView(this);
        log.setTypeface(Typeface.MONOSPACE);
        log.setTextSize(TypedValue.COMPLEX_UNIT_SP, 10);
        log.setTextColor(0xffb9c9b9);
        log.setPadding(24, 16, 24, 16);
        scroll.addView(log);
        setContentView(scroll);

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
                handler.postDelayed(this, 200);
            }
        });
    }
}
