package org.mp2native;

import android.app.Activity;
import android.content.Context;
import android.content.Intent;
import android.content.SharedPreferences;
import android.util.DisplayMetrics;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.LinearGradient;
import android.graphics.Paint;
import android.graphics.RadialGradient;
import android.graphics.Shader;
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.graphics.drawable.StateListDrawable;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.os.Environment;
import android.os.Handler;
import android.os.Looper;
import android.provider.DocumentsContract;
import android.provider.Settings;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.InputDevice;
import android.view.View;
import android.view.ViewGroup;
import android.view.WindowManager;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;

import java.io.BufferedReader;
import java.io.File;
import java.io.FileReader;
import java.util.Random;

// Launcher: the game folder, its checks, controls and the log of the last run. The game itself runs in GameActivity,
// in a process of its own (":game"), so the launcher stays when the game quits.
public class LauncherActivity extends Activity {
    static final int NIGHT = 0xff0b0f16, PANEL = 0xe0121822, STEEL = 0xff1d2532, EDGE = 0xff34404f;
    static final int TEXT = 0xffe6e9ee, DIM = 0xff8a96a6, AMBER = 0xffd9a63a, AMBER_DARK = 0xff8a6215, RED = 0xffb3262b, OK = 0xff6fbf73;
    static final int REQ_FOLDER = 1;

    private SharedPreferences prefs;
    private TextView status, logView, folderValue, checks, pads;
    private LinearLayout pages;
    private final TextView[] tabs = new TextView[3];
    private ScrollView logScroll;
    private final Handler handler = new Handler(Looper.getMainLooper());

    // ---------------------------------------------------------------- layout
    @Override
    protected void onCreate(Bundle b) {
        super.onCreate(b);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_FULLSCREEN);
        prefs = getSharedPreferences("launcher", MODE_PRIVATE);

        FrameLayout root = new FrameLayout(this);
        root.addView(new Backdrop(this), new FrameLayout.LayoutParams(-1, -1));
        LinearLayout row = new LinearLayout(this);
        row.setPadding(dp(28), dp(18), dp(18), dp(18));
        root.addView(row, new FrameLayout.LayoutParams(-1, -1));

        // left: title and the main buttons
        LinearLayout left = new LinearLayout(this);
        left.setOrientation(LinearLayout.VERTICAL);
        row.addView(left, new LinearLayout.LayoutParams(0, -1, 0.9f));
        left.addView(label("THE FALL OF", 12, DIM, true, 0.45f));
        TextView title = label("MAX PAYNE 2", 40, TEXT, true, 0.06f);
        title.setTypeface(Typeface.create(Typeface.SERIF, Typeface.BOLD));
        title.setShadowLayer(dp(6), 0, dp(2), 0xcc000000);
        left.addView(title);
        TextView sub = label("NATIVE  •  ANDROID", 12, AMBER, true, 0.35f);
        left.addView(sub);
        View gap = new View(this);
        left.addView(gap, new LinearLayout.LayoutParams(1, dp(18)));
        left.addView(button("PLAY", true, v -> play()), buttonLp());
        left.addView(button("GAME FOLDER", false, v -> pickFolder()), buttonLp());
        left.addView(button("EXIT", false, v -> finish()), buttonLp());
        View spacer = new View(this);
        left.addView(spacer, new LinearLayout.LayoutParams(1, 0, 1f));
        status = label("", 11, DIM, false, 0.05f);
        left.addView(status);
        String id = BuildConfig.BUILD_ID;
        left.addView(label("v" + BuildConfig.VERSION_NAME + "  •  " + id.substring(0, Math.min(7, id.length())) + "  •  early build", 10, 0xff5d6878, false, 0.05f));

        // right: tabbed panel
        LinearLayout panel = new LinearLayout(this);
        panel.setOrientation(LinearLayout.VERTICAL);
        GradientDrawable pbg = new GradientDrawable();
        pbg.setColor(PANEL);
        pbg.setStroke(dp(1), EDGE);
        pbg.setCornerRadius(dp(4));
        panel.setBackground(pbg);
        LinearLayout.LayoutParams plp = new LinearLayout.LayoutParams(0, -1, 1.25f);
        plp.leftMargin = dp(18);
        row.addView(panel, plp);

