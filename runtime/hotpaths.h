#pragma once
#include <cstdint>
#include "cpu.h"
// hotpaths.cpp; the addresses are those of the hooked function / instruction and of the driver's two state setters
void materialApplyHook(CPU* c, LiftedFn real, uint32_t fn, uint32_t setRS, uint32_t setTS);
void shadowTrianglesHook(CPU* c, uint32_t va);
