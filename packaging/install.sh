#!/usr/bin/env bash
# SPDX-License-Identifier: LGPL-3.0-or-later
# Install the tarball layout into a prefix (default: ~/.local).
# Usage: ./install.sh [PREFIX]
set -euo pipefail
cd "$(dirname "$0")"
PREFIX=${1:-$HOME/.local}

mkdir -p "$PREFIX/bin" "$PREFIX/lib" "$PREFIX/share/man/man1" "$PREFIX/share/man/man7" "$PREFIX/share/doc/clap-arm64-bridge"
cp -a usr/lib/clap-arm64-bridge "$PREFIX/lib/"
cp usr/bin/cab-manager "$PREFIX/bin/"
cp usr/share/man/man1/cab-manager.1.gz "$PREFIX/share/man/man1/"
cp usr/share/man/man7/clap-arm64-bridge.7.gz "$PREFIX/share/man/man7/"
cp README.md LICENSE "$PREFIX/share/doc/clap-arm64-bridge/"

echo "Installed to $PREFIX"
echo "Next: run 'cab-manager runtime' to set up the per-user runtime in ~/.local/share/clap-arm64-bridge"
echo "Then: 'cab-manager install <plugin>' to install plug-ins into ~/.clap"
echo "Make sure qemu-user (qemu-aarch64 and qemu-arm) is installed."
