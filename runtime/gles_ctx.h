// The OpenGL ES 3 context of the renderer (gles_ctx.cpp). The render thread owns it (d3d8_rq.cpp): d3d8_gl.cpp makes it current
// at device creation and draws into an off-screen framebuffer; presenting copies that to the window.
// Android: the window comes from GameActivity's SurfaceView (setWindow from JNI, any thread).
// PC (tests, MP2_GLES builds): a surfaceless Mesa context; MP2_DUMP=<dir> writes every 60th frame as a .ppm.
#pragma once
#include <cstdint>

struct ANativeWindow;

namespace glctx
{
bool init();                                   // creates the context and makes it current on the calling thread
// shows the colour texture (w x h, drawn upside down: D3D's top row is row 0) letterboxed in the window, then
// swaps; returns true when a window took it (the display paced the call)
bool present(uint32_t tex, int w, int h);
void savePng(const char* name, const uint8_t* rgb, int w, int h);   // into $MP2_SHOT_DIR
bool hasExt(const char* name);
bool hasWindow();
void setWindow(ANativeWindow* w);              // JNI: surfaceCreated / surfaceChanged (null: surfaceDestroyed, waits)
uint64_t framesShown();
// CPU placement: the game thread on the fastest cores (prime), the render thread on the next fastest
void boostThisThread(bool prime);
int thermalStatus();   // Android AThermal status 0 none .. 6 shutdown, -1 unknown
void gameFrame();                              // the game thread finished a frame: performance hints
}
