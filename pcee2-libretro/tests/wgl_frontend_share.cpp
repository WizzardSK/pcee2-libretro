// SPDX-License-Identifier: GPL-3.0+

// Run with a current desktop GL context on the calling thread. Keep it
// bound while waiting for the GS, as happens during a synchronous state load.
#include "GS/Renderers/OpenGL/GLLibretro.h"
#include "common/Error.h"

#include <thread>

bool TestWGLFrontendShare(Error* error)
{
	constexpr GLContext::Version versions[] = {{GLContext::Profile::Core, 3, 3}};
	for (int reset = 0; reset < 2; ++reset)
	{
		if (!GLLibretro::CaptureFrontendContext(error))
			return false;

		bool shared = false;
		std::thread gs([&]() {
			auto context = GLLibretro::CreateSharedContext(WindowInfo{}, versions, error);
			shared = context && context->IsCurrent();
		});
		gs.join();
		if (!shared)
		{
			GLLibretro::ReleaseFrontendContext();
			return false;
		}
	}

	GLLibretro::ReleaseFrontendContext();
	GLLibretro::Shutdown();
	return !GLLibretro::HasFrontendContext();
}
