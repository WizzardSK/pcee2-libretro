// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

// The Nintendo Switch 2 (libounce): no mmap, no page protection that faults can be taken from, and
// code memory whose writable and executable views are apart. Fastmem is off (Config.h) and code
// pages are checked by the blocks themselves (mmap_GetRamPageInfo), so plain memory does for the rest.

#include "common/Assertions.h"
#include "common/BitUtils.h"
#include "common/Console.h"
#include "common/Error.h"
#include "common/HostSys.h"

#include <cstdlib>
#include <cstring>
#include <malloc.h>
#include <mutex>
#include <vector>

#include "common/Switch2/NXJit.h"

void HostSys::MemProtect(void* baseaddr, size_t size, const PageProtectionMode& mode)
{
}

std::string HostSys::GetFileMappingName(const char* prefix)
{
	return prefix;
}

void* HostSys::CreateSharedMemory(const char* name, size_t size)
{
	// Nothing maps it twice, the area below is the memory itself.
	static int s_dummy;
	return &s_dummy;
}

void HostSys::DestroySharedMemory(void* ptr)
{
}

size_t HostSys::GetRuntimePageSize()
{
	return 0x1000;
}

size_t HostSys::GetRuntimeCacheLineSize()
{
	return 64;
}

SharedMemoryMappingArea::SharedMemoryMappingArea(u8* base_ptr, size_t size, size_t num_pages)
	: m_base_ptr(base_ptr)
	, m_size(size)
	, m_num_pages(num_pages)
{
}

SharedMemoryMappingArea::~SharedMemoryMappingArea()
{
	free(m_base_ptr);
}

std::unique_ptr<SharedMemoryMappingArea> SharedMemoryMappingArea::Create(size_t size, bool jit)
{
	pxAssertRel(Common::IsAlignedPow2(size, __pagesize), "Size is page aligned");

	void* alloc = memalign(__pagesize, size);
	if (!alloc)
		return nullptr;

	std::memset(alloc, 0, size);
	return std::unique_ptr<SharedMemoryMappingArea>(new SharedMemoryMappingArea(static_cast<u8*>(alloc), size, size / __pagesize));
}

u8* SharedMemoryMappingArea::Map(void* file_handle, size_t file_offset, void* map_base, size_t map_size, const PageProtectionMode& mode)
{
	m_num_mappings++;
	return static_cast<u8*>(map_base);
}

bool SharedMemoryMappingArea::Unmap(void* map_base, size_t map_size, bool is_file)
{
	m_num_mappings--;
	return true;
}

u8* HostSys::AllocateCode(size_t size)
{
	return NXJit::Allocate(size);
}

void HostSys::FreeCode(void* code)
{
	NXJit::Free(static_cast<u8*>(code));
}

u8* HostSys::GetWritableCode(const void* code)
{
	return NXJit::GetWritable(static_cast<const u8*>(code));
}

void HostSys::FlushInstructionCache(void* address, u32 size)
{
	NXJit::Publish(static_cast<u8*>(address), size);
}

bool PageFaultHandler::Install(Error* error)
{
	return true;
}

void PageFaultHandler::Uninstall()
{
}

bool PageFaultHandler::InstallSecondaryThread()
{
	return true;
}
