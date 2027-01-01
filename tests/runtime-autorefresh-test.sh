#!/usr/bin/env bash
# SPDX-License-Identifier: LGPL-3.0-or-later
# clap-arm64-bridge -- run aarch64 and armv7 VST2/CLAP plug-ins on a
# foreign-arch host.
#
# Load-time runtime staleness check test (Linux front-end): a wrapper
# whose runtime dir carries a .runtime-source marker must spawn
# `cab-manager [--root R] runtime --if-stale --from <source>` once per
# plug-in module when the source hash, the runtime hash, or the marker
# hash differs, and must not spawn when fresh or when the marker is
# absent. Each comparison path is isolated: the source is restored
# between cases, and the runtime-only case changes an optional component
# (bridge_armv7) so the smoke test still runs against the untouched
# bridge_aarch64. The spawn target is a stub that logs its argv; the
# plug-in itself runs against the real bridge, so every case also proves
# the check does not disturb normal operation. The fresh case doubles as
# a cross-implementation check: the marker hash is computed by
# cab_manager.runtime_core_hash (python) and must equal the front-end's
# own hash (C++), otherwise it would spawn. The last case runs the real
# cab-manager end to end: the spawn must refresh an isolated root's
# runtime and update its marker.
#
# Run from ./build.sh test (needs the built artifacts). Linux only.
set -euo pipefail
cd "$(dirname "$0")/.."

[ -x build/x86_64/clap_host_test ] || { echo "build first" >&2; exit 1; }
[ -f build/aarch64/bridge_aarch64 ] || { echo "build first" >&2; exit 1; }

T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
fail=0

SYSROOT=${CAB_SYSROOT:-$PWD/build/aarch64-sysroot}
[ -e "$SYSROOT/lib/ld-linux-aarch64.so.1" ] || SYSROOT=/usr/aarch64-linux-gnu

# Fake runtime dir: real bridge + real front-end template (so the smoke
# test runs for real), plus the marker.
RT=$T/rt
mkdir -p "$RT"
cp build/aarch64/bridge_aarch64 "$RT/bridge_aarch64"
cp build/x86_64/clap-arm64-bridge.clap "$RT/clap-arm64-bridge.clap"

# Fake source dir with identical content (fresh case).
SRC=$T/src
mkdir -p "$SRC"
cp "$RT/bridge_aarch64" "$SRC/bridge_aarch64"
cp "$RT/clap-arm64-bridge.clap" "$SRC/clap-arm64-bridge.clap"

# Stub cab-manager: log argv, do nothing else.
STUB=$T/cab-manager-stub
LOG=$T/spawn.log
cat > "$STUB" <<EOF
#!/bin/sh
echo "\$@" >> "$LOG"
EOF
chmod +x "$STUB"

mark() { # $1 = hash override (empty: compute from the runtime dir)
    local h=$1
    if [ -z "$h" ]; then
        h=$(python3 - "$RT" <<'EOF'
import sys
from pathlib import Path
sys.path.insert(0, "tools")
import cab_manager as cm
print(cm.runtime_core_hash(Path(sys.argv[1]), "posix"))
EOF
)
    fi
    cat > "$RT/.runtime-source" <<EOF
# test marker
source = $SRC
root =
manager = $STUB
hash = $h
EOF
}

run_smoke() { # $1 = runtime dir holding bridge_aarch64
    env -u CAB_RUNTIME -u CAB_ARCH \
        CAB_PLUGIN="$PWD/build/aarch64/test_gain.clap" \
        CAB_BRIDGE="$1/bridge_aarch64" \
        CAB_SYSROOT="$SYSROOT" \
        CAB_QEMU="${CAB_QEMU:-qemu-aarch64}" \
        CAB_CLAP_ID="dev.clap-arm64-bridge.test-clap" \
        ./build/x86_64/clap_host_test "$T/wrapper.clap" smoke
}

# Poll up to ~10 s for the spawn log; the refresh is fire-and-forget.
wait_spawn() {
    for _ in $(seq 1 20); do
        [ -e "$LOG" ] && return 0
        sleep 0.5
    done
    return 1
}

# Assert no spawn within a ~3 s window (a slow spawn would otherwise
# pass unnoticed); fails immediately when the log appears.
assert_no_spawn() {
    for _ in $(seq 1 6); do
        if [ -e "$LOG" ]; then
            echo "FAIL: unexpected spawn: $(cat "$LOG")"
            fail=1
            return
        fi
        sleep 0.5
    done
}

smoke_ok() { # $1 = case label
    if ! grep -q "RESULT: ALL PASS" "$1"; then
        echo "FAIL: smoke regression in case: $2"
        cat "$1"
        fail=1
    fi
}

cp build/x86_64/clap-arm64-bridge.clap "$T/wrapper.clap"

echo "== no marker: no spawn, smoke passes =="
rm -f "$RT/.runtime-source" "$LOG"
run_smoke "$RT" > "$T/out1.txt" 2>&1 || fail=1
smoke_ok "$T/out1.txt" "no marker"
assert_no_spawn
[ "$fail" -eq 0 ] && echo "PASS no marker: no spawn, smoke OK"

