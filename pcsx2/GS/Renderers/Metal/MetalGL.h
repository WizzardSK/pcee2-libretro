// SPDX-License-Identifier: GPL-3.0+

#pragma once

#include "common/Pcsx2Types.h"

class GSTexture;
class GSVector4;
enum class Filter;

namespace MetalGL
{
	// Fixed for the lifetime of a loaded game. The frontend owns OpenGL and
	// only the GS thread encodes work on the Metal device.
	extern bool Active;
	void Publish(GSTexture* source, const GSVector4& uv, u32 width, u32 height, Filter filter);

	// Serialize Draw and Blit with the same lock as frame publication.
	bool Draw(GSTexture* source, const GSVector4& uv, u32 width, u32 height, Filter filter);
	bool Blit(u32 framebuffer);
	void ResetContext();
	void DestroyContext();
	void Shutdown();
}
