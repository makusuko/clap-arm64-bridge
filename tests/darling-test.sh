#!/bin/bash
# SPDX-License-Identifier: LGPL-3.0-or-later
# clap-arm64-bridge -- run aarch64 VST2 plug-ins on a foreign-arch host.
#
# RAM-backed transport test through a **macOS** qemu: the guest boots on
# the macOS qemu-system-aarch64 running inside Darling
# (www.darlinghq.com) on a Linux host, while the host side of the test
# (test_host) runs natively on Linux and maps the guest-RAM backing
# file directly -- a cross-boundary proof of the transport macOS hosts
# will use (on real macOS the same qemu runs natively, with HVF instead
# of TCG).
#
# Prerequisites (this machine's setup):
#   - Darling at /opt/darling (override: CAB_DARLING)
#   - the macOS qemu bottle inside the Darling prefix at
#     /usr/local/opt/qemu/bin/qemu-system-aarch64 (Homebrew bottles
#     pulled into ~/.darling; Intel build, TCG only under Darling)
#   - tools/darling/stubs.dylib built from tools/darling/stubs.c (zig:
#     see the header comment there) and reachable inside Darwin at
#     /Volumes/SystemRoot/tmp/stubs.dylib -- Darling's dyld needs
#     DYLD_FORCE_FLAT_NAMESPACE=1 plus this stub for qemu's vmnet
#     import, which Darling's vmnet.framework lacks.
#   - the guest image (tools/build-guest-image.sh) and ./build.sh first
#
# The launch command runs inside `darling shell`, fed through stdin:
# test_host execs `darling shell` as the VM child and the piped script
# carries the exports and the qemu command line.
#
# No accelerator flag here: Darling provides no Hypervisor framework and
# the Homebrew qemu bottle lists tcg only (`-accel help`). On a real Mac
# the same launch line should query `-accel help` and pass
# `-machine accel=hvf:tcg` when hvf is listed -- see tests/ram-test.sh, which
# does exactly that.
#
# Usage: tests/darling-test.sh [GUEST_IMAGE_DIR]
set -u
cd "$(dirname "$0")/.."

IMG="${1:-build/guest-image}"
DARLING=${CAB_DARLING:-/opt/darling/bin/darling}
[ -f "$IMG/vmlinuz" ] && [ -f "$IMG/initramfs.cpio.gz" ] \
    || { echo "darling-test: $IMG needs vmlinuz + initramfs.cpio.gz (tools/build-guest-image.sh)" >&2; exit 2; }
[ -x "$DARLING" ] || { echo "darling-test: $DARLING missing" >&2; exit 2; }
[ -f build/aarch64/test_gain.so ] || { echo "darling-test: run ./build.sh local first" >&2; exit 2; }
[ -f /tmp/stubs.dylib ] \
    || { echo "darling-test: /tmp/stubs.dylib missing (build tools/darling/stubs.c, see its header)" >&2; exit 2; }

W=$(mktemp -d /tmp/cab-darling.XXXXXX)
# Snapshot qemu pids already running inside Darling: the cleanup below
# kills only the ones this test started (a shared Darling environment
# may run other qemu instances).
printf 'ps -axo pid,command | grep qemu-system-aarch64 | grep -v grep | while read -r line; do set -- $line; echo "$1"; done\nexit\n' \
    | "$DARLING" shell 2>/dev/null > "$W/pre-qemu.pids"
cleanup() {
    # Killing the darling shell client does NOT stop qemu inside
    # Darling (verified on this machine: the VM keeps running after
    # the client dies), and pkill/pgrep do not reach those processes
    # there -- ps + kill by pid does. Kill only the qemu processes
    # this test started (pre-existing pids are in pre-qemu.pids) so a
    # failed run leaves no VM holding the deleted workspace.
    [ -n "${WAKE_HOLDER:-}" ] && kill "$WAKE_HOLDER" 2>/dev/null
    printf '%s\n' \
        "ps -axo pid,command | grep qemu-system-aarch64 | grep -v grep | while read -r line; do set -- \$line; grep -qx \"\$1\" /Volumes/SystemRoot$W/pre-qemu.pids || kill -9 \"\$1\"; done" \
        'exit' | "$DARLING" shell >/dev/null 2>&1
    rm -rf "$W"
}
trap cleanup EXIT
mkdir -p "$W/plugdir" "$W/ctldir"
cp "$IMG/vmlinuz" "$IMG/initramfs.cpio.gz" "$W/"
cp build/aarch64/test_gain.so build/aarch64/test_gain.clap "$W/plugdir/"
truncate -s 536870912 "$W/guestram.bin"

