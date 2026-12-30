#!/usr/bin/env bash
# SPDX-License-Identifier: LGPL-3.0-or-later
# clap-arm64-bridge -- run aarch64 VST2 plug-ins on a foreign-arch host.
#
# Builds the aarch64 guest image for the system-VM transports:
# vmlinuz, initramfs.cpio.gz, size.txt. Consumed by tests/vm-test.sh
# (ivshmem), tests/ram-test.sh (RAM-backed), tests/win-test.sh and the
# Windows zip packaging. The image boots the repo's bridge_aarch64 in
# --map mode; tools/guest/init.c finds the shared block -- the ivshmem
# BAR, or the cab_shm.ko carveout of the guest RAM for the RAM-backed
# transport -- and execs the bridge, powering off when it exits.
# cab_shm.ko is built here against the exact kernel's headers (the
# linux-headers/linux-kbuild debs, pinned like the kernel deb).
#
# Usage: tools/build-guest-image.sh [OUTDIR]   (default: build/guest-image)
#
# Runs with the local aarch64 cross toolchain when present, otherwise
# inside the project's podman build image. The Debian kernel and
# headers are downloaded from the pool (overrides: CAB_KERNEL_DEB_URL,
# CAB_HEADERS_COMMON_DEB_URL, CAB_HEADERS_ARCH_DEB_URL,
# CAB_KBUILD_DEB_URL, each with a _SHA256 companion). Run
# ./build.sh local|podman first (or let this script do it).
set -euo pipefail
cd "$(dirname "$0")/.."

OUT="${1:-build/guest-image}"
KERNEL_DEB_URL="${CAB_KERNEL_DEB_URL:-https://ftp.debian.org/debian/pool/main/l/linux/linux-image-6.1.0-50-arm64-unsigned_6.1.176-1_arm64.deb}"
# Pinned digest of the default kernel deb; override together with the URL
# when pointing at a different kernel build.
KERNEL_DEB_SHA256="${CAB_KERNEL_DEB_SHA256:-31ba9c41615c6e3a2c5397671ecd169af9822871cf19a6ac711d56b39833bd08}"
POOL=https://ftp.debian.org/debian/pool/main/l/linux
HEADERS_COMMON_URL="${CAB_HEADERS_COMMON_DEB_URL:-$POOL/linux-headers-6.1.0-50-common_6.1.176-1_all.deb}"
HEADERS_COMMON_SHA256="${CAB_HEADERS_COMMON_DEB_SHA256:-7f6f7bee50efbc36dc02c976be5982b96cf36abe544f03f09368e98cfcc5ac3b}"
HEADERS_ARCH_URL="${CAB_HEADERS_ARCH_DEB_URL:-$POOL/linux-headers-6.1.0-50-arm64_6.1.176-1_arm64.deb}"
HEADERS_ARCH_SHA256="${CAB_HEADERS_ARCH_DEB_SHA256:-64c93d13ce119aaaf6604482f3237a132709217723a6f78f3775380cbc8519be}"
# linux-kbuild carries the host-arch build tools; pick by build machine.
case $(uname -m) in
    aarch64) KBUILD_ARCH=arm64 ;;
    *)       KBUILD_ARCH=amd64 ;;
esac
KBUILD_URL="${CAB_KBUILD_DEB_URL:-$POOL/linux-kbuild-6.1_6.1.176-1_${KBUILD_ARCH}.deb}"
if [ "$KBUILD_ARCH" = arm64 ]; then
    KBUILD_SHA256="${CAB_KBUILD_DEB_SHA256:-9085d4306fa39788ee2e3f5f652d029e54cac424ca5eb8665a9ec7f0727210fb}"
else
    KBUILD_SHA256="${CAB_KBUILD_DEB_SHA256:-667d2e1e94047031c3bcefa4bb67c2520bbc3cc1cce0aa592e67b108dbbead03}"
fi

