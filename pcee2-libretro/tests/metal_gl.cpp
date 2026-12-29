// SPDX-License-Identifier: GPL-3.0+

// Offscreen macOS libretro frontend. Use a disposable system and save
// directory, a raw retro_serialize state and the same content for both runs.
// Link with the core and -framework OpenGL. No display or audio device.
#define GL_SILENCE_DEPRECATION
#include "../libretro.h"
#include <OpenGL/OpenGL.h>
#include <OpenGL/gl3.h>

#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <vector>

namespace
{
	CGLContextObj context;
	GLuint target, texture;
	retro_hw_render_callback hw{};
	const char* system_dir;
	const char* saves;
	const char* renderer;
	const char* scale;
	unsigned width, height, frames;
	bool shared;
	bool sample_frames;

	void Check(bool condition, const char* message)
	{
		if (!condition)
		{
			std::fprintf(stderr, "%s\n", message);
			std::exit(1);
		}
	}

	void CreateContext()
	{
		CGLPixelFormatAttribute attributes[] = {kCGLPFAAccelerated, kCGLPFAOpenGLProfile,
			static_cast<CGLPixelFormatAttribute>(kCGLOGLPVersion_3_2_Core), static_cast<CGLPixelFormatAttribute>(0)};
		CGLPixelFormatObj format;
		GLint count;
		Check(CGLChoosePixelFormat(attributes, &format, &count) == kCGLNoError && count, "Missing pixel format");
		Check(CGLCreateContext(format, nullptr, &context) == kCGLNoError, "CGL creation failed");
		CGLDestroyPixelFormat(format);
		Check(CGLSetCurrentContext(context) == kCGLNoError, "CGL activation failed");
		glGenTextures(1, &texture);
		glBindTexture(GL_TEXTURE_2D, texture);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 4096, 4096, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
		glGenFramebuffers(1, &target);
		glBindFramebuffer(GL_FRAMEBUFFER, target);
		glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture, 0);
		Check(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE, "Incomplete frontend FBO");
		if (hw.context_reset)
			hw.context_reset();
	}

	void DestroyContext()
	{
		if (hw.context_destroy)
			hw.context_destroy();
		glDeleteFramebuffers(1, &target);
		glDeleteTextures(1, &texture);
		CGLSetCurrentContext(nullptr);
		CGLDestroyContext(context);
	}

	void Log(retro_log_level, const char* fmt, ...)
	{
		va_list args;
		va_start(args, fmt);
		std::vfprintf(stderr, fmt, args);
		va_end(args);
	}

	bool Environment(unsigned cmd, void* data)
	{
		switch (cmd)
		{
			case RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY:
				*static_cast<const char**>(data) = system_dir;
				return true;
			case RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY:
				*static_cast<const char**>(data) = saves;
				return true;
			case RETRO_ENVIRONMENT_GET_LOG_INTERFACE:
				static_cast<retro_log_callback*>(data)->log = Log;
				return true;
			case RETRO_ENVIRONMENT_SET_PIXEL_FORMAT:
				return *static_cast<retro_pixel_format*>(data) == RETRO_PIXEL_FORMAT_XRGB8888;
			case RETRO_ENVIRONMENT_GET_VARIABLE:
			{
				auto& v = *static_cast<retro_variable*>(data);
				if (!std::strcmp(v.key, "pcsx2_renderer"))
					v.value = renderer;
				else if (!std::strcmp(v.key, "pcsx2_upscale_multiplier"))
					v.value = scale;
				else if (!std::strcmp(v.key, "pcsx2_frame_limiter"))
					v.value = "frontend";
				else if (!std::strcmp(v.key, "pcsx2_widescreen_patches"))
					v.value = "enabled";
				else
					return false;
				return true;
			}
			case RETRO_ENVIRONMENT_SET_HW_RENDER:
			{
				auto& request = *static_cast<retro_hw_render_callback*>(data);
				Check(shared && request.context_type == RETRO_HW_CONTEXT_OPENGL_CORE && request.bottom_left_origin,
					"Unexpected hardware context");
				request.get_current_framebuffer = []() -> uintptr_t { return target; };
				hw = request;
				return true;
			}
			case RETRO_ENVIRONMENT_SET_GEOMETRY:
				return true;
			case RETRO_ENVIRONMENT_SHUTDOWN:
				Check(false, "Core requested shutdown");
				return true;
			default:
				return false;
		}
	}

	void Video(const void* data, unsigned w, unsigned h, size_t pitch)
	{
		if (!data)
			return;
		Check((data == RETRO_HW_FRAME_BUFFER_VALID) == shared, "Unexpected video path");
		Check(w && h && w <= 4096 && h <= 4096, "Invalid frame dimensions");
		if (!shared)
		{
			Check(pitch == w * 4, "Unexpected readback pitch");
			glBindTexture(GL_TEXTURE_2D, texture);
			glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_BGRA, GL_UNSIGNED_INT_8_8_8_8_REV, data);
		}
		Check(glGetError() == GL_NO_ERROR, "OpenGL presentation error");
		width = w;
		height = h;
		++frames;
		// In capture mode, compare these samples across runs from the
		// same state. A final image alone can miss a repeated frame.
		if (sample_frames && w >= 64 && h >= 64)
		{
			unsigned char tile[64 * 64 * 4];
			glBindFramebuffer(GL_READ_FRAMEBUFFER, target);
			glReadPixels(w / 2 - 32, h / 2 - 32, 64, 64, GL_RGBA, GL_UNSIGNED_BYTE, tile);
			Check(glGetError() == GL_NO_ERROR, "Frame sample failed");
			uint64_t hash = 14695981039346656037ULL;
			for (unsigned y = 0; y < 64; y++)
			{
				const auto* row = tile + (shared ? 63 - y : y) * 64 * 4;
				for (unsigned x = 0; x < 64 * 4; x++)
					hash = (hash ^ row[x]) * 1099511628211ULL;
			}
			std::fprintf(stderr, "frame %u %016llx\n", frames, static_cast<unsigned long long>(hash));
		}
	}

	void Capture(const char* path)
	{
		std::vector<unsigned char> rgba(width * height * 4);
		glBindFramebuffer(GL_READ_FRAMEBUFFER, target);
		glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
		Check(glGetError() == GL_NO_ERROR, "ReadPixels failed");
		bool visible = false;
		std::ofstream out(path, std::ios::binary);
		out << "P6\n" << width << " " << height << "\n255\n";
		std::vector<unsigned char> rgb(width * 3);
		for (unsigned y = 0; y < height; ++y)
		{
			const auto* row = rgba.data() + (shared ? height - 1 - y : y) * width * 4;
			for (unsigned x = 0; x < width; ++x)
			{
				const auto* pixel = row + x * 4;
				Check(pixel[3] == 255, "Unexpected alpha");
				visible |= pixel[0] || pixel[1] || pixel[2];
				std::memcpy(rgb.data() + x * 3, pixel, 3);
			}
			out.write(reinterpret_cast<const char*>(rgb.data()), rgb.size());
		}
		Check(visible && out.good(), "Empty or unwritable frame");
	}
}

