// JNI bridge of the bring-up app: starts the runtime on a thread with a large stack and hands its log lines to the
// launcher's log view. No picture yet (the render driver comes next): the log shows how far the game gets.
#include <jni.h>
#include <android/log.h>
#include <pthread.h>

#include <deque>
#include <mutex>
#include <string>

#include "launch.h"
#include "rt.h"
#include "user32.h"

namespace
{
std::mutex mu;
std::deque<std::string> lines;
bool started = false;

void onLog(const char* s)
{
	__android_log_print(ANDROID_LOG_INFO, "mp2native", "%s", s);
	std::lock_guard<std::mutex> l(mu);
	lines.emplace_back(s);
	if (lines.size() > 4000) lines.pop_front();
}
}

extern "C" JNIEXPORT jboolean JNICALL Java_org_mp2native_GameActivity_nativeStart(JNIEnv* env, jclass, jstring game, jstring data, jstring logFile, jint w, jint h, jstring build)
{
	if (started) return JNI_FALSE;
	started = true;
	auto str = [&](jstring s) { const char* c = env->GetStringUTFChars(s, nullptr); std::string r = c; env->ReleaseStringUTFChars(s, c); return r; };
	rt::config.gameRoot = str(game);
	rt::config.dataRoot = str(data);
	rt::config.logFile = str(logFile);
	user32::screenW = w;
	user32::screenH = h;
	rt::logHook = onLog;
	rt::buildId = str(build);
	pthread_attr_t at;
	pthread_attr_init(&at);
	pthread_attr_setstacksize(&at, 256u << 20);   // lifted code needs deep host stacks
	pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
	pthread_t th;
	pthread_create(&th, &at, [](void*) -> void* {
		int rc = rt::launch();
		rt::log("game ended with code %d", rc);
		return nullptr;
	}, nullptr);
	return JNI_TRUE;
}

// new log lines since the last call, joined with '\n' (empty when none)
extern "C" JNIEXPORT jstring JNICALL Java_org_mp2native_GameActivity_nativePollLog(JNIEnv* env, jclass)
{
	std::string out;
	{
		std::lock_guard<std::mutex> l(mu);
		while (!lines.empty() && out.size() < 64 * 1024) { out += lines.front(); out += '\n'; lines.pop_front(); }
	}
	return env->NewStringUTF(out.c_str());
}
