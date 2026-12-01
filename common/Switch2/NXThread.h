// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#pragma once

namespace NXThread
{
	static constexpr unsigned int STACK_SIZE = 2 * 1024 * 1024;

	/// Lets the calling thread run on every core the process has. A new thread starts on the
	/// process's default core, where those that spin would keep the others from running.
	void UseAllCores();
} // namespace NXThread
