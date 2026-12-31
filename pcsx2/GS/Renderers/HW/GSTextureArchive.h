// SPDX-License-Identifier: GPL-3.0+

#pragma once

#include "common/ZipHelpers.h"

#include <mutex>
#include <utility>

// One reader per replacement map. libzip owns entry names and the file cursor,
// so hold the lock until the entry has been read and closed.
class GSTextureArchive
{
public:
	[[nodiscard]] std::pair<std::unique_lock<std::mutex>, zip_t*> Acquire(const std::string& path, zip_error_t* error)
	{
		std::unique_lock lock(m_mutex);
		if (!m_file || path != m_path)
		{
			m_file.reset();
			m_file = zip_open_managed(path.c_str(), ZIP_RDONLY, error);
			m_path = path;
		}
		return {std::move(lock), m_file.get()};
	}

private:
	std::mutex m_mutex;
	std::string m_path;
	std::unique_ptr<zip_t, void (*)(zip_t*)> m_file{nullptr, zip_discard};
};
