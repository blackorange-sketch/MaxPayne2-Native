// EGL context and window presentation for the GLES renderer (see gles_ctx.h).
#include "gles_ctx.h"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#ifdef __ANDROID__
#include <android/native_window.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "rt.h"

namespace d3d8 { extern std::atomic<int> screenshotRequest; }

namespace glctx
{
static void writePng(const std::string& path, const std::vector<uint8_t>& raw, int ow, int oh);
void savePng(const char* name, const uint8_t* rgb, int w, int h)
{
	const char* dir = getenv("MP2_SHOT_DIR");
	if (!dir) return;
	std::vector<uint8_t> raw;
	raw.reserve((size_t)(w * 3 + 1) * h);
	for (int y = 0; y < h; y++) { raw.push_back(0); raw.insert(raw.end(), rgb + (size_t)y * w * 3, rgb + (size_t)(y + 1) * w * 3); }
	writePng(std::string(dir) + "/" + name, raw, w, h);
}
// the texture at half size
static void screenshot(uint32_t tex, int w, int h)
{
	int number = d3d8::screenshotRequest.exchange(0);
	const char* dir = getenv("MP2_SHOT_DIR");
	if (!number || !dir) return;
	std::vector<uint8_t> px((size_t)w * h * 4);
	GLuint fb = 0;
	glGenFramebuffers(1, &fb);
	glBindFramebuffer(GL_FRAMEBUFFER, fb);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
	glPixelStorei(GL_PACK_ALIGNMENT, 4);
	glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
	glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
	glBindFramebuffer(GL_FRAMEBUFFER, 0);
	glDeleteFramebuffers(1, &fb);

	int ow = w / 2, oh = h / 2;
	std::vector<uint8_t> raw;
	raw.reserve((size_t)(ow * 3 + 1) * oh);
	for (int y = 0; y < oh; y++)   // row 0 is the top of the picture
	{
		raw.push_back(0);
		for (int x = 0; x < ow; x++)
			for (int k = 0; k < 3; k++)
			{
				const uint8_t* a = &px[((size_t)(y * 2) * w + x * 2) * 4 + k];
				raw.push_back((uint8_t)((a[0] + a[4] + a[(size_t)w * 4] + a[(size_t)w * 4 + 4] + 2) / 4));
			}
	}
	writePng(std::string(dir) + "/shot" + std::to_string(number) + ".png", raw, ow, oh);
}

// stored, not compressed: no zlib needed; raw: every row with a leading 0 (no filter)
static void writePng(const std::string& path, const std::vector<uint8_t>& raw, int ow, int oh)
{
	static uint32_t table[256];
	if (!table[1]) for (uint32_t i = 0; i < 256; i++) { uint32_t v = i; for (int k = 0; k < 8; k++) v = v & 1 ? 0xedb88320u ^ (v >> 1) : v >> 1; table[i] = v; }
	std::vector<uint8_t> out = {0x89, 'P', 'N', 'G', 13, 10, 26, 10};
	auto be = [](std::vector<uint8_t>& o, uint32_t v) { for (int s = 24; s >= 0; s -= 8) o.push_back((uint8_t)(v >> s)); };
	auto chunk = [&](const char* type, const std::vector<uint8_t>& d) {
		be(out, (uint32_t)d.size());
		size_t at = out.size();
		out.insert(out.end(), type, type + 4);
		out.insert(out.end(), d.begin(), d.end());
		uint32_t crc = ~0u;
		for (size_t i = at; i < out.size(); i++) crc = table[(crc ^ out[i]) & 255] ^ (crc >> 8);
		be(out, ~crc);
	};
	std::vector<uint8_t> hd, z = {0x78, 0x01};
	be(hd, (uint32_t)ow); be(hd, (uint32_t)oh);
	for (uint8_t v : {8, 2, 0, 0, 0}) hd.push_back(v);
	uint32_t a = 1, b = 0;
	for (size_t i = 0; i < raw.size(); i += 65535)
	{
		size_t n = std::min<size_t>(65535, raw.size() - i);
		z.push_back(i + n == raw.size());
		z.push_back((uint8_t)n); z.push_back((uint8_t)(n >> 8)); z.push_back((uint8_t)~n); z.push_back((uint8_t)(~n >> 8));
		z.insert(z.end(), raw.begin() + (long)i, raw.begin() + (long)(i + n));
	}
	for (uint8_t v : raw) { a = (a + v) % 65521; b = (b + a) % 65521; }
	be(z, b << 16 | a);
	chunk("IHDR", hd); chunk("IDAT", z); chunk("IEND", {});
	FILE* f = fopen(path.c_str(), "wb");
	if (f) { fwrite(out.data(), 1, out.size(), f); fclose(f); }
	rt::log("screenshot %s%s", path.c_str(), f ? "" : ": cannot be written");
}

namespace
{
EGLDisplay dpy = EGL_NO_DISPLAY;
EGLConfig cfg = nullptr;
EGLContext ctx = EGL_NO_CONTEXT;
EGLSurface surf = EGL_NO_SURFACE;
std::string exts;
std::atomic<uint64_t> shown{0};

// the window, handed over by the UI thread and taken by the game thread at the next present
std::mutex wmu;
std::condition_variable wcv;
ANativeWindow* pending = nullptr;   // the window the UI wants us to use (null: none)
ANativeWindow* current = nullptr;   // the window our surface is made on
uint64_t pendingGen = 0, takenGen = 0;

GLuint blitProg = 0, blitVao = 0;

GLuint compile(GLenum type, const char* src)
{
	GLuint s = glCreateShader(type);
	glShaderSource(s, 1, &src, nullptr);
	glCompileShader(s);
	GLint ok = 0;
	glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
	if (!ok) { char b[1024]; glGetShaderInfoLog(s, sizeof b, nullptr, b); rt::log("gles: blit shader: %s", b); }
	return s;
}

// a textured quad that flips the picture upright (the renderer draws D3D's top row at row 0)
void makeBlit()
{
	const char* vs = "#version 300 es\nout vec2 uv;\nvoid main(){ vec2 p = vec2(gl_VertexID & 1, gl_VertexID >> 1); uv = vec2(p.x, 1.0 - p.y); gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0); }\n";
	const char* fs = "#version 300 es\nprecision mediump float;\nin vec2 uv;\nuniform sampler2D t;\nout vec4 o;\nvoid main(){ o = vec4(texture(t, uv).rgb, 1.0); }\n";
	blitProg = glCreateProgram();
	glAttachShader(blitProg, compile(GL_VERTEX_SHADER, vs));
	glAttachShader(blitProg, compile(GL_FRAGMENT_SHADER, fs));
	glLinkProgram(blitProg);
	glGenVertexArrays(1, &blitVao);
}

void takeWindow()
{
	std::unique_lock<std::mutex> l(wmu);
	if (takenGen == pendingGen) return;
	if (surf != EGL_NO_SURFACE)
	{
		eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx);
		eglDestroySurface(dpy, surf);
		surf = EGL_NO_SURFACE;
	}
#ifdef __ANDROID__
	if (current) ANativeWindow_release(current);
#endif
	current = pending;
	if (current)
	{
#ifdef __ANDROID__
		ANativeWindow_acquire(current);
		surf = eglCreateWindowSurface(dpy, cfg, (EGLNativeWindowType)current, nullptr);
		if (surf == EGL_NO_SURFACE) rt::log("gles: eglCreateWindowSurface failed (0x%x)", eglGetError());
		else
		{
			EGLint w = 0, h = 0;
			eglQuerySurface(dpy, surf, EGL_WIDTH, &w);
			eglQuerySurface(dpy, surf, EGL_HEIGHT, &h);
			rt::log("gles: window surface %dx%d", w, h);
		}
#endif
	}
	eglMakeCurrent(dpy, surf, surf, ctx);
	if (surf != EGL_NO_SURFACE) eglSwapInterval(dpy, 1);
	takenGen = pendingGen;
	wcv.notify_all();
}
}

