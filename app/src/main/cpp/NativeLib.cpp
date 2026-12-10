#include "JNIUtils.h"
#include <cstdio>

extern "C" [[maybe_unused]] JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM* vm, [[maybe_unused]] void* reserved)
{
	JNIUtils::SetJavaVM(vm);
	// Route stderr to a file so libc assert()/terminate()/malloc diagnostics
	// (which are written to stderr right before SIGABRT) become inspectable.
	freopen("/data/data/dev.andwellu.emulator.debug/files/stderr.txt", "w", stderr);
	setvbuf(stderr, nullptr, _IONBF, 0);
	return JNI_VERSION_1_6;
}
