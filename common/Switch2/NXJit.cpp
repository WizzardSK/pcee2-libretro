// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <vector>

#include <switch.h>
#include <kaihen.h>

// What common/Pcsx2Types.h would declare, libounce has the same types already.
namespace NXJit
{
	u8* Allocate(size_t size);
	void Free(u8* code);
	u8* GetWritable(const u8* code);
	void Publish(u8* code, size_t size);
	void TakeStats(u64* calls, u64* bytes, u64* micros);
} // namespace NXJit

static std::atomic<u64> s_publish_calls, s_publish_bytes, s_publish_ticks;

void NXJit::TakeStats(u64* calls, u64* bytes, u64* micros)
{
	*calls = s_publish_calls.exchange(0);
	*bytes = s_publish_bytes.exchange(0);
	*micros = armTicksToNs(s_publish_ticks.exchange(0)) / 1000;
}

static std::mutex s_lock;
static std::vector<Jit*> s_jits;

static Jit* Find(const u8* code)
{
	for (Jit* jit : s_jits)
	{
		const u8* rx = static_cast<const u8*>(jit->rx_addr);
		if (code >= rx && code < rx + jit->size)
			return jit;
	}
	return nullptr;
}

u8* NXJit::Allocate(size_t size)
{
	Jit* jit = new Jit{};
	Result rc = jitCreate(jit, size);
	// Code is patched while the rest of it stays mapped (and may be running): that takes a writable
	// view apart from the running one, which the unmap-write-map kind of JIT does not have.
	if (R_SUCCEEDED(rc) && jit->type != JitType_CodeMemory && jit->rw_addr == jit->src_addr)
	{
		jitClose(jit);
		rc = MAKERESULT(Module_Libnx, LibnxError_JitUnavailable);
	}
	if (R_FAILED(rc))
	{
		std::printf("Code memory of %zu bytes failed: %08x\n", size, rc);
		delete jit;
		return nullptr;
	}

	std::lock_guard guard(s_lock);
	s_jits.push_back(jit);
	return static_cast<u8*>(jit->rx_addr);
}

void NXJit::Free(u8* code)
{
	std::lock_guard guard(s_lock);
	Jit* jit = Find(code);
	if (!jit)
		return;

	s_jits.erase(std::remove(s_jits.begin(), s_jits.end(), jit), s_jits.end());
	jitClose(jit);
	delete jit;
}

u8* NXJit::GetWritable(const u8* code)
{
	// Allocated once before anything is compiled and freed after the last, so the list doesn't
	// change under the recompilers.
	if (const Jit* jit = Find(code))
		return static_cast<u8*>(jit->rw_addr) + (code - static_cast<const u8*>(jit->rx_addr));
	return const_cast<u8*>(code);
}

void NXJit::Publish(u8* code, size_t size)
{
	Jit* jit = Find(code);
	if (!jit || !size)
		return;

	const u64 start = armGetSystemTick();
	const size_t offset = code - static_cast<u8*>(jit->rx_addr);
	u8* const written = static_cast<u8*>(jit->rw_addr) + offset;
	if (jit->type == JitType_CodeMemory)
	{
		armDCacheFlush(written, size);
	}
	else
	{
		std::lock_guard guard(s_lock);
		const Result rc = kaihenPublishJitAlias(jit, offset, written, size);
		if (R_FAILED(rc))
		{
			// What would run next isn't the code that was compiled.
			std::printf("Publishing code failed: %08x\n", rc);
			std::abort();
		}
	}
	armICacheInvalidate(code, size);
	s_publish_calls.fetch_add(1, std::memory_order_relaxed);
	s_publish_bytes.fetch_add(size, std::memory_order_relaxed);
	s_publish_ticks.fetch_add(armGetSystemTick() - start, std::memory_order_relaxed);
}