int main(int argc, char** argv)
{
	Check(argc == 9, "usage: metal_gl SYSTEM SAVES GAME STATE metal|metal-gl SCALE FRAMES OUT.ppm|-");
	system_dir = argv[1];
	saves = argv[2];
	renderer = argv[5];
	shared = !std::strcmp(renderer, "metal-gl");
	scale = argv[6];
	const unsigned count = std::strtoul(argv[7], nullptr, 10);
	const bool capture = std::strcmp(argv[8], "-") != 0;
	Check(count >= 2 && count <= 10000, "Invalid frame count");
	std::ifstream in(argv[4], std::ios::binary | std::ios::ate);
	Check(in.good() && in.tellg() > 0, "Invalid state");
	std::vector<char> state(in.tellg());
	in.seekg(0);
	Check(!!in.read(state.data(), state.size()), "Cannot read state");

	retro_set_environment(Environment);
	retro_set_video_refresh(Video);
	retro_set_audio_sample([](int16_t, int16_t) {});
	retro_set_audio_sample_batch([](const int16_t*, size_t n) { return n; });
	retro_set_input_poll([]() {});
	retro_set_input_state([](unsigned, unsigned, unsigned, unsigned) -> int16_t { return 0; });
	retro_init();
	retro_game_info game{argv[3], nullptr, 0, nullptr};
	Check(retro_load_game(&game), "Load failed");
	Check(!shared || (hw.context_reset && hw.context_destroy), "Missing GL lifecycle");
	CreateContext();
	retro_set_controller_port_device(0, RETRO_DEVICE_JOYPAD);
	Check(retro_unserialize(state.data(), state.size()), "Restore failed");
	for (unsigned i = 0; i < 30; ++i)
		retro_run();
	glFinish();
	frames = 0;
	sample_frames = capture;
	const auto start = std::chrono::steady_clock::now();
	for (unsigned i = 0; i < count; ++i)
	{
		if (capture && i == count / 2)
		{
			DestroyContext();
			CreateContext();
		}
		retro_run();
	}
	glFinish();
	const auto elapsed = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start);
	std::printf("%s %s %ux%u %u/%u frames %.2f ms\n", renderer, scale, width, height, frames, count, elapsed.count());
	Check(frames == count, "Missing frame");
	if (capture)
		Capture(argv[8]);
	retro_unload_game();
	DestroyContext();
	retro_deinit();
	return 0;
}
