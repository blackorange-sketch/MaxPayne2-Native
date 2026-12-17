// JNI bridge of the bring-up app: starts the runtime on a thread with a large stack and hands its log lines to the
// launcher's log view. No picture yet (the render driver comes next): the log shows how far the game gets.
#include <jni.h>
#include <android/log.h>
#include <pthread.h>

#include <atomic>
#include <deque>
#include <mutex>
#include <string>

#include <android/native_window_jni.h>

#include "d3d8.h"
#include "gles_ctx.h"
#include "input.h"
#include "launch.h"
#include "rt.h"
#include "user32.h"

namespace
{
std::mutex mu;
std::deque<std::string> lines;
bool started = false;

void onLog(const char* s)
{
	__android_log_print(ANDROID_LOG_INFO, "mp2native", "%s", s);
	std::lock_guard<std::mutex> l(mu);
	lines.emplace_back(s);
	if (lines.size() > 4000) lines.pop_front();
}
}

extern "C" JNIEXPORT jboolean JNICALL Java_org_mp2native_GameActivity_nativeStart(JNIEnv* env, jclass, jstring game, jstring data, jstring logFile, jint w, jint h, jstring build)
{
	if (started) return JNI_FALSE;
	started = true;
	auto str = [&](jstring s) { const char* c = env->GetStringUTFChars(s, nullptr); std::string r = c; env->ReleaseStringUTFChars(s, c); return r; };
	rt::config.gameRoot = str(game);
	rt::config.dataRoot = str(data);
	rt::config.logFile = str(logFile);
	user32::screenW = w;
	user32::screenH = h;
	rt::logHook = onLog;
	rt::buildId = str(build);
	pthread_attr_t at;
	pthread_attr_init(&at);
	pthread_attr_setstacksize(&at, 256u << 20);   // lifted code needs deep host stacks
	pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
	pthread_t th;
	pthread_create(&th, &at, [](void*) -> void* {
		int rc = rt::launch();
		rt::log("game ended with code %d", rc);
		return nullptr;
	}, nullptr);
	return JNI_TRUE;
}

// new log lines since the last call, joined with '\n' (empty when none)
extern "C" JNIEXPORT jstring JNICALL Java_org_mp2native_GameActivity_nativePollLog(JNIEnv* env, jclass)
{
	std::string out;
	{
		std::lock_guard<std::mutex> l(mu);
		while (!lines.empty() && out.size() < 64 * 1024) { out += lines.front(); out += '\n'; lines.pop_front(); }
	}
	// NewStringUTF aborts the process on bytes that are not (modified) UTF-8: keep valid 1..3-byte sequences only
	std::string ok;
	ok.reserve(out.size());
	for (size_t i = 0; i < out.size();)
	{
		unsigned char ch = (unsigned char)out[i];
		size_t n = ch < 0x80 ? 1 : (ch & 0xe0) == 0xc0 ? 2 : (ch & 0xf0) == 0xe0 ? 3 : 0;
		bool good = n > 0 && i + n <= out.size() && !(n == 2 && ch < 0xc2);
		for (size_t k = 1; good && k < n; k++) good = ((unsigned char)out[i + k] & 0xc0) == 0x80;
		if (good && ch != 0) { ok.append(out, i, n); i += n; }
		else { ok += '?'; i++; }
	}
	return env->NewStringUTF(ok.c_str());
}

// the SurfaceView's surface: created / changed (a window) or destroyed (null; returns once the renderer let go)
extern "C" JNIEXPORT void JNICALL Java_org_mp2native_GameActivity_nativeSurface(JNIEnv* env, jclass, jobject surface)
{
	static ANativeWindow* win = nullptr;
	ANativeWindow* w = surface ? ANativeWindow_fromSurface(env, surface) : nullptr;
	glctx::setWindow(w);
	if (win) ANativeWindow_release(win);   // the renderer holds its own reference while it uses a window
	win = w;   // (the same window again: fromSurface took one more reference, the release above balances it)
}
extern "C" JNIEXPORT jlong JNICALL Java_org_mp2native_GameActivity_nativeFramesShown(JNIEnv*, jclass) { return (jlong)glctx::framesShown(); }

