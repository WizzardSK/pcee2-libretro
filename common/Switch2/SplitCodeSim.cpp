// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

// The Switch 2's code memory on Linux: what is executed can't be written, and what is written is
// executed only once it is published. A write that misses the writable view crashes, one that is
// not published runs the old code.

#include "common/HostSys.h"
#include "common/Assertions.h"

#include <cstring>
#include <mutex>
#include <sys/mman.h>
#include <unistd.h>

static u8* s_code;    // executed, read only
static u8* s_publish; // the same memory, writable, for Publish alone
static u8* s_written; // what the recompilers write to
static size_t s_size;
static std::mutex s_lock;

u8* HostSys::AllocateCode(size_t size)
{
	const int fd = memfd_create("split-code", 0);
	if (fd < 0 || ftruncate(fd, size) != 0)
		return nullptr;
	s_code = static_cast<u8*>(mmap(nullptr, size, PROT_READ | PROT_EXEC, MAP_SHARED, fd, 0));
	s_publish = static_cast<u8*>(mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
	s_written = static_cast<u8*>(mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
	close(fd);
	if (s_code == MAP_FAILED || s_publish == MAP_FAILED || s_written == MAP_FAILED)
		return nullptr;
	s_size = size;
	std::fprintf(stderr, "SplitCodeSim: %zu MB, executed at %p, written at %p\n", size >> 20, s_code, s_written);
	return s_code;
}

void HostSys::FreeCode(void* code)
{
	munmap(s_code, s_size);
	munmap(s_publish, s_size);
	munmap(s_written, s_size);
	s_size = 0;
}

u8* HostSys::GetWritableCode(const void* code)
{
	const u8* const ptr = static_cast<const u8*>(code);
	if (ptr >= s_code && ptr < s_code + s_size)
		return s_written + (ptr - s_code);
	return const_cast<u8*>(ptr);
}

void HostSys::FlushInstructionCache(void* address, u32 size)
{
	u8* const ptr = static_cast<u8*>(address);
	if (ptr >= s_code && ptr < s_code + s_size)
	{
		std::lock_guard guard(s_lock);
		std::memcpy(s_publish + (ptr - s_code), s_written + (ptr - s_code), size);
	}
	__builtin___clear_cache(reinterpret_cast<char*>(ptr), reinterpret_cast<char*>(ptr) + size);
}
