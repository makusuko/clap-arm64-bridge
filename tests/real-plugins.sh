#!/usr/bin/env bash
# SPDX-License-Identifier: LGPL-3.0-or-later
# End-to-end test with real Open MPC aarch64 plug-ins. Installs them through
# cab-manager itself (dogfooding the installer) into a scratch root under
# build/, then runs the CLAP host smoke test, parameter enumeration and a
# state save/load round trip against each installed front-end, plus
# clap-validator when available. Downloads are cached in the scratch root,
# so repeat runs are cheap; CI reuses this same script. Needs network on
# the first run.
#
# Usage: tests/real-plugins.sh [plugin-id ...]
# Env:   CAB_REAL_PLUGINS  space-separated ids (default: "poli-shhhhh sinwarp")
set -euo pipefail
cd "$(dirname "$0")/.."

PLUGINS=("$@")
if [ ${#PLUGINS[@]} -eq 0 ]; then
    read -r -a PLUGINS <<< "${CAB_REAL_PLUGINS:-poli-shhhhh sinwarp}"
fi

ROOT="$PWD/build/real-root"
MANAGER="$PWD/build/cab-manager"
[ -x "$MANAGER" ] || ./build.sh manager
[ -x build/x86_64/clap_host_test ] || { echo "build first: ./build.sh local (or podman)" >&2; exit 1; }

# A local cross-toolchain build has no exported sysroot; point cab-manager
# at the system one so 'runtime' has something to copy.
if [ ! -e build/aarch64-sysroot ] && [ -e /usr/aarch64-linux-gnu/lib/ld-linux-aarch64.so.1 ]; then
    ln -s /usr/aarch64-linux-gnu build/aarch64-sysroot
fi

echo "== runtime into scratch root =="
"$MANAGER" --root "$ROOT" runtime --from "$PWD/build"

for pid in "${PLUGINS[@]}"; do
    echo "== install $pid =="
    "$MANAGER" --root "$ROOT" install "$pid"
done

# Sidecar confs must rule: no CAB_* overrides leaking from the environment.
run_clean() {
    env -u CAB_PLUGIN -u CAB_QEMU -u CAB_SYSROOT -u CAB_BRIDGE \
        -u CAB_UID -u CAB_ID -u CAB_NAME -u CAB_RUNTIME_SRC "$@"
}

echo "== host smoke test + params + state round trip =="
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
fail=0
for clap in "$ROOT"/.clap/*.clap; do
    [ -e "$clap" ] || continue
    echo "--- $(basename "$clap")"
    run_clean ./build/x86_64/clap_host_test "$clap" smoke || fail=1
    if run_clean ./build/x86_64/state_tool "$clap" params > "$tmp/params.txt"; then
        n=$(($(wc -l < "$tmp/params.txt") - 1))  # minus the "plug-in:" header
        echo "     $n parameters enumerated"
        [ "$n" -gt 0 ] || { echo "FAIL: no parameters enumerated"; fail=1; }
    else
        fail=1
    fi
    # state_tool exit codes: 0 ok, 1 failure, 3 = plug-in has no clap.state.
    # Only 3 is skippable; every other failure is fatal (kept visible).
    # roundtrip runs save -> change a parameter -> load -> verify inside one
    # plug-in instance, so a load that restores nothing cannot pass.
    if out=$(run_clean ./build/x86_64/state_tool "$clap" roundtrip 2>&1); then
        echo "$out" | sed 's/^/     /'
    else
        rc=$?
        if [ "$rc" -eq 3 ]; then
            echo "     (no clap.state; round trip skipped)"
        else
            echo "$out" | sed 's/^/     /'
            echo "FAIL: state round trip failed (exit $rc)"
            fail=1
        fi
    fi
    # Byte-reproducibility of the chunk through the bridge (reported;
    # real plug-ins may capture evolving DSP state in their chunk).
    if out=$(run_clean ./build/x86_64/state_tool "$clap" repro 2>&1); then
        echo "$out" | sed 's/^/     /'
    else
        rc=$?
        if [ "$rc" -eq 3 ]; then
            echo "     (repro skipped: no clap.state)"
        else
            echo "$out" | sed 's/^/     /'
            echo "FAIL: state repro failed (exit $rc)"
            fail=1
        fi
    fi
done

# clap-validator on the real plug-ins, when available. Informational:
# real plug-ins have their own chunk/parameter quirks (e.g. 6W6's chunk
# size varies between saves), so validation failures are reported, not
# fatal. A validator crash or timeout (no summary line) is fatal.
# Sequential runs only: concurrent validators starve each other's
# emulated plug-ins.
VALIDATOR="${CLAP_VALIDATOR:-}"
if [ -z "$VALIDATOR" ]; then
    if command -v clap-validator >/dev/null; then
        VALIDATOR="$(command -v clap-validator)"
    elif [ -x /tmp/clap-validator-src/target/release/clap-validator ]; then
        VALIDATOR=/tmp/clap-validator-src/target/release/clap-validator
    fi
fi
if [ -n "$VALIDATOR" ]; then
    for clap in "$ROOT"/.clap/*.clap; do
        [ -e "$clap" ] || continue
        echo "== clap-validator: $(basename "$clap") (informational) =="
        out=$(run_clean "$VALIDATOR" validate "$clap" 2>&1 | sed 's/\x1b\[[0-9;]*m//g' || true)
        if echo "$out" | grep -aqE "tests run"; then
            echo "$out" | grep -aE "tests run" | sed 's/^/     /'
        else
            echo "$out" | tail -5
            echo "FAIL: clap-validator produced no summary (crash/timeout)"
            fail=1
        fi
    done
else
    echo "clap-validator not found; skipping (see README 'Testing')"
fi

if [ "$fail" -ne 0 ]; then
    echo "RESULT: FAILURES"
    exit 1
fi
echo "RESULT: ALL PASS"
