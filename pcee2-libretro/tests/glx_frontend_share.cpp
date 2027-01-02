// SPDX-License-Identifier: GPL-3.0+

// Share a context with a frontend whose OpenGL context is a GLX one, as in
// RetroArch on X11. EGL is installed but not in use, so we must skip it when
// we capture the context, and use the GLX context. Run it on an X server.
#include "GS/Renderers/OpenGL/GLLibretro.h"
#include "common/Error.h"

#include <GL/glx.h>
#include <X11/Xlib.h>

#include <cstdio>
#include <thread>

int main()
{
	XInitThreads();
	Display* display = XOpenDisplay(nullptr);
	if (!display)
	{
		std::fputs("no X server\n", stderr);
		return 2;
	}

	int attributes[] = {GLX_RGBA, GLX_DOUBLEBUFFER, None};
	XVisualInfo* visual = glXChooseVisual(display, DefaultScreen(display), attributes);
	XSetWindowAttributes window_attributes = {};
	window_attributes.colormap =
		XCreateColormap(display, DefaultRootWindow(display), visual->visual, AllocNone);
	Window window = XCreateWindow(display, DefaultRootWindow(display), 0, 0, 64, 64, 0, visual->depth,
		InputOutput, visual->visual, CWColormap, &window_attributes);
	GLXContext frontend = glXCreateContext(display, visual, nullptr, True);
	glXMakeCurrent(display, window, frontend);

	// We do this twice, as after the player switches to or from fullscreen.
	constexpr GLContext::Version versions[] = {{GLContext::Profile::Core, 3, 3}};
	for (int reset = 0; reset < 2; ++reset)
	{
		Error error;
		bool shared = false;
		if (GLLibretro::CaptureFrontendContext(&error))
		{
			std::thread gs([&]() {
				auto context = GLLibretro::CreateSharedContext(WindowInfo{}, versions, &error);
				shared = context && context->IsCurrent();
			});
			gs.join();
		}
		GLLibretro::ReleaseFrontendContext();
		if (!shared)
		{
			std::fprintf(stderr, "reset %d: %s\n", reset, error.GetDescription().c_str());
			return 1;
		}
	}
	std::puts("shared the frontend's GLX context twice");
	return 0;
}