# Inside Darwin the host root is /Volumes/SystemRoot.
D="/Volumes/SystemRoot$W"
QEMU=/usr/local/opt/qemu/bin/qemu-system-aarch64

# Serial wake: two localhost UDP ports for the virtconsole chardev
# (Darling shares the host network stack, so the Linux-side test_host
# reaches the Darling qemu's bound socket). A helper holds both sockets
# bound until just before the launch; qemu connects to READY_PORT
# (remote) and only accepts wake datagrams from that peer, which
# test_host binds.
python3 - "$W/wake_ports" <<'EOF' &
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
for i in $(seq 1 100); do [ -s "$W/wake_ports" ] && break; sleep 0.1; done
read WAKE_PORT READY_PORT < "$W/wake_ports"

# panic=-1 + -no-reboot: a guest kernel panic exits qemu instead of
# resetting (a reset would re-carve the block out of the guest RAM).
CMDS=$(cat <<EOF
export DYLD_FORCE_FLAT_NAMESPACE=1
export DYLD_INSERT_LIBRARIES=/Volumes/SystemRoot/tmp/stubs.dylib
$QEMU -machine virt,memory-backend=mem -cpu cortex-a57 -m 512M -smp 2 -display none -serial file:$D/serial.log -nic none -no-reboot -kernel $D/vmlinuz -initrd $D/initramfs.cpio.gz -append "console=ttyAMA0 cab_shm panic=-1" -object memory-backend-file,id=mem,size=536870912,mem-path=$D/guestram.bin,share=on -virtfs local,path=$D/plugdir,mount_tag=plugins,security_model=none,readonly=on -virtfs local,path=$D/ctldir,mount_tag=cabctl,security_model=none -chardev udp,id=wake,host=127.0.0.1,port=$READY_PORT,localaddr=127.0.0.1,localport=$WAKE_PORT -device virtio-serial-pci,id=wakebus -device virtconsole,bus=wakebus.0,chardev=wake
exit
EOF
)

echo "== RAM-backed bridge test through macOS qemu (Darling) =="
kill "$WAKE_HOLDER" 2>/dev/null; wait "$WAKE_HOLDER" 2>/dev/null # release the ports
rc=0
printf '%s\n' "$CMDS" | env \
    CAB_RAM_BASE=0x40000000 \
    CAB_SHM_ADDR_FILE="$W/ctldir/addr" \
    CAB_VM_LAUNCH="$DARLING shell" \
    CAB_WAKE_PORT="$WAKE_PORT" CAB_READY_PORT="$READY_PORT" \
    ./build/x86_64/test_host - - - /plugins/test_gain.so - "$W/guestram.bin" || rc=$?
if [ $rc -eq 0 ]; then
    echo "== RAM-backed bridge test through macOS qemu (CLAP guest plug-in) =="
    truncate -s 536870912 "$W/guestram.bin"
    rm -f "$W/ctldir/addr"
    printf '%s\n' "$CMDS" | env \
        CAB_RAM_BASE=0x40000000 \
        CAB_SHM_ADDR_FILE="$W/ctldir/addr" \
        CAB_VM_LAUNCH="$DARLING shell" \
        CAB_WAKE_PORT="$WAKE_PORT" CAB_READY_PORT="$READY_PORT" \
        ./build/x86_64/test_host_clap - - - /plugins/test_gain.clap - "$W/guestram.bin" || rc=$?
fi
if [ $rc -ne 0 ]; then
    echo "--- guest serial log (last 25 lines) ---"
    tail -25 "$W/serial.log" 2>/dev/null
fi
exit $rc