bool init()
{
	if (ctx != EGL_NO_CONTEXT) return true;
#ifdef __ANDROID__
	dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
#else
	auto getPlatform = (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
	dpy = getPlatform ? getPlatform(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, nullptr) : eglGetDisplay(EGL_DEFAULT_DISPLAY);
#endif
	EGLint major = 0, minor = 0;
	if (!eglInitialize(dpy, &major, &minor)) { rt::log("gles: eglInitialize failed (0x%x)", eglGetError()); return false; }
	eglBindAPI(EGL_OPENGL_ES_API);
	const EGLint attrs[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8,
		EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 0, EGL_DEPTH_SIZE, 0, EGL_NONE};
	EGLint n = 0;
	if (!eglChooseConfig(dpy, attrs, &cfg, 1, &n) || n < 1)
	{
		const EGLint any[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_NONE};
		if (!eglChooseConfig(dpy, any, &cfg, 1, &n) || n < 1) cfg = nullptr;   // surfaceless Mesa: no config needed
	}
	const EGLint cattrs[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
	ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, cattrs);
	if (ctx == EGL_NO_CONTEXT) { rt::log("gles: eglCreateContext failed (0x%x)", eglGetError()); return false; }
	eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx);
	exts = (const char*)glGetString(GL_EXTENSIONS);
	rt::log("gles: %s, %s (EGL %d.%d)", (const char*)glGetString(GL_RENDERER), (const char*)glGetString(GL_VERSION), major, minor);
	makeBlit();
	takeWindow();
	return true;
}

