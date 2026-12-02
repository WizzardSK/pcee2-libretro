// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#pragma once

#include "common/Pcsx2Types.h"

#include <cstddef>

// libounce's code memory. Apart from HostSys because <switch.h> has names of ours (u32, Event, ...).
namespace NXJit
{
	/// The executable view, null without a usable JIT.
	u8* Allocate(size_t size);
	void Free(u8* code);

	/// Where to write what is to be executed at code. Addresses that are in no code memory come back as they are.
	u8* GetWritable(const u8* code);

	/// Makes what was written executable.
	void Publish(u8* code, size_t size);

	/// Publish calls, bytes and microseconds spent in them since the last call.
	void TakeStats(u64* calls, u64* bytes, u64* micros);
} // namespace NXJit
