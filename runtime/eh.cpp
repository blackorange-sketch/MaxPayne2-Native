// C++ exceptions of the game (MSVC 7.1). A throw has to unwind lifted frames and resume inside a lifted function at
// the end of the catch block, which needs lifter support (docs/PLAN.md). Until then a throw stops the game with the
// thrown type, so the start-up shows which exceptions are part of the normal flow.
#include "rt.h"

using namespace rt;

// _CxxThrowException(object, ThrowInfo*): ThrowInfo {attributes, pmfnUnwind, pForwardCompat, pCatchableTypeArray};
// CatchableTypeArray {count, CatchableType*[]}; CatchableType {properties, TypeDescriptor*, ...};
// TypeDescriptor {vftable, spare, char name[]}
IMP_ID("MSVCR71.dll", "_CxxThrowException", CxxThrowException, 8)
{
	uint32_t obj = ARG(0), ti = ARG(1);
	std::string types;
	if (ti)
		if (uint32_t cta = guest::load<uint32_t>(ti + 12))
		{
			uint32_t n = guest::load<uint32_t>(cta);
			for (uint32_t i = 0; i < n && i < 8; i++)
			{
				uint32_t ct = guest::load<uint32_t>(cta + 4 + 4 * i);
				uint32_t td = ct ? guest::load<uint32_t>(ct + 4) : 0;
				if (td) types += (types.empty() ? "" : ", ") + gstrn(td + 8, 120);
			}
		}
	fatal("C++ exception thrown (object %08x, types: %s) from guest %08x - exceptions are not supported yet", obj, types.c_str(), guest::load<uint32_t>(c->r[ESP]));
}
