// GDI32: a stand-in. Nothing is drawn through GDI (the picture comes from the render driver); objects are fake
// handles, DIB sections get real guest memory, and the queries return plausible values for a 32-bit screen.
#include <map>
#include <mutex>

#include "rt.h"
#include "user32.h"

#define GDI "GDI32.dll"
using namespace rt;

namespace
{
std::mutex mu;
uint32_t nextObj = 0x00ab0010;
uint32_t newObj() { std::lock_guard<std::mutex> l(mu); uint32_t h = nextObj; nextObj += 4; return h; }
struct Dib { uint32_t bits, w, h, bpp; };
std::map<uint32_t, Dib> dibs;   // DIB sections and bitmaps, by handle
}

// a function that only has to succeed: returns `ret`
#define G(name, nargs, ret) IMP_ID(GDI, #name, name, 4 * (nargs)) { SET(ret); }

// GetDeviceCaps: HORZSIZE 4, VERTSIZE 6, HORZRES 8, VERTRES 10, BITSPIXEL 12, PLANES 14, NUMCOLORS 24, RASTERCAPS 38,
// LOGPIXELSX 88, LOGPIXELSY 90, SIZEPALETTE 104, VREFRESH 116, DESKTOPVERTRES 117, DESKTOPHORZRES 118
IMP_ID(GDI, "GetDeviceCaps", GetDeviceCaps, 8)
{
	switch (ARG(1))
	{
	case 4: SET(320); return;
	case 6: SET(240); return;
	case 8: case 118: SET(user32::screenW); return;
	case 10: case 117: SET(user32::screenH); return;
	case 12: SET(32); return;
	case 14: SET(1); return;
	case 24: SET(0xffffffffu); return;
	case 38: SET(0x7e99); return;
	case 88: case 90: SET(96); return;
	case 104: SET(0); return;
	case 116: SET(60); return;
	}
	SET(0);
}
IMP_ID(GDI, "GetStockObject", GetStockObject, 4) { SET(0x00aa0000 + ARG(0)); }
// CreateDIBSection(dc, BITMAPINFO*, usage, void** bits, section, offset)
IMP_ID(GDI, "CreateDIBSection", CreateDIBSection, 24)
{
	uint32_t bi = ARG(1);
	int32_t w = guest::load<int32_t>(bi + 4), h = guest::load<int32_t>(bi + 8);
	uint16_t bpp = guest::load<uint16_t>(bi + 14);
	uint32_t stride = ((uint32_t)std::abs(w) * bpp / 8 + 3) & ~3u;
	uint32_t size = stride * (uint32_t)std::abs(h);
	uint32_t bits = gmalloc(size ? size : 4);
	memset(guest::host(bits), 0, size);
	if (ARG(3)) guest::store<uint32_t>(ARG(3), bits);
	uint32_t hb = newObj();
	std::lock_guard<std::mutex> l(mu);
	dibs[hb] = {bits, (uint32_t)std::abs(w), (uint32_t)std::abs(h), bpp};
	SET(hb);
}
IMP_ID(GDI, "CreateCompatibleBitmap", CreateCompatibleBitmap, 12) { uint32_t hb = newObj(); std::lock_guard<std::mutex> l(mu); dibs[hb] = {0, ARG(1), ARG(2), 32}; SET(hb); }
IMP_ID(GDI, "CreateBitmap", CreateBitmap, 20) { uint32_t hb = newObj(); std::lock_guard<std::mutex> l(mu); dibs[hb] = {0, ARG(0), ARG(1), ARG(3)}; SET(hb); }
// GetObjectA(obj, size, out): BITMAP {type, width, height, widthBytes, planes(16), bpp(16), bits}
IMP_ID(GDI, "GetObjectA", GetObjectA, 12)
{
	std::lock_guard<std::mutex> l(mu);
	auto it = dibs.find(ARG(0));
	if (!ARG(2)) { SET(it != dibs.end() ? 24 : 0); return; }
	memset(guest::host(ARG(2)), 0, ARG(1));
	if (it == dibs.end() || ARG(1) < 24) { SET(0); return; }
	const Dib& d = it->second;
	guest::store<uint32_t>(ARG(2) + 4, d.w); guest::store<uint32_t>(ARG(2) + 8, d.h);
	guest::store<uint32_t>(ARG(2) + 12, ((d.w * d.bpp / 8) + 3) & ~3u);
	guest::store<uint16_t>(ARG(2) + 16, 1); guest::store<uint16_t>(ARG(2) + 18, (uint16_t)d.bpp);
	guest::store<uint32_t>(ARG(2) + 20, d.bits);
	SET(24);
}
IMP_ID(GDI, "GetObjectType", GetObjectType, 4) { std::lock_guard<std::mutex> l(mu); SET(dibs.count(ARG(0)) ? 7 : 1); }   // OBJ_BITMAP / OBJ_PEN
IMP_ID(GDI, "DeleteObject", DeleteObject, 4) { std::lock_guard<std::mutex> l(mu); dibs.erase(ARG(0)); SET(1); }
IMP_ID(GDI, "GetDIBits", GetDIBits, 28) { SET(ARG(3)); }
// GetTextMetricsA: height 16, ascent 13, descent 3, average width 7, max width 14, weight 400
IMP_ID(GDI, "GetTextMetricsA", GetTextMetricsA, 8)
{
	uint32_t p = ARG(1);
	memset(guest::host(p), 0, 56);
	guest::store<int32_t>(p, 16); guest::store<int32_t>(p + 4, 13); guest::store<int32_t>(p + 8, 3);
	guest::store<int32_t>(p + 20, 7); guest::store<int32_t>(p + 24, 14); guest::store<int32_t>(p + 28, 400);
	guest::store<int32_t>(p + 40, 96); guest::store<int32_t>(p + 44, 96);   // digitized aspect
	guest::store<uint8_t>(p + 46, 0x20); guest::store<uint8_t>(p + 47, 0xff); guest::store<uint8_t>(p + 48, '?'); guest::store<uint8_t>(p + 49, ' ');
	guest::store<uint8_t>(p + 55, 204);   // RUSSIAN_CHARSET
	SET(1);
}
IMP_ID(GDI, "GetTextExtentPoint32A", GetTextExtentPoint32A, 16) { guest::store<int32_t>(ARG(3), 7 * (int32_t)ARG(2)); guest::store<int32_t>(ARG(3) + 4, 16); SET(1); }
IMP_ID(GDI, "GetCharWidthA", GetCharWidthA, 16) { for (uint32_t i = ARG(1); i <= ARG(2); i++) guest::store<int32_t>(ARG(3) + 4 * (i - ARG(1)), 7); SET(1); }
IMP_ID(GDI, "GetTextFaceA", GetTextFaceA, 12) { SET(ARG(1) ? putStr(ARG(2), std::string("Arial").substr(0, ARG(1) - 1)) : 0); }
IMP_ID(GDI, "GetClipBox", GetClipBox, 8) { guest::store<int32_t>(ARG(1), 0); guest::store<int32_t>(ARG(1) + 4, 0); guest::store<int32_t>(ARG(1) + 8, user32::screenW); guest::store<int32_t>(ARG(1) + 12, user32::screenH); SET(2); }
IMP_ID(GDI, "GetRgnBox", GetRgnBox, 8) { memset(guest::host(ARG(1)), 0, 16); SET(1); }
static void zeroPoint(uint32_t p) { if (p) { guest::store<int32_t>(p, 0); guest::store<int32_t>(p + 4, 0); } }
static void onePoint(uint32_t p) { if (p) { guest::store<int32_t>(p, 1); guest::store<int32_t>(p + 4, 1); } }
IMP_ID(GDI, "GetViewportOrgEx", GetViewportOrgEx, 8) { zeroPoint(ARG(1)); SET(1); }
IMP_ID(GDI, "GetWindowOrgEx", GetWindowOrgEx, 8) { zeroPoint(ARG(1)); SET(1); }
IMP_ID(GDI, "GetViewportExtEx", GetViewportExtEx, 8) { onePoint(ARG(1)); SET(1); }
IMP_ID(GDI, "GetWindowExtEx", GetWindowExtEx, 8) { onePoint(ARG(1)); SET(1); }
IMP_ID(GDI, "GetCurrentPositionEx", GetCurrentPositionEx, 8) { zeroPoint(ARG(1)); SET(1); }
IMP_ID(GDI, "SetViewportOrgEx", SetViewportOrgEx, 16) { zeroPoint(ARG(3)); SET(1); }
IMP_ID(GDI, "SetWindowOrgEx", SetWindowOrgEx, 16) { zeroPoint(ARG(3)); SET(1); }
IMP_ID(GDI, "SetViewportExtEx", SetViewportExtEx, 16) { onePoint(ARG(3)); SET(1); }
IMP_ID(GDI, "SetWindowExtEx", SetWindowExtEx, 16) { onePoint(ARG(3)); SET(1); }
IMP_ID(GDI, "OffsetViewportOrgEx", OffsetViewportOrgEx, 16) { zeroPoint(ARG(3)); SET(1); }
IMP_ID(GDI, "OffsetWindowOrgEx", OffsetWindowOrgEx, 16) { zeroPoint(ARG(3)); SET(1); }
IMP_ID(GDI, "ScaleViewportExtEx", ScaleViewportExtEx, 24) { onePoint(ARG(5)); SET(1); }
IMP_ID(GDI, "ScaleWindowExtEx", ScaleWindowExtEx, 24) { onePoint(ARG(5)); SET(1); }
IMP_ID(GDI, "MoveToEx", MoveToEx, 16) { zeroPoint(ARG(3)); SET(1); }
IMP_ID(GDI, "SetBrushOrgEx", SetBrushOrgEx, 16) { zeroPoint(ARG(3)); SET(1); }

