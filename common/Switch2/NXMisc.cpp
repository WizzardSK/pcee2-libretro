// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "common/Pcsx2Types.h"
#include "common/Console.h"
#include "common/HostSys.h"
#include "common/Threading.h"
#include "common/WindowInfo.h"

#include <cstdio>
#include <ctime>
#include <functional>
#include <unistd.h>

u64 GetPhysicalMemory()
{
	return 0; // not known
}

u64 GetAvailablePhysicalMemory()
{
	return 0;
}

u64 GetTickFrequency()
{
	return 1000000000;
}

u64 GetCPUTicks()
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (static_cast<u64>(ts.tv_sec) * 1000000000ULL) + ts.tv_nsec;
}

std::string GetOSVersionString()
{
	return "Switch 2";
}

bool Common::InhibitScreensaver(bool inhibit)
{
	return false;
}

void Common::SetMousePosition(int x, int y)
{
}

bool Common::AttachMousePositionCb(std::function<void(int, int)> cb)
{
	return false;
}

void Common::DetachMousePositionCb()
{
}

bool Common::PlaySoundAsync(const char* path)
{
	return false;
}

void Threading::Sleep(int ms)
{
	usleep(1000 * ms);
}

void Threading::SleepUntil(u64 ticks)
{
	const u64 now = GetCPUTicks();
	if (ticks <= now)
		return;

	struct timespec ts;
	ts.tv_sec = static_cast<time_t>((ticks - now) / 1000000000ULL);
	ts.tv_nsec = static_cast<long>((ticks - now) % 1000000000ULL);
	nanosleep(&ts, nullptr);
}

#include "common/Switch2/NXStep.h"

void NXStep(const std::string& step)
{
	Console.WriteLnFmt("[Switch 2] {}", step);
	static bool s_started;
	FILE* const f = std::fopen("sdmc:/retroarch/pcee2-steps.txt", s_started ? "a" : "w");
	s_started = true;
	if (!f)
		return;
	std::fprintf(f, "%s\n", step.c_str());
	std::fflush(f);
	fsync(fileno(f));
	std::fclose(f);
}
