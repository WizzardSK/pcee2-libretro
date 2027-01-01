// SPDX-License-Identifier: GPL-3.0+
//
// A frontend can request an undo snapshot as soon as retro_load_game returns.
// Boot without firmware in an empty system directory to fail asynchronously.
// Build with c++ -std=c++17 serialize_failed_boot.cpp -o check (-ldl on Linux).
// Run: check <path to core> <empty scratch directory>
#include "../libretro.h"

#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#endif

static const char* directory;
static std::atomic<bool> boot_failed{false};

static void RETRO_CALLCONV Log(retro_log_level, const char* format, ...)
{
	char message[2048];
	va_list args;
	va_start(args, format);
	std::vsnprintf(message, sizeof(message), format, args);
	va_end(args);
	std::fputs(message, stderr);
	if (std::strstr(message, "VMManager::Initialize() failed"))
		boot_failed.store(true);
}

static bool RETRO_CALLCONV Environment(unsigned command, void* data)
{
	switch (command)
	{
		case RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY:
		case RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY:
			*static_cast<const char**>(data) = directory;
			return true;
		case RETRO_ENVIRONMENT_GET_LOG_INTERFACE:
			static_cast<retro_log_callback*>(data)->log = Log;
			return true;
		case RETRO_ENVIRONMENT_GET_VARIABLE:
		{
			auto& var = *static_cast<retro_variable*>(data);
			if (std::strcmp(var.key, "pcsx2_renderer") != 0)
				return false;
			var.value = "software";
			return true;
		}
		case RETRO_ENVIRONMENT_SET_PIXEL_FORMAT:
			return true;
		default:
			return false;
	}
}

int main(int argc, char** argv)
{
	if (argc != 3 || !std::filesystem::is_directory(argv[2]) || !std::filesystem::is_empty(argv[2]))
	{
		std::fprintf(stderr, "Usage: %s <core> <empty scratch directory>\n", argv[0]);
		return 2;
	}
	const auto root = std::filesystem::absolute(argv[2]).string();
	directory = root.c_str();
#ifdef _WIN32
	const auto library = LoadLibraryA(argv[1]);
#define SYMBOL(name) GetProcAddress(library, #name)
#else
	const auto library = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
#define SYMBOL(name) dlsym(library, #name)
#endif
	if (!library)
	{
		std::fprintf(stderr, "Could not load %s\n", argv[1]);
		return 2;
	}
#define BIND(name) auto name = reinterpret_cast<decltype(&::name)>(SYMBOL(name)); if (!name) return 2
	BIND(retro_set_environment);
	BIND(retro_init);
	BIND(retro_serialize_size);
	BIND(retro_load_game);
	BIND(retro_serialize);
	BIND(retro_unload_game);
	BIND(retro_deinit);
#undef BIND
#undef SYMBOL
	retro_set_environment(Environment);
	retro_init();
	std::vector<unsigned char> buffer(retro_serialize_size());
	std::thread([] {
		std::this_thread::sleep_for(std::chrono::seconds(10));
		std::fprintf(stderr, "Timed out waiting for the frontend call to return (boot failed: %d)\n", int(boot_failed.load()));
		std::_Exit(1);
	}).detach();
	for (int session = 0; session < 2; session++)
	{
		boot_failed.store(false);
		if (!retro_load_game(nullptr))
			return 2;
		std::fprintf(stderr, "Requesting snapshot during boot %d\n", session + 1);
		if (retro_serialize(buffer.data(), buffer.size()))
			return 1;
		std::fprintf(stderr, "Snapshot declined\n");
		retro_unload_game();
		if (!boot_failed.load())
			return 2;
	}
	retro_deinit();
	std::puts("PASS: failed boots release the frontend and allow a new session");
	return 0;
}
