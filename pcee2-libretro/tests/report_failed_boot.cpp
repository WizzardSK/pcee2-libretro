// SPDX-License-Identifier: GPL-3.0+
//
// Link this C++17 frontend against pcee2_libretro and pass it an empty
// directory. A BIOS boot is accepted synchronously but fails on the CPU thread.
#include "../libretro.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <thread>

static const auto frontend = std::this_thread::get_id();
static std::string directory;
static unsigned errors;
static unsigned shutdowns;
static unsigned frames;

static bool RETRO_CALLCONV Environment(unsigned cmd, void* data)
{
	switch (cmd)
	{
		case RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY:
		case RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY:
			*static_cast<const char**>(data) = directory.c_str();
			return true;
		case RETRO_ENVIRONMENT_SET_PIXEL_FORMAT:
			return true;
		case RETRO_ENVIRONMENT_GET_VARIABLE:
		{
			auto& var = *static_cast<retro_variable*>(data);
			if (std::strcmp(var.key, "pcsx2_renderer") != 0)
				return false;
			var.value = "software";
			return true;
		}
		case RETRO_ENVIRONMENT_GET_MESSAGE_INTERFACE_VERSION:
			*static_cast<unsigned*>(data) = 1;
			return true;
		case RETRO_ENVIRONMENT_SET_MESSAGE_EXT:
		{
			const auto& message = *static_cast<const retro_message_ext*>(data);
			if (message.level != RETRO_LOG_ERROR)
				return true;
			if (std::this_thread::get_id() != frontend || !message.msg ||
				!std::strstr(message.msg, "BIOS") || message.target == RETRO_MESSAGE_TARGET_LOG)
				std::abort();
			errors++;
			return true;
		}
		case RETRO_ENVIRONMENT_SHUTDOWN:
			if (std::this_thread::get_id() != frontend || errors != 1)
				std::abort();
			shutdowns++;
			return true;
		default:
			return false;
	}
}

int main(int argc, char** argv)
{
	if (argc != 2 || !std::filesystem::is_directory(argv[1]) || !std::filesystem::is_empty(argv[1]))
		return 2;
	directory = std::filesystem::absolute(argv[1]).string();
	retro_set_environment(Environment);
	retro_set_video_refresh([](const void*, unsigned, unsigned, size_t) { frames++; });
	retro_init();
	for (int session = 1; session <= 2; session++)
	{
		errors = shutdowns = frames = 0;
		if (!retro_load_game(nullptr))
			return 2;
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
		while (!shutdowns && std::chrono::steady_clock::now() < deadline)
		{
			retro_run();
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		}
		std::fprintf(stderr, "Session %d: %u frames, %u errors, %u shutdowns\n", session, frames, errors, shutdowns);
		retro_unload_game();
		if (errors != 1 || shutdowns != 1)
		{
			retro_deinit();
			return 1;
		}
	}
	retro_deinit();
	return 0;
}
