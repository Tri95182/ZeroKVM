#!/bin/sh
# Build dist/zerokvm_VERSION_arm64.deb from ./zerokvm. Run through "make deb".
set -eu
cd "$(dirname "$0")/.."
version=$(sed -n 's/^Version: //p' packaging/control)
case $(od -An -tx1 -j18 -N1 zerokvm | tr -d ' ') in
b7) ;;
*) echo "zerokvm isn't an arm64 program: make clean, then make CROSS=aarch64-linux-gnu- deb" >&2; exit 1 ;;
esac
t=$(mktemp -d)
trap 'rm -rf "$t"' EXIT
chmod 755 "$t"
share=$t/usr/share
install -Dm644 packaging/control "$t/DEBIAN/control"
install -Dm755 zerokvm "$share/APPLaunch/bin/zerokvm"
install -Dm644 packaging/zerokvm.desktop "$share/APPLaunch/applications/zerokvm.desktop"
install -Dm644 packaging/zerokvm.png "$share/APPLaunch/share/images/zerokvm.png"
install -Dm755 packaging/zerokvm-setup "$t/usr/bin/zerokvm-setup"
install -d "$share/doc/zerokvm"
{
	cat LICENSE
	printf '\n\nThe letters are Terminus Font, under this licence:\n\n'
	cat tools/OFL.txt
} > "$share/doc/zerokvm/copyright"
chmod 644 "$share/doc/zerokvm/copyright"
mkdir -p dist
dpkg-deb --root-owner-group -b "$t" "dist/zerokvm_${version}_arm64.deb"
