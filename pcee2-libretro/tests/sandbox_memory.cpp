// SPDX-License-Identifier: GPL-3.0+

// Run as a command-line executable signed with com.apple.security.app-sandbox.
// Exercise an offset alias as used by fastmem and a wrap as used by GS.
#include "common/HostSys.h"
#include <cstdio>

int main()
{
	constexpr size_t page = __pagesize;
	void* handle = HostSys::CreateSharedMemory(HostSys::GetFileMappingName("pcsx2").c_str(), page * 2);
	if (!handle)
	{
		std::fprintf(stderr, "Cannot create shared VM memory\n");
		return 1;
	}

	auto area = SharedMemoryMappingArea::Create(page * 4, true);
	if (!area)
		return 2;
	u8* original = area->Map(handle, 0, area->BasePointer(), page * 2, PageAccess_ReadWrite());
	u8* alias = area->Map(handle, page, area->OffsetPointer(page * 2), page, PageAccess_ReadWrite());
	u8* wrap = area->Map(handle, 0, area->OffsetPointer(page * 3), page, PageAccess_ReadWrite());
	HostSys::DestroySharedMemory(handle);
	if (!original || !alias || !wrap)
		return 3;

	original[page] = 42;
	wrap[0] = 17;
	const bool shared = alias[0] == 42 && original[0] == 17;
	if (!area->Unmap(wrap, page) || !area->Unmap(alias, page) || !area->Unmap(original, page * 2))
		return 4;
	return shared ? 0 : 5;
}
