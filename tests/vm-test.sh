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
#   initramfs.cpio.gz  initramfs with /init, /bridge_aarch64, the
#                      runtime libraries and the 9p module chain;
#                      /init finds the ivshmem device (1af4:1110),
#                      mounts the host plug-in share at /plugins and
#                      execs the bridge with --map <resource2>
#                      (build it with tools/build-guest-image.sh)
#   size.txt           power-of-two ivshmem region size, >= sizeof
#                      (BridgeShared) (see include/bridge_protocol.h)
#
# The test plug-ins reach the guest through the same 9p share the
# Windows front-end uses for installed plug-ins: the host stages
# build/aarch64/test_gain.so (VST2) and build/aarch64/test_gain.clap
# (CLAP) into a directory shared read-write at /plugins (the plug-in's
# own payload tree; writes stay inside it), and the bridge
# opens /plugins/test_gain.so resp. /plugins/test_gain.clap.
#
# Usage: tests/vm-test.sh GUEST_IMAGE_DIR
set -u
cd "$(dirname "$0")/.."

IMG="${1:?usage: vm-test.sh GUEST_IMAGE_DIR}"
[ -f "$IMG/vmlinuz" ] && [ -f "$IMG/initramfs.cpio.gz" ] && [ -f "$IMG/size.txt" ] \
    || { echo "vm-test: $IMG needs vmlinuz, initramfs.cpio.gz, size.txt" >&2; exit 2; }
SIZE=$(cat "$IMG/size.txt")
QEMU=qemu-system-aarch64
command -v "$QEMU" >/dev/null || { echo "vm-test: $QEMU missing" >&2; exit 2; }

# Accelerator: ask the binary what it supports and prefer the native
# hypervisor with a TCG fallback (HVF on macOS, KVM on Linux/aarch64).
# The fallback list is a -machine accel= property (qemu 10.2 rejects
# colon lists in -accel itself). x86_64 hosts running an aarch64 guest
# are TCG only, so this is usually a no-op. CPU: cortex-a57 under plain
# TCG; max when a hypervisor may be used (named models are rejected by
# KVM on most ARM hosts). See tests/ram-test.sh.
MACHINE_ACCEL=""
CPU=cortex-a57
ACCELS=$("$QEMU" -accel help 2>/dev/null | tail -n +2)
if printf '%s\n' "$ACCELS" | grep -qx hvf; then
    MACHINE_ACCEL=",accel=hvf:tcg"
    CPU=max
elif printf '%s\n' "$ACCELS" | grep -qx kvm; then
    MACHINE_ACCEL=",accel=kvm:tcg"
    CPU=max
fi

WORK=$(mktemp -d /tmp/cab-vm.XXXXXX)
trap '[ -n "${WAKE_HOLDER:-}" ] && kill "$WAKE_HOLDER" 2>/dev/null; rm -rf "$WORK"' EXIT
SHM="$WORK/shm.bin"
truncate -s "$SIZE" "$SHM"

# The guest finds the ivshmem BAR itself; the host only shares the
# backing file. Default machine layout (highmem=on): the kernel needs
# the mem64 PCI window to assign the ivshmem 64-bit prefetchable BAR.
# Stage the image files under the space-free $WORK anyway (the launch
# command is parsed by the test harness; quotes group spaces, but
# space-free paths keep it simple).
cp "$IMG/vmlinuz" "$IMG/initramfs.cpio.gz" "$WORK/"
[ -f build/aarch64/test_gain.so ] && [ -f build/aarch64/test_gain.clap ] \
    || { echo "vm-test: run ./build.sh local first" >&2; exit 2; }
mkdir "$WORK/plugdir"
cp build/aarch64/test_gain.so build/aarch64/test_gain.clap "$WORK/plugdir/"
# panic=-1 + -no-reboot: a guest kernel panic exits qemu instead of
# resetting (a reset would re-run the initramfs and re-carve the block).
LAUNCH="$QEMU -machine virt$MACHINE_ACCEL -cpu $CPU -m 512M -smp 2"
LAUNCH="$LAUNCH -display none -serial file:$WORK/serial.log -nic none -no-reboot"
LAUNCH="$LAUNCH -kernel $WORK/vmlinuz -initrd $WORK/initramfs.cpio.gz"
LAUNCH="$LAUNCH -append \"console=ttyAMA0 panic=-1\""
LAUNCH="$LAUNCH -object memory-backend-file,id=shm,mem-path=$SHM,size=$SIZE,share=on"
LAUNCH="$LAUNCH -device ivshmem-plain,memdev=shm"
LAUNCH="$LAUNCH -virtfs local,path=$WORK/plugdir,mount_tag=plugins,security_model=none"

# Serial wake: two localhost UDP ports for the virtconsole chardev.
# A helper holds both sockets bound until just before the launch, so
# nothing else can take the ports in between (qemu binds WAKE_PORT at
# startup, the host side binds READY_PORT); qemu connects to READY_PORT
# (remote) and only accepts wake datagrams from that peer.
python3 - "$WORK/wake_ports" <<'EOF' &
import socket, sys, time
socks, ports = [], []
while len(ports) < 2:
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.bind(("127.0.0.1", 0))
    p = s.getsockname()[1]
    if p in ports:
        s.close()
        continue
    socks.append(s)
    ports.append(p)
open(sys.argv[1], "w").write("%d %d" % (ports[0], ports[1]))
time.sleep(600)
EOF
WAKE_HOLDER=$!
for i in $(seq 1 100); do [ -s "$WORK/wake_ports" ] && break; sleep 0.1; done
read WAKE_PORT READY_PORT < "$WORK/wake_ports"
LAUNCH="$LAUNCH -chardev udp,id=wake,host=127.0.0.1,port=$READY_PORT,localaddr=127.0.0.1,localport=$WAKE_PORT"
LAUNCH="$LAUNCH -device virtio-serial-pci,id=wakebus -device virtconsole,bus=wakebus.0,chardev=wake"

echo "== system-VM bridge test (qemu-system + ivshmem + 9p share, polling transport) =="
echo "   guest image: $IMG (region $SIZE bytes)"
kill "$WAKE_HOLDER" 2>/dev/null; wait "$WAKE_HOLDER" 2>/dev/null # release the ports
rc=0
CAB_VM_LAUNCH="$LAUNCH" CAB_WAKE_PORT="$WAKE_PORT" CAB_READY_PORT="$READY_PORT" \
    ./build/x86_64/test_host - - - /plugins/test_gain.so - "$SHM" || rc=$?
if [ $rc -eq 0 ]; then
    echo "== system-VM bridge test (CLAP guest plug-in) =="
    # The first run unlinked the backing file; re-create it pre-sized.
    truncate -s "$SIZE" "$SHM"
    CAB_VM_LAUNCH="$LAUNCH" CAB_WAKE_PORT="$WAKE_PORT" CAB_READY_PORT="$READY_PORT" \
        ./build/x86_64/test_host_clap - - - /plugins/test_gain.clap - "$SHM" || rc=$?
fi
if [ $rc -ne 0 ]; then
    echo "--- guest serial log (last 30 lines) ---"
    tail -30 "$WORK/serial.log" 2>/dev/null
fi
exit $rc
