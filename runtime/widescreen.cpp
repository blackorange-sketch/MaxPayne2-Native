// Widescreen: the game projects a 640x480 (4:3) virtual screen. This widens the 3D view to the screen's aspect
// ratio (Hor+), keeps 2D in the centered 4:3 area, moves edge-anchored HUD elements to the screen edges and draws
// black bars where 4:3 content (loading screens, camera overlays, scopes, graphic novels) leaves the sides open.
//
// The places in the game and the method follow ThirteenAG's Max Payne 2 widescreen fix / Fusion Fix
// (github.com/ThirteenAG/WidescreenFixesPack); this is an independent implementation on the lifted code's hooks
// (tools/hooks.txt: functions wrapped, instructions preceded by a call into here).
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <strings.h>
#include <string>
#include <unordered_map>
#include <unordered_set>

#include "cpu.h"
#include "d3d8.h"
#include "guest.h"
#include "rt.h"
#include "hotpaths.h"
#include "skinning.h"

using d3d8::st;
namespace backend = d3d8::backend;

namespace
{
enum Hook
{
	CAM_VALIDATE = 1, CAM_PREPARE = 2, CAM_DTOR = 3,
	SPRITE_EXEC = 4, TEXT_EXEC = 5, SCRIPT_CTOR = 6, SCRIPT_DTOR = 7, SCRIPT_COUNT = 8, SCRIPT_LOCK = 9,
	SPRITE_CTOR = 10, SPRITE_DTOR = 11, TEXT_CTOR = 12, TEXT_DTOR = 13, SPRITE_CORNERS = 14,
	QUAD_RENDER = 15, POSTFX_WARP = 16, SHADOW_RENDER = 17, SHADOW_FADER_REF = 18,
	LEVEL_SETFOV = 19, UPDATE_VISIBILITY = 20, SUB_VIEWPORT = 21, MIRROR_AREA = 22, MIRROR_TEXTURE = 23,
	CAMERA_OVERLAY = 24, CAMERA_PATH_RUNNING_REF = 25,
	GAMEMODE_RENDER = 26, GAMEMODE_DTOR = 27, HEIGHT_MULT = 28, HEIGHT_SITE_FIRST = 29, HEIGHT_SITE_LAST = 33,
	HUD_FADE_LAYER = 34, MODE_UPDATE = 35, MODE_RENDER = 36, LOADING_BARS = 37, MOVIE_RECT = 38,
	GAME_ERROR = 39, GAME_VERBOSE = 40,
	DIAG_FIRST = 41, DIAG_LAST = 45, DIAG_COLOR_BITMAP = 46, DIAG_COLOR_TEXT = 47, MSG_PARSE = 48, MSG_WARNING = 49, MSG_PARSE_STRING = 50,
	SKIN_SIMPLE = 51, SKIN_GENERAL = 52, MATERIAL_APPLY = 53, SHADOW_TRIANGLES = 54, SET_RENDER_STATE = 55, SET_STAGE_STATE = 56, COAT = 57, AIM = 58,
	HOOK_COUNT = 64
};

struct HookAddr { int id; uint32_t va; };
const HookAddr kHooks[] = {
#if __has_include("hooks.inc")
#include "hooks.inc"
#endif
	{0, 0}
};
uint32_t hookVa(int id)
{
	for (auto& h : kHooks) if (h.id == id) return h.va;
	return 0;
}

inline uint32_t g32(uint32_t a) { return guest::load<uint32_t>(a); }
inline uint8_t g8(uint32_t a) { return guest::load<uint8_t>(a); }
inline float gf(uint32_t a) { return guest::load<float>(a); }
inline void sf(uint32_t a, float v) { guest::store<float>(a, v); }
inline void mulf(uint32_t a, float k) { sf(a, gf(a) * k); }
std::string gstr(uint32_t a, size_t max = 256)
{
	std::string s;
	if (!a) return s;
	for (size_t i = 0; i < max; i++) { char ch = (char)g8(a + (uint32_t)i); if (!ch) break; s += ch; }
	return s;
}
bool ieq(const std::string& a, const char* b) { return strcasecmp(a.c_str(), b) == 0; }

bool enabled() { return rt::config.widescreen == 2; }

// ---- the screen
struct Screen
{
	int w = 0, h = 0;
	float aspect = 4.0f / 3.0f, sx = 1, sy = 1;   // tangent multipliers: Hor+ above 4:3, Vert+ below
	float extX = 0, extY = 0;                      // from the 4:3 area to the edges, in 640x480 units
	float barX = 0, barY = 0;                      // the same in pixels
	float hudOffset = 0;                           // how far edge-anchored HUD moves, 640x480 units
	uint32_t generation = 1;
} S;

void refreshScreen()
{
	int w = (int)st.backW, h = (int)st.backH;
	if (w <= 0 || h <= 0 || (w == S.w && h == S.h)) return;
	S.w = w; S.h = h;
	S.aspect = (float)w / (float)h;
	const float a43 = 4.0f / 3.0f;
	if (S.aspect >= a43) { S.sx = S.aspect / a43; S.sy = 1; }
	else { S.sx = 1; S.sy = a43 / S.aspect; }
	S.extX = (S.sx - 1) * 320.0f;
	S.extY = (S.sy - 1) * 240.0f;
	S.barX = std::max(0.0f, (w - h * a43) / 2);
	S.barY = std::max(0.0f, (h - w / a43) / 2);
	S.hudOffset = S.extX;   // edge elements move to the screen edges
	S.generation++;
	rt::log("widescreen: %dx%d, view x%.3f / y%.3f, HUD offset %.1f", w, h, S.sx, S.sy, S.hudOffset);
}

// ---- black bars, drawn into the back buffer (like the game's own letterbox bars)
void bars(int l, int t, int r, int b)
{
	if (r <= l || b <= t) return;
	int32_t rc[4] = {l, t, r, b};
	backend::clearBlack(1, rc);
}
void pillarbox(int left, int right)
{
	bars(0, 0, left, S.h);
	bars(S.w - right, 0, S.w, S.h);
}
void borders43(int overlap = 0)
{
	int x = (int)S.barX, y = (int)S.barY;
	if (x > 0) pillarbox(x + overlap, x + overlap);
	if (y > 0) { bars(0, 0, S.w, y + overlap); bars(0, S.h - y - overlap, S.w, S.h); }
}

// ---- the camera
constexpr uint32_t CAM_FLAGS = 0xEC, CAM_DIRTY = 0x40, CAM_TANX = 0x20C, CAM_TANY = 0x210;
std::unordered_set<uint32_t> originalCams;               // cameras of effects covering their whole viewport
std::unordered_map<uint32_t, uint32_t> camGeneration;
void keepOriginal(uint32_t cam)
{
	if (cam && originalCams.insert(cam).second) guest::store<uint8_t>(cam + CAM_FLAGS, g8(cam + CAM_FLAGS) | CAM_DIRTY);
}

// ---- game mode and cutscenes
constexpr uint32_t GM_GLOBAL_CONFIG = 0x1220, GM_SNIPER = 0x1244, GM_HEIGHT = 0x1254;
uint32_t gameMode = 0;
uint32_t gameViewFrame = ~0u;   // the frame the game view was last drawn in
bool gameViewRendered = false, overlayBorders = false;
std::string modeName;

bool sniperScopeOn()
{
	if (!gameMode) return false;
	int32_t s = (int32_t)g32(gameMode + GM_SNIPER);
	return s == 1 || s == 2;
}
float wideScreenMultiplier(uint32_t gm)
{
	uint32_t cfg = g32(gm + GM_GLOBAL_CONFIG);
	uint32_t cs = cfg ? g32(cfg + 0x11) : 0;
	return cs ? gf(cs + 0x0C) : 1.0f;
}
struct Cine { float progress = 0, mult = 1; };
Cine cineState(uint32_t gm)
{
	Cine s;
	if (!gm) return s;
	s.mult = wideScreenMultiplier(gm);
	if (s.mult > 0 && s.mult < 1) s.progress = std::clamp((1 - gf(gm + GM_HEIGHT)) / (1 - s.mult), 0.0f, 1.0f);
	return s;
}
// a cutscene shows exactly the vanilla frame: the 4:3 view cut to `mult` of its height (16:9 for 0.75)
float frameAspect(float mult) { return (4.0f / 3.0f) / mult; }
float cutsceneZoom(float mult) { return std::max(1.0f, S.aspect / frameAspect(mult)); }
float bordersShown = 0, bordersMult = 0.75f, letterbox = 0, pillar = 0;
void updateBorders(uint32_t gm)
{
	Cine s = cineState(gm);
	if (s.progress > 0) bordersMult = s.mult;
	using clk = std::chrono::steady_clock;
	static clk::time_point last = clk::now();
	auto now = clk::now();
	float dt = std::min(std::chrono::duration<float>(now - last).count(), 0.1f);
	last = now;
	float step = dt / 0.35f;
	bordersShown += std::clamp(s.progress - bordersShown, -step, step);
	float r = S.aspect / frameAspect(bordersMult);
	letterbox = r < 1 ? (1 - r) * bordersShown : 0;
	pillar = r >= 1 ? (1 - 1 / r) * bordersShown : 0;
}
float levelFov(float fov)
{
	float t = tanf(fov * 0.5f);
	if (t <= 0) return fov;
	float zoom = S.sx;
	if (!overlayBorders)
	{
		Cine s = cineState(gameMode);
		if (s.progress > 0) zoom += (cutsceneZoom(s.mult) - zoom) * s.progress;
	}
	return 2.0f * atanf(t * zoom / S.sx);
}

// ---- HUD: hud.txt blocks whose elements belong to a screen edge (-1 left, 1 right); the rest stays centered
const std::pair<const char*, float> kAnchors[] = {
	{"Health", -1}, {"SlowMotion", -1}, {"PrintTip", -1}, {"Objectives", -1}, {"Weapons/Painkiller", -1},
	{"Print", 1}, {"Inventory/Slot0", 1}, {"Inventory/Slot1", 1}, {"Inventory/Slot2", 1}, {"TimedMode", 1},
	{"Weapons/AmmoInClipsText", 1}, {"Weapons/AmmoInPocketText", 1}, {"Weapons/SecondaryAmmoText", 1},
	{"Weapons/ActiveWeapons", 1},
};
constexpr uint32_t SPR_W = 0x15C, SPR_H = 0x160, SPR_REF = 0x178, SPR_UV = 0x17C, SPR_X = 0x1A0, SPR_Y = 0x1A4, TEXT_X = 0x190;
uint32_t hudScript = 0;                          // the R_Script reading hud.txt, while it exists
std::unordered_map<uint32_t, float> elements;    // P_Sprite / P_Text -> edge
std::unordered_map<uint32_t, std::string> hudNames;   // P_Sprite / P_Text -> its block in hud.txt (for the log)
uint32_t fadeSprite = 0;                         // MP_HUDMode's fade layer
// sniper scope: the overlay's SpriteWindow gets two more pieces covering the screen beyond it
constexpr uint32_t PIECES = 3;
uint32_t scopeOverlay = 0, scopePiece = 0;
bool scopeEvery = false;
std::unordered_map<uint32_t, uint32_t> scopePieces;
std::unordered_set<uint32_t> keepSprites;        // full-screen sprites that stay 4:3 (the scope overlay itself)
bool scopeFilled() { return scopeEvery && !scopePieces.empty(); }

std::string scriptPath()
{
	std::string path;
	for (uint32_t b = g32(hudScript + 4); b && g32(b + 0x14); b = g32(b + 0x14))
	{
		std::string n = gstr(g32(b));
		path = path.empty() ? n : n + '/' + path;
	}
	return path;
}
bool isIn(const std::string& p, const char* block)
{
	size_t n = strlen(block);
	return p.size() >= n && strncasecmp(p.c_str(), block, n) == 0 && (p.size() == n || p[n] == '/');
}
bool isSame(const std::string& p, const char* block) { return p.size() == strlen(block) && isIn(p, block); }

void registerObj(uint32_t o)
{
	if (!hudScript) return;
	std::string p = scriptPath();
	hudNames[o] = p;
	if (isSame(p, "Weapons/Overlay/SpriteWindow"))
	{
		if (scopePiece) scopePieces[o] = scopePiece; else keepSprites.insert(o);
		return;
	}
	for (auto& [b, d] : kAnchors) if (isIn(p, b)) { elements[o] = d; return; }
}
void unregisterObj(uint32_t o) { elements.erase(o); scopePieces.erase(o); keepSprites.erase(o); hudNames.erase(o); }
float hudOffsetOf(uint32_t o)
{
	if (elements.empty() || S.hudOffset == 0 || (sniperScopeOn() && !scopeFilled())) return 0;
	auto it = elements.find(o);
	return it == elements.end() ? 0 : it->second * S.hudOffset;
}

// executeAlways (thiscall, no arguments, bool in al) of an object moved by `off` along x
void runMoved(CPU* c, LiftedFn real, uint32_t o, uint32_t field)
{
	float off = hudOffsetOf(o);
	if (off == 0) { real(c); return; }
	float x = gf(o + field);
	// and the crosshair among the active weapons' sprites: it belongs to the middle
	if (off > 0 && fabsf(x - 320) < 40) { real(c); return; }
	// the original game has health and bullet time at the left; mods (Payne Evolution) move them to the right half
	if (off < 0 && x > 400) off = -off;
	sf(o + field, x + off);
	real(c);
	sf(o + field, x);
}

void pivot(uint32_t ref, float w, float h, float& px, float& py)
{
	switch (ref)
	{
	case 0: px = 0; py = h; break;
	case 1: px = 0; py = h / 2; break;
	case 3: px = w / 2; py = 0; break;
	case 4: px = w; py = 0; break;
	case 5: px = w; py = h / 2; break;
	case 6: px = w; py = h; break;
	case 7: px = w / 2; py = h; break;
	case 8: px = w / 2; py = h / 2; break;
	default: px = 0; py = 0;
	}
}
// a scope piece between the overlay and the screen edge: the outer band of the overlay's texture, stretched
void runScopePiece(CPU* c, LiftedFn real, uint32_t o, uint32_t piece)
{
	bool sides = S.extX > 0;
	if (!sides && S.extY <= 0) { c->r[EAX] &= ~0xffu; c->r[ESP] += 4; return; }   // 4:3: not drawn
	uint8_t saved[SPR_Y + 4 - SPR_W];
	memcpy(saved, guest::host(o + SPR_W), sizeof saved);
	float w = gf(o + SPR_W), h = gf(o + SPR_H);
	uint32_t ref = g32(o + SPR_REF);
	float x = gf(o + SPR_X), y = gf(o + SPR_Y);
	float u0 = gf(o + SPR_UV), v0 = gf(o + SPR_UV + 4), u1 = gf(o + SPR_UV + 16), v1 = gf(o + SPR_UV + 20);
	float px, py;
	pivot(ref, w, h, px, py);
	float left = x - px, top = y - py, right = left + w, bottom = top + h;
	bool first = piece == 1;
	const float band = 0.043f;
	float bu0 = u0, bu1 = u1, bv0 = v0, bv1 = v1;
	if (sides)
	{
		float edge = first ? -S.extX - 1 : 640 + S.extX + 1;
		float bw = std::min(band * (u1 - u0), first ? u0 : 1 - u1);
		x = first ? edge : right; y = top;
		w = first ? left - edge : edge - right;
		bu0 = first ? u0 - bw : u1; bu1 = first ? u0 : u1 + bw;
	}
	else
	{
		float edge = first ? -S.extY - 1 : 480 + S.extY + 1;
		float bh = std::min(band * (v1 - v0), first ? v0 : 1 - v1);
		x = left; y = first ? edge : bottom;
		h = first ? top - edge : edge - bottom;
		bv0 = first ? v0 - bh : v1; bv1 = first ? v0 : v1 + bh;
	}
	sf(o + SPR_W, w); sf(o + SPR_H, h); sf(o + SPR_X, x); sf(o + SPR_Y, y);
	guest::store<uint32_t>(o + SPR_REF, 2);   // reference point: top left
	float uv[8] = {bu0, bv0, bu1, bv0, bu1, bv1, bu0, bv1};
	memcpy(guest::host(o + SPR_UV), uv, sizeof uv);
	if (w > 0 && h > 0) real(c);
	else { c->r[EAX] &= ~0xffu; c->r[ESP] += 4; }
	memcpy(guest::host(o + SPR_W), saved, sizeof saved);
}

// the active mode's class (MSVC RTTI: vtable[-1] -> complete object locator -> type descriptor name)
std::string className(uint32_t obj)
{
	if (!obj) return {};
	uint32_t vt = g32(obj);
	if (!vt) return {};
	uint32_t col = g32(vt - 4);
	uint32_t td = col ? g32(col + 12) : 0;
	return td ? gstr(td + 8, 64) : std::string();
}
}