bool hasExt(const char* name)
{
	size_t n = strlen(name);
	for (size_t p = exts.find(name); p != std::string::npos; p = exts.find(name, p + 1))
		if ((p == 0 || exts[p - 1] == ' ') && (p + n == exts.size() || exts[p + n] == ' ')) return true;
	return false;
}

bool hasWindow() { std::lock_guard<std::mutex> l(wmu); return current != nullptr; }

void setWindow(ANativeWindow* w)
{
	std::unique_lock<std::mutex> l(wmu);
	if (w && w == pending) return;   // surfaceChanged on the same window: the surface follows its size by itself
	pending = w;
	uint64_t gen = ++pendingGen;
	// the surface must be gone before surfaceDestroyed returns: wait for the game thread (it takes the window at its
	// next present; a stalled game gives up after a second)
	if (!w) wcv.wait_for(l, std::chrono::seconds(1), [&] { return takenGen >= gen; });
}

uint64_t framesShown() { return shown; }

static void dump(int w, int h)
{
	static const char* dir = getenv("MP2_DUMP");
	static uint64_t n = 0;
	if (!dir || n++ % 60 != 0) return;
	std::vector<uint8_t> px((size_t)w * h * 4);
	glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
	char path[512];
	snprintf(path, sizeof path, "%s/frame%05llu.ppm", dir, (unsigned long long)(n - 1));
	if (FILE* f = fopen(path, "wb"))
	{
		fprintf(f, "P6\n%d %d\n255\n", w, h);
		for (int y = 0; y < h; y++)   // row 0 is the top of the picture (drawn upside down)
			for (int x = 0; x < w; x++) fwrite(&px[((size_t)y * w + x) * 4], 1, 3, f);
		fclose(f);
		rt::log("gles: frame written to %s", path);
	}
}

