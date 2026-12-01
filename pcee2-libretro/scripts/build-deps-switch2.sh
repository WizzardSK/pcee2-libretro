#!/bin/bash
# The core's dependencies for the Nintendo Switch 2 (libounce), static and
# position independent, into a prefix. Run in the buildbot's libounce image,
# with switch2vars.sh sourced:
#   pcee2-libretro/scripts/build-deps-switch2.sh <prefix>
# SDL3 and shaderc are left out: the frontend has the pads and the sound, and
# the renderer is OpenGL ES.
set -e

PREFIX=$(mkdir -p "$1" && cd "$1" && pwd)
HERE=$(cd "$(dirname "$0")" && pwd)
NPROCS=${NPROCS:-$(nproc)}
. "$HERE/deps.versions"

WORK=$PREFIX/build
mkdir -p "$WORK"
cd "$WORK"

clone() {
	[ -d "$2" ] || git clone -q --depth 1 --branch "$3" "$1" "$2"
}

build() {
	local src=$1
	shift
	echo "== $src"
	cmake -S "$src" -B "b/${src//\//_}" -G Ninja \
		-DCMAKE_TOOLCHAIN_FILE="$DEVKITPRO/libounce/cmake/Switch2.cmake" -DOUNCE_SHARED=ON \
		-DCMAKE_BUILD_TYPE=Release -DCMAKE_POSITION_INDEPENDENT_CODE=ON -DBUILD_SHARED_LIBS=OFF \
		-DCMAKE_POLICY_VERSION_MINIMUM=3.5 \
		-DCMAKE_INSTALL_PREFIX="$PREFIX" -DCMAKE_PREFIX_PATH="$PREFIX" -DCMAKE_FIND_ROOT_PATH="$PREFIX" "$@"
	cmake --build "b/${src//\//_}" --parallel "$NPROCS" --target install
}

clone https://github.com/madler/zlib zlib "$ZLIB"
build zlib -DZLIB_BUILD_SHARED=OFF -DZLIB_BUILD_STATIC=ON -DZLIB_BUILD_TESTING=OFF -DZLIB_BUILD_MINIZIP=OFF
# its package configuration asks for the shared library too
rm -rf "$PREFIX/lib/cmake/zlib"

clone https://github.com/pnggroup/libpng libpng "$LIBPNG"
build libpng -DPNG_SHARED=OFF -DPNG_STATIC=ON -DPNG_TESTS=OFF -DPNG_TOOLS=OFF -DPNG_FRAMEWORK=OFF

clone https://github.com/libjpeg-turbo/libjpeg-turbo libjpeg-turbo "$JPEGTURBO"
build libjpeg-turbo -DENABLE_SHARED=OFF -DENABLE_STATIC=ON -DWITH_SIMD=OFF -DWITH_TURBOJPEG=OFF -DWITH_TOOLS=OFF -DWITH_TESTS=OFF

clone https://github.com/facebook/zstd zstd "$ZSTD"
build zstd/build/cmake -DZSTD_BUILD_SHARED=OFF -DZSTD_BUILD_STATIC=ON -DZSTD_BUILD_PROGRAMS=OFF -DZSTD_BUILD_TESTS=OFF -DZSTD_MULTITHREAD_SUPPORT=OFF

clone https://github.com/lz4/lz4 lz4 "$LZ4"
build lz4/build/cmake -DLZ4_BUILD_CLI=OFF -DLZ4_BUILD_LEGACY_LZ4C=OFF

clone https://github.com/webmproject/libwebp libwebp "$WEBP"
build libwebp -DWEBP_BUILD_ANIM_UTILS=OFF -DWEBP_BUILD_CWEBP=OFF -DWEBP_BUILD_DWEBP=OFF \
	-DWEBP_BUILD_GIF2WEBP=OFF -DWEBP_BUILD_IMG2WEBP=OFF -DWEBP_BUILD_VWEBP=OFF \
	-DWEBP_BUILD_WEBPINFO=OFF -DWEBP_BUILD_WEBPMUX=OFF -DWEBP_BUILD_EXTRAS=OFF

clone https://github.com/freetype/freetype freetype "$FREETYPE"
build freetype -DFT_REQUIRE_ZLIB=TRUE -DFT_REQUIRE_PNG=TRUE -DFT_DISABLE_BZIP2=TRUE \
	-DFT_DISABLE_BROTLI=TRUE -DFT_DISABLE_HARFBUZZ=TRUE

clone https://github.com/sammycage/plutovg plutovg "$PLUTOVG"
# no mmap: the font cache reads its files that way. Nothing here uses it (fonts
# come from memory), an always failing stand-in is enough.
mkdir -p "$PREFIX/mman/sys"
cat > "$PREFIX/mman/sys/mman.h" <<'H'
#pragma once
#include <stddef.h>
#include <sys/types.h>
#define PROT_READ 1
#define MAP_PRIVATE 2
#define MAP_FAILED ((void*)-1)
static inline void* mmap(void* a, size_t n, int p, int f, int fd, off_t o) { return MAP_FAILED; }
static inline int munmap(void* a, size_t n) { return -1; }
H
build plutovg -DPLUTOVG_BUILD_EXAMPLES=OFF "-DCMAKE_C_FLAGS=$CFLAGS -I$PREFIX/mman"

clone https://github.com/sammycage/plutosvg plutosvg "$PLUTOSVG"
build plutosvg -DPLUTOSVG_ENABLE_FREETYPE=ON -DPLUTOSVG_BUILD_EXAMPLES=OFF

clone https://github.com/biojppm/rapidyaml rapidyaml "$RAPIDYAML"
git -C rapidyaml submodule update -q --init --recursive --depth 1
build rapidyaml

# libpcap's headers only: DEV9 compiles against them but loads the library at
# run time, and there is none to load.
clone https://github.com/the-tcpdump-group/libpcap libpcap libpcap-1.10.5
mkdir -p "$PREFIX/include/pcap"
cp libpcap/pcap.h libpcap/pcap-bpf.h libpcap/pcap-namedb.h "$PREFIX/include/"
cp libpcap/pcap/*.h "$PREFIX/include/pcap/"