// printf-style text from a guest format and guest varargs (cdecl: the arguments follow on the stack)
std::string guestFormat(uint32_t fmt, uint32_t args)
{
	std::string out, f = gstr(fmt, 1024);
	for (size_t i = 0; i < f.size(); i++)
	{
		if (f[i] != '%') { out += f[i]; continue; }
		size_t j = i + 1;
		while (j < f.size() && strchr("-+ #0123456789.lhI", f[j])) j++;
		if (j >= f.size()) break;
		std::string spec = f.substr(i, j - i + 1);
		char t = f[j], buf[512];
		buf[0] = 0;
		switch (t)
		{
		case '%': out += '%'; break;
		case 's': out += gstr(g32(args), 400); args += 4; break;
		case 'c': out += (char)g32(args); args += 4; break;
		case 'f': case 'g': case 'e': { double v; memcpy(&v, guest::host(args), 8); args += 8; snprintf(buf, sizeof buf, spec.c_str(), v); out += buf; break; }
		default: snprintf(buf, sizeof buf, "%u", g32(args)); if (t == 'd' || t == 'i') snprintf(buf, sizeof buf, "%d", (int32_t)g32(args)); else if (t == 'x' || t == 'X') snprintf(buf, sizeof buf, "%x", g32(args)); out += buf; args += 4; break;
		}
		i = j;
	}
	return out;
}

