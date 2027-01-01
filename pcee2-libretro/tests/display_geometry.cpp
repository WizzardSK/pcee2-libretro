// SPDX-License-Identifier: GPL-3.0+

// Link with the core and run without a game. Check the maximum frame a
// frontend must accept on the readback path, before any GPU negotiation.
#include "../libretro.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

static unsigned maximum_scale;
static bool offered[7];

static bool Environment(unsigned command, void* data)
{
	if (command == RETRO_ENVIRONMENT_GET_CORE_OPTIONS_VERSION)
	{
		*static_cast<unsigned*>(data) = 2;
		return true;
	}

	const retro_core_options_v2* options;
	if (command == RETRO_ENVIRONMENT_SET_CORE_OPTIONS_V2_INTL)
		options = static_cast<retro_core_options_v2_intl*>(data)->us;
	else if (command == RETRO_ENVIRONMENT_SET_CORE_OPTIONS_V2)
		options = static_cast<retro_core_options_v2*>(data);
	else
		return false;

	for (auto* def = options->definitions; def->key; ++def)
	{
		if (std::strcmp(def->key, "pcsx2_upscale_multiplier") != 0)
			continue;
		for (const auto& entry : def->values)
		{
			if (!entry.value)
				break;
			const unsigned scale = std::strtoul(entry.value, nullptr, 10);
			if (scale <= 6)
				offered[scale] = true;
			if (scale > maximum_scale)
				maximum_scale = scale;
		}
	}
	return true;
}

int main()
{
	retro_set_environment(Environment);
	retro_system_av_info info{};
	retro_get_system_av_info(&info);
	const retro_game_geometry& g = info.geometry;
	std::printf("Default %ux%u, maximum %ux%u, highest scale %ux\n",
		g.base_width, g.base_height, g.max_width, g.max_height, maximum_scale);
	for (unsigned scale = 1; scale <= 6; scale++)
	{
		if (!offered[scale])
		{
			std::fprintf(stderr, "Missing %ux internal resolution\n", scale);
			return EXIT_FAILURE;
		}
	}
	if (g.base_width != 640 || g.base_height != 480)
		return EXIT_FAILURE;
	if (g.max_width < 640 * maximum_scale || g.max_height < 512 * maximum_scale)
	{
		std::fprintf(stderr, "Cannot present a full PAL frame at %ux\n", maximum_scale);
		return EXIT_FAILURE;
	}
	return EXIT_SUCCESS;
}
