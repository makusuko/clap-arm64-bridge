#!/bin/bash
# SPDX-License-Identifier: LGPL-3.0-or-later
# clap-arm64-bridge -- run aarch64 VST2 plug-ins on a foreign-arch host.
#
# System-VM end-to-end test (the Windows transport path, proven on
# Linux first): boot the aarch64 guest image under qemu-system-aarch64
# with an ivshmem-plain shared region, then run the standard bridge
# test suite against it through the polling transport. The guest image
# directory must contain:
#
#   vmlinuz            aarch64 Linux kernel
#   initramfs.cpio.gz  initramfs with /init, /bridge_aarch64,
#                      /plugin/test_gain.so and the runtime libraries;
#                      /init finds the ivshmem device (1af4:1110) and
#                      execs the bridge with --map <resource2>
#   size.txt           power-of-two ivshmem region size, >= sizeof
#                      (BridgeShared) (see include/bridge_protocol.h)
#
# Usage: tests/vm-test.sh GUEST_IMAGE_DIR
set -u
cd "$(dirname "$0")/.."

IMG="${1:?usage: vm-test.sh GUEST_IMAGE_DIR}"
[ -f "$IMG/vmlinuz" ] && [ -f "$IMG/initramfs.cpio.gz" ] && [ -f "$IMG/size.txt" ] \
    || { echo "vm-test: $IMG needs vmlinuz, initramfs.cpio.gz, size.txt" >&2; exit 2; }
SIZE=$(cat "$IMG/size.txt")
command -v qemu-system-aarch64 >/dev/null || { echo "vm-test: qemu-system-aarch64 missing" >&2; exit 2; }

WORK=$(mktemp -d /tmp/cab-vm.XXXXXX)
trap 'rm -rf "$WORK"' EXIT
SHM="$WORK/shm.bin"
truncate -s "$SIZE" "$SHM"

# The guest finds the ivshmem BAR itself; the host only shares the
# backing file. Default machine layout (highmem=on): the kernel needs
# the mem64 PCI window to assign the ivshmem 64-bit prefetchable BAR.
# Stage the image files under the space-free $WORK: the launch command
# is split on spaces by the test harness, so paths must not contain any.
cp "$IMG/vmlinuz" "$IMG/initramfs.cpio.gz" "$WORK/"
LAUNCH="qemu-system-aarch64 -machine virt -cpu cortex-a57 -m 512M -smp 2"
LAUNCH="$LAUNCH -display none -serial file:$WORK/serial.log -nic none"
LAUNCH="$LAUNCH -kernel $WORK/vmlinuz -initrd $WORK/initramfs.cpio.gz"
LAUNCH="$LAUNCH -append console=ttyAMA0"
LAUNCH="$LAUNCH -object memory-backend-file,id=shm,mem-path=$SHM,size=$SIZE,share=on"
LAUNCH="$LAUNCH -device ivshmem-plain,memdev=shm"

echo "== system-VM bridge test (qemu-system + ivshmem, polling transport) =="
echo "   guest image: $IMG (region $SIZE bytes)"
CAB_VM_LAUNCH="$LAUNCH" ./build/x86_64/test_host - - - /plugin/test_gain.so - "$SHM"
rc=$?
if [ $rc -ne 0 ]; then
    echo "--- guest serial log (last 30 lines) ---"
    tail -30 "$WORK/serial.log" 2>/dev/null
fi
exit $rc
