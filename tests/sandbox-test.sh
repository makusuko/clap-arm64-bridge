#!/bin/bash
# SPDX-License-Identifier: LGPL-3.0-or-later
# End-to-end check of the qemu-user write confinement (Landlock): the
# probe binary is exec'd AS the bridge child (passed as the "qemu"
# binary to test_host), so it runs with the same pre-exec sandbox a
# real bridge child gets and reports which operations the kernel
# denied. Skips when the kernel has no Landlock; fails when the
# sandbox is active but a write outside the tree succeeds.
set -u
cd "$(dirname "$0")/.."
PROBE=./build/x86_64/sandbox_probe
HOST=./build/x86_64/test_host
[ -x "$PROBE" ] && [ -x "$HOST" ] \
    || { echo "sandbox-test: run ./build.sh podman first" >&2; exit 2; }
WORK=$(mktemp -d /tmp/cab-sandbox.XXXXXX)
trap 'rm -rf "$WORK"' EXIT
mkdir -p "$WORK/inside" "$WORK/outside"
echo data > "$WORK/outside/victim.txt"
# argv[4] of test_host doubles as the plugin path; its dirname becomes
# the confined directory. The probe ignores the path itself.
PLUGIN="$WORK/inside/plugin.so"
touch "$PLUGIN"

run_probe() {
    env $1 CAB_PROBE_INSIDE="$WORK/inside" CAB_PROBE_OUTSIDE="$WORK/outside" \
        CAB_PROBE_VICTIM="$WORK/outside/victim.txt" \
        "$HOST" "$PROBE" - - "$PLUGIN" 2>&1
}

out=$(run_probe "")
echo "$out" | grep '^PROBE'
if echo "$out" | grep -q 'Landlock unavailable\|Landlock setup failed\|Landlock restrict failed'; then
    echo "SKIP sandbox-test: Landlock unavailable on this kernel"
    exit 0
fi
fail=0
check() {
    echo "$out" | grep -q "$1" || { echo "FAIL sandbox-test: expected '$1'"; fail=1; }
}
check 'PROBE inside_write=OK'
check 'PROBE outside_write=DENIED'
check 'PROBE outside_truncate=DENIED'
check 'PROBE outside_symlink=DENIED'
check 'PROBE outside_readdir=OK'
check 'PROBE devnull_write=OK'
# Negative control: with the sandbox disabled the outside write must
# succeed, proving the probe can tell the difference.
out0=$(run_probe "CAB_SANDBOX=0")
echo "$out0" | grep -q 'PROBE outside_write=OK' \
    || { echo "FAIL sandbox-test: control run (CAB_SANDBOX=0) did not allow the outside write"; fail=1; }
[ "$fail" -eq 0 ] && echo "RESULT: ALL PASS (sandbox)"
exit "$fail"
