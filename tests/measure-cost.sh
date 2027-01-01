#!/bin/bash
# SPDX-License-Identifier: LGPL-3.0-or-later
# Phase 0 cost measurement: N plug-in instances in ONE host process
# (the way a DAW loads them), through the built front-end .clap.
# Reports per-instance init (bridge boot) time, host/children RSS and
# idle CPU with all instances alive. Linux qemu-user transport (the
# front-end's system-VM path exists only on Windows/macOS; VM numbers
# need those platforms or tests/vm-test.sh single-instance runs).
#
# Usage: tests/measure-cost.sh [N ...]     (default N: 1 4 8 16)
# Env:   CAB_PLUGIN/CAB_QEMU/CAB_SYSROOT/CAB_BRIDGE like build.sh test
#        (defaults point at the in-tree test plug-in); CAB_TRACE=1 also
#        enables the front-end lifecycle trace for correlation.
# Needs ./build.sh podman (or local) first. Results go to stdout; the
# summary lines are grep-able ("summary n=...").
set -u
cd "$(dirname "$0")/.."

HOST=./build/x86_64/multi_instance_test
FRONTEND=./build/x86_64/clap-arm64-bridge.clap
[ -x "$HOST" ] && [ -f "$FRONTEND" ] \
    || { echo "measure-cost: run ./build.sh podman first" >&2; exit 2; }

export CAB_PLUGIN="${CAB_PLUGIN:-$PWD/build/aarch64/test_gain.so}"
export CAB_QEMU="${CAB_QEMU:-qemu-aarch64}"
export CAB_SYSROOT="${CAB_SYSROOT:-$PWD/build/aarch64-sysroot}"
export CAB_BRIDGE="${CAB_BRIDGE:-$PWD/build/aarch64/bridge_aarch64}"

if [ $# -eq 0 ]; then
    set -- 1 4 8 16
fi
for n in "$@"; do
    echo "== N=$n =="
    "$HOST" "$FRONTEND" "$n" || echo "measure-cost: N=$n run failed" >&2
done