// ---- entry points from the lifted code
// a fight starts when the crosshair appears: shortly after, one frame is described in the log and pictures of the screen are
// written next to it (diagnostics of the HUD and the crosshair)
static std::chrono::steady_clock::time_point clickAt;   // the last click of the fire button the game took
static int clickShots = 0;
static void watchCrosshair(uint32_t self, bool on)
{
	using clk = std::chrono::steady_clock;
	static clk::time_point since;
	static bool was = false;
	static int fights = 0, step = 0;
	auto now = clk::now();
	if (on && !was) { since = now; step = 0; fights++; clickShots = 0; clickAt = {}; }
	was = on;
	if (!on || fights > 3) return;
	double t = std::chrono::duration<double>(now - since).count();
	if (step == 0 && t > 0.4)
	{
		step = 1;
		rt::log("crosshair: at %.2f %.2f %.2f, distance %.2f, object %08x", gf(self + 0x8e), gf(self + 0x92), gf(self + 0x96), gf(self + 0x9c), g32(self + 0x88));
		if (fights == 1) d3d8::requestFrameDump();
		if (fights == 1) d3d8::requestTextureSheet(1);
		d3d8::requestScreenshot(fights * 10 + 1);
	}
	else if (step == 1 && t > 1.2) { step = 2; d3d8::requestScreenshot(fights * 10 + 2); }
	else if (clickAt != clk::time_point() && now - clickAt > std::chrono::milliseconds(60) && clickShots < 2)
	{
		clickAt = {};
		d3d8::requestScreenshot(fights * 10 + 3 + clickShots++);   // does the click fire a shot?
	}
}

