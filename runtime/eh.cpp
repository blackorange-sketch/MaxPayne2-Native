// C++ exceptions of the game (MSVC 7.1, x86 frame-based EH), handled on the host side.
//
// A throw (_CxxThrowException) walks the guest SEH chain at fs:0. Each C++ frame's handler is a thunk
// `mov eax, FuncInfo; jmp __CxxFrameHandler` registered at [ebp-8]; [ebp-4] holds the frame's state and [ebp-0x10]
// its saved esp. The first frame with a try block covering its state and a matching catch is the target:
//   1. the frames above it run their unwind actions (destructors) down to state -1,
//   2. the target unwinds to the try block's low state and its state becomes tryHigh + 1,
//   3. the catch object is set up in the frame and the catch funclet runs (it returns where to continue),
//   4. GuestResume{ebp, esp, continuation} is thrown on the host: the lifted function that owns the frame catches it
//      and continues there (tools/lift.cpp, ehContinuations), the lifted frames in between unwind with it.
// Funclets (catch blocks, unwind actions) are lifted as functions of their own and run with the frame's ebp.
#include <set>

#include "rt.h"

using namespace rt;

namespace
{
struct Throw { uint32_t obj, info; };
thread_local std::vector<Throw> current;   // exceptions whose catch block is running (for `throw;`)

std::string typeName(uint32_t td) { return td ? gstrn(td + 8, 200) : ""; }

// the thrown types: CatchableType addresses from ThrowInfo {attributes, pmfnUnwind, pForwardCompat, pCTA}
std::vector<uint32_t> catchables(uint32_t ti)
{
	std::vector<uint32_t> v;
	if (!ti) return v;
	uint32_t cta = guest::load<uint32_t>(ti + 12);
	if (!cta) return v;
	uint32_t n = guest::load<uint32_t>(cta);
	for (uint32_t i = 0; i < n && i < 64; i++) v.push_back(guest::load<uint32_t>(cta + 4 + 4 * i));
	return v;
}
std::string typesOf(uint32_t ti)
{
	std::string s;
	for (uint32_t ct : catchables(ti)) s += (s.empty() ? "" : ", ") + typeName(guest::load<uint32_t>(ct + 4));
	return s;
}

// FuncInfo of a frame handler thunk, 0 when the handler is not MSVC C++ EH
uint32_t funcInfoOf(uint32_t handler)
{
	if (guest::load<uint8_t>(handler) != 0xb8) return 0;
	uint8_t j = guest::load<uint8_t>(handler + 5);
	if (j != 0xe9 && !(j == 0xff && guest::load<uint8_t>(handler + 6) == 0x25)) return 0;
	uint32_t fi = guest::load<uint32_t>(handler + 1);
	uint32_t magic = guest::load<uint32_t>(fi);
	return magic >= 0x19930520u && magic <= 0x19930522u ? fi : 0;
}

// runs a funclet with the frame's ebp; returns eax
uint32_t callFunclet(CPU* c, uint32_t fn, uint32_t ebp)
{
	uint32_t saveEbp = c->r[EBP];
	c->r[EBP] = ebp;
	uint32_t r = callGuestRet(c, fn, {});
	c->r[EBP] = saveEbp;
	return r;
}

// runs the unwind actions of a frame from its current state down to `target`
void unwindTo(CPU* c, uint32_t ebp, uint32_t fi, int32_t target)
{
	uint32_t map = guest::load<uint32_t>(fi + 8), maxState = guest::load<uint32_t>(fi + 4);
	int32_t st = (int32_t)guest::load<uint32_t>(ebp - 4);
	for (int guard = 0; st != target && st >= 0 && (uint32_t)st < maxState && guard < 10000; guard++)
	{
		int32_t next = (int32_t)guest::load<uint32_t>(map + 8 * st);
		uint32_t action = guest::load<uint32_t>(map + 8 * st + 4);
		guest::store<uint32_t>(ebp - 4, (uint32_t)next);
		if (action) callFunclet(c, action, ebp);
		st = next;
	}
	guest::store<uint32_t>(ebp - 4, (uint32_t)target);
}

// does handler type `ht` (HandlerType {adjectives, pType, dispCatchObj, addressOfHandler}) catch the throw?
// Returns the matching CatchableType (or 1 for catch(...)), 0 when not.
uint32_t matches(uint32_t ht, uint32_t ti)
{
	uint32_t td = guest::load<uint32_t>(ht + 4);
	if (!td || typeName(td).empty()) return 1;   // catch (...)
	std::string want = typeName(td);
	for (uint32_t ct : catchables(ti))
	{
		uint32_t ctd = guest::load<uint32_t>(ct + 4);
		if (ctd == td || typeName(ctd) == want) return ct;
	}
	return 0;
}

// the catch object in the frame: by reference, simple copy (pointers, scalars) or copy constructor
void setCatchObject(CPU* c, uint32_t ht, uint32_t ct, uint32_t ebp, uint32_t obj)
{
	uint32_t adj = guest::load<uint32_t>(ht), disp = guest::load<uint32_t>(ht + 8);
	if (ct == 1 || !disp || !obj) return;
	uint32_t dst = ebp + disp;
	int32_t mdisp = (int32_t)guest::load<uint32_t>(ct + 8);
	uint32_t props = guest::load<uint32_t>(ct), size = guest::load<uint32_t>(ct + 20), copy = guest::load<uint32_t>(ct + 24);
	if (adj & 8) { guest::store<uint32_t>(dst, obj + mdisp); return; }   // catch by reference
	if (props & 1)                                                      // simple type
	{
		memcpy(guest::host(dst), guest::host(obj), size);
		if (size == 4 && mdisp) { uint32_t p = guest::load<uint32_t>(dst); if (p) guest::store<uint32_t>(dst, p + mdisp); }
		return;
	}
	if (copy)
	{
		c->r[ECX] = dst;
		callGuest(c, copy, {obj + mdisp}, 4);   // thiscall copy constructor
		return;
	}
	memcpy(guest::host(dst), guest::host(obj + mdisp), size);
}

[[noreturn]] void dispatch(CPU* c, uint32_t obj, uint32_t ti, uint32_t from)
{
	uint32_t teb = thisThread().teb;
	struct Frame { uint32_t reg, fi; };
	std::vector<Frame> above;   // frames passed so far (unwound once the target is found)
	for (uint32_t reg = guest::load<uint32_t>(teb); reg && reg != 0xffffffffu; reg = guest::load<uint32_t>(reg))
	{
		uint32_t handler = guest::load<uint32_t>(reg + 4);
		uint32_t fi = funcInfoOf(handler);
		if (!fi) { above.push_back({reg, 0}); continue; }   // SEH (__try) frames: not catching C++ exceptions here
		uint32_t ebp = reg + 0xc;
		int32_t st = (int32_t)guest::load<uint32_t>(ebp - 4);
		uint32_t nTry = guest::load<uint32_t>(fi + 12), tryMap = guest::load<uint32_t>(fi + 16);
		for (uint32_t t = 0; t < nTry; t++)
		{
			uint32_t e = tryMap + 20 * t;
			int32_t lo = (int32_t)guest::load<uint32_t>(e), hi = (int32_t)guest::load<uint32_t>(e + 4);
			if (st < lo || st > hi) continue;
			uint32_t nCatch = guest::load<uint32_t>(e + 12), hs = guest::load<uint32_t>(e + 16);
			for (uint32_t h = 0; h < nCatch; h++)
			{
				uint32_t ht = hs + 16 * h;
				uint32_t ct = matches(ht, ti);
				if (!ct) continue;
				// found: unwind the frames above, then this one to the try block
				for (auto& f : above) if (f.fi) unwindTo(c, f.reg + 0xc, f.fi, -1);
				guest::store<uint32_t>(teb, reg);
				unwindTo(c, ebp, fi, lo);
				guest::store<uint32_t>(ebp - 4, (uint32_t)(hi + 1));
				setCatchObject(c, ht, ct, ebp, obj);
				uint32_t fn = guest::load<uint32_t>(ht + 12);
				if (verbose()) log("C++ exception %s from %08x caught by frame ebp=%08x (catch %08x)", typesOf(ti).c_str(), from, ebp, fn);
				current.push_back({obj, ti});
				uint32_t cont = callFunclet(c, fn, ebp);
				current.pop_back();
				// the exception object is done with (unless the catch block threw it on, which leaves above)
				if (uint32_t dtor = ti ? guest::load<uint32_t>(ti + 4) : 0) { c->r[ECX] = obj; callGuest(c, dtor, {}); }
				throw GuestResume{ebp, guest::load<uint32_t>(ebp - 0x10), cont};
			}
		}
		above.push_back({reg, fi});
	}
	fatal("unhandled C++ exception (object %08x, types: %s) thrown from guest %08x", obj, typesOf(ti).c_str(), from);
}
}

// _CxxThrowException(object, ThrowInfo*); (0, 0) rethrows the exception whose catch block is running
IMP_ID("MSVCR71.dll", "_CxxThrowException", CxxThrowException, 8)
{
	uint32_t obj = ARG(0), ti = ARG(1), from = guest::load<uint32_t>(c->r[ESP]);
	if (!ti)
	{
		if (current.empty()) fatal("throw; outside a catch block (from guest %08x)", from);
		obj = current.back().obj;
		ti = current.back().info;
	}
	static int n = 0;
	if (n++ < 40) log("C++ exception thrown: %s (object %08x) from %08x", typesOf(ti).c_str(), obj, from);
	// the catch funclets run below the thrower's stack: keep its frame (the exception object lives there)
	uint32_t saveEsp = c->r[ESP];
	c->r[ESP] -= 0x100;
	try { dispatch(c, obj, ti, from); }
	catch (...) { c->r[ESP] = saveEsp; throw; }
}
