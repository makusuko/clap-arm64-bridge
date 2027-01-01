#!/bin/bash
# SPDX-License-Identifier: LGPL-3.0-or-later
# clap-arm64-bridge -- run aarch64 VST2 plug-ins on a foreign-arch host.
#
# Windows transport end-to-end test under Wine: the MinGW win-test.exe
# drives the Win32 transport (CreateFileMapping + CreateProcess + spin
# on the reply word) against a real qemu-system-aarch64 guest whose
# ivshmem BAR is backed by the same file. This proves the transport the
# Windows front-end uses; on real Windows the front-end launches
# qemu-system-aarch64.exe directly and no harness is involved.
#
# Wine harness notes (test-only, not part of the shipped code):
#   - Wine's CreateProcess cannot start a Unix ELF, and a shebang script
#     child gets a handle that signals immediately, which would make the
#     bridge's child-dead check misfire. launcher.exe (a PE that stays
#     alive and waitable) starts the script and keeps the handle valid.
#   - launch-qemu.sh translates the Z:\ paths in the launch command back
#     to Unix paths and execs qemu-system-aarch64.
#   - A dedicated WINEPREFIX keeps the test away from the user's prefix.
#
# The guest image dir must contain vmlinuz, initramfs.cpio.gz (with
# /init, /bridge_aarch64, the runtime libs and the 9p module chain) and
# size.txt -- the same image tests/vm-test.sh uses; build it with
# tools/build-guest-image.sh. The test plug-in reaches the guest through
# the same read-write 9p share (/plugins, the plug-in's own payload
# tree) the Windows front-end uses for installed plug-ins.
#
# Usage: tests/win-test.sh GUEST_IMAGE_DIR
set -u
cd "$(dirname "$0")/.."

IMG="${1:?usage: win-test.sh GUEST_IMAGE_DIR}"
[ -f "$IMG/vmlinuz" ] && [ -f "$IMG/initramfs.cpio.gz" ] && [ -f "$IMG/size.txt" ] \
    || { echo "win-test: $IMG needs vmlinuz, initramfs.cpio.gz, size.txt" >&2; exit 2; }
SIZE=$(cat "$IMG/size.txt")
for t in wine qemu-system-aarch64 x86_64-w64-mingw32-gcc; do
    command -v "$t" >/dev/null || { echo "win-test: $t missing" >&2; exit 2; }
done
if [ ! -f build/windows/win-test.exe ] || \
   [ -n "$(find src/host tests/test_host.cpp include -newer build/windows/win-test.exe -print -quit 2>/dev/null)" ]; then
    ./build.sh windows
fi

export WINEPREFIX="${CAB_WINEPREFIX:-${XDG_CACHE_HOME:-$HOME/.cache}/cab-wineprefix}"
mkdir -p "$WINEPREFIX" # wine chdir's into the prefix; it must exist (fresh CI runners)
# Headless safety: never let Wine prompt for Gecko/Mono in CI.
export WINEDLLOVERRIDES="${WINEDLLOVERRIDES:-mscoree,mshtml=}"
WORK=$(mktemp -d /tmp/cab-win.XXXXXX)
export CAB_QEMU_PIDFILE="$WORK/qemu.pid"

cleanup() {
    [ -n "${WAKE_HOLDER:-}" ] && kill "$WAKE_HOLDER" 2>/dev/null
    [ -f "$WORK/qemu.pid" ] && kill "$(cat "$WORK/qemu.pid")" 2>/dev/null
    # Stray launcher.exe wine processes of THIS run (matched by its work
    # dir in the command line; never the script itself).
    ps -eo pid,args | grep '[l]auncher\.exe' | grep -F "$(basename "$WORK")" \
        | awk '{print $1}' | while read -r p; do
        [ "$p" != "$$" ] && [ "$p" != "$PPID" ] && kill "$p" 2>/dev/null
    done
    wineserver -k 2>/dev/null
    rm -rf "$WORK"
}
trap cleanup EXIT