// a finger as the mouse (until the touch controls): position in back-buffer pixels (the picture is letterboxed),
// moves as relative mouse motion too (DirectInput), touching = left button. action: 0 down, 1 up, 2 move.
extern "C" JNIEXPORT void JNICALL Java_org_mp2native_GameActivity_nativeTouch(JNIEnv*, jclass, jint action, jfloat x, jfloat y, jint vw, jint vh)
{
	int bw = (int)d3d8::st.backW, bh = (int)d3d8::st.backH;
	if (bw <= 0 || bh <= 0 || vw <= 0 || vh <= 0) return;
	int pw = vw, ph = vh;
	if ((int64_t)vw * bh > (int64_t)vh * bw) pw = (int)((int64_t)vh * bw / bh); else ph = (int)((int64_t)vw * bh / bw);
	int gx = (int)((x - (vw - pw) / 2.f) * bw / pw), gy = (int)((y - (vh - ph) / 2.f) * bh / ph);
	// widescreen: the menus (and their cursor) are drawn in the centered 4:3 area, the game maps the cursor over the
	// whole back buffer as 640x480: a tap in that area is stretched to it
	if (rt::config.widescreen == 2 && (int64_t)bw * 3 > (int64_t)bh * 4)
	{
		float a = bh * 4.f / 3.f, bar = (bw - a) / 2;
		gx = (int)((gx - bar) * bw / a);
	}
	gx = gx < 0 ? 0 : gx >= bw ? bw - 1 : gx;
	gy = gy < 0 ? 0 : gy >= bh ? bh - 1 : gy;
	static int lx = 0, ly = 0;
	if (action != 0) input::mouseMove(gx - lx, gy - ly);
	lx = gx; ly = gy;
	user32::setCursorPos(gx, gy);
	uint32_t hwnd = user32::mainWindow();
	uint32_t lp = (uint32_t)(gy & 0xffff) << 16 | (uint32_t)(gx & 0xffff);
	if (action == 0) { input::mouseButton(0, true); user32::setKey(1, true); if (hwnd) user32::post(hwnd, 0x0201, 1, lp); }        // WM_LBUTTONDOWN
	else if (action == 1) { input::mouseButton(0, false); user32::setKey(1, false); if (hwnd) user32::post(hwnd, 0x0202, 0, lp); } // WM_LBUTTONUP
	else if (hwnd) user32::post(hwnd, 0x0200, 1, lp);                                                                            // WM_MOUSEMOVE
}

// ---- launcher settings: render resolution (the game's "Display Width / Height"), before nativeStart
extern "C" JNIEXPORT void JNICALL Java_org_mp2native_GameActivity_nativeSettings(JNIEnv*, jclass, jint renderW, jint renderH, jint widescreen)
{
	rt::config.widescreen = widescreen;
	rt::config.renderW = renderW > 0 ? (uint32_t)renderW : 0;
	rt::config.renderH = renderH > 0 ? (uint32_t)renderH : 0;
}

// ---- touch controls and gamepads: DirectInput keys (scan codes), relative mouse, buttons, wheel. The window also
// gets key messages for the few keys the menus read that way.
static uint32_t vkOf(int dik)
{
	switch (dik)
	{
	case 0x01: return 0x1b;   // Esc
	case 0x1c: return 0x0d;   // Enter
	case 0x39: return 0x20;   // Space
	case 0x0f: return 0x09;   // Tab
	case 0x0e: return 0x08;   // Backspace
	case 0x2a: return 0x10;   // Shift
	case 0x1d: return 0x11;   // Ctrl
	case 0xc8: return 0x26; case 0xd0: return 0x28; case 0xcb: return 0x25; case 0xcd: return 0x27;   // arrows
	}
	static const char row1[] = "1234567890", rowq[] = "QWERTYUIOP", rowa[] = "ASDFGHJKL", rowz[] = "ZXCVBNM";
	if (dik >= 0x02 && dik <= 0x0b) return (uint32_t)row1[dik - 0x02];
	if (dik >= 0x10 && dik <= 0x19) return (uint32_t)rowq[dik - 0x10];
	if (dik >= 0x1e && dik <= 0x26) return (uint32_t)rowa[dik - 0x1e];
	if (dik >= 0x2c && dik <= 0x32) return (uint32_t)rowz[dik - 0x2c];
	return 0;
}
extern "C" JNIEXPORT void JNICALL Java_org_mp2native_GameActivity_nativeKey(JNIEnv*, jclass, jint dik, jboolean down)
{
	input::key(dik, down);
	if (uint32_t vk = vkOf(dik))
	{
		user32::setKey((int)vk, down);
		if (uint32_t hwnd = user32::mainWindow())
		{
			uint32_t lp = (uint32_t)(dik & 0xff) << 16 | 1 | (down ? 0 : 0xc0000000u);
			user32::post(hwnd, down ? 0x0100 : 0x0101, vk, lp);   // WM_KEYDOWN / WM_KEYUP
		}
	}
}
extern "C" JNIEXPORT void JNICALL Java_org_mp2native_GameActivity_nativeMouseMove(JNIEnv*, jclass, jint dx, jint dy) { input::mouseMove(dx, dy); }
extern "C" JNIEXPORT void JNICALL Java_org_mp2native_GameActivity_nativeMouseButton(JNIEnv*, jclass, jint b, jboolean down)
{
	static int logged = 0;
	if (logged < 12) { logged++; rt::log("input: mouse button %d %s", (int)b, down ? "down" : "up"); }
	input::mouseButton(b, down);
	user32::setKey(b == 0 ? 1 : b == 1 ? 2 : 4, down);
}
// a note from the Java side (touch control mode switches) into the log
extern "C" JNIEXPORT void JNICALL Java_org_mp2native_GameActivity_nativeNote(JNIEnv* env, jclass, jstring msg)
{
	const char* m = env->GetStringUTFChars(msg, nullptr);
	rt::log("%s", m);
	env->ReleaseStringUTFChars(msg, m);
}
extern "C" JNIEXPORT void JNICALL Java_org_mp2native_GameActivity_nativeWheel(JNIEnv*, jclass, jint dz) { input::mouseWheel(dz); }

// the game's menu cursor was drawn in the last frame (the touch controls follow it: cursor or game controls)
namespace d3d8 { namespace glb { extern std::atomic<bool> cursorShown; } }
extern "C" JNIEXPORT jboolean JNICALL Java_org_mp2native_GameActivity_nativeCursorShown(JNIEnv*, jclass) { return d3d8::glb::cursorShown.load(); }
