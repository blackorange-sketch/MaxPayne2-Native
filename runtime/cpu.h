// CPU state and helpers used by lifted code. Lifted functions keep registers in C locals and
// spill them into CPU around calls; the guest stack lives in guest memory.
#pragma once
#include <atomic>
#include <cstdint>

#include "guest.h"

typedef float v4f __attribute__((vector_size(16)));      // NEON / SSE vectors (GCC and clang vector extensions)
typedef uint32_t v4u __attribute__((vector_size(16)));
typedef int32_t v4i __attribute__((vector_size(16)));
struct X128
{
	union
	{
		v4f v;          // whole-register operations: one NEON instruction instead of four lanes
		v4u uv;
		float f[4];
		uint32_t u[4];
		int32_t i[4];
		uint64_t q[2];
		double d[2];
		uint16_t w[8];
		uint8_t b[16];
	};
};

extern thread_local uint32_t mp2_ring[256];
extern thread_local uint32_t mp2_ring_ra[256];
extern thread_local uint32_t mp2_ring_pos;

struct CPU
{
	uint32_t r[8];      // eax ecx edx ebx esp ebp esi edi
	uint32_t fsbase;    // guest address of the TEB (fs:0)
	uint32_t df;        // direction flag, kept across calls
	X128 xmm[8];
	uint64_t mm[8] = {};   // MMX registers (not aliased with the x87 stack)
	double st[8];       // x87 stack as doubles (see docs/PLAN.md: precision follows the control word)
	uint32_t top = 0;   // x87 TOP
	uint16_t fcw = 0x37f;
	uint16_t fcc = 0;   // condition codes C0..C3 in their status-word positions (bits 8, 9, 10, 14)
	uint32_t mxcsr = 0x1f80;
	uint8_t t_cf = 0, t_pf = 0, t_af = 0, t_zf = 0, t_sf = 0, t_of = 0;   // flags handed over by tail jumps (see lift.cpp)
	// the creating thread's ring of entered functions (trace): reached through here, since every lifted function
	// writes it and a thread_local access from a dlopen'd library is a call into the dynamic linker
	uint32_t* tr_ring; uint32_t* tr_ra; uint32_t* tr_pos;
	CPU();
};

inline CPU::CPU() : r{}, fsbase(0), df(0), xmm{}, st{}, tr_ring(mp2_ring), tr_ra(mp2_ring_ra), tr_pos(&mp2_ring_pos) {}

enum { EAX, ECX, EDX, EBX, ESP, EBP, ESI, EDI };

using LiftedFn = void (*)(CPU*);

// Indirect call/jump target resolution: lifted functions and import stubs.
void call_target(CPU* c, uint32_t guestAddr);
struct LiftedEntry { uint32_t addr; LiftedFn fn; };
extern const LiftedEntry lifted_table[];
// per call site inline cache: {table index << 32 | guest address} of the last lifted target of that site
void call_target_ic(CPU* c, uint32_t guestAddr, std::atomic<uint64_t>* ic);
#define ICALL(t_) do { static std::atomic<uint64_t> ic_; uint32_t ta_ = (t_); uint64_t e_ = ic_.load(std::memory_order_relaxed); \
	if ((uint32_t)e_ == ta_ && ta_) lifted_table[e_ >> 32].fn(c); else call_target_ic(c, ta_, &ic_); } while (0)
[[noreturn]] void unsupported(CPU* c, uint32_t va, const char* what);

#define G8(a)  (::guest::load<uint8_t>(a))
#define G16(a) (::guest::load<uint16_t>(a))
#define G32(a) (::guest::load<uint32_t>(a))
#define S8(a, v)  (::guest::store<uint8_t>((a), (uint8_t)(v)))
#define S16(a, v) (::guest::store<uint16_t>((a), (uint16_t)(v)))
#define S32(a, v) (::guest::store<uint32_t>((a), (uint32_t)(v)))

extern uint32_t g_eflags_hi;
extern uint32_t mp2_stub_tolower;   // guest stub address of MSVCR71!tolower (indirect calls to it are inlined)   // EFLAGS.ID / AC, which software toggles to probe for CPUID
static inline uint8_t par8(uint32_t v) { return (uint8_t)(!__builtin_parity(v & 0xff)); }

#include <time.h>
static inline uint64_t rdtsc_host() { timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000ull + t.tv_nsec; }

struct GuestLongjmp { uint32_t buf, esp, eip, val; };   // thrown by longjmp, caught in the function that called _setjmp3
struct GuestResume { uint32_t ebp, esp, eip; };          // C++ catch done (runtime/eh.cpp): the frame at ebp continues at eip
