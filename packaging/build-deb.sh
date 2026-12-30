#!/bin/sh
# Build dist/zerokvm_VERSION_arm64.deb from ./zerokvm, web/dist/zerokvm-web and bt/dist/zerokvm-bt. Run through "make deb".
set -eu
cd "$(dirname "$0")/.."
version=$(sed -n 's/^Version: //p' packaging/control)
case $(od -An -tx1 -j18 -N1 zerokvm | tr -d ' ') in
b7) ;;
*) echo "zerokvm isn't an arm64 program: make clean, then make CROSS=aarch64-linux-gnu- deb" >&2; exit 1 ;;
esac
[ -s web/dist/zerokvm-web ] || { echo "no web/dist/zerokvm-web: run web/build.sh first" >&2; exit 1; }
[ -s bt/dist/zerokvm-bt ] || { echo "no bt/dist/zerokvm-bt: run bt/build.sh first" >&2; exit 1; }
t=$(mktemp -d)
trap 'rm -rf "$t"' EXIT
chmod 755 "$t"
share=$t/usr/share
install -Dm644 packaging/control "$t/DEBIAN/control"
install -Dm755 zerokvm "$share/APPLaunch/bin/zerokvm"
install -Dm755 web/dist/zerokvm-web "$share/APPLaunch/bin/zerokvm-web"
install -Dm755 bt/dist/zerokvm-bt "$share/APPLaunch/bin/zerokvm-bt"
install -Dm644 packaging/zerokvm.desktop "$share/APPLaunch/applications/zerokvm.desktop"
install -Dm644 packaging/zerokvm.png "$share/APPLaunch/share/images/zerokvm.png"
install -Dm755 packaging/zerokvm-setup "$t/usr/bin/zerokvm-setup"
install -d "$share/doc/zerokvm"
{
	echo 'ZeroKVM, Copyright (c) 2026 Tri95182. GPL-3.0-or-later, as below.'
	echo 'Its source: https://github.com/Tri95182/ZeroKVM'
	echo 'src/dl.c is ported from https://github.com/doominator42/ZeroKVM, GPL-3.0.'
	printf '\n\n'
	cat bt/NOTICE
	printf '\n\n'
	cat web/NOTICE
	printf '\n\nzerokvm contains libjpeg-turbo:\n\n'
	cat dist/jpeg-*aarch64*/LICENSE.md
	printf '\n\n'
	cat LICENSE
	printf '\n\nThe letters are Terminus Font, under this licence:\n\n'
	cat tools/OFL.txt
} > "$share/doc/zerokvm/copyright"
chmod 644 "$share/doc/zerokvm/copyright"
mkdir -p dist
dpkg-deb --root-owner-group -b "$t" "dist/zerokvm_${version}_arm64.deb"
