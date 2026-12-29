#!/bin/sh
# Makes web/dist/zerokvm-web for the CardputerZero: arm64, static, so it runs on any Linux.
# Needs Rust with rustup, cmake, and gcc for arm64 (Debian: gcc-aarch64-linux-gnu).
set -eu
cd "$(dirname "$0")"
target=aarch64-unknown-linux-musl
rustup target add "$target" >/dev/null 2>&1 || true

export CARGO_TARGET_AARCH64_UNKNOWN_LINUX_MUSL_LINKER="${CC_ARM64:-aarch64-linux-gnu-gcc}"
export CC_aarch64_unknown_linux_musl="${CC_ARM64:-aarch64-linux-gnu-gcc}"
export AR_aarch64_unknown_linux_musl="${AR_ARM64:-aarch64-linux-gnu-ar}"
# The compiler's headers are glibc's: leave out what only glibc has.
export CFLAGS_aarch64_unknown_linux_musl="-U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=0 -mtune=cortex-a53 ${CFLAGS_ARM64:-}"
# Not target-cpu=cortex-a53: that would have the program use AES instructions without asking, and
# this chip's A53 has none.
export CARGO_TARGET_AARCH64_UNKNOWN_LINUX_MUSL_RUSTFLAGS="-C target-feature=+crt-static"

cargo build --release --locked --target "$target"
mkdir -p dist
cp "target/$target/release/zerokvm-web" dist/zerokvm-web
ls -l dist/zerokvm-web
