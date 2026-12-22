#!/usr/bin/env bash
# SPDX-License-Identifier: LGPL-3.0-or-later
# clap-arm64-bridge -- run aarch64 VST2 plug-ins on a foreign-arch host.
#
# Build the macOS distribution: the universal2 front-end bundle, the
# guest image (kernel + initramfs with the bridge, runtime libs, 9p
# module chain and cab_shm.ko), cab-manager and an install.command that
# provisions the per-user runtime under
# ~/Library/Application Support/ClapARMBridge. Wrappers install into
# ~/Library/Audio/Plug-Ins/CLAP as .clap bundles.
#
# Output:
#   dist/clap-arm64-bridge-<ver>-macos.tar.gz   always
#   dist/clap-arm64-bridge-<ver>-macos.dmg      only when run on macOS
#                                               (hdiutil); DMG creation
#                                               needs a Mac -- no
#                                               maintained HFS+ writer
#                                               exists on Linux
#                                               (libdmg-hfsplus
#                                               segfaults on x86_64,
#                                               Debian's hp* tools
#                                               cannot read modern
#                                               volumes, Darling's
#                                               hdiutil is an attach/
#                                               detach-only stub).
#
# Usage: packaging/build-macos-pkg.sh [QEMU_MAC_DIR]
#   QEMU_MAC_DIR   directory with a self-contained qemu-system-aarch64,
#                  copied into runtime/. A Homebrew bottle is NOT
#                  self-contained (otool -L shows absolute Cellar dylib
#                  references), so a copied bottle qemu launches only on
#                  Macs with Homebrew at the same prefix. Without
#                  QEMU_MAC_DIR the payload ships no qemu and
#                  install.command copies it from the target's own
#                  Homebrew (/opt/homebrew, /usr/local), or asks for
#                  `brew install qemu`.
set -euo pipefail
cd "$(dirname "$0")/.."

VERSION=$(sed -n 's/^VERSION=//p' packaging/build-packages.sh)
[ -n "$VERSION" ] || { echo "macos-pkg: cannot read VERSION" >&2; exit 1; }
QEMU_MAC_DIR=${1:-${QEMU_MAC_DIR:-}}
NAME=clap-arm64-bridge-$VERSION-macos

# Prerequisites; rebuild what is missing or stale.
if [ ! -f build/macos/clap-arm64-bridge.clap/Contents/MacOS/clap-arm64-bridge ] || \
   [ -n "$(find src/host include -newer build/macos/clap-arm64-bridge.clap/Contents/MacOS/clap-arm64-bridge -print -quit 2>/dev/null)" ]; then
    ./build.sh macos
fi
if [ ! -f build/guest-image/initramfs.cpio.gz ] || \
   [ -n "$(find tools/guest tools/build-guest-image.sh src/bridge include/bridge_protocol.h \
              build/aarch64/bridge_aarch64 -newer build/guest-image/initramfs.cpio.gz \
              -print -quit 2>/dev/null)" ]; then
    tools/build-guest-image.sh
fi
./build.sh manager

STAGE=$(mktemp -d build/macos-stage.XXXXXX)
trap 'rm -rf "$STAGE"' EXIT
mkdir -p "$STAGE/$NAME/runtime"
cp -R build/macos/clap-arm64-bridge.clap "$STAGE/$NAME/runtime/"
cp build/guest-image/vmlinuz build/guest-image/initramfs.cpio.gz "$STAGE/$NAME/runtime/"
cp build/cab-manager "$STAGE/$NAME/cab-manager"
cp packaging/macos/install.command packaging/macos/README-Mac.txt "$STAGE/$NAME/"
chmod +x "$STAGE/$NAME/install.command" "$STAGE/$NAME/cab-manager"
if [ -n "$QEMU_MAC_DIR" ]; then
    [ -f "$QEMU_MAC_DIR/qemu-system-aarch64" ] \
        || { echo "macos-pkg: $QEMU_MAC_DIR has no qemu-system-aarch64" >&2; exit 1; }
    cp "$QEMU_MAC_DIR/qemu-system-aarch64" "$STAGE/$NAME/runtime/"
fi

DIST=$PWD/dist
mkdir -p "$DIST"
rm -f "$DIST/$NAME.tar.gz" "$DIST/$NAME.dmg"
( cd "$STAGE" && tar -czf "$DIST/$NAME.tar.gz" "$NAME" )
echo "built $DIST/$NAME.tar.gz"

# A real compressed DMG needs hdiutil, i.e. a Mac. On Linux no
# maintained HFS+ writer exists (see the header), so the tar.gz above
# is the artifact; on a Mac, wrap the same payload:
if command -v hdiutil >/dev/null; then
    hdiutil create -srcfolder "$STAGE/$NAME" -volname "ClapARMBridge" \
        -ov -format UDZO "$DIST/$NAME.dmg" >/dev/null
    echo "built $DIST/$NAME.dmg"
else
    echo "note: no hdiutil (not on macOS) -- skipping the .dmg; on a Mac run:"
    echo "  hdiutil create -srcfolder <payload-dir> -volname ClapARMBridge -format UDZO $NAME.dmg"
fi
tar -tzf "$DIST/$NAME.tar.gz" | head -8
