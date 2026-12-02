// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#pragma once

// Steps of the start, on the Switch 2 only: there is no debugger there, so a crash shows where it
// happened by the last step. They go to the frontend's log and to sdmc:/retroarch/pcee2-steps.txt,
// written and closed at each step, so the file has them even when the log loses its last lines.
#ifdef __SWITCH2__
#include "fmt/format.h"
#include <string>
void NXStep(const std::string& step);
#define NX_STEP(...) NXStep(fmt::format(__VA_ARGS__))
#else
#define NX_STEP(...) \
	do \
	{ \
	} while (0)
#endif
