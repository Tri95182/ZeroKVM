#!/bin/sh
# Makes OUT/libturbojpeg.a and OUT/turbojpeg.h, which unpack the pictures of USB HDMI adapters.
# Usage: tools/turbojpeg.sh COMPILER OUT. Needs curl and cmake, and nasm for a PC's.
set -eu
version=3.1.4.1
sum=ecae8008e2cc9ade2f2c1bb9d5e6d4fb73e7c433866a056bd82980741571a022
cc=$1
mkdir -p "$2"
out=$(cd "$2" && pwd)
cd "$out"
tar=libjpeg-turbo-$version.tar.gz
curl -fsSL --retry 3 -o "$tar" "https://github.com/libjpeg-turbo/libjpeg-turbo/releases/download/$version/$tar"
echo "$sum  $tar" | sha256sum -c --quiet
tar xzf "$tar"
cpu=$("$cc" -dumpmachine | cut -d- -f1)
tune=
[ "$cpu" != aarch64 ] || tune=-mtune=cortex-a53
cmake -S "libjpeg-turbo-$version" -B build -DCMAKE_SYSTEM_NAME=Linux -DCMAKE_SYSTEM_PROCESSOR="$cpu" \
	-DCMAKE_C_COMPILER="$cc" -DCMAKE_ASM_COMPILER="$cc" -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_FLAGS="$tune" \
	-DENABLE_SHARED=0 -DREQUIRE_SIMD=1 -DWITH_TOOLS=0 -DWITH_TESTS=0 > build.log
cmake --build build --target turbojpeg-static -j "$(nproc)" >> build.log
cp build/libturbojpeg.a "libjpeg-turbo-$version/src/turbojpeg.h" .
cp "libjpeg-turbo-$version/LICENSE.md" LICENSE.md
rm -rf build "libjpeg-turbo-$version" "$tar"
