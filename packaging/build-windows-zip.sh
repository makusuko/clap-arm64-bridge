#!/usr/bin/env bash
# SPDX-License-Identifier: LGPL-3.0-or-later
# clap-arm64-bridge -- run aarch64 VST2 plug-ins on a foreign-arch host.
#
# Build the Windows zip: the MinGW front-end, the guest image (kernel +
# initramfs with the bridge, runtime libs and the 9p module chain),
# cab-manager and an install.bat that provisions the per-user runtime
# under %LOCALAPPDATA%\ClapARMBridge.
#
# Usage: packaging/build-windows-zip.sh [QEMU_WIN_DIR]
#   QEMU_WIN_DIR   directory with a Windows qemu build (qemu-system-
#                  aarch64.exe + its DLLs, e.g. extracted from a
#                  qemu.weilnetz.de w64 package); copied flat into
#                  runtime\. Without it the zip ships without qemu and
#                  install.bat / README-Windows.txt say where to drop it.
# Output: dist/clap-arm64-bridge-<ver>-win-x86_64.zip
set -euo pipefail
cd "$(dirname "$0")/.."

VERSION=$(sed -n 's/^VERSION=//p' packaging/build-packages.sh)
[ -n "$VERSION" ] || { echo "windows-zip: cannot read VERSION" >&2; exit 1; }
QEMU_WIN_DIR=${1:-${QEMU_WIN_DIR:-}}
NAME=clap-arm64-bridge-$VERSION-win-x86_64

# Prerequisites; rebuild what is missing or stale (the zipapp always:
# it must pick up tools/cab_manager.py edits).
if [ ! -f build/windows/clap-arm64-bridge.clap ] || \
   [ -n "$(find src/host include -newer build/windows/clap-arm64-bridge.clap -print -quit 2>/dev/null)" ]; then
    ./build.sh windows
fi
if [ ! -f build/guest-image/initramfs.cpio.gz ] || \
   [ -n "$(find tools/guest tools/build-guest-image.sh src/bridge include/bridge_protocol.h \
              build/aarch64/bridge_aarch64 -newer build/guest-image/initramfs.cpio.gz \
              -print -quit 2>/dev/null)" ]; then
    tools/build-guest-image.sh
fi
./build.sh manager

STAGE=$(mktemp -d)
trap 'rm -rf "$STAGE"' EXIT
mkdir -p "$STAGE/$NAME/runtime"
cp build/windows/clap-arm64-bridge.clap "$STAGE/$NAME/runtime/"
cp build/guest-image/vmlinuz build/guest-image/initramfs.cpio.gz "$STAGE/$NAME/runtime/"
cp build/cab-manager "$STAGE/$NAME/cab-manager.pyz"
cp packaging/windows/install.bat packaging/windows/cab-manager.bat \
   packaging/windows/README-Windows.txt "$STAGE/$NAME/"
if [ -n "$QEMU_WIN_DIR" ]; then
    [ -f "$QEMU_WIN_DIR/qemu-system-aarch64.exe" ] \
        || { echo "windows-zip: $QEMU_WIN_DIR has no qemu-system-aarch64.exe" >&2; exit 1; }
    cp -r "$QEMU_WIN_DIR"/. "$STAGE/$NAME/runtime/"
fi

DIST=$PWD/dist
mkdir -p "$DIST"
rm -f "$DIST/$NAME.zip"
( cd "$STAGE" && zip -qr "$DIST/$NAME.zip" "$NAME" )
echo "built $DIST/$NAME.zip"
unzip -l "$DIST/$NAME.zip" | tail -5