if [ "${CAB_GUEST_INNER:-0}" != 1 ]; then
    # Functional check, not just command -v: a ccache shim without the
    # cross headers installed would pass a name lookup but fail here.
    local_ok=1
    for t in cpio curl ar xz make; do
        command -v "$t" >/dev/null || local_ok=0
    done
    printf '#include <dirent.h>\n#include <stdio.h>\nint main(void){return 0;}\n' \
        | aarch64-linux-gnu-gcc -xc -c -o /dev/null - 2>/dev/null || local_ok=0
    if [ "$local_ok" = 1 ]; then
        export CAB_GUEST_INNER=1
        exec bash "$0" "$OUT"
    fi
    command -v podman >/dev/null \
        || { echo "guest-image: need aarch64-linux-gnu-gcc + cpio + curl + ar + xz + make, or podman" >&2; exit 2; }
    podman build -t localhost/clap-arm64-bridge-build -f Containerfile . >&2
    # The container only sees the repo mount: build into build/guest-image
    # there, then copy to the requested OUT on the host. Forward the
    # download overrides when set (bare -e copies the host value).
    env_args=(-e CAB_GUEST_INNER=1)
    for v in CAB_KERNEL_DEB_URL CAB_KERNEL_DEB_SHA256 \
             CAB_HEADERS_COMMON_DEB_URL CAB_HEADERS_COMMON_DEB_SHA256 \
             CAB_HEADERS_ARCH_DEB_URL CAB_HEADERS_ARCH_DEB_SHA256 \
             CAB_KBUILD_DEB_URL CAB_KBUILD_DEB_SHA256; do
        [ -n "${!v:-}" ] && env_args+=(-e "$v")
    done
    podman run --rm -v "$PWD":/src:Z -w /src "${env_args[@]}" \
        localhost/clap-arm64-bridge-build bash tools/build-guest-image.sh build/guest-image
    abs_out=$(realpath -m "$OUT")
    if [ "$abs_out" != "$PWD/build/guest-image" ]; then
        rm -rf "$abs_out"
        cp -r build/guest-image "$abs_out"
    fi
    exit $?
fi

# ---- inner: the actual build ----
[ -x build/aarch64/bridge_aarch64 ] && [ -f build/aarch64/test_gain.so ] \
    && [ -f build/aarch64/test_gain.clap ] || ./build.sh local

# The bridge must have --map mode (a stale pre---map binary mmaps fd 0
# and fails with ENODEV inside the guest).
grep -qa -- '--map' build/aarch64/bridge_aarch64 \
    || { echo "guest-image: build/aarch64/bridge_aarch64 lacks --map mode; rebuild" >&2; exit 1; }

# Shared-block size -> power-of-two ivshmem region.
SZ=$(./build/x86_64/layout_dump | sed -n 's/^sizeof(BridgeShared)=\([0-9]*\)$/\1/p')
[ -n "$SZ" ] || { echo "guest-image: cannot read sizeof(BridgeShared)" >&2; exit 1; }
REGION=4096
while [ "$REGION" -lt "$SZ" ]; do REGION=$((REGION * 2)); done

# Runtime libraries: the repo's trimmed sysroot when exported, else the
# toolchain's own aarch64 lib dir.
if [ -e build/aarch64-sysroot/lib/ld-linux-aarch64.so.1 ]; then
    LIBS=build/aarch64-sysroot/lib
else
    LIBS=/usr/aarch64-linux-gnu/lib
fi

WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT
mkdir -p "$OUT"

echo "== kernel =="
curl -fsSL -o "$WORK/kernel.deb" "$KERNEL_DEB_URL"
echo "$KERNEL_DEB_SHA256  $WORK/kernel.deb" | sha256sum -c - \
    || { echo "guest-image: kernel deb digest mismatch (set CAB_KERNEL_DEB_SHA256 with CAB_KERNEL_DEB_URL)" >&2; exit 1; }
( cd "$WORK" && ar x kernel.deb && tar xf data.tar.xz )
cp "$WORK"/boot/vmlinuz-* "$OUT/vmlinuz"

