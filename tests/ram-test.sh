#!/bin/bash
# SPDX-License-Identifier: LGPL-3.0-or-later
# clap-arm64-bridge -- run aarch64 VST2 plug-ins on a foreign-arch host.
#
# RAM-backed shared-memory end-to-end test (the transport for hosts
# whose qemu lacks ivshmem, e.g. macOS): the whole guest RAM is a
# host-visible backing file (-object memory-backend-file,...,share=on).
# The guest's cab_shm.ko carves the shared block out of that RAM and
# maps it as /dev/cab_shm; the guest init hands the block's physical
# address to the host through a rw 9p control share, and the host maps
# the same bytes at <phys - RAM base> inside the backing file. Otherwise
# identical to vm-test.sh: same guest image, same 9p plug-in share,
# same test suite, polling transport.
#
# The guest image directory must contain vmlinuz, initramfs.cpio.gz and
# size.txt (build it with tools/build-guest-image.sh; the initramfs
# carries cab_shm.ko built for that kernel).
#
# Layout: 512 MB RAM at 0x40000000 (qemu virt); the block lands wherever
# cab_shm.ko allocates it. Overrides: RAM_MB, CAB_QEMU (qemu binary).
#
# Usage: tests/ram-test.sh GUEST_IMAGE_DIR
set -u
cd "$(dirname "$0")/.."

IMG="${1:?usage: ram-test.sh GUEST_IMAGE_DIR}"
[ -f "$IMG/vmlinuz" ] && [ -f "$IMG/initramfs.cpio.gz" ] && [ -f "$IMG/size.txt" ] \
    || { echo "ram-test: $IMG needs vmlinuz, initramfs.cpio.gz, size.txt" >&2; exit 2; }
QEMU=${CAB_QEMU:-qemu-system-aarch64}
command -v "$QEMU" >/dev/null || { echo "ram-test: $QEMU missing" >&2; exit 2; }

# Accelerator: ask the binary what it supports and prefer the native
# hypervisor with a TCG fallback -- HVF on macOS (Apple Silicon runs the
# aarch64 guest at near-native speed), KVM on Linux/aarch64. The fallback
# list is a -machine accel= property (qemu 10.2 rejects colon lists in
# -accel itself). x86_64 hosts running an aarch64 guest are TCG only, and
# the Homebrew macOS bottle lists tcg only, so this is a no-op on both.
# CPU: cortex-a57 under plain TCG (the verified path); max when a
# hypervisor may be used -- named models are rejected by KVM on most ARM
# hosts, and max works under KVM, HVF and the TCG fallback alike.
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

RAM_MB=${RAM_MB:-512}
RAM_BYTES=$((RAM_MB * 1024 * 1024))
RAM_BASE=0x40000000                   # qemu virt machine RAM base

WORK=$(mktemp -d /tmp/cab-ram.XXXXXX)
trap '[ -n "${WAKE_HOLDER:-}" ] && kill "$WAKE_HOLDER" 2>/dev/null; rm -rf "$WORK"' EXIT
SHM="$WORK/guestram.bin"
truncate -s "$RAM_BYTES" "$SHM"

cp "$IMG/vmlinuz" "$IMG/initramfs.cpio.gz" "$WORK/"
[ -f build/aarch64/test_gain.so ] && [ -f build/aarch64/test_gain.clap ] \
    || { echo "ram-test: run ./build.sh local first" >&2; exit 2; }
mkdir "$WORK/plugdir" "$WORK/ctldir"
cp build/aarch64/test_gain.so build/aarch64/test_gain.clap "$WORK/plugdir/"

# cab_shm selects the RAM-backed transport in the guest init; the ctl
# share carries the block address back to the host.
# panic=-1 + -no-reboot: a guest kernel panic exits qemu instead of
# resetting (a reset would re-carve the block out of the guest RAM).
LAUNCH="$QEMU -machine virt$MACHINE_ACCEL,memory-backend=mem -cpu $CPU -m ${RAM_MB}M -smp 2"
LAUNCH="$LAUNCH -display none -serial file:$WORK/serial.log -nic none -no-reboot"
LAUNCH="$LAUNCH -kernel $WORK/vmlinuz -initrd $WORK/initramfs.cpio.gz"
LAUNCH="$LAUNCH -append \"console=ttyAMA0 cab_shm panic=-1\""
LAUNCH="$LAUNCH -object memory-backend-file,id=mem,size=$RAM_BYTES,mem-path=$SHM,share=on"
LAUNCH="$LAUNCH -virtfs local,path=$WORK/plugdir,mount_tag=plugins,security_model=none"
LAUNCH="$LAUNCH -virtfs local,path=$WORK/ctldir,mount_tag=cabctl,security_model=none"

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

echo "== RAM-backed bridge test (guest RAM as backing file, cab_shm.ko carveout, polling transport) =="
echo "   guest image: $IMG (RAM ${RAM_MB}M at $RAM_BASE)"
kill "$WAKE_HOLDER" 2>/dev/null; wait "$WAKE_HOLDER" 2>/dev/null # release the ports
rc=0
CAB_RAM_BASE="$RAM_BASE" CAB_SHM_ADDR_FILE="$WORK/ctldir/addr" CAB_VM_LAUNCH="$LAUNCH" \
    CAB_WAKE_PORT="$WAKE_PORT" CAB_READY_PORT="$READY_PORT" \
    ./build/x86_64/test_host - - - /plugins/test_gain.so - "$SHM" || rc=$?
if [ $rc -eq 0 ]; then
    echo "== RAM-backed bridge test (CLAP guest plug-in) =="
    # The first run unlinked the backing file and the ctl address; fresh
    # ones for the second boot.
    truncate -s "$RAM_BYTES" "$SHM"
    rm -f "$WORK/ctldir/addr"
    CAB_RAM_BASE="$RAM_BASE" CAB_SHM_ADDR_FILE="$WORK/ctldir/addr" CAB_VM_LAUNCH="$LAUNCH" \
        CAB_WAKE_PORT="$WAKE_PORT" CAB_READY_PORT="$READY_PORT" \
        ./build/x86_64/test_host_clap - - - /plugins/test_gain.clap - "$SHM" || rc=$?
fi
if [ $rc -ne 0 ]; then
    echo "--- guest serial log (last 30 lines) ---"
    tail -30 "$WORK/serial.log" 2>/dev/null
fi
exit $rc