// device contexts and objects
G(CreateCompatibleDC, 1, newObj())
G(CreateDCA, 4, newObj())
G(DeleteDC, 1, 1)
G(SaveDC, 1, 1)
G(RestoreDC, 2, 1)
G(SelectObject, 2, 0x00aa0000)
G(SelectPalette, 3, 0x00aa000f)
G(UnrealizeObject, 1, 1)
G(CreateFontA, 14, newObj())
G(CreateFontIndirectA, 1, newObj())
G(CreatePen, 3, newObj())
G(ExtCreatePen, 5, newObj())
G(CreateSolidBrush, 1, newObj())
G(CreateHatchBrush, 2, newObj())
G(CreatePatternBrush, 1, newObj())
G(CreateDIBPatternBrushPt, 2, newObj())
G(CreateRectRgn, 4, newObj())
G(CreateRectRgnIndirect, 1, newObj())
G(CreateEllipticRgn, 4, newObj())
G(CombineRgn, 4, 2)
G(OffsetRgn, 3, 2)
G(SetRectRgn, 5, 1)
G(EnumFontFamiliesExA, 5, 1)
// state
G(GetMapMode, 1, 1)
G(SetMapMode, 2, 1)
G(GetBkColor, 1, 0xffffff)
G(SetBkColor, 2, 0xffffff)
G(GetBkMode, 1, 2)
G(SetBkMode, 2, 2)
G(GetTextColor, 1, 0)
G(SetTextColor, 2, 0)
G(GetTextAlign, 1, 0)
G(SetTextAlign, 2, 0)
G(GetROP2, 1, 13)
G(SetROP2, 2, 13)
G(GetPolyFillMode, 1, 1)
G(SetPolyFillMode, 2, 1)
G(GetStretchBltMode, 1, 1)
G(SetStretchBltMode, 2, 1)
G(SetMapperFlags, 2, 0)
G(SetArcDirection, 2, 1)
G(SetTextCharacterExtra, 2, 0)
G(SetTextJustification, 3, 1)
G(SetColorAdjustment, 2, 1)
G(GetNearestColor, 2, ARG(1))
G(GetPixel, 3, 0)
G(DPtoLP, 3, 1)
G(LPtoDP, 3, 1)
G(PtVisible, 3, 1)
G(RectVisible, 2, 1)
// clipping
G(GetClipRgn, 2, 0)
G(SelectClipRgn, 2, 2)
G(ExtSelectClipRgn, 3, 2)
G(SelectClipPath, 2, 1)
G(IntersectClipRect, 5, 2)
G(ExcludeClipRect, 5, 2)
G(OffsetClipRgn, 3, 2)
// drawing: nothing visible
G(BitBlt, 9, 1)
G(PatBlt, 6, 1)
G(StretchDIBits, 13, ARG(4))
G(TextOutA, 5, 1)
G(ExtTextOutA, 8, 1)
G(LineTo, 3, 1)
G(Rectangle, 5, 1)
G(Ellipse, 5, 1)
G(ArcTo, 9, 1)
G(PolyBezierTo, 3, 1)
G(PolyDraw, 4, 1)
G(PolylineTo, 3, 1)
G(Escape, 5, 0)
// printing and metafiles: unused
G(StartDocA, 2, 0)
G(EndDoc, 1, 0)
G(AbortDoc, 1, 0)
G(StartPage, 1, 0)
G(EndPage, 1, 0)
G(SetAbortProc, 2, 0)
G(CreateMetaFileA, 1, 0)
G(CloseMetaFile, 1, 0)
G(CopyMetaFileA, 2, 0)
G(DeleteMetaFile, 1, 1)
G(PlayMetaFile, 2, 0)
G(PlayMetaFileRecord, 4, 0)
G(EnumMetaFile, 4, 0)
