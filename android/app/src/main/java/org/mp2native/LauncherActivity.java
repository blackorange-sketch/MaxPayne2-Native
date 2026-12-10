package org.mp2native;

import android.app.Activity;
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
import android.provider.Settings;
import android.util.DisplayMetrics;
import android.view.View;
import android.view.ViewGroup;
import android.widget.Button;
import android.widget.EditText;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;

import java.io.File;

// Bring-up launcher: the game folder, a start button and the runtime's log (how far the game gets). The log is also
// written to <app files>/../MP2Native/log.txt on the shared storage, to send with a bug report.
public class LauncherActivity extends Activity {
    static { System.loadLibrary("mp2native"); }
    static native boolean nativeStart(String gameRoot, String dataRoot, String logFile, int width, int height);
    static native String nativePollLog();

    private TextView log;
    private ScrollView scroll;
    private EditText path;
    private final Handler handler = new Handler(Looper.getMainLooper());
    private boolean running;

    @Override
    protected void onCreate(Bundle b) {
        super.onCreate(b);
        SharedPreferences prefs = getSharedPreferences("launcher", MODE_PRIVATE);

        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setBackgroundColor(Color.rgb(16, 16, 18));
        root.setPadding(24, 16, 24, 16);

        TextView title = new TextView(this);
        title.setText("MP2 Native " + BuildConfig.VERSION_NAME + " (" + BuildConfig.BUILD_ID.substring(0, Math.min(7, BuildConfig.BUILD_ID.length())) + ") — bring-up build");
        title.setTextColor(Color.WHITE);
        title.setTextSize(16);
        root.addView(title);

        TextView hint = new TextView(this);
        hint.setText("Game folder (the one with MaxPayne2.exe and data):");
        hint.setTextColor(Color.LTGRAY);
        root.addView(hint);

        LinearLayout row = new LinearLayout(this);
        row.setOrientation(LinearLayout.HORIZONTAL);
        path = new EditText(this);
        path.setSingleLine(true);
        path.setTextColor(Color.WHITE);
        path.setText(prefs.getString("game", Environment.getExternalStorageDirectory() + "/Download/Browser/Setup"));
        row.addView(path, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1));
        Button start = new Button(this);
        start.setText("Start");
        start.setOnClickListener(v -> start());
        row.addView(start);
        root.addView(row);

        scroll = new ScrollView(this);
        log = new TextView(this);
        log.setTypeface(Typeface.MONOSPACE);
        log.setTextSize(11);
        log.setTextColor(Color.rgb(200, 220, 200));
        log.setTextIsSelectable(true);
        scroll.addView(log);
        root.addView(scroll, new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, 0, 1));
        setContentView(root);

        if (Build.VERSION.SDK_INT >= 30 && !Environment.isExternalStorageManager()) {
            append("The app needs access to all files to read the game folder: allow it on the next screen, then come back.");
            try {
                startActivity(new Intent(Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION, Uri.parse("package:" + getPackageName())));
            } catch (Exception e) {
                startActivity(new Intent(Settings.ACTION_MANAGE_ALL_FILES_ACCESS_PERMISSION));
            }
        }
    }

    private void append(String s) {
        log.append(s);
        if (!s.endsWith("\n")) log.append("\n");
        scroll.post(() -> scroll.fullScroll(View.FOCUS_DOWN));
    }

    private void start() {
        if (running) return;
        String game = path.getText().toString().trim();
        if (!new File(game, "MaxPayne2.exe").exists()) {
            append("MaxPayne2.exe is not in " + game);
            return;
        }
        getSharedPreferences("launcher", MODE_PRIVATE).edit().putString("game", game).apply();
        File out = new File(Environment.getExternalStorageDirectory(), "MP2Native");
        out.mkdirs();
        File logFile = new File(out, "log.txt");
        logFile.delete();
        DisplayMetrics dm = new DisplayMetrics();
        getWindowManager().getDefaultDisplay().getRealMetrics(dm);
        int w = Math.max(dm.widthPixels, dm.heightPixels), h = Math.min(dm.widthPixels, dm.heightPixels);
        running = nativeStart(game, getFilesDir().getAbsolutePath() + "/data", logFile.getAbsolutePath(), w, h);
        append("started: log also in " + logFile);
        handler.post(new Runnable() {
            @Override public void run() {
                String s = nativePollLog();
                if (!s.isEmpty()) append(s);
                handler.postDelayed(this, 200);
            }
        });
    }
}
