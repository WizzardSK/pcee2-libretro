// SPDX-License-Identifier: GPL-3.0+

// Standalone test. Link against the core's common, fmt and libzip libraries.
#include "pcsx2/GS/Renderers/HW/GSTextureArchive.h"

#include "common/ScopedGuard.h"

#include <chrono>
#include <cstdio>
#include <filesystem>

#define CHECK(expr) do { if (!(expr)) { std::fprintf(stderr, "Failed at line %d: %s\n", __LINE__, #expr); return 1; } } while (0)

static bool MakeArchive(const char* path, const char* data)
{
	auto* archive = zip_open(path, ZIP_CREATE | ZIP_EXCL, nullptr);
	if (!archive)
		return false;
	for (const char* entry : {"first", "second"})
	{
		auto* source = zip_source_buffer(archive, data, 1, 0);
		if (!source || zip_file_add(archive, entry, source, 0) < 0)
		{
			if (source)
				zip_source_free(source);
			zip_discard(archive);
			return false;
		}
	}
	if (!zip_close(archive))
		return true;
	zip_discard(archive);
	return false;
}

static bool Read(GSTextureArchive& reader, const char* path, int index, char expected, unsigned* closes = nullptr)
{
	zip_error_t error{};
	auto [lock, archive] = reader.Acquire(path, &error);
	zip_error_fini(&error);
	if (!archive)
		return false;
	// libzip releases this state on close, even for read-only archives.
	if (closes && zip_register_progress_callback_with_state(archive, 0.1, [](zip_t*, double, void*) {},
		[](void* data) { ++*static_cast<unsigned*>(data); }, closes) != 0)
		return false;
	char byte = 0;
	auto entry = zip_fopen_index_managed(archive, index, 0);
	return entry && zip_fread(entry.get(), &byte, 1) == 1 && byte == expected;
}

int main()
{
	namespace fs = std::filesystem;
	const auto root = fs::temp_directory_path() / ("pcee2-zip-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
	CHECK(fs::create_directory(root));
	const auto a = (root / "a.zip").string();
	const auto b = (root / "b.zip").string();
	const ScopedGuard cleanup([&]() {
		std::error_code ec;
		fs::remove(a, ec);
		fs::remove(b, ec);
		fs::remove(root, ec);
	});
	CHECK(MakeArchive(a.c_str(), "a"));
	CHECK(MakeArchive(b.c_str(), "b"));
	unsigned closes = 0;
	{
		GSTextureArchive reader;
		CHECK(Read(reader, a.c_str(), 0, 'a', &closes));
		for (int i = 0; i < 120; ++i)
			CHECK(Read(reader, a.c_str(), i % 2, 'a'));
		CHECK(closes == 0);
		CHECK(Read(reader, b.c_str(), 1, 'b', &closes));
		CHECK(closes == 1);
		CHECK(fs::remove(a));
		CHECK(!Read(reader, a.c_str(), 0, 'a'));
		CHECK(closes == 2);
		CHECK(MakeArchive(a.c_str(), "c"));
		CHECK(Read(reader, a.c_str(), 1, 'c', &closes));
	}
	CHECK(closes == 3);
	return 0;
}
