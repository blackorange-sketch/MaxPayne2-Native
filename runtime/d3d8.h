// Direct3D 8 for the game's render driver (d3d8.cpp): objects, recorded device state and the backend interface.
#pragma once
#include <atomic>
#include <cstdint>
#include <map>
#include <mutex>
#include <vector>

namespace d3d8
{
enum Kind { D3D, Device, Texture, CubeTexture, VolumeTexture, Surface, VB, IB, KindCount };

// formats (D3DFORMAT)
enum : uint32_t
{
	FMT_R8G8B8 = 20, FMT_A8R8G8B8 = 21, FMT_X8R8G8B8 = 22, FMT_R5G6B5 = 23, FMT_X1R5G5B5 = 24, FMT_A1R5G5B5 = 25, FMT_A4R4G4B4 = 26,
	FMT_A8 = 28, FMT_L8 = 50, FMT_A8L8 = 51, FMT_D16 = 80, FMT_D24S8 = 75, FMT_D24X8 = 77, FMT_INDEX16 = 101, FMT_INDEX32 = 102,
	FMT_DXT1 = 0x31545844, FMT_DXT2 = 0x32545844, FMT_DXT3 = 0x33545844, FMT_DXT4 = 0x34545844, FMT_DXT5 = 0x35545844,
};
// render states used by name (D3DRENDERSTATETYPE, D3D8 numbering)
enum : uint32_t
{
	RS_ZENABLE = 7, RS_FILLMODE = 8, RS_SHADEMODE = 9, RS_ZWRITEENABLE = 14, RS_ALPHATESTENABLE = 15, RS_LASTPIXEL = 16, RS_SRCBLEND = 19,
	RS_DESTBLEND = 20, RS_CULLMODE = 22, RS_ZFUNC = 23, RS_ALPHAREF = 24, RS_ALPHAFUNC = 25, RS_DITHERENABLE = 26, RS_ALPHABLENDENABLE = 27,
	RS_FOGENABLE = 28, RS_SPECULARENABLE = 29, RS_FOGCOLOR = 34, RS_FOGTABLEMODE = 35, RS_FOGSTART = 36, RS_FOGEND = 37, RS_FOGDENSITY = 38,
	RS_ZBIAS = 47, RS_STENCILENABLE = 52, RS_STENCILFAIL = 53, RS_STENCILZFAIL = 54, RS_STENCILPASS = 55, RS_STENCILFUNC = 56, RS_STENCILREF = 57,
	RS_STENCILMASK = 58, RS_STENCILWRITEMASK = 59, RS_TEXTUREFACTOR = 60, RS_WRAP0 = 128, RS_CLIPPING = 136, RS_LIGHTING = 137, RS_AMBIENT = 139,
	RS_FOGVERTEXMODE = 140, RS_COLORVERTEX = 141, RS_LOCALVIEWER = 142, RS_NORMALIZENORMALS = 143, RS_DIFFUSEMATERIALSOURCE = 145,
	RS_SPECULARMATERIALSOURCE = 146, RS_AMBIENTMATERIALSOURCE = 147, RS_EMISSIVEMATERIALSOURCE = 148, RS_VERTEXBLEND = 151, RS_CLIPPLANEENABLE = 152,
	RS_POINTSIZE = 154, RS_COLORWRITEENABLE = 168, RS_TWEENFACTOR = 170, RS_BLENDOP = 171,
};
// texture stage states (D3D8: sampler states included)
enum : uint32_t
{
	TSS_COLOROP = 1, TSS_COLORARG1 = 2, TSS_COLORARG2 = 3, TSS_ALPHAOP = 4, TSS_ALPHAARG1 = 5, TSS_ALPHAARG2 = 6, TSS_BUMPENVMAT00 = 7,
	TSS_TEXCOORDINDEX = 11, TSS_ADDRESSU = 13, TSS_ADDRESSV = 14, TSS_BORDERCOLOR = 15, TSS_MAGFILTER = 16, TSS_MINFILTER = 17, TSS_MIPFILTER = 18,
	TSS_MIPMAPLODBIAS = 19, TSS_MAXMIPLEVEL = 20, TSS_MAXANISOTROPY = 21, TSS_BUMPENVLSCALE = 22, TSS_BUMPENVLOFFSET = 23,
	TSS_TEXTURETRANSFORMFLAGS = 24, TSS_ADDRESSW = 25, TSS_COLORARG0 = 26, TSS_ALPHAARG0 = 27, TSS_RESULTARG = 28,
};

struct Obj
{
	Kind kind = Device;
	uint32_t addr = 0;            // guest COM object
	int ref = 1;
	uint32_t w = 0, h = 0, d = 1, levels = 1, faces = 1, fmt = 0, usage = 0, pool = 0, size = 0, fvf = 0, priority = 0;
	uint32_t data = 0;            // guest storage: all levels / faces, or the buffer
	bool ownsData = true, locked = false, isBackBuffer = false;
	std::vector<uint32_t> levelOff;
	std::vector<Obj*> surfaces;   // texture: level surfaces made on request
	Obj* container = nullptr;     // surface of a texture level
	uint32_t level = 0, face = 0;
	Obj* parent = nullptr;        // device -> IDirect3D8
	uint32_t version = 1;         // contents changed (unlock): the backend re-uploads
	uint32_t sentVersion = 0;     // the version whose contents went to the render thread
	void* backend = nullptr;      // backend data (GL texture, buffer...): render thread only
};

struct Shader
{
	bool vertex = false;
	std::vector<uint32_t> decl;   // vertex shader declaration tokens (D3DVSD_*)
	std::vector<uint32_t> code;   // shader tokens (empty: fixed-function vertex processing with a declaration)
	void* backend = nullptr;
};

struct Light { uint32_t d[26] = {}; bool enabled = false; };   // D3DLIGHT8 (104 bytes)
struct Stream { Obj* vb = nullptr; uint32_t stride = 0; };

struct State
{
	uint32_t rs[256];
	uint32_t tss[8][32];
	Obj* tex[8] = {};
	Stream streams[16];
	Obj* indices = nullptr;
	uint32_t baseVertex = 0;
	uint32_t vs = 0, ps = 0;      // vertex shader: FVF code or handle (odd); pixel shader handle (0: fixed function)
	std::map<uint32_t, Shader*> shaders;
	float vsConst[96 * 4] = {}, psConst[8 * 4] = {};
	float transform[14][16];      // view, projection, texture 0-7, world 0-3
	uint32_t material[17] = {};
	std::map<uint32_t, Light> lights;
	float clipPlane[6][4] = {};
	uint32_t viewport[6] = {};    // X, Y, Width, Height, MinZ (float), MaxZ (float)
	Obj* renderTarget = nullptr;
	Obj* depth = nullptr;
	uint32_t backW = 0, backH = 0;
	uint32_t stateVersion = 1, transformVersion = 1, lightVersion = 1, constVersion = 1;
	State();
	uint32_t* transformOf(uint32_t d3dts);   // null for an unknown transform
};
extern State st;
extern std::recursive_mutex mu;

struct DrawCall
{
	uint32_t prim = 4, count = 0, start = 0;   // D3DPRIMITIVETYPE, primitive count, first vertex / index
	bool indexed = false;
	uint32_t minIndex = 0, numVertices = 0;
	uint32_t upVerts = 0, upStride = 0, upIdx = 0, upIdxFmt = FMT_INDEX16;   // *PrimitiveUP: guest pointers
};
inline uint32_t primVertices(uint32_t prim, uint32_t n)
{
	switch (prim) { case 1: return n; case 2: return 2 * n; case 3: return n + 1; case 4: return 3 * n; case 5: case 6: return n + 2; }
	return 0;
}

Obj* objectAt(uint32_t addr);
bool isDxt(uint32_t fmt);
uint32_t bitsPerPixel(uint32_t fmt);
uint32_t pitchOf(uint32_t fmt, uint32_t w);
uint32_t levelSize(uint32_t fmt, uint32_t w, uint32_t h);
void draw(const DrawCall& d);
void present();
uint32_t frameNumber();   // frames presented so far (game thread)
extern std::atomic<int> sheetRequest;
void requestTextureSheet(int number);   // $MP2_SHOT_DIR/textures<number>.png: what the next frame draws on the screen itself (HUD), colour and alpha side by side
extern std::atomic<bool> gameplay;   // the game itself is running, not a menu: a cursor-like sprite is no cursor then
extern std::atomic<int> watchFlashes;   // for how many frames more to look for sudden bright ones: each is dumped and stored as shot41.png and on
void requestScreenshot(int number);   // the next presented frame as $MP2_SHOT_DIR/shot<number>.png
void requestFrameDump();   // describe the next frame draw by draw in the log

// The renderer behind the recorded state (d3d8_null.cpp until the OpenGL ES backend exists).
// The game thread talks to backend:: (d3d8_rq.cpp): it records commands with snapshots of the state and of the
// data a draw reads, and a render thread replays them on the GL backend (glb::, d3d8_gl.cpp), which sees its own
// copy of the state. backend::destroy / destroyShader take ownership: the object is deleted after the render
// thread is done with it.
namespace backend
{
void init();
void resize(uint32_t w, uint32_t h);
void clear(uint32_t count, uint32_t rects, uint32_t flags, uint32_t color, float z, uint32_t stencil);
void clearBlack(uint32_t count, const int32_t* rects);   // host rectangles of the back buffer, whatever the viewport
void draw(const DrawCall& d);
void present();
bool paced();                  // present() waits for the display (else d3d8.cpp paces at 60 Hz)
void destroy(Obj* o);          // and deletes it
void destroyShader(Shader* s); // and deletes it
void runOnRenderThread(void (*fn)(void*), void* arg);   // after the recorded commands, waits (tests, readbacks)
}
namespace glb
{
extern State rst;              // the render thread's copy of the device state
const uint8_t* gptr(uint32_t guestAddr);           // the current draw's copy of guest data (vertices, indices)
const std::vector<uint8_t>* shadowOf(Obj* o, uint32_t* version);   // contents sent for a texture / static buffer, not yet uploaded
void shadowUsed(Obj* o);                                         // uploaded: the copy can go
void init();
void resize(uint32_t w, uint32_t h);
void clear(uint32_t count, const uint32_t* rects, uint32_t flags, uint32_t color, float z, uint32_t stencil);
void draw(const DrawCall& d);
void present();
bool paced();
void destroy(Obj* o);
void destroyShader(Shader* s);
}
}