# Harness helper 1: PE launcher that starts the script and stays alive so
# the bridge's WaitForSingleObject on the child behaves.
cat > "$WORK/launcher.c" <<'EOF'
#include <windows.h>
#include <stdio.h>
#include <string.h>
static void append_arg(char* dst, size_t cap, const char* a)
{
    int quote = strchr(a, ' ') != NULL;
    size_t need = strlen(a) + 3; /* worst case: quotes + space + NUL */
    if (strlen(dst) + need >= cap)
        return; /* test harness: the launch line is far below 4096 */
    if (quote) strncat(dst, "\"", cap - strlen(dst) - 1);
    strncat(dst, a, cap - strlen(dst) - 1);
    if (quote) strncat(dst, "\"", cap - strlen(dst) - 1);
    strncat(dst, " ", cap - strlen(dst) - 1);
}
int main(int argc, char** argv)
{
    char line[4096] = "";
    for (int i = 1; i < argc; i++)
        append_arg(line, sizeof(line), argv[i]);
    STARTUPINFOA si = {}; si.cb = sizeof(si);
    PROCESS_INFORMATION pi = {};
    if (CreateProcessA(NULL, line, NULL, NULL, FALSE, CREATE_NO_WINDOW,
                       NULL, NULL, &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
    for (;;)
        Sleep(1000);
    return 0;
}
EOF
x86_64-w64-mingw32-gcc -static -O2 -o "$WORK/launcher.exe" "$WORK/launcher.c" \
    || { echo "win-test: launcher build failed" >&2; exit 2; }

# Harness helper 2: translate Z:\ paths back to Unix and exec qemu.
cat > "$WORK/launch-qemu.sh" <<'EOF'
#!/bin/bash
echo $$ > "${CAB_QEMU_PIDFILE:-$(dirname "$0")/qemu.pid}"
args=()
for a in "$@"; do
    args+=("$(printf '%s' "$a" | sed -e 's/Z://g' -e 's/\\/\//g')")
done
exec qemu-system-aarch64 "${args[@]}"
EOF
chmod +x "$WORK/launch-qemu.sh"

# Stage the image under the space-free $WORK: the launch command is split
# on spaces by the test harness, so no token may contain a space.
cp "$IMG/vmlinuz" "$IMG/initramfs.cpio.gz" "$WORK/"
[ -f build/aarch64/test_gain.so ] && [ -f build/aarch64/test_gain.clap ] \
    || { echo "win-test: run ./build.sh local first" >&2; exit 2; }
mkdir "$WORK/plugdir"
cp build/aarch64/test_gain.so build/aarch64/test_gain.clap "$WORK/plugdir/"
SHM="$WORK/shm.bin"
truncate -s "$SIZE" "$SHM"

# Z:\ paths for the Windows side (single backslashes).
Z() { printf 'Z:%s' "$(printf '%s' "$1" | sed 's|/|\\|g')"; }

# panic=-1 + -no-reboot: a guest kernel panic exits qemu instead of
# resetting (a reset would re-run the initramfs against the same block).
LAUNCH="$(Z "$WORK/launcher.exe") $(Z "$WORK/launch-qemu.sh")"
LAUNCH="$LAUNCH -machine virt -cpu cortex-a57 -m 512M -smp 2"
LAUNCH="$LAUNCH -display none -serial file:$(Z "$WORK/serial.log") -nic none -no-reboot"
LAUNCH="$LAUNCH -kernel $(Z "$WORK/vmlinuz") -initrd $(Z "$WORK/initramfs.cpio.gz")"
LAUNCH="$LAUNCH -append \"console=ttyAMA0 panic=-1\""
LAUNCH="$LAUNCH -object memory-backend-file,id=shm,mem-path=$(Z "$SHM"),size=$SIZE,share=on"
LAUNCH="$LAUNCH -device ivshmem-plain,memdev=shm"
LAUNCH="$LAUNCH -virtfs local,path=$(Z "$WORK/plugdir"),mount_tag=plugins,security_model=none"

# Serial wake: two localhost UDP ports for the virtconsole chardev.
# A helper holds both sockets bound until just before the launch, so
# nothing else can take them in between; qemu connects to READY_PORT
# (remote) and only accepts wake datagrams from that peer, which
# win-test.exe (Winsock under Wine) binds. The WAKE_PORT window stays
# open during the Wine/launcher startup chain (seconds) — a lost race
# fails loudly (qemu bind error) and a rerun passes.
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

echo "== windows transport test under Wine (file mapping + CreateProcess + spin) =="
echo "   guest image: $IMG (region $SIZE bytes), WINEPREFIX=$WINEPREFIX"
kill "$WAKE_HOLDER" 2>/dev/null; wait "$WAKE_HOLDER" 2>/dev/null # release the ports
rc=0
CAB_VM_LAUNCH="$LAUNCH" CAB_WAKE_PORT="$WAKE_PORT" CAB_READY_PORT="$READY_PORT" \
    wine ./build/windows/win-test.exe \
    - - - /plugins/test_gain.so - "$(Z "$SHM")" || rc=$?
if [ $rc -eq 0 ]; then
    echo "== windows transport test under Wine (CLAP guest plug-in) =="
    truncate -s "$SIZE" "$SHM"
    CAB_VM_LAUNCH="$LAUNCH" CAB_WAKE_PORT="$WAKE_PORT" CAB_READY_PORT="$READY_PORT" \
        wine ./build/windows/test_host_clap.exe \
        - - - /plugins/test_gain.clap - "$(Z "$SHM")" || rc=$?
fi
if [ $rc -ne 0 ]; then
    echo "--- guest serial log (last 30 lines) ---"
    tail -30 "$WORK/serial.log" 2>/dev/null
fi
exit $rc
