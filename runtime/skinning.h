#pragma once
#include <cstdint>
struct CPU;
void skinningHook(CPU* c, bool simple, uint32_t va);   // skinning.cpp; va: the address of the hooked instruction