// Diagnostics of the coat: a chain of two bones ("Ponytail") the game moves after the animation. What goes in and what
// comes out, in full, to repeat the calculation with the original code. X_CharacterPonytail (thiscall, X_TimeUpdate&):
// character, bones +4 +8, back +0Ch, reset +10h, time +14h, nodes +18h +24h +30h
static uint32_t playerCharacter = 0;
static void logRow(const char* what, uint32_t a, int n)
{
	std::string t;
	char b[32];
	for (int i = 0; i < n; i++) { snprintf(b, sizeof b, " %.7g", gf(a + (uint32_t)i * 4)); t += b; }
	rt::log("coat: %s%s", what, t.c_str());
}
// the same moment for the aim and the coat: every two seconds while the player's crosshair shows
static bool sampleNow(int which)
{
	static std::chrono::steady_clock::time_point last[2];
	static int count[2];
	auto now = std::chrono::steady_clock::now();
	if (count[which] >= 20 || now - last[which] < std::chrono::seconds(2)) return false;
	last[which] = now;
	count[which]++;
	return true;
}
static void coatHook(CPU* c, LiftedFn real)
{
	uint32_t o = c->r[ECX], time = g32(c->r[ESP] + 4);
	bool take = playerCharacter && g32(o) == playerCharacter && sampleNow(0);
	if (!take) { real(c); return; }
	uint32_t b1 = g32(o + 4), b2 = g32(o + 8), back = g32(o + 12);
	rt::log("coat: ---- character %08x, bones %08x %08x, back %08x, reset %u", g32(o), b1, b2, back, g8(o + 16));
	if (!b1 || !b2 || !back) { real(c); return; }
	logRow("nodes before", o + 0x14, 10);
	logRow("bone 1 local", b1 + 0x38, 12);
	logRow("bone 2 local", b2 + 0x38, 12);
	logRow("clock", time, 8);
	real(c);
	logRow("nodes after", o + 0x14, 10);
	logRow("bone 1 turned", b1 + 0x38, 12);
	logRow("bone 2 turned", b2 + 0x38, 12);
	logRow("back", back + 0x68, 12);
	logRow("character", hookVa(COAT) - 0xcd92e0 + 0xe080dc, 12);
	uint32_t p = b1;
	for (int k = 0; k < 9 && (p = g32(p + 0x100)); k++)
	{
		std::string n = "parent " + std::to_string(k + 1) + (p == back ? " (back)" : "") + " local";
		logRow(n.c_str(), p + 0x38, 12);
		logRow("  world", p + 0x68, 12);
	}
}
// X_AimSetup: turns the pivot bone (the back) towards the target
static void aimHook(CPU* c, LiftedFn real)
{
	uint32_t o = c->r[ECX], esp = c->r[ESP];
	if (!playerCharacter || g32(playerCharacter + 0x354) != o || !sampleNow(1)) { real(c); return; }
	uint32_t a[8];
	for (int i = 0; i < 8; i++) a[i] = g32(esp + 4 + (uint32_t)i * 4);
	rt::log("coat: aim %08x args %08x %08x %08x %08x %08x %08x %08x %08x", o, a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7]);
	logRow("aim numbers", esp + 4, 8);
	for (int i = 1; i < 8; i++) if (a[i] > 0x100000 && a[i] < 0x3f000000) logRow(("aim vector " + std::to_string(i + 1)).c_str(), a[i], 3);
	logRow("aim state", o + 4, 5);
	real(c);
	uint32_t bone = g32(o + 0x24);
	logRow("aim turn", o + 0x28, 9);
	if (bone) { logRow("aim bone world", bone + 0x68, 12); logRow("aim bone inverse", bone + 0x98, 9); logRow("aim bone local", bone + 0x38, 12); }
	if (uint32_t hand = g32(o + 0x18)) logRow("hand", hand + 0x68, 12);
}

