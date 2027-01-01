#!/bin/bash
# SPDX-License-Identifier: LGPL-3.0-or-later
# clap-arm64-bridge -- run aarch64 VST2 plug-ins on a foreign-arch host.
#
# macOS front-end full-stack test under Darling: the universal2 front-end
# bundle and a Mach-O clap_host_test (both from ./build.sh macos) run
# inside `darling shell`; the front-end launches the macOS qemu (also
# inside Darling), boots the guest and drives the aarch64 test plug-in
# through the RAM-backed transport -- the exact code path a real macOS
# DAW would take (__APPLE__ vmSetup in bridge_core.cpp). Also runs
# packaging/macos/install.command first, so the test exercises the
# installed layout (bundle loaded from its .clap bundle path, runtime
# from ~/Library/Application Support/ClapARMBridge).
#
# Prerequisites (this machine's setup; see tests/darling-test.sh):
#   - Darling at /opt/darling (override: CAB_DARLING)
#   - the macOS qemu bottle inside the Darling prefix
#     (/usr/local/opt/qemu/bin/qemu-system-aarch64)
#   - /tmp/stubs.dylib built from tools/darling/stubs.c (Dyld stub for
#     qemu's vmnet import; reachable inside Darwin as
#     /Volumes/SystemRoot/tmp/stubs.dylib)
#   - ./build.sh macos, tools/build-guest-image.sh, ./build.sh manager
#
# Usage: tests/darling-frontend-test.sh
set -u
cd "$(dirname "$0")/.."

DARLING=${CAB_DARLING:-/opt/darling/bin/darling}
BUNDLE=build/macos/clap-arm64-bridge.clap/Contents/MacOS/clap-arm64-bridge
HOST_TEST=build/macos/clap_host_test
[ -f "$BUNDLE" ] && [ -f "$HOST_TEST" ] \
    || { echo "darling-frontend-test: run ./build.sh macos first" >&2; exit 2; }
[ -f build/guest-image/initramfs.cpio.gz ] \
    || { echo "darling-frontend-test: run tools/build-guest-image.sh first" >&2; exit 2; }
[ -f build/aarch64/test_gain.so ] \
    || { echo "darling-frontend-test: run ./build.sh local first" >&2; exit 2; }
[ -x "$DARLING" ] || { echo "darling-frontend-test: $DARLING missing" >&2; exit 2; }
[ -f /tmp/stubs.dylib ] \
    || { echo "darling-frontend-test: /tmp/stubs.dylib missing (tools/darling/stubs.c)" >&2; exit 2; }

W=$(mktemp -d /tmp/cab-darling-fe.XXXXXX)
# Snapshot qemu pids already running inside Darling: the cleanup below
# kills only the ones this test started (a shared Darling environment
# may run other qemu instances).
printf 'ps -axo pid,command | grep qemu-system-aarch64 | grep -v grep | while read -r line; do set -- $line; echo "$1"; done\nexit\n' \
    | "$DARLING" shell 2>/dev/null > "$W/pre-qemu.pids"
cleanup() {
    # Killing the darling shell client does not stop qemu inside Darling
    # (verified); kill leftovers by pid -- only the ones this test
    # started (pre-existing pids are in pre-qemu.pids).
    printf '%s\n' \
        "ps -axo pid,command | grep qemu-system-aarch64 | grep -v grep | while read -r line; do set -- \$line; grep -qx \"\$1\" /Volumes/SystemRoot$W/pre-qemu.pids || kill -9 \"\$1\"; done" \
        'exit' | "$DARLING" shell >/dev/null 2>&1
    rm -rf "$W"
}
trap cleanup EXIT

# Stage what install.command needs, then let the installer provision the
# Darwin-side per-user layout exactly like on a real Mac.
[ -f build/cab-manager ] || ./build.sh manager
mkdir -p "$W/pkg/runtime"
cp -R build/macos/clap-arm64-bridge.clap "$W/pkg/runtime/"
cp build/guest-image/vmlinuz build/guest-image/initramfs.cpio.gz "$W/pkg/runtime/"
cp build/cab-manager "$W/pkg/cab-manager"
cp packaging/macos/install.command "$W/pkg/"
cp "$HOST_TEST" "$W/host-test"
mkdir -p "$W/plugins" "$W/home"
cp build/aarch64/test_gain.so "$W/plugins/"

D="/Volumes/SystemRoot$W"
CMDS=$(cat <<EOF
export DYLD_FORCE_FLAT_NAMESPACE=1
export DYLD_INSERT_LIBRARIES=/Volumes/SystemRoot/tmp/stubs.dylib
# Fresh HOME: a failed installer must not pass against a runtime left
# by an earlier run.
export HOME=$D/home
bash $D/pkg/install.command || echo "FAIL installer"
R="\$HOME/Library/Application Support/ClapARMBridge"
cp /usr/local/opt/qemu/bin/qemu-system-aarch64 "\$R/runtime/"
mkdir -p "\$R/plugins"
cp $D/plugins/test_gain.so "\$R/plugins/"
export CAB_PLUGIN="\$R/plugins/test_gain.so"
export CAB_RUNTIME="\$R/runtime"
$D/host-test "\$R/runtime/clap-arm64-bridge.clap/Contents/MacOS/clap-arm64-bridge"
exit
EOF
)

echo "== macOS front-end full-stack test (Darling: installer + bundle + VM + plug-in) =="
# darling shell may not propagate the exit code; judge by the output.
OUT=$(printf '%s\n' "$CMDS" | "$DARLING" shell 2>&1)
echo "$OUT"
if echo "$OUT" | grep -q "RESULT: ALL PASS" && ! echo "$OUT" | grep -q "^FAIL"; then
    echo "darling-frontend-test: ALL PASS"
else
    echo "darling-frontend-test: FAILED" >&2
    exit 1
fi