echo "== fresh marker: no spawn (also proves C++ hash == python hash) =="
mark ""
rm -f "$LOG"
run_smoke "$RT" > "$T/out2.txt" 2>&1 || fail=1
smoke_ok "$T/out2.txt" "fresh marker"
assert_no_spawn
if [ "$fail" -eq 0 ]; then
    echo "PASS fresh marker: no spawn (hashes match across implementations)"
fi

echo "== stale source: spawns cab-manager runtime --from <source> =="
printf 'x' >> "$SRC/bridge_aarch64"   # source changed under the marker
rm -f "$LOG"
run_smoke "$RT" > "$T/out3.txt" 2>&1 || fail=1
smoke_ok "$T/out3.txt" "stale source"
if wait_spawn; then
    want="runtime --if-stale --from $SRC"
    got=$(cat "$LOG")
    if [ "$got" = "$want" ]; then
        echo "PASS stale source: spawned '$got'"
    else
        echo "FAIL: spawned '$got', want '$want'"
        fail=1
    fi
else
    echo "FAIL: no spawn with a stale source"
    fail=1
fi
# Restore the source and a fresh marker for the runtime-only case.
cp "$RT/bridge_aarch64" "$SRC/bridge_aarch64"
mark ""

echo "== stale runtime only (optional component added): spawns =="
# Adding bridge_armv7 changes the runtime hash while bridge_aarch64
# stays untouched, so the smoke test still runs and the spawn is
# attributable to the runtime-hash comparison alone.
cp build/armv7/bridge_armv7 "$RT/bridge_armv7" 2>/dev/null || printf 'armv7' > "$RT/bridge_armv7"
rm -f "$LOG"
run_smoke "$RT" > "$T/out4.txt" 2>&1 || fail=1
smoke_ok "$T/out4.txt" "stale runtime"
if wait_spawn; then
    echo "PASS stale runtime: spawned '$(cat "$LOG")'"
else
    echo "FAIL: no spawn with a changed runtime dir"
    fail=1
fi
rm -f "$RT/bridge_armv7"
mark ""

echo "== bogus marker hash: spawns =="
mark "0000000000000000000000000000000000000000000000000000000000000000"
rm -f "$LOG"
run_smoke "$RT" > "$T/out5.txt" 2>&1 || fail=1
smoke_ok "$T/out5.txt" "bogus marker hash"
if wait_spawn; then
    echo "PASS bogus marker hash: spawned"
else
    echo "FAIL: no spawn with a bogus marker hash"
    fail=1
fi

echo "== end to end: the spawn refreshes via the real cab-manager =="
# An isolated root provisioned from a source holding the real bridge and
# front-end; the marker then names python3 + tools/cab_manager.py (the
# invocation style that wrote it), so the front-end's spawn runs the real
# manager with --root <this root>. The source change touches only the
# front-end file: the bridge the smoke test execs keeps identical bytes
# (the refresh swaps files by rename), so the smoke cannot flake.
SRC2=$T/src2
ROOT2=$T/root2
RT2=$ROOT2/.local/share/clap-arm64-bridge
mkdir -p "$SRC2/sysroot/lib"
cp build/aarch64/bridge_aarch64 "$SRC2/bridge_aarch64"
cp build/x86_64/clap-arm64-bridge.clap "$SRC2/clap-arm64-bridge.clap"
printf 'loader' > "$SRC2/sysroot/lib/ld-linux-aarch64.so.1"
python3 tools/cab_manager.py --root "$ROOT2" runtime --from "$SRC2" > "$T/provision.txt" 2>&1 \
    || { echo "FAIL: provisioning: $(cat "$T/provision.txt")"; fail=1; }
[ -f "$RT2/.runtime-source" ] || { echo "FAIL: no marker after provisioning"; fail=1; }
printf 'x' >> "$SRC2/clap-arm64-bridge.clap"   # source changed (front-end only)
run_smoke "$RT2" > "$T/out6.txt" 2>&1 || fail=1
smoke_ok "$T/out6.txt" "end to end"
refreshed=0
for _ in $(seq 1 40); do
    if cmp -s "$SRC2/clap-arm64-bridge.clap" "$RT2/clap-arm64-bridge.clap" 2>/dev/null; then
        refreshed=1
        break
    fi
    sleep 0.5
done
if [ "$refreshed" -eq 1 ]; then
    echo "PASS end to end: runtime refreshed by the spawned cab-manager"
else
    echo "FAIL: runtime not refreshed within 20 s"
    fail=1
fi
if python3 - "$RT2" "$SRC2" <<'EOF'
import sys
from pathlib import Path
sys.path.insert(0, "tools")
import cab_manager as cm
rt, src = Path(sys.argv[1]), Path(sys.argv[2])
marker = rt / ".runtime-source"
h = cm.conf_value(marker, "hash")
ok = (h == cm.runtime_core_hash(src, "posix")
      == cm.runtime_core_hash(rt, "posix"))
print("marker hash matches source and runtime" if ok else "MISMATCH")
sys.exit(0 if ok else 1)
EOF
then
    echo "PASS end to end: marker hash updated"
else
    echo "FAIL: marker hash not updated after the refresh"
    fail=1
fi

if [ "$fail" -ne 0 ]; then
    echo "RESULT: FAILURES"
    exit 1
fi
echo "RESULT: ALL PASS"