void mp2_wrap(CPU* c, int id, LiftedFn real)
{
	if (id == COAT) { coatHook(c, real); return; }
	if (id == AIM) { aimHook(c, real); return; }
	if (id == MATERIAL_APPLY)
	{
		static const uint32_t fn = hookVa(MATERIAL_APPLY), rs = hookVa(SET_RENDER_STATE), ts = hookVa(SET_STAGE_STATE);
		materialApplyHook(c, real, fn, rs, ts);
		return;
	}
	if (id == GAME_ERROR)   // R_Exception::setError(this, format, ...)
	{
		static int n = 0;
		if (n < 200) { n++; rt::log("[game error] %s", guestFormat(g32(c->r[ESP] + 8), c->r[ESP] + 12).c_str()); }
		real(c);
		return;
	}
	if (id == GAME_VERBOSE)   // X_Verbose::printFormatted(text), __fastcall
	{
		static int n = 0;
		if (n < 200) { n++; rt::log("[game] %s", gstr(c->r[ECX], 400).c_str()); }
		real(c);
		return;
	}
	if (id == MSG_PARSE || id == MSG_PARSE_STRING)   // __fastcall: ecx = the message text; returns the parsed message or 0
	{
		std::string text = gstr(c->r[ECX], 300);
		real(c);
		bool ok = c->r[EAX] != 0;
		static std::unordered_set<std::string> seen;
		static int lines = 0;
		if (lines < 700 && seen.insert(text).second)
		{
			lines++;
			rt::log("[script]%s %s", ok ? "" : " FAILED:", text.c_str());
		}
		return;
	}
	if (id == MSG_WARNING)
	{
		static int lines = 0;
		if (lines < 200) { lines++; rt::log("[script warning] %s", gstr(c->r[ECX], 400).c_str()); }
		real(c);
		return;
	}
	if (id == DIAG_COLOR_BITMAP || id == DIAG_COLOR_TEXT)
	{
		// colours (alpha = opacity) the HUD gives its sprites and texts: logged when an object's alpha changes a lot
		uint32_t self = c->r[ECX], col = g32(c->r[ESP] + 4);
		float r = gf(col), g = gf(col + 4), b = gf(col + 8), a = gf(col + 12);
		static std::unordered_map<uint32_t, float> lastA;
		static int lines = 0;
		auto it = lastA.find(self);
		auto cat = [](float x) { return x <= 0 ? 0 : x >= 254.5f ? 2 : 1; };
		if (modeName == "game" && lines < 250 && (it == lastA.end() || cat(it->second) != cat(a)))
		{
			lines++;
			lastA[self] = a;
			auto nm = hudNames.end();
			for (auto i = hudNames.begin(); i != hudNames.end(); ++i)   // self may be a base inside the object
				if (self >= i->first && self - i->first < 0x200 && (nm == hudNames.end() || i->first > nm->first)) nm = i;
			rt::log("diag: %s %s(%08x) colour %.0f %.0f %.0f a %.0f, x %.0f", id == DIAG_COLOR_TEXT ? "text" : "sprite", nm == hudNames.end() ? "?" : nm->second.c_str(), self, r, g, b, a,
				gf((nm == hudNames.end() ? self : nm->first) + (id == DIAG_COLOR_TEXT ? TEXT_X : SPR_X)));
		}
		real(c);
		return;
	}
	if (id >= DIAG_FIRST && id <= DIAG_LAST)
	{
		// log the result when it changes (per object and argument), at most 150 lines per function
		static const char* names[] = {"mouse isPressed", "mouse isSingleClicked", "control button get", "crosshair object", "camera path running"};
		uint32_t self = c->r[ECX], arg = g32(c->r[ESP] + 4);
		bool hasArg = id <= 42;
		real(c);
		uint32_t r = c->r[EAX];
		if (id != 44) r &= 0xff;
		else r = r != 0;
		static std::unordered_map<uint64_t, uint32_t> last;
		static int lines[8];
		if (id == 44) watchCrosshair(self, r != 0);
		if (id == 44 && r) { playerCharacter = self - 0x408; d3d8::watchFlashes = 8; }   // X_Character has its crosshair at +408h
		if (id == 42 && r && arg == 0) clickAt = std::chrono::steady_clock::now();
		uint64_t key = ((uint64_t)id << 56) ^ ((uint64_t)self << 20) ^ (hasArg ? arg : 0);
		auto it = last.find(key);
		if ((it == last.end() || it->second != r) && lines[id - DIAG_FIRST] < 150)
		{
			last[key] = r;
			lines[id - DIAG_FIRST]++;
			if (hasArg) rt::log("diag: %s(%08x, %u) -> %u", names[id - DIAG_FIRST], self, arg, r);
			else rt::log("diag: %s(%08x) -> %u", names[id - DIAG_FIRST], self, r);
		}
		return;
	}
	if (!enabled()) { real(c); return; }
	uint32_t ecx = c->r[ECX], esp = c->r[ESP];
	switch (id)
	{
	case CAM_VALIDATE:
	{
		bool dirty = (g8(ecx + CAM_FLAGS) & CAM_DIRTY) != 0;
		real(c);
		if (dirty && !originalCams.count(ecx)) { mulf(ecx + CAM_TANX, S.sx); mulf(ecx + CAM_TANY, S.sy); }
		return;
	}
	case CAM_PREPARE:
	{
		refreshScreen();
		uint32_t& g = camGeneration[ecx];
		if (g != S.generation) { g = S.generation; guest::store<uint8_t>(ecx + CAM_FLAGS, g8(ecx + CAM_FLAGS) | CAM_DIRTY); }
		real(c);
		return;
	}
	case CAM_DTOR: originalCams.erase(ecx); camGeneration.erase(ecx); real(c); return;
	case SPRITE_EXEC:
		if (auto it = scopePieces.find(ecx); it != scopePieces.end()) { runScopePiece(c, real, ecx, it->second); return; }
		runMoved(c, real, ecx, SPR_X);
		return;
	case TEXT_EXEC: runMoved(c, real, ecx, TEXT_X); return;
	case SCRIPT_CTOR:
	{
		std::string name = gstr(g32(esp + 4));
		real(c);
		if (ieq(name, "hud.txt")) { hudScript = ecx; scopeOverlay = 0; scopePiece = 0; scopeEvery = true; }
		return;
	}
	case SCRIPT_DTOR: if (ecx == hudScript) hudScript = 0; real(c); return;
	case SCRIPT_COUNT:
	{
		std::string name = gstr(g32(esp + 4));
		real(c);
		if (ecx == hudScript && ieq(name, "SpriteWindow") && isSame(scriptPath(), "Weapons/Overlay"))
		{
			if (c->r[EAX] == 1) { scopeOverlay = g32(ecx + 4); c->r[EAX] = PIECES; }
			else scopeEvery = false;   // made of several: left as it is
		}
		return;
	}
	case SCRIPT_LOCK:
		if (ecx == hudScript)
		{
			scopePiece = 0;
			uint32_t idx = g32(esp + 8);
			if (idx > 0 && idx < PIECES && g32(ecx + 4) == scopeOverlay && ieq(gstr(g32(esp + 4)), "SpriteWindow"))
			{
				scopePiece = idx;
				guest::store<uint32_t>(esp + 8, 0);
			}
		}
		real(c);
		return;
	case SPRITE_CTOR: case TEXT_CTOR: real(c); registerObj(ecx); return;
	case SPRITE_DTOR: case TEXT_DTOR: unregisterObj(ecx); real(c); return;
	case QUAD_RENDER: keepOriginal(g32(ecx + 8)); real(c); return;
	case HEIGHT_MULT:
	{
		uint32_t ret = g32(esp);
		real(c);
		for (int k = HEIGHT_SITE_FIRST; k <= HEIGHT_SITE_LAST; k++)
			if (ret == hookVa(k) && ret) { c->st[c->top & 7] = 1.0 - letterbox; break; }
		return;
	}
	default: real(c); return;
	}
}

