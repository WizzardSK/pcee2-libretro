// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#pragma once

// Steps of the start written to the frontend's log, on the Switch 2 only: there is no debugger
// there, so a crash shows where it happened by the last step in the log.
#ifdef __SWITCH2__
#include "common/Console.h"
#define NX_STEP(...) Console.WriteLnFmt("[Switch 2] " __VA_ARGS__)
#else
#define NX_STEP(...) \
	do \
	{ \
	} while (0)
#endif
