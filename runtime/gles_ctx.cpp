// EGL context and window presentation for the GLES renderer (see gles_ctx.h).
#include "gles_ctx.h"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#ifdef __ANDROID__
#include <android/native_window.h>
#endif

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

namespace glctx
{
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

bool present(uint32_t tex, int w, int h)
{
	if (ctx == EGL_NO_CONTEXT) return false;
	takeWindow();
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
	glUniform1i(glGetUniformLocation(blitProg, "t"), 0);
	glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
	if (!eglSwapBuffers(dpy, surf)) rt::log("gles: eglSwapBuffers failed (0x%x)", eglGetError());
	shown++;
	return true;
}
}