void mp2_mid(CPU* c, int id)
{
	if (id == SHADOW_TRIANGLES)
	{
		static const uint32_t va = hookVa(SHADOW_TRIANGLES);
		shadowTrianglesHook(c, va);
		return;
	}
	if (id == SKIN_SIMPLE || id == SKIN_GENERAL)
	{
		static const uint32_t va = hookVa(SKIN_GENERAL);
		skinningHook(c, id == SKIN_SIMPLE, va);
		return;
	}
	if (!enabled()) return;
	uint32_t esp = c->r[ESP];
	switch (id)
	{
	case SPRITE_CORNERS:   // fades and flashes: [esp+30h] left, [esp+1Ch] right, [esp+2Ch] top, [esp+20h] bottom
	{
		// the HUD fade layer, and over a rendered game view (not menus or loading screens, whose pictures would stretch) any sprite covering the whole 640x480 screen (tints, overlays of
		// scenes, like the hospital dream's), cover the whole widescreen; the sniper scope's own window stays
		uint32_t o = c->r[ESI];
		// not when the sprite fills something else than the screen: a render target of another size (the shadow map copy of
		// dynamic shadows: widened, shadows were stretched 1.67 times to both sides) or the view of a camera that keeps
		// the original projection. P_Sprite+0F4h: its scene, +44h: the scene's camera
		d3d8::Obj* rt = st.renderTarget;
		if (rt && !rt->isBackBuffer && (rt->w != st.backW || rt->h != st.backH)) return;
		uint32_t scene = g32(o + 0xF4);
		if (scene && originalCams.count(g32(scene + 0x44))) return;
		bool full = gf(esp + 0x30) <= 0.5f && gf(esp + 0x1C) >= 639.5f && gf(esp + 0x2C) <= 0.5f && gf(esp + 0x20) >= 479.5f;
		if ((o == fadeSprite && fadeSprite) || (full && gameViewRendered && gameViewFrame == d3d8::frameNumber() && !keepSprites.count(o) && !scopePieces.count(o)))
		{
			sf(esp + 0x30, gf(esp + 0x30) - S.extX); sf(esp + 0x1C, gf(esp + 0x1C) + S.extX);
			sf(esp + 0x2C, gf(esp + 0x2C) - S.extY); sf(esp + 0x20, gf(esp + 0x20) + S.extY);
		}
		return;
	}
	case POSTFX_WARP: keepOriginal(g32(c->r[ECX] + 0x10)); return;
	case SHADOW_RENDER:
	{
		keepOriginal(c->r[EDX]);
		uint32_t ref = hookVa(SHADOW_FADER_REF);
		uint32_t fader = ref ? g32(g32(ref)) : 0;
		if (fader) keepOriginal(g32(fader + 0x10));
		return;
	}
	case LEVEL_SETFOV: refreshScreen(); sf(esp, levelFov(gf(esp))); return;
	case UPDATE_VISIBILITY: mulf(esp + 0x14, S.sx); mulf(esp + 0x1C, S.sy); return;
	case SUB_VIEWPORT: mulf(esp + 0x08, S.sx); mulf(esp + 0x0C, S.sy); return;
	case MIRROR_AREA: case MIRROR_TEXTURE:
	{
		float fov = gf(esp);
		sf(esp, 2.0f * atanf(tanf(fov * 0.5f) * S.sx));
		mulf(esp + 4, S.sy / S.sx);
		return;
	}
	case CAMERA_OVERLAY:
	{
		// camera paths that show a 4:3 overlay image (security camera views): known by their position
		uint32_t esi = c->r[ESI], x = g32(esi + 0x48), y = g32(esi + 0x4C), z = g32(esi + 0x50);
		static const uint32_t known[][3] = {
			{0x40d9d740, 0x40d9d95a, 0xc24f706a}, {0x405b016c, 0x40d69c24, 0xc1a50336}, {0xc0a3f326, 0x40ee9c24, 0xc2101fe9},
			{0xc1564e4e, 0x406865f0, 0xc253cb06}, {0xc01d03ff, 0x40e39c24, 0x42ce75c2}, {0xc10a916a, 0x412ee03e, 0x42cc4f35},
			{0x4117f993, 0x418ee709, 0x424c1fe9}};
		overlayBorders = false;
		for (auto& k : known) if (x == k[0] && y == k[1] && z == k[2]) overlayBorders = true;
		return;
	}
	case GAMEMODE_RENDER: gameMode = c->r[ESI]; gameViewRendered = true; gameViewFrame = d3d8::frameNumber(); refreshScreen(); updateBorders(gameMode); return;
	case GAMEMODE_DTOR: if (c->r[ESI] == gameMode) gameMode = 0; return;
	case HUD_FADE_LAYER: if (c->r[ECX]) fadeSprite = g32(c->r[ECX] + 0xAD); return;
	case MODE_UPDATE:
	{
		uint32_t active = g32(c->r[ESI] + 0x19);
		static uint32_t prev = 0;
		if (active != prev)
		{
			prev = active;
			std::string cn = className(active);
			modeName = cn == ".?AVMP_GameMode@@" ? "game" : cn == ".?AVMP_MenuMode@@" ? "menu" : cn == ".?AVMP_GraphicNovelMode@@" ? "graphicnovel" : cn;
			d3d8::gameplay = modeName == "game";
			rt::log("widescreen: mode %s, HUD elements at the edges %zu", modeName.c_str(), elements.size());
		}
		uint32_t ref = hookVa(CAMERA_PATH_RUNNING_REF);
		if (ref && !g8(g32(ref))) overlayBorders = false;
		return;
	}
	case MODE_RENDER:   // after the overlaid modes (HUD), before the frame ends
		refreshScreen();
		if (gameViewRendered)
		{
			int w = (int)lroundf(S.w * pillar * 0.5f);
			if (w > 0) pillarbox(w, w);
			if (sniperScopeOn() && !scopeFilled()) borders43(1);
		}
		if (modeName == "graphicnovel") borders43();   // pages are 3D scenes: the original 4:3 framing
		else if (overlayBorders) borders43(1);
		gameViewRendered = false;
		return;
	case LOADING_BARS: refreshScreen(); borders43(1); gameViewRendered = false; return;
	case MOVIE_RECT:
	{
		// the Bink size in ebp, the driver and the destination on the stack: the movie fitted into the 4:3 area
		uint32_t drv = g32(esp + 0x2C), mv = c->r[EBP];
		float w = (float)g32(drv + 0x108), h = (float)g32(drv + 0x10C), vw = (float)g32(mv), vh = (float)g32(mv + 4);
		if (w <= 0 || h <= 0 || vw <= 0 || vh <= 0) return;
		float aw = std::min(w, h * 4 / 3), ah = std::min(h, w * 3 / 4);
		float k = std::min(aw / vw, ah / vh);
		sf(esp + 0x28, (w - vw * k) * 0.5f);
		sf(esp + 0x24, (h - vh * k) * 0.5f);
		sf(esp + 0x58, k);
		sf(esp + 0x54, k);
		return;
	}
	}
}
