#!/bin/bash
# clap-arm64-bridge macOS installer -- run from the extracted payload
# (double-click in Finder runs it in Terminal, or: bash install.command).
# Installs per user, no admin needed:
#   runtime + cab-manager -> ~/Library/Application Support/ClapARMBridge
# Plug-in wrappers then install into ~/Library/Audio/Plug-Ins/CLAP.
set -e
SRC="$(cd "$(dirname "$0")" && pwd)"
DEST="$HOME/Library/Application Support/ClapARMBridge"

mkdir -p "$DEST"
cp -R "$SRC/runtime" "$DEST/"
cp "$SRC/cab-manager" "$DEST/cab-manager"
chmod +x "$DEST/cab-manager"

# qemu: prefer the payload copy; otherwise take it from a standard
# prefix -- Homebrew (/opt/homebrew on Apple Silicon, /usr/local on
# Intel; per-user) or MacPorts (/opt/local; system-wide). The binary's
# dylib references are absolute prefix paths, so a bare copy works when
# the same package manager is installed.
if [ ! -x "$DEST/runtime/qemu-system-aarch64" ]; then
    for q in /opt/homebrew/bin/qemu-system-aarch64 /usr/local/bin/qemu-system-aarch64 \
             /opt/local/bin/qemu-system-aarch64; do
        if [ -x "$q" ]; then
            cp "$q" "$DEST/runtime/qemu-system-aarch64"
            break
        fi
    done
fi

echo "installed clap-arm64-bridge to: $DEST"
if [ ! -x "$DEST/runtime/qemu-system-aarch64" ]; then
    echo
    echo "qemu-system-aarch64 not found -- install it first:"
    echo "  brew install qemu"
    echo "then re-run this installer (or copy the binary into $DEST/runtime/)."
fi
echo
echo "next steps:"
echo "  \"$DEST/cab-manager\" search <name>     # browse the Open MPC catalog"
echo "  \"$DEST/cab-manager\" install <id>     # install a plug-in into ~/Library/Audio/Plug-Ins/CLAP"
echo "  \"$DEST/cab-manager\" list             # list installed plug-ins"
echo "Rescan your DAW's plug-ins afterwards. Unsigned build: macOS may"
echo "show a Gatekeeper warning on first load (right-click > Open)."