        LinearLayout tabRow = new LinearLayout(this);
        String[] names = {"GAME", "CONTROLS", "LOG"};
        for (int i = 0; i < 3; i++) {
            final int k = i;
            TextView t = label(names[i], 12, DIM, true, 0.25f);
            t.setGravity(Gravity.CENTER);
            t.setPadding(0, dp(12), 0, dp(10));
            t.setOnClickListener(v -> showTab(k));
            tabs[i] = t;
            tabRow.addView(t, new LinearLayout.LayoutParams(0, -2, 1f));
        }
        panel.addView(tabRow);
        View rule = new View(this);
        rule.setBackgroundColor(EDGE);
        panel.addView(rule, new LinearLayout.LayoutParams(-1, dp(1)));

        pages = new LinearLayout(this);
        panel.addView(pages, new LinearLayout.LayoutParams(-1, 0, 1f));
        pages.addView(gamePage(), new LinearLayout.LayoutParams(-1, -1));
        pages.addView(controlsPage(), new LinearLayout.LayoutParams(-1, -1));
        pages.addView(logPage(), new LinearLayout.LayoutParams(-1, -1));
        setContentView(root);
        showTab(0);
    }

    private View gamePage() {
        ScrollView s = new ScrollView(this);
        LinearLayout p = page();
        s.addView(p);
        p.addView(heading("Game folder"));
        folderValue = label("", 13, TEXT, false, 0);
        folderValue.setPadding(0, dp(2), 0, dp(8));
        p.addView(folderValue);
        p.addView(button("CHANGE…", false, v -> pickFolder()), new LinearLayout.LayoutParams(dp(150), dp(40)));
        p.addView(heading("Resolution"));
        TextView res = label("", 13, TEXT, false, 0);
        res.setText(scaleText(prefs.getInt("scale", 0)));
        p.addView(res);
        p.addView(button("CHANGE", false, v -> {
            int k = (prefs.getInt("scale", 0) + 1) % SCALES.length;
            prefs.edit().putInt("scale", k).apply();
            res.setText(scaleText(k));
        }), new LinearLayout.LayoutParams(dp(150), dp(40)));
        p.addView(heading("Widescreen"));
        TextView wsl = label("", 13, TEXT, false, 0);
        wsl.setText(WS[Math.min(prefs.getInt("widescreen", 2), WS.length - 1)]);
        p.addView(wsl);
        p.addView(button("CHANGE", false, v -> {
            int k = (Math.min(prefs.getInt("widescreen", 2), WS.length - 1) + 1) % WS.length;
            prefs.edit().putInt("widescreen", k).apply();
            wsl.setText(WS[k]);
        }), new LinearLayout.LayoutParams(dp(150), dp(40)));
        p.addView(heading("Checks"));
        checks = label("", 13, TEXT, false, 0);
        checks.setLineSpacing(dp(3), 1f);
        p.addView(checks);
        p.addView(heading("About"));
        p.addView(label("Max Payne 2 (PC, patch 1.01) recompiled for arm64 — no emulator. You need your own copy of the game: "
                + "the folder with MaxPayne2.exe, its DLLs and the data folder (unpacked data or .ras archives).", 12, DIM, false, 0));
        return s;
    }

    private View controlsPage() {
        ScrollView s = new ScrollView(this);
        LinearLayout p = page();
        s.addView(p);
        p.addView(heading("Touch"));
        p.addView(label("Left half: move stick. Right half: drag to aim. Buttons: shoot, Bullet Time, shootdodge, jump, crouch, "
                + "reload, use, next weapon, painkillers, pause. The corner button switches between the in-game controls "
                + "and the mouse cursor for the menus.", 12, DIM, false, 0));
        p.addView(slider("Aim sensitivity", "lookSens", 100, 20, 300, "%"));
        p.addView(slider("Buttons opacity", "padAlpha", 55, 15, 100, "%"));
        p.addView(slider("Buttons size", "padSize", 100, 60, 160, "%"));
        p.addView(heading("Gamepad"));
        p.addView(label("PS2 layout: left stick move, right stick aim, R1 / R2 shoot, L1 Bullet Time, L2 shootdodge, "
                + "Cross jump, Circle crouch, Square reload, Triangle use, D-pad up / down weapons, D-pad left painkillers, "
                + "Start pause, Select menu cursor.", 12, DIM, false, 0));
        p.addView(slider("Stick aim speed", "padSens", 100, 20, 300, "%"));
        pads = label("", 13, TEXT, false, 0);
        pads.setPadding(0, dp(8), 0, 0);
        p.addView(pads);
        return s;
    }

    // a labelled slider saved in the preferences
    private View slider(String name, String key, int def, int min, int max, String unit) {
        LinearLayout box = new LinearLayout(this);
        box.setOrientation(LinearLayout.VERTICAL);
        box.setPadding(0, dp(10), 0, 0);
        TextView t = label("", 13, TEXT, false, 0);
        int v0 = prefs.getInt(key, def);
        t.setText(name + ":  " + v0 + unit);
        android.widget.SeekBar sb = new android.widget.SeekBar(this);
        sb.setMax(max - min);
        sb.setProgress(v0 - min);
        sb.setOnSeekBarChangeListener(new android.widget.SeekBar.OnSeekBarChangeListener() {
            @Override public void onProgressChanged(android.widget.SeekBar b, int v, boolean user) {
                t.setText(name + ":  " + (v + min) + unit);
                prefs.edit().putInt(key, v + min).apply();
            }
            @Override public void onStartTrackingTouch(android.widget.SeekBar b) {}
            @Override public void onStopTrackingTouch(android.widget.SeekBar b) {}
        });
        box.addView(t);
        box.addView(sb, new LinearLayout.LayoutParams(-1, dp(36)));
        return box;
    }

    // render resolution: a share of the screen's own size (its aspect), or the game's 1920x1080
    static final int[] SCALES = {100, 85, 75, 66, 50, 0};
    static final String[] WS = {"Stretched to the whole screen", "4:3, true proportions, bars at the sides", "Widescreen: wider view, HUD at the edges"};
    private String scaleText(int k) {
        if (SCALES[k] == 0) return "1920 x 1080 / 1440 x 1080 (fixed)";
        DisplayMetrics dm = new DisplayMetrics();
        getWindowManager().getDefaultDisplay().getRealMetrics(dm);
        int w = Math.max(dm.widthPixels, dm.heightPixels), h = Math.min(dm.widthPixels, dm.heightPixels);
        return SCALES[k] + "%  —  " + (w * SCALES[k] / 100 & ~7) + " x " + (h * SCALES[k] / 100 & ~7);
    }

    private View logPage() {
        LinearLayout p = page();
        p.addView(label("Log of the last run (" + logFile() + ")", 11, DIM, false, 0));
        logScroll = new ScrollView(this);
        logView = new TextView(this);
        logView.setTypeface(Typeface.MONOSPACE);
        logView.setTextSize(TypedValue.COMPLEX_UNIT_SP, 10);
        logView.setTextColor(0xffb9c9b9);
        logView.setTextIsSelectable(true);
        logScroll.addView(logView);
        p.addView(logScroll, new LinearLayout.LayoutParams(-1, 0, 1f));
        return p;
    }

    private void showTab(int k) {
        for (int i = 0; i < 3; i++) {
            pages.getChildAt(i).setVisibility(i == k ? View.VISIBLE : View.GONE);
            tabs[i].setTextColor(i == k ? AMBER : DIM);
            tabs[i].setBackgroundColor(i == k ? 0x22d9a63a : 0);
        }
        if (k == 1) refreshPads();
        if (k == 2) loadLog();
    }

    // ---------------------------------------------------------------- state
    @Override
    protected void onResume() {
        super.onResume();
        refresh();
        loadLog();
    }

    static File logFile() { return new File(Environment.getExternalStorageDirectory(), "MP2Native/log.txt"); }
    String gameRoot() { return prefs.getString("game", Environment.getExternalStorageDirectory() + "/Download/Browser/Setup"); }

    private boolean storageOk() { return Build.VERSION.SDK_INT < 30 || Environment.isExternalStorageManager(); }

    private void refresh() {
        String g = gameRoot();
        folderValue.setText(g);
        if (!storageOk()) {
            status.setText("STORAGE ACCESS NEEDED  •  tap PLAY to grant it");
            status.setTextColor(RED);
            checks.setText("The app cannot read the game folder without access to all files.");
            return;
        }
        File root = new File(g);
        boolean exe = new File(root, "MaxPayne2.exe").exists();
        boolean data = new File(root, "data").isDirectory() || hasRas(root);
        boolean driver = new File(root, "e2_d3d8_driver_mfc.dll").exists() || new File(root, "e2driver/e2_d3d8_driver_mfc.dll").exists();
        boolean movies = new File(root, "movies").isDirectory();
        StringBuilder sb = new StringBuilder();
        sb.append(mark(exe)).append("  MaxPayne2.exe\n");
        sb.append(mark(data)).append("  game data (data folder or .ras archives)\n");
        sb.append(mark(driver)).append("  render driver DLL (folder or e2driver)\n");
        sb.append(mark(movies)).append("  movies (optional)");
        checks.setText(sb.toString());
        boolean ready = exe && data;
        status.setText(ready ? "GAME: " + g : "GAME FOLDER NOT FOUND  •  tap GAME FOLDER");
        status.setTextColor(ready ? DIM : RED);
    }

    private static boolean hasRas(File root) {
        String[] l = root.list();
        if (l != null) for (String n : l) if (n.toLowerCase().endsWith(".ras")) return true;
        return false;
    }

    private static String mark(boolean ok) { return ok ? "✔" : "✖"; }

    private void refreshPads() {
        StringBuilder sb = new StringBuilder();
        for (int id : InputDevice.getDeviceIds()) {
            InputDevice d = InputDevice.getDevice(id);
            if (d == null || d.isVirtual()) continue;
            int src = d.getSources();
            if ((src & InputDevice.SOURCE_GAMEPAD) == InputDevice.SOURCE_GAMEPAD || (src & InputDevice.SOURCE_JOYSTICK) == InputDevice.SOURCE_JOYSTICK)
                sb.append("✔  ").append(d.getName()).append('\n');
        }
        pads.setText(sb.length() == 0 ? "No gamepad connected." : "Connected:\n" + sb);
    }

    private void loadLog() {
        if (logView == null) return;
        File f = logFile();
        StringBuilder sb = new StringBuilder();
        if (storageOk() && f.exists()) {
            try (BufferedReader r = new BufferedReader(new FileReader(f))) {
                String line;
                int n = 0;
                while ((line = r.readLine()) != null && n++ < 3000) sb.append(line).append('\n');
            } catch (Exception e) {
                sb.append("cannot read the log: ").append(e);
            }
        } else sb.append("No run yet.");
        logView.setText(sb);
        logScroll.post(() -> logScroll.fullScroll(View.FOCUS_DOWN));
    }

    // ---------------------------------------------------------------- actions
    private void requestStorage() {
        try {
            startActivity(new Intent(Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION, Uri.parse("package:" + getPackageName())));
        } catch (Exception e) {
            startActivity(new Intent(Settings.ACTION_MANAGE_ALL_FILES_ACCESS_PERMISSION));
        }
    }

    private void play() {
        if (!storageOk()) { requestStorage(); return; }
        if (!new File(gameRoot(), "MaxPayne2.exe").exists()) { pickFolder(); return; }
        startActivity(new Intent(this, GameActivity.class).putExtra("game", gameRoot())
                .putExtra("scale", SCALES[prefs.getInt("scale", 0)]).putExtra("widescreen", Math.min(prefs.getInt("widescreen", 2), WS.length - 1))
                .putExtra("lookSens", prefs.getInt("lookSens", 100)).putExtra("padSens", prefs.getInt("padSens", 100))
                .putExtra("padAlpha", prefs.getInt("padAlpha", 55)).putExtra("padSize", prefs.getInt("padSize", 100)));
    }

    private void pickFolder() {
        if (!storageOk()) { requestStorage(); return; }
        try {
            startActivityForResult(new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE), REQ_FOLDER);
        } catch (Exception e) {
            status.setText("No folder picker on this device: " + e.getMessage());
        }
    }

    @Override
    protected void onActivityResult(int req, int res, Intent data) {
        super.onActivityResult(req, res, data);
        if (req != REQ_FOLDER || res != RESULT_OK || data == null || data.getData() == null) return;
        // tree id "primary:Download/Browser/Setup" or "1234-ABCD:Games/MP2" -> a file path (the app has all-files access)
        String id = DocumentsContract.getTreeDocumentId(data.getData());
        int c = id.indexOf(':');
        String vol = c < 0 ? "primary" : id.substring(0, c), rel = c < 0 ? "" : id.substring(c + 1);
        String base = vol.equalsIgnoreCase("primary") ? Environment.getExternalStorageDirectory().getPath() : "/storage/" + vol;
        String path = rel.isEmpty() ? base : base + "/" + rel;
        prefs.edit().putString("game", path).apply();
        refresh();
    }

    // ---------------------------------------------------------------- widgets
    int dp(float v) { return (int) (v * getResources().getDisplayMetrics().density + 0.5f); }

    TextView label(String s, float sp, int color, boolean bold, float spacing) {
        TextView t = new TextView(this);
        t.setText(s);
        t.setTextSize(TypedValue.COMPLEX_UNIT_SP, sp);
        t.setTextColor(color);
        if (bold) t.setTypeface(Typeface.create("sans-serif-condensed", Typeface.BOLD));
        t.setLetterSpacing(spacing);
        return t;
    }

    TextView heading(String s) {
        TextView t = label(s.toUpperCase(), 11, AMBER, true, 0.25f);
        t.setPadding(0, dp(14), 0, dp(4));
        return t;
    }

    LinearLayout page() {
        LinearLayout p = new LinearLayout(this);
        p.setOrientation(LinearLayout.VERTICAL);
        p.setPadding(dp(18), dp(8), dp(18), dp(12));
        return p;
    }

    LinearLayout.LayoutParams buttonLp() {
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(dp(230), dp(46));
        lp.bottomMargin = dp(10);
        return lp;
    }

    TextView button(String s, boolean primary, View.OnClickListener l) {
        TextView t = label(s, 14, primary ? 0xff1a1306 : TEXT, true, 0.2f);
        t.setGravity(Gravity.CENTER);
        StateListDrawable st = new StateListDrawable();
        st.addState(new int[]{android.R.attr.state_pressed}, face(primary ? 0xfff0c460 : 0xff2b3647, primary ? AMBER_DARK : 0xff1d2532, primary ? 0xffffe29a : EDGE));
        st.addState(new int[]{}, face(primary ? AMBER : STEEL, primary ? AMBER_DARK : 0xff131a24, primary ? 0xffffd57a : EDGE));
        t.setBackground(st);
        t.setOnClickListener(l);
        t.setClickable(true);
        return t;
    }

    GradientDrawable face(int top, int bottom, int edge) {
        GradientDrawable g = new GradientDrawable(GradientDrawable.Orientation.TOP_BOTTOM, new int[]{top, bottom});
        g.setCornerRadius(dp(3));
        g.setStroke(dp(1), edge);
        return g;
    }

    // Night backdrop: a cold glow, slanted rain and a vignette (drawn, no game artwork)
    static class Backdrop extends View {
        final Paint glow = new Paint(), rain = new Paint(Paint.ANTI_ALIAS_FLAG), vignette = new Paint();
        final float[] drops = new float[180 * 3];
        final Random rnd = new Random(7);
        long last;

        Backdrop(Context c) {
            super(c);
            rain.setStrokeCap(Paint.Cap.ROUND);
            for (int i = 0; i < drops.length; i += 3) { drops[i] = rnd.nextFloat(); drops[i + 1] = rnd.nextFloat(); drops[i + 2] = 0.4f + rnd.nextFloat() * 0.6f; }
        }

        @Override
        protected void onSizeChanged(int w, int h, int ow, int oh) {
            glow.setShader(new RadialGradient(w * 0.72f, h * 0.25f, Math.max(w, h) * 0.75f, new int[]{0xff2a3a55, 0xff121a28, NIGHT}, new float[]{0, 0.5f, 1}, Shader.TileMode.CLAMP));
            vignette.setShader(new LinearGradient(0, 0, w * 0.55f, 0, new int[]{0xcc05070b, 0x0005070b}, null, Shader.TileMode.CLAMP));
        }

        @Override
        protected void onDraw(Canvas cv) {
            int w = getWidth(), h = getHeight();
            cv.drawRect(0, 0, w, h, glow);
            long now = System.nanoTime();
            float dt = last == 0 ? 0 : Math.min(0.05f, (now - last) / 1e9f);
            last = now;
            for (int i = 0; i < drops.length; i += 3) {
                float sp = drops[i + 2];
                drops[i + 1] += dt * 0.9f * sp;
                drops[i] -= dt * 0.25f * sp;
                if (drops[i + 1] > 1.05f) { drops[i + 1] = -0.05f; drops[i] = rnd.nextFloat() * 1.2f; }
                float x = drops[i] * w, y = drops[i + 1] * h, len = h * 0.045f * sp;
                rain.setColor(Color.argb((int) (40 + 70 * sp), 190, 210, 240));
                rain.setStrokeWidth(1.2f + sp);
                cv.drawLine(x, y, x - len * 0.28f, y + len, rain);
            }
            cv.drawRect(0, 0, w, h, vignette);
            postInvalidateOnAnimation();
        }
    }
}
