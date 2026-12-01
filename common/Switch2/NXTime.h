// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#pragma once

#include <ctime>

// newlib here has no timegm: days since the epoch from the civil date.
static inline std::time_t timegm(const std::tm* t)
{
	long long y = t->tm_year + 1900LL + t->tm_mon / 12;
	int m = t->tm_mon % 12 + 1;
	if (m < 1)
	{
		m += 12;
		y--;
	}
	y -= m <= 2;
	const long long era = (y >= 0 ? y : y - 399) / 400;
	const long long yoe = y - era * 400;
	const long long doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + t->tm_mday - 1;
	const long long doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
	return static_cast<std::time_t>((era * 146097 + doe - 719468) * 86400 + t->tm_hour * 3600LL + t->tm_min * 60LL + t->tm_sec);
}
