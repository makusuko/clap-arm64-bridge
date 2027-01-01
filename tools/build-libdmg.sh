#!/usr/bin/env bash
# SPDX-License-Identifier: LGPL-3.0-or-later
# clap-arm64-bridge -- run aarch64 and armv7 VST2/CLAP plug-ins on a
# foreign-arch host.
#
# Build Mozilla's libdmg-hfsplus (branch mozilla; used for every Firefox
# and Tor Browser macOS release) into build/libdmg/: the `dmg` and
# `hfsplus` tools that tools/make-dmg.sh needs to write a compressed
# UDIF .dmg on Linux. Pinned by URL + tarball sha256; override both
# via CAB_LIBDMG_URL / CAB_LIBDMG_SHA256 when bumping the pin (the pin
# file records what was actually used, so an override invalidates the
# cache). Cached: a rerun with the same pin does nothing. Installed
# atomically (temp dir + rename) so concurrent runs cannot see a
# half-copied tool pair.
#
# Prereqs: cmake, make, a C++ compiler, curl, tar, gzip, sha256sum,
# and the zlib/bzip2/liblzma dev headers (Fedora: zlib-devel
# bzip2-devel xz-devel; Debian: zlib1g-dev libbz2-dev liblzma-dev).
# OpenSSL is disabled (not needed; avoids the OpenSSL 3 API break in
# the upstream crypt code).
#
# Note: GitHub codeload tarballs are not guaranteed byte-stable over
# time; a sha256 mismatch after an upstream infrastructure change may
# need a pin bump rather than indicating tampering.
set -euo pipefail
cd "$(dirname "$0")/.."

LIBDMG_COMMIT=fa1f1561cad074f5bd75811d3914a4d6191679e1
LIBDMG_SHA256=edfd8feffd2a4115405116ab1d96e3f25e00e7be7a334ac1851aff02077844e1
URL=${CAB_LIBDMG_URL:-https://codeload.github.com/mozilla/libdmg-hfsplus/tar.gz/$LIBDMG_COMMIT}
SHA256=${CAB_LIBDMG_SHA256:-$LIBDMG_SHA256}
PIN="$URL $SHA256"
OUT=build/libdmg

if [ -f "$OUT/.pin" ] && [ "$(cat "$OUT/.pin")" = "$PIN" ] \
   && [ -x "$OUT/dmg" ] && [ -x "$OUT/hfsplus" ]; then
    exit 0
fi

for t in cmake make curl tar gzip sha256sum; do
    command -v "$t" >/dev/null || { echo "build-libdmg: $t not found" >&2; exit 1; }
done
command -v g++ >/dev/null || command -v c++ >/dev/null \
    || { echo "build-libdmg: no C++ compiler found" >&2; exit 1; }

TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
curl -fsSL --proto '=https' --tlsv1.2 -o "$TMP/src.tar.gz" "$URL" \
    || { echo "build-libdmg: download failed: $URL" >&2; exit 1; }
echo "$SHA256  $TMP/src.tar.gz" | sha256sum -c - > /dev/null \
    || { echo "build-libdmg: sha256 mismatch for $URL" >&2; exit 1; }
tar xzf "$TMP/src.tar.gz" -C "$TMP"
SRC=$(echo "$TMP"/libdmg-hfsplus-*)
[ -d "$SRC" ] || { echo "build-libdmg: unexpected tarball layout" >&2; exit 1; }

cmake -S "$SRC" -B "$TMP/build" -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_DISABLE_FIND_PACKAGE_OpenSSL=TRUE > /dev/null \
    || { echo "build-libdmg: cmake failed (missing zlib/bzip2/liblzma dev headers?)" >&2; exit 1; }
JOBS=$(nproc 2>/dev/null || echo 4)
cmake --build "$TMP/build" --target dmg-bin hfsplus -j"$JOBS" > /dev/null \
    || { echo "build-libdmg: build failed" >&2; exit 1; }

rm -rf "$OUT.tmp.$$"
mkdir -p "$OUT.tmp.$$"
cp "$TMP/build/dmg/dmg" "$TMP/build/hfs/hfsplus" "$OUT.tmp.$$/"
echo "$PIN" > "$OUT.tmp.$$/.pin"
rm -rf "$OUT"
mv "$OUT.tmp.$$" "$OUT"
echo "built $OUT/dmg and $OUT/hfsplus (libdmg-hfsplus ${LIBDMG_COMMIT:0:12})"
