#!/usr/bin/env bash
# SPDX-License-Identifier: LGPL-3.0-or-later
# Run clap-validator against the built front-end and any installed plug-ins.
# Skips cleanly when clap-validator is not available. Run sequentially:
# concurrent validators starve each other's emulated plug-ins.
#
# Usage: tests/validate.sh [extra .clap paths...]
# Env:   CLAP_VALIDATOR  path to the clap-validator binary
set -euo pipefail
cd "$(dirname "$0")/.."

VALIDATOR="${CLAP_VALIDATOR:-}"
if [ -z "$VALIDATOR" ]; then
    if command -v clap-validator >/dev/null; then
        VALIDATOR="$(command -v clap-validator)"
    elif [ -x /tmp/clap-validator-src/target/release/clap-validator ]; then
        VALIDATOR=/tmp/clap-validator-src/target/release/clap-validator
    else
        echo "clap-validator not found; skipping (see README 'Testing')"
        exit 0
    fi
fi

QEMU="${CAB_QEMU:-qemu-aarch64}"
if [ -e "$PWD/build/aarch64-sysroot/lib/ld-linux-aarch64.so.1" ]; then
    SYSROOT="$PWD/build/aarch64-sysroot"
else
    SYSROOT=/usr/aarch64-linux-gnu
fi

run_one() {
    local clap="$1"
    echo "== clap-validator: $clap =="
    env -u CAB_PLUGIN -u CAB_QEMU -u CAB_SYSROOT -u CAB_BRIDGE -u CAB_UID -u CAB_CLAP_ID \
        -u CAB_ID -u CAB_NAME \
        "$VALIDATOR" validate "$clap"
}

# 1. The built front-end hosting the aarch64 test plug-in (env config).
if [ -f build/x86_64/clap-arm64-bridge.clap ] && [ -f build/aarch64/test_gain.so ]; then
    echo "== clap-validator: built front-end + test gain =="
    CAB_PLUGIN="$PWD/build/aarch64/test_gain.so" \
    CAB_BRIDGE="$PWD/build/aarch64/bridge_aarch64" \
    CAB_SYSROOT="$SYSROOT" \
        "$VALIDATOR" validate ./build/x86_64/clap-arm64-bridge.clap
fi

# 1b. The same front-end hosting the aarch64 CLAP test plug-in.
if [ -f build/x86_64/clap-arm64-bridge.clap ] && [ -f build/aarch64/test_gain.clap ]; then
    echo "== clap-validator: built front-end + CLAP test plug-in =="
    CAB_PLUGIN="$PWD/build/aarch64/test_gain.clap" \
    CAB_CLAP_ID="dev.clap-arm64-bridge.test-clap" \
    CAB_BRIDGE="$PWD/build/aarch64/bridge_aarch64" \
    CAB_SYSROOT="$SYSROOT" \
        "$VALIDATOR" validate ./build/x86_64/clap-arm64-bridge.clap
fi

# 2. Extra .clap paths given on the command line (e.g. cab-manager installs).
for clap in "$@"; do
    run_one "$clap"
done

# 3. Everything cab-manager installed under the default data dir, if any.
if [ -d "$HOME/.clap" ]; then
    for clap in "$HOME"/.clap/*.clap; do
        [ -e "$clap" ] || continue
        case "$clap" in
            */clap-arm64-bridge.clap) continue ;; # generic front-end, needs env
        esac
        run_one "$clap" || echo "warning: $clap failed validation"
    done
fi
