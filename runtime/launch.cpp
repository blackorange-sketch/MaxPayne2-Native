// Start-up shared by the PC runner and the Android app: maps the modules, creates the main guest thread, runs the
// DLL entry points and then MaxPayne2.exe's entry point (WinMainCRTStartup in the lifted code).
#include <unwind.h>
#include <dlfcn.h>
#include <cxxabi.h>
#include "launch.h"

#include <csignal>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <stdexcept>
#include <pthread.h>
#include <cstdio>
#include <unistd.h>

#include "loader.h"
#include "rt.h"

namespace rt
{
static void onFault(int sig, siginfo_t* si, void*)
{
	char buf[256];
	uintptr_t a = (uintptr_t)si->si_addr, b = (uintptr_t)guest::base;
	if (a >= b && a < b + (1ull << 32))
		snprintf(buf, sizeof buf, "FATAL: signal %d, guest memory access at %08x\n", sig, (uint32_t)(a - b));
	else
		snprintf(buf, sizeof buf, "FATAL: signal %d at host address %p (runtime bug or stack overflow)\n", sig, si->si_addr);
	write(2, buf, strlen(buf));
	if (CPU* c = thisThread().cpu)
	{
		snprintf(buf, sizeof buf, "   guest (last call boundary) eax=%08x ecx=%08x edx=%08x ebx=%08x esp=%08x ebp=%08x esi=%08x edi=%08x\n",
			c->r[EAX], c->r[ECX], c->r[EDX], c->r[EBX], c->r[ESP], c->r[EBP], c->r[ESI], c->r[EDI]);
		write(2, buf, strlen(buf));
	}
	if (!config.logFile.empty()) log("%s", buf);
	traceDump();
	_exit(71);
}

// a signal stack for this thread, so that a stack overflow still reaches onFault and gets logged
void installAltStack()
{
	static thread_local bool done = false;
	if (done) return;
	done = true;
	stack_t ss{};
	ss.ss_size = 256 * 1024;
	ss.ss_sp = malloc(ss.ss_size);
	if (ss.ss_sp) sigaltstack(&ss, nullptr);
}

// the host call stack (runtime / libc / driver frames), symbolised where the symbol is exported
struct BtState { uintptr_t pcs[32]; int n; };
static _Unwind_Reason_Code btStep(struct _Unwind_Context* ctx, void* arg)
{
	auto* s = (BtState*)arg;
	uintptr_t pc = _Unwind_GetIP(ctx);
	if (pc && s->n < 32) s->pcs[s->n++] = pc;
	return s->n < 32 ? _URC_NO_REASON : _URC_END_OF_STACK;
}
static void hostBacktrace()
{
	BtState st{{}, 0};
	_Unwind_Backtrace(btStep, &st);
	for (int i = 0; i < st.n; i++)
	{
		Dl_info di{};
		const char* lib = "?"; const char* sym = "";
		uintptr_t off = 0;
		if (dladdr((void*)st.pcs[i], &di))
		{
			if (di.dli_fname) { lib = strrchr(di.dli_fname, '/') ? strrchr(di.dli_fname, '/') + 1 : di.dli_fname; off = st.pcs[i] - (uintptr_t)di.dli_fbase; }
			if (di.dli_sname) sym = di.dli_sname;
		}
		int dst = 0;
		char* dm = *sym ? abi::__cxa_demangle(sym, nullptr, nullptr, &dst) : nullptr;
		log("  host #%d %s+0x%lx %s", i, lib, (unsigned long)off, dm ? dm : sym);
		free(dm);
	}
}

static void onOtherSignal(int sig)
{
	char buf[160];
	snprintf(buf, sizeof buf, "FATAL: signal %d (%s) in the runtime\n", sig, sig == SIGABRT ? "abort: e.g. an uncaught host exception" : sig == SIGFPE ? "arithmetic" : "illegal instruction");
	write(2, buf, strlen(buf));
	if (!config.logFile.empty()) log("%s", buf);
	hostBacktrace();
	traceDump();
	_exit(73);
}

// lines stop coming for a while: log what every guest thread did last (a hang, not a crash)
static void stallWatch()
{
	spawnHostThread([] {
		uint64_t last = logLines.load();
		int quiet = 0, reported = 0;
		for (;;)
		{
			sleep(5);
			uint64_t n = logLines.load();
			if (n != last) { last = n; quiet = 0; continue; }
			quiet += 5;
			if (quiet == 20 || (quiet > 20 && quiet - reported >= 120))
			{
				reported = quiet;
				log("stall: no log lines for %d s; last functions of each thread:", quiet);
				traceDump();
				last = logLines.load();
			}
		}
	}, 1 << 20);
}

void spawnHostThread(std::function<void()> fn, size_t stackBytes)
{
	auto* f = new std::function<void()>([fn = std::move(fn)] { installAltStack(); fn(); });
	pthread_attr_t attr;
	pthread_attr_init(&attr);
	pthread_attr_setstacksize(&attr, stackBytes);
	pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
	pthread_t th;
	if (pthread_create(&th, &attr, [](void* p) -> void* { auto* fn = static_cast<std::function<void()>*>(p); (*fn)(); delete fn; return nullptr; }, f) != 0)
		fatal("cannot create a host thread");
	pthread_attr_destroy(&attr);
}


int launch()
{
	struct sigaction sa{};
	sa.sa_sigaction = onFault;
	sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
	sigaction(SIGSEGV, &sa, nullptr);
	sigaction(SIGBUS, &sa, nullptr);
	installAltStack();
	signal(SIGABRT, onOtherSignal);
	signal(SIGFPE, onOtherSignal);
	signal(SIGILL, onOtherSignal);
	std::set_terminate([] {
		const char* what = "unknown";
		try { if (auto e = std::current_exception()) std::rethrow_exception(e); }
		catch (const std::exception& ex) { what = ex.what(); }
		catch (...) {}
		log("FATAL: uncaught host exception (%s)", what);
		traceDump();
		_exit(74);
	});
	stallWatch();

	log("Max Payne 2 Native (build %s): game %s, data %s, command line %s", buildId.substr(0, 7).c_str(), config.gameRoot.c_str(), config.dataRoot.c_str(), commandLine().c_str());
	if (!guest::init()) fatal("cannot reserve the 4 GiB guest window");
	heapInit();
	imports::dataAlloc = [](uint32_t n) { return gmalloc(n); };
	std::string err;
	if (!loader::load(err)) fatal("loader: %s", err.c_str());

	if (getenv("MP2_MISSING"))
	{
		// bring-up: the imports bound to the runtime that have no implementation yet
		size_t n = 0;
		for (auto& e : imports::all()) if (!e.fn) { printf("missing %s!%s\n", e.dll.c_str(), e.name.c_str()); n++; }
		printf("%zu of %zu imports not implemented\n", n, imports::all().size());
		return 0;
	}
	static CPU main;
	spawnMainThread(&main);
	if (!loader::initDlls(&main)) fatal("a DLL failed to initialize");
	log("entry point %08x", imageEntry);
	callGuest(&main, imageEntry, {});
	log("entry point returned eax=%08x", main.r[EAX]);
	return (int)main.r[EAX];
}
}
