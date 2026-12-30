#!/bin/sh
# Makes bt/dist/zerokvm-bt for the CardputerZero: arm64, static, so it runs on any Linux.
# Needs Rust with rustup, and gcc for arm64 (Debian: gcc-aarch64-linux-gnu).
# "bt/build.sh pc" makes bt/dist/zerokvm-bt-pc instead, for the emulated PC of test/run.py.
set -eu
cd "$(dirname "$0")"
target=aarch64-unknown-linux-musl
out=dist/zerokvm-bt
if [ "${1:-}" = pc ]; then
	target=x86_64-unknown-linux-musl
	out=dist/zerokvm-bt-pc
fi
rustup target add "$target" >/dev/null 2>&1 || true
export CARGO_TARGET_AARCH64_UNKNOWN_LINUX_MUSL_LINKER="${CC_ARM64:-aarch64-linux-gnu-gcc}"
export CARGO_TARGET_X86_64_UNKNOWN_LINUX_MUSL_LINKER=gcc
cargo build --release --locked --target "$target"
mkdir -p dist
cp "target/$target/release/zerokvm-bt" "$out"
ls -l "$out"
