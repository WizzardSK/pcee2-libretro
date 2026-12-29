// SPDX-License-Identifier: GPL-3.0+

#define GL_SILENCE_DEPRECATION
#include "MetalGL.h"
#include "GSDeviceMTL.h"
#include "GSTextureMTL.h"
#include "common/Console.h"

#import <IOSurface/IOSurface.h>
#import <OpenGL/OpenGL.h>
#import <OpenGL/gl3.h>
#import <OpenGL/CGLIOSurface.h>

namespace MetalGL
{
	bool Active = false;

	// The frontend copies the latest render on this call. Only the storage
	// rotates, so we never queue an extra frame of input.
	struct Import
	{
		GLuint texture = 0;
		GLuint fbo = 0;
		IOSurfaceRef surface = nullptr; // retained by the GL texture
		GLsync fence = nullptr;
	};

	static std::unique_ptr<GSTextureMTL> s_targets[2];
	static Import s_imports[2];
	static unsigned s_write = 0;
	static MRCOwned<id<MTLCommandBuffer>> s_submission;
	static CGLContextObj s_context = nullptr;

	static std::unique_ptr<GSTextureMTL> CreateTarget(GSDeviceMTL* device, u32 width, u32 height)
	{
		IOSurfaceRef surface = IOSurfaceCreate((CFDictionaryRef)@{
			(id)kIOSurfaceWidth: @(width),
			(id)kIOSurfaceHeight: @(height),
			(id)kIOSurfaceBytesPerElement: @4,
			(id)kIOSurfacePixelFormat: @(static_cast<u32>('BGRA'))
		});
		if (!surface)
			return {};

		MTLTextureDescriptor* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
			width:width height:height mipmapped:NO];
		desc.storageMode = MTLStorageModeShared;
		desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
		auto texture = MRCTransfer([device->m_dev.dev newTextureWithDescriptor:desc iosurface:surface plane:0]);
		CFRelease(surface);
		if (!texture)
			return {};
		return std::make_unique<GSTextureMTL>(device, std::move(texture), nullptr,
			GSTexture::RenderTarget, GSTexture::Format::Color);
	}

	bool Draw(GSTexture* source, const GSVector4& uv, u32 width, u32 height, Filter filter)
	{
		@autoreleasepool
		{
			auto& target = s_targets[s_write];
			auto* device = static_cast<GSDeviceMTL*>(g_gs_device.get());
			if (!target || target->GetWidth() != static_cast<int>(width) || target->GetHeight() != static_cast<int>(height) ||
				[target->GetTexture() device] != device->m_dev.dev)
			{
				target = CreateTarget(device, width, height);
				if (!target)
					return false;
			}

			const GSVector4 rect(0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height));
			device->PresentRect(source, uv, target.get(), rect, PresentShader::COPY, 0.0f, filter);
			s_submission = MRCRetain(device->GetRenderCmdBuf());
			device->FlushEncoders();
			return true;
		}
	}

	static void ReleaseGL(Import& view)
	{
		if (s_context && s_context == CGLGetCurrentContext())
		{
			if (view.fence)
			{
				glFinish();
				glDeleteSync(view.fence);
			}
			glDeleteFramebuffers(1, &view.fbo);
			glDeleteTextures(1, &view.texture);
		}
		view = {};
	}

	void ResetContext()
	{
		// After context loss the old names may identify unrelated objects.
		for (auto& view : s_imports)
			view = {};
		s_context = CGLGetCurrentContext();
	}

	void DestroyContext()
	{
		for (auto& view : s_imports)
			ReleaseGL(view);
		s_context = nullptr;
	}

	static bool ImportSurface(Import& view, id<MTLTexture> texture)
	{
		ReleaseGL(view);
		GLint previous;
		glGetIntegerv(GL_TEXTURE_BINDING_RECTANGLE, &previous);
		glGenTextures(1, &view.texture);
		glBindTexture(GL_TEXTURE_RECTANGLE, view.texture);
		const CGLError error = CGLTexImageIOSurface2D(s_context, GL_TEXTURE_RECTANGLE, GL_RGBA8,
			texture.width, texture.height, GL_BGRA, GL_UNSIGNED_INT_8_8_8_8_REV, texture.iosurface, 0);
		glBindTexture(GL_TEXTURE_RECTANGLE, previous);
		if (error != kCGLNoError)
		{
			Console.ErrorFmt("CGLTexImageIOSurface2D failed: {}", CGLErrorString(error));
			return false;
		}
		glGenFramebuffers(1, &view.fbo);
		glBindFramebuffer(GL_READ_FRAMEBUFFER, view.fbo);
		glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_RECTANGLE, view.texture, 0);
		glReadBuffer(GL_COLOR_ATTACHMENT0);
		if (glCheckFramebufferStatus(GL_READ_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
			return false;
		view.surface = texture.iosurface;
		return true;
	}

	bool Blit(u32 framebuffer)
	{
		if (!s_context || CGLGetCurrentContext() != s_context || !s_submission)
			return false;

		// Metal and CGL have independent command streams. Finish writing
		// before sampling, and finish the copy before reusing this surface.
		[s_submission waitUntilCompleted];
		if ([s_submission status] != MTLCommandBufferStatusCompleted)
			return false;
		s_submission = nullptr;
		auto& view = s_imports[s_write];
		auto& target = s_targets[s_write];
		if (view.surface != [target->GetTexture() iosurface] && !ImportSurface(view, target->GetTexture()))
			return false;

		const int w = target->GetWidth();
		const int h = target->GetHeight();
		glBindFramebuffer(GL_READ_FRAMEBUFFER, view.fbo);
		glBindFramebuffer(GL_DRAW_FRAMEBUFFER, framebuffer);
		glDisable(GL_SCISSOR_TEST);
		glDisable(GL_FRAMEBUFFER_SRGB);
		glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
		// The first Metal row belongs at the top of the bottom-left GL FBO.
		glBlitFramebuffer(0, 0, w, h, 0, h, w, 0, GL_COLOR_BUFFER_BIT, GL_NEAREST);
		glBindFramebuffer(GL_READ_FRAMEBUFFER, framebuffer);
		view.fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
		if (!view.fence)
			return false;
		glFlush();

		// Only the frontend thread has the GL context. Retire the other
		// surface here before the GS thread can write into it again.
		const unsigned next = s_write ^ 1;
		GLsync& fence = s_imports[next].fence;
		if (fence)
		{
			constexpr GLuint64 timeout_ns = 1'000'000'000;
			const GLenum status = glClientWaitSync(fence, 0, timeout_ns);
			if (status != GL_ALREADY_SIGNALED && status != GL_CONDITION_SATISFIED)
			{
				Console.ErrorFmt("OpenGL could not release the previous IOSurface (status {:#x}).", status);
				return false;
			}
			glDeleteSync(fence);
			fence = nullptr;
		}
		s_write = next;
		return true;
	}

	void Shutdown()
	{
		DestroyContext();
		s_submission = nullptr;
		for (auto& target : s_targets)
			target.reset();
		s_write = 0;
		Active = false;
	}
}
