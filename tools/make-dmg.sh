#!/usr/bin/env bash
# SPDX-License-Identifier: LGPL-3.0-or-later
# clap-arm64-bridge -- run aarch64 and armv7 VST2/CLAP plug-ins on a
# foreign-arch host.
#
# Build a compressed UDIF .dmg (HFS+) from a payload directory on Linux:
# the same container hdiutil create -format UDZO produces on macOS
# (zlib block type, mounts on any macOS that mounts UDZO). Recipe as
# used by Firefox/Tor releases: zero-filled image sized from the
# payload's apparent size plus a per-file margin, mkfs.hfsplus,
# hfsplus addall, dmg build. The result is verified by round-trip
# before it is moved into place: dmg extract -> fsck.hfsplus ->
# hfsplus extractall -> diff against the payload (content and
# permission modes), so filesystem-level corruption fails the build
# here instead of on a user's Mac. (The UDIF wrapper itself is only
# checked with the same library that wrote it; tests/macos-dmg-test.sh
# adds an independent 7z read when available.)
#
# Tools: mkfs.hfsplus/fsck.hfsplus (Fedora hfsplus-tools; Debian
# bookworm has no mkfs.hfsplus package, hfsprogs was dropped) and
# libdmg-hfsplus (tools/build-libdmg.sh, auto-built when missing).
# Linux only; macOS packaging uses hdiutil.
#
# Usage: tools/make-dmg.sh PAYLOAD_DIR OUT.dmg [VOLNAME]
set -euo pipefail
umask 022

[ $# -ge 2 ] || { echo "usage: $0 PAYLOAD_DIR OUT.dmg [VOLNAME]" >&2; exit 2; }
# Resolve arguments before cd: relative paths belong to the caller.
PAYLOAD=$(realpath "$1")
OUT=$(realpath -m "$2")
VOLNAME=${3:-ClapARMBridge}
cd "$(dirname "$0")/.."

[ -d "$PAYLOAD" ] || { echo "make-dmg: $PAYLOAD is not a directory" >&2; exit 1; }

command -v mkfs.hfsplus >/dev/null \
    || { echo "make-dmg: mkfs.hfsplus not found (Fedora: hfsplus-tools; Debian bookworm has no package)" >&2; exit 1; }
command -v fsck.hfsplus >/dev/null \
    || { echo "make-dmg: fsck.hfsplus not found" >&2; exit 1; }
for t in diff cmp stat find du dd; do
    command -v "$t" >/dev/null \
        || { echo "make-dmg: $t not found (install diffutils/coreutils/findutils)" >&2; exit 1; }
done
if [ ! -x build/libdmg/dmg ] || [ ! -x build/libdmg/hfsplus ]; then
    tools/build-libdmg.sh
fi
DMG=$PWD/build/libdmg/dmg
HFSP=$PWD/build/libdmg/hfsplus

WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT
IMG=$WORK/img

# Size from the apparent size plus 4 KiB per file (HFS+ catalog and
# allocation overhead) plus 10%: du -sm reflects the host filesystem's
# allocation, which can undersize the image for many small files.
PAYLOAD_BYTES=$(du -s --apparent-size -B1 "$PAYLOAD" | cut -f1)
PAYLOAD_FILES=$(find "$PAYLOAD" | wc -l)
SIZE=$(( (PAYLOAD_BYTES + PAYLOAD_FILES * 4096) * 110 / 100 / 1048576 + 1 ))
dd if=/dev/zero of="$IMG" bs=1M count="$SIZE" status=none
mkfs.hfsplus -v "$VOLNAME" "$IMG" > /dev/null
# -s fail: the payload must not contain symlinks (the default policy
# traverses and duplicates them); the macOS payload has none.
"$HFSP" -s fail "$IMG" addall "$PAYLOAD" > /dev/null
fsck.hfsplus -n "$IMG" > /dev/null
"$DMG" build --compression zlib "$IMG" "$WORK/out.dmg" > /dev/null

# Round-trip verification of the artifact itself, before it replaces
# any previous output.
"$DMG" extract "$WORK/out.dmg" "$WORK/roundtrip.img" > /dev/null
fsck.hfsplus -n "$WORK/roundtrip.img" > /dev/null
mkdir "$WORK/extracted"
( cd "$WORK/extracted" && "$HFSP" "$WORK/roundtrip.img" extractall > /dev/null )
if ! diff -r "$PAYLOAD" "$WORK/extracted" > "$WORK/diff.txt" 2>&1; then
    echo "make-dmg: round-trip content mismatch:" >&2
    head -20 "$WORK/diff.txt" >&2
    exit 1
fi
( cd "$PAYLOAD" && find . -mindepth 1 -exec stat -c '%a %n' {} + | sort ) > "$WORK/modes-payload"
( cd "$WORK/extracted" && find . -mindepth 1 -exec stat -c '%a %n' {} + | sort ) > "$WORK/modes-extracted"
cmp -s "$WORK/modes-payload" "$WORK/modes-extracted" \
    || { echo "make-dmg: round-trip permission mode mismatch" >&2; exit 1; }

mv -f "$WORK/out.dmg" "$OUT"
echo "built $OUT (verified: fsck clean, extract round-trip identical)"
