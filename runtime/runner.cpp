// PC runner (Linux, for bring-up): runs the lifted game against the runtime without a phone.
//   mp2run <prelinked image dir> [game dir] [data dir]
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <pthread.h>
#include <unistd.h>

#include "launch.h"
#include "rt.h"

int main(int argc, char** argv)
{
	if (argc < 2) { fprintf(stderr, "usage: mp2run <image dir> [game dir] [data dir]\n"); return 2; }
	rt::config.imageDir = argv[1];
	rt::config.gameRoot = argc > 2 ? argv[2] : argv[1];
	if (argc > 3) rt::config.dataRoot = argv[3];
	if (const char* lf = getenv("MP2_LOG")) rt::config.logFile = lf;
	if (const char* w = getenv("MP2_WATCHDOG"))
	{
		static int secs = atoi(w);
		std::thread([] { std::this_thread::sleep_for(std::chrono::seconds(secs)); rt::log("watchdog: still running after %d s", secs); rt::traceDump(); _exit(72); }).detach();
	}
	// lifted code needs deep host stacks: run the game on a thread with a large one
	int rc = 0;
	pthread_attr_t at;
	pthread_attr_init(&at);
	pthread_attr_setstacksize(&at, 512u << 20);
	pthread_t th;
	pthread_create(&th, &at, [](void* p) -> void* { *(int*)p = rt::launch(); return nullptr; }, &rc);
	pthread_join(th, nullptr);
	return rc;
}