// ---- CPU placement. The game thread is the bottleneck: pinned to the fastest cores, raised priority, and its
// frame times go to the performance hint API so the clocks follow the frame budget. The render thread takes the
// next fastest cores.
#ifdef __ANDROID__
#include <dlfcn.h>
#include <sched.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
typedef void* (*PFN_getManager)();
typedef void* (*PFN_createSession)(void*, const int32_t*, size_t, int64_t);
typedef int (*PFN_reportActual)(void*, int64_t);
static void* hintSession = nullptr;
static PFN_reportActual hintReport = nullptr;
#endif
int thermalStatus()
{
#ifdef __ANDROID__
	typedef void* (*PFN_acquire)();
	typedef int (*PFN_status)(void*);
	static void* mgr = nullptr;
	static PFN_status status = nullptr;
	static bool tried = false;
	if (!tried)
	{
		tried = true;
		if (void* lib = dlopen("libandroid.so", RTLD_NOW))
		{
			auto acquire = (PFN_acquire)dlsym(lib, "AThermal_acquireManager");
			status = (PFN_status)dlsym(lib, "AThermal_getCurrentThermalStatus");
			if (acquire && status) mgr = acquire();
		}
	}
	return mgr && status ? status(mgr) : -1;
#else
	return -1;
#endif
}
void boostThisThread(bool prime)
{
#ifdef __ANDROID__
	std::vector<long> mf(16, 0);
	long best = 0, second = 0;
	for (int i = 0; i < 16; i++)
	{
		char path[96];
		snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", i);
		if (FILE* f = fopen(path, "r")) { if (fscanf(f, "%ld", &mf[i]) != 1) mf[i] = 0; fclose(f); }
		best = std::max(best, mf[i]);
	}
	for (long v : mf) if (v < best) second = std::max(second, v);
	long want = prime || !second ? best : second;
	std::string cores;
	if (want > 0)
	{
		cpu_set_t set;
		CPU_ZERO(&set);
		for (int i = 0; i < 16; i++) if (mf[i] == want) { CPU_SET(i, &set); cores += std::to_string(i) + " "; }
		if (sched_setaffinity(0, sizeof set, &set) != 0) cores += "(affinity refused) ";
	}
	setpriority(PRIO_PROCESS, 0, prime ? -10 : -8);
	if (prime && !hintSession)
		if (void* lib = dlopen("libandroid.so", RTLD_NOW))
		{
			auto getManager = (PFN_getManager)dlsym(lib, "APerformanceHint_getManager");
			auto create = (PFN_createSession)dlsym(lib, "APerformanceHint_createSession");
			hintReport = (PFN_reportActual)dlsym(lib, "APerformanceHint_reportActualWorkDuration");
			if (getManager && create && hintReport)
				if (void* m = getManager())
				{
					int32_t tid = (int32_t)syscall(SYS_gettid);
					hintSession = create(m, &tid, 1, 16666667);
				}
		}
	rt::log("cpu: %s thread on cores %s(max %ld MHz)%s", prime ? "game" : "render", cores.c_str(), want / 1000,
		prime ? (hintSession ? ", performance hints on" : ", performance hints not available") : "");
#else
	(void)prime;
#endif
}
void gameFrame()
{
#ifdef __ANDROID__
	static auto last = std::chrono::steady_clock::now();
	auto now = std::chrono::steady_clock::now();
	if (hintSession) hintReport(hintSession, std::max<int64_t>(1, std::chrono::duration_cast<std::chrono::nanoseconds>(now - last).count()));
	last = now;
#endif
}

bool present(uint32_t tex, int w, int h)
{
	if (ctx == EGL_NO_CONTEXT) return false;
	takeWindow();
	if (d3d8::screenshotRequest.load()) screenshot(tex, w, h);
	if (surf == EGL_NO_SURFACE) { dump(w, h); return false; }
	EGLint sw = 0, sh = 0;
	eglQuerySurface(dpy, surf, EGL_WIDTH, &sw);
	eglQuerySurface(dpy, surf, EGL_HEIGHT, &sh);
	// letterbox: keep the back buffer's aspect
	int vw = sw, vh = sh;
	if ((int64_t)sw * h > (int64_t)sh * w) vw = (int)((int64_t)sh * w / h); else vh = (int)((int64_t)sw * h / w);
	glBindFramebuffer(GL_FRAMEBUFFER, 0);
	glDisable(GL_SCISSOR_TEST);
	glDisable(GL_DEPTH_TEST);
	glDisable(GL_STENCIL_TEST);
	glDisable(GL_BLEND);
	glDisable(GL_CULL_FACE);
	glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
	glViewport(0, 0, sw, sh);
	glClearColor(0, 0, 0, 1);
	glClear(GL_COLOR_BUFFER_BIT);
	glViewport((sw - vw) / 2, (sh - vh) / 2, vw, vh);
	glUseProgram(blitProg);
	glBindVertexArray(blitVao);
	glActiveTexture(GL_TEXTURE0);
	glBindTexture(GL_TEXTURE_2D, tex);
	glBindSampler(0, 0);   // the texture's own (linear) filtering, not a sampler the game's last draw left on unit 0
	glUniform1i(glGetUniformLocation(blitProg, "t"), 0);
	glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
	if (!eglSwapBuffers(dpy, surf)) rt::log("gles: eglSwapBuffers failed (0x%x)", eglGetError());
	shown++;
	return true;
}
}
