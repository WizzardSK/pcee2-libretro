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

	// Both APIs retain the IOSurface. Only the Metal texture survives a
	// frontend context replacement. No window, drawable or swapchain.
	static std::unique_ptr<GSTextureMTL> s_target;
	static MRCOwned<id<MTLCommandBuffer>> s_submission;
	static CGLContextObj s_context = nullptr;
	static GLuint s_texture = 0;
	static GLuint s_fbo = 0;
	static IOSurfaceRef s_imported = nullptr; // retained by the GL texture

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
			auto* device = static_cast<GSDeviceMTL*>(g_gs_device.get());
			if (!s_target || s_target->GetWidth() != static_cast<int>(width) || s_target->GetHeight() != static_cast<int>(height) ||
				[s_target->GetTexture() device] != device->m_dev.dev)
			{
				s_target = CreateTarget(device, width, height);
				if (!s_target)
					return false;
			}

			const GSVector4 rect(0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height));
			device->PresentRect(source, uv, s_target.get(), rect, PresentShader::COPY, 0.0f, filter);
			s_submission = MRCRetain(device->GetRenderCmdBuf());
			device->FlushEncoders();
			return true;
		}
	}

	static void ReleaseGL()
	{
		// Names from an old context may name unrelated objects in a new one.
		if (s_context && s_context == CGLGetCurrentContext())
		{
			glDeleteFramebuffers(1, &s_fbo);
			glDeleteTextures(1, &s_texture);
		}
		s_fbo = 0;
		s_texture = 0;
		s_imported = nullptr;
	}

	void ResetContext()
	{
		// A reset without destroy means the previous context was lost.
		s_fbo = 0;
		s_texture = 0;
		s_context = CGLGetCurrentContext();
		s_imported = nullptr;
	}

	void DestroyContext()
	{
		ReleaseGL();
		s_context = nullptr;
	}

	static bool ImportSurface(id<MTLTexture> texture)
	{
		ReleaseGL();
		GLint previous;
		glGetIntegerv(GL_TEXTURE_BINDING_RECTANGLE, &previous);
		glGenTextures(1, &s_texture);
		glBindTexture(GL_TEXTURE_RECTANGLE, s_texture);
		const CGLError error = CGLTexImageIOSurface2D(s_context, GL_TEXTURE_RECTANGLE, GL_RGBA8,
			texture.width, texture.height, GL_BGRA, GL_UNSIGNED_INT_8_8_8_8_REV, texture.iosurface, 0);
		glBindTexture(GL_TEXTURE_RECTANGLE, previous);
		if (error != kCGLNoError)
		{
			Console.ErrorFmt("CGLTexImageIOSurface2D failed: {}", CGLErrorString(error));
			return false;
		}
		glGenFramebuffers(1, &s_fbo);
		glBindFramebuffer(GL_READ_FRAMEBUFFER, s_fbo);
		glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_RECTANGLE, s_texture, 0);
		glReadBuffer(GL_COLOR_ATTACHMENT0);
		if (glCheckFramebufferStatus(GL_READ_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
			return false;
		s_imported = texture.iosurface;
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
		if (s_imported != [s_target->GetTexture() iosurface] && !ImportSurface(s_target->GetTexture()))
			return false;

		const int w = s_target->GetWidth();
		const int h = s_target->GetHeight();
		glBindFramebuffer(GL_READ_FRAMEBUFFER, s_fbo);
		glBindFramebuffer(GL_DRAW_FRAMEBUFFER, framebuffer);
		glDisable(GL_SCISSOR_TEST);
		glDisable(GL_FRAMEBUFFER_SRGB);
		glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
		// The first Metal row belongs at the top of the bottom-left GL FBO.
		glBlitFramebuffer(0, 0, w, h, 0, h, w, 0, GL_COLOR_BUFFER_BIT, GL_NEAREST);
		glBindFramebuffer(GL_READ_FRAMEBUFFER, framebuffer);
		glFinish();
		return true;
	}

	void Shutdown()
	{
		DestroyContext();
		s_submission = nullptr;
		s_target.reset();
		Active = false;
	}
}
