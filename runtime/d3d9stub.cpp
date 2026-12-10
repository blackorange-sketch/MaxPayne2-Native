// d3d9.dll: Max Payne 2 only checks that DirectX 9 is installed (LoadLibrary, then Direct3DCreate9 and
// IDirect3D9::GetAdapterIdentifier for the adapter's name); it renders through its own Direct3D 8 driver, which
// the port replaces. A minimal IDirect3D9 answers that check.
#include "rt.h"

using namespace rt;

namespace
{
uint32_t object = 0;
enum { QI, AddRef, Release, GetAdapterCount = 4, GetAdapterIdentifier = 5 };
void method(CPU* c)
{
	switch (imports::current->user)
	{
	case QI: if (ARG(2)) guest::store<uint32_t>(ARG(2), 0); SET(0x80004002u); return;   // E_NOINTERFACE
	case AddRef: SET(2); return;
	case Release: SET(1); return;
	case GetAdapterCount: SET(1); return;
	case GetAdapterIdentifier:
	{
		// D3DADAPTER_IDENTIFIER9: Driver[512], Description[512], DeviceName[32], DriverVersion (8), VendorId, DeviceId,
		// SubSysId, Revision, DeviceIdentifier (GUID), WHQLLevel
		uint32_t p = ARG(3);
		if (!p) { SET(0x8876086cu); return; }   // D3DERR_INVALIDCALL
		memset(guest::host(p), 0, 1100);
		putStr(p, "mp2native.dll");
		putStr(p + 512, "Android OpenGL ES");
		putStr(p + 1024, "\\\\.\\DISPLAY1");
		guest::store<uint32_t>(p + 1056, 0x00060006);
		guest::store<uint32_t>(p + 1060, 0x00010000);
		SET(0);
		return;
	}
	}
	SET(0x8876086au);   // D3DERR_NOTAVAILABLE
}
}

IMP_ID("d3d9.dll", "Direct3DCreate9", Direct3DCreate9, 4)
{
	if (!object)
	{
		// argument bytes of IDirect3D9's 17 methods (this included)
		static const int pops[17] = {12, 4, 4, 8, 4, 16, 12, 20, 12, 24, 28, 28, 24, 20, 16, 8, 32};
		uint32_t vt = gmalloc(4 * 17);
		for (uint32_t i = 0; i < 17; i++)
			guest::store<uint32_t>(vt + 4 * i, imports::addDynamic("d3d9.dll", "IDirect3D9::" + std::to_string(i), method, pops[i], i));
		object = gmalloc(16);
		guest::store<uint32_t>(object, vt);
	}
	log("Direct3DCreate9(%u): stand-in for the DirectX 9 check", ARG(0));
	SET(object);
}
