#!/usr/bin/env bash
# SPDX-License-Identifier: LGPL-3.0-or-later
# clap-arm64-bridge -- run aarch64 and armv7 VST2/CLAP plug-ins on a
# foreign-arch host.
#
# DMG creation test (Linux): tools/make-dmg.sh on a fixture payload
# (exec bit, nested dirs, incompressible blob). make-dmg.sh itself
# round-trip-verifies every image it builds (fsck + extract + diff);
# this test adds the UDIF koly trailer check and a symlink rejection
# case. Skips cleanly when the tools are unavailable (no mkfs.hfsplus,
# or libdmg-hfsplus cannot be built: no cmake/C++/network), unless
# CAB_DMG_TEST_REQUIRED=1, which turns every skip into a failure (set
# by the CI macos-dmg job so a broken pin or missing package cannot
# pass silently). Linux only; macOS packaging uses hdiutil. Prereqs:
# hfsplus-tools (Fedora; Debian bookworm has no mkfs.hfsplus package),
# cmake, a C++ compiler.
set -euo pipefail
cd "$(dirname "$0")/.."

fail=0
REQUIRED=${CAB_DMG_TEST_REQUIRED:-0}
skip() { # $1 = reason
    if [ "$REQUIRED" = "1" ]; then
        echo "FAIL: required but unavailable: $1"
        exit 1
    fi
    echo "SKIP: $1"
    exit 0
}
command -v mkfs.hfsplus >/dev/null || skip "no mkfs.hfsplus"
if [ ! -x build/libdmg/dmg ] || [ ! -x build/libdmg/hfsplus ]; then
    tools/build-libdmg.sh > /dev/null 2>&1 \
        || skip "libdmg-hfsplus unavailable (cmake/C++/network)"
fi

T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
mkdir -p "$T/payload/sub"
echo hello > "$T/payload/readme.txt"
printf '#!/bin/sh\necho hi\n' > "$T/payload/install.command"
chmod +x "$T/payload/install.command"
head -c 65536 /dev/urandom > "$T/payload/sub/blob.bin"

echo "== fixture payload: build + round-trip verify =="
tools/make-dmg.sh "$T/payload" "$T/out.dmg" TestVol > "$T/build.log" 2>&1 \
    || { echo "FAIL: make-dmg.sh failed"; cat "$T/build.log"; exit 1; }
grep -q "round-trip identical" "$T/build.log" \
    || { echo "FAIL: no verification line in output"; fail=1; }
[ "$(tail -c 512 "$T/out.dmg" | head -c 4)" = "koly" ] \
    || { echo "FAIL: no UDIF koly trailer"; fail=1; }
[ "$fail" -eq 0 ] && echo "PASS: dmg built, koly trailer present, round-trip verified"

echo "== symlink in payload: rejected =="
ln -s sub "$T/payload/link"
if tools/make-dmg.sh "$T/payload" "$T/out2.dmg" TestVol > "$T/build2.log" 2>&1; then
    echo "FAIL: symlink payload accepted"
    fail=1
elif grep -q 'symlink policy is "fail"' "$T/build2.log"; then
    echo "PASS: symlink payload rejected by the -s fail policy"
else
    echo "FAIL: rejected, but not by the symlink policy (wrong failure):"
    head -5 "$T/build2.log"
    fail=1
fi
rm -f "$T/payload/link"

echo "== independent UDIF read (7z, when available) =="
SZ=$(command -v 7z || command -v 7zz || command -v 7za || true)
if [ -n "$SZ" ]; then
    "$SZ" t "$T/out.dmg" > "$T/7z.log" 2>&1 \
        && echo "PASS: $SZ reads the UDIF container" \
        || { echo "FAIL: $SZ cannot read the dmg"; head -5 "$T/7z.log"; fail=1; }
else
    echo "note: no 7z/7zz/7za installed, skipping the independent UDIF read"
fi

if [ "$fail" -ne 0 ]; then
    echo "RESULT: FAILURES"
    exit 1
fi
echo "RESULT: ALL PASS"
