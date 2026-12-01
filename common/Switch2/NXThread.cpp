// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include <atomic>
#include <cstdio>
#include <memory>
#include <pthread.h>
#include <system_error>
#include <thread>

#include <switch.h>

#include "NXThread.h"

void NXThread::UseAllCores()
{
	::u64 mask = 0;
	if (R_FAILED(svcGetInfo(&mask, InfoType_CoreMask, CUR_PROCESS_HANDLE, 0)) || !mask)
		return;

	// Start them on different cores, the system may move them from there.
	static std::atomic<unsigned> s_next{1};
	unsigned skip = s_next.fetch_add(1) % __builtin_popcountll(mask);
	int core = 0;
	for (::u64 left = mask; left; left &= left - 1)
	{
		core = __builtin_ctzll(left);
		if (skip-- == 0)
			break;
	}
	const Result rc = svcSetThreadCoreMask(CUR_THREAD_HANDLE, core, static_cast<::u32>(mask));
	if (R_FAILED(rc))
		std::printf("Setting the core mask %llx failed: %08x\n", static_cast<unsigned long long>(mask), rc);
}

// libstdc++'s, with a stack of STACK_SIZE and all cores. The core is linked with -Bsymbolic, so its
// own std::threads start here.
void std::thread::_M_start_thread(std::thread::_State_ptr state, void (*)())
{
	pthread_attr_t attr;
	pthread_attr_init(&attr);
	pthread_attr_setstacksize(&attr, NXThread::STACK_SIZE);
	const int err = pthread_create(
		&_M_id._M_thread, &attr,
		[](void* param) -> void* {
			std::unique_ptr<std::thread::_State> run(static_cast<std::thread::_State*>(param));
			NXThread::UseAllCores();
			run->_M_run();
			return nullptr;
		},
		state.get());
	pthread_attr_destroy(&attr);
	if (err)
		std::__throw_system_error(err);
	state.release();
}