echo "== cab_shm.ko (RAM-backed transport carveout) =="
# Build the module against the exact kernel's headers. The debs extract
# into a private prefix; the arch Makefile's absolute "include
# /usr/src/..." is repointed at it (relative symlinks resolve inside
# the prefix). CC is overridden because .kernelvariables pins the
# version-suffixed gcc the kernel was built with, which may not exist
# on the build machine.
HDR="$WORK/khdr"
mkdir -p "$HDR"
for spec in "$HEADERS_COMMON_URL $HEADERS_COMMON_SHA256" \
            "$HEADERS_ARCH_URL $HEADERS_ARCH_SHA256" \
            "$KBUILD_URL $KBUILD_SHA256"; do
    set -- $spec
    curl -fsSL -o "$WORK/hdr.deb" "$1"
    echo "$2  $WORK/hdr.deb" | sha256sum -c - >/dev/null \
        || { echo "guest-image: headers deb digest mismatch (override with the CAB_*_DEB_URL/SHA256 vars)" >&2; exit 1; }
    ( cd "$WORK" && ar x hdr.deb && tar xf data.tar.xz -C "$HDR" && rm -f data.tar.xz control.tar.* debian-binary )
done
HDRDIR="$HDR/usr/src/linux-headers-6.1.0-50-arm64"
sed -i "s|^include /usr/src|include $HDR/usr/src|" "$HDRDIR/Makefile"
mkdir -p "$WORK/modsrc"
cp tools/guest/cab_shm.c tools/guest/Makefile "$WORK/modsrc/"
MODCC=$(command -v aarch64-linux-gnu-gcc || command -v aarch64-linux-gnu-gcc-12)
make -C "$HDRDIR" M="$WORK/modsrc" ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- \
     CC="$MODCC" CAB_SHM_REGION="$REGION" modules \
    || { echo "guest-image: cab_shm.ko build failed" >&2; exit 1; }
[ -f "$WORK/modsrc/cab_shm.ko" ] || { echo "guest-image: cab_shm.ko missing after build" >&2; exit 1; }

echo "== init + rootfs =="
R="$WORK/rootfs"
mkdir -p "$R/dev" "$R/proc" "$R/sys" "$R/plugin" "$R/lib/aarch64-linux-gnu" "$R/lib/modules"
aarch64-linux-gnu-gcc -static -O2 -Wall -Wextra -Iinclude -o "$R/init" tools/guest/init.c
cp build/aarch64/bridge_aarch64 "$R/bridge_aarch64"
cp "$WORK/modsrc/cab_shm.ko" "$R/lib/modules/cab_shm.ko"
cp build/aarch64/test_gain.so "$R/plugin/test_gain.so"
cp build/aarch64/test_gain.clap "$R/plugin/test_gain.clap"
cp -L "$LIBS/ld-linux-aarch64.so.1" "$R/lib/"
for l in libc.so.6 libm.so.6 libdl.so.2 libpthread.so.0 libgcc_s.so.1 libgomp.so.1 libstdc++.so.6; do
    cp -L "$LIBS/$l" "$R/lib/aarch64-linux-gnu/$l"
done
# 9p module chain for the host plug-in share + virtio_console for the
# serial wake channel (from the same kernel deb; load order is encoded
# in tools/guest/init.c).
KMODS=$(echo "$WORK"/lib/modules/*/kernel)
for m in fs/netfs/netfs fs/fscache/fscache net/9p/9pnet fs/9p/9p \
         drivers/virtio/virtio_pci_legacy_dev drivers/virtio/virtio_pci_modern_dev \
         drivers/virtio/virtio_pci net/9p/9pnet_virtio \
         drivers/char/virtio_console; do
    cp "$KMODS/$m.ko" "$R/lib/modules/$(basename "$m").ko"
done

echo "== initramfs =="
( cd "$R" && find . | cpio -o -H newc 2>/dev/null | gzip -9 ) > "$OUT/initramfs.cpio.gz"
echo "$REGION" > "$OUT/size.txt"

echo "guest image ready in $OUT (region $REGION bytes, sizeof(BridgeShared) $SZ):"
ls -la "$OUT"
echo "test it: tests/vm-test.sh $OUT, tests/ram-test.sh $OUT   (or: ./build.sh wintest $OUT)"
