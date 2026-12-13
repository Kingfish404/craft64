#include <stdexcept>
#include <cstdint>

extern "C" uint64_t craft64_ndk_plugin_eval(uint64_t x, int do_throw) {
	try {
		if (do_throw)
			throw std::runtime_error("craft64-android-cpp-unwind");
		return x * 3u + 7u;
	} catch (const std::runtime_error &) {
		return x * 5u + 11u;
	}
}
