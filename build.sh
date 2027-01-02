#!/usr/bin/env bash
# SPDX-License-Identifier: LGPL-3.0-or-later
# clap-arm64-bridge -- run aarch64 and armv7 VST2/CLAP plug-ins on a
# foreign-arch host.
#
# Usage:
#   ./build.sh          auto: inside podman (Debian bookworm) when the local
#                       aarch64 sysroot is missing, else locally
#   ./build.sh local    build with the machine's own compilers
#   ./build.sh podman   build inside a debian:bookworm podman container
#   ./build.sh windows  cross-build the Windows front-end + test harness (MinGW)
#   ./build.sh macos    cross-build the macOS front-end bundle (zig, universal2)
#   ./build.sh wintest  run the Windows transport test under Wine (after windows)
#   ./build.sh test     run the end-to-end tests (after a build)
#   ./build.sh real     test with real Open MPC plug-ins (network, cached)
#   ./build.sh validate run clap-validator when available
set -euo pipefail
cd "$(dirname "$0")"

CXX="${CXX:-g++}"
CC="${CC:-gcc}"
AARCH64_CC="${AARCH64_CC:-aarch64-linux-gnu-gcc}"
ARMV7_CC="${ARMV7_CC:-arm-linux-gnueabihf-gcc}"
QEMU="${CAB_QEMU:-qemu-aarch64}"
QEMU_ARM="${CAB_QEMU_ARM:-qemu-arm}"
# The aarch64 library prefix qemu-user runs the bridge against. Prefer the
# sysroot exported from the build container (build/aarch64-sysroot), so the
# tests run the same libraries the binaries were built against.
if [ -z "${CAB_SYSROOT:-}" ]; then
    if [ -e "$PWD/build/aarch64-sysroot/lib/ld-linux-aarch64.so.1" ]; then
        SYSROOT="$PWD/build/aarch64-sysroot"
    else
        SYSROOT=/usr/aarch64-linux-gnu
    fi
else
    SYSROOT="$CAB_SYSROOT"
fi
# Same for the armv7 (armhf) side.
if [ -z "${CAB_SYSROOT_ARM:-}" ]; then
    if [ -e "$PWD/build/armv7-sysroot/lib/ld-linux-armhf.so.3" ]; then
        SYSROOT_ARM="$PWD/build/armv7-sysroot"
    else
        SYSROOT_ARM=/usr/arm-linux-gnueabihf
    fi
else
    SYSROOT_ARM="$CAB_SYSROOT_ARM"
fi

build_local() {
    mkdir -p build/aarch64 build/x86_64
    echo "== aarch64 side (runs under qemu-user) =="
    "$AARCH64_CC" -O2 -Wall -Wextra -Iinclude -Isrc/bridge -Ivendor/clap/include \
        -o build/aarch64/bridge_aarch64 \
        src/bridge/bridge_main.c src/bridge/bridge_clap.c -ldl -lpthread
    "$AARCH64_CC" -O2 -Wall -Wextra -fPIC -shared -Iinclude -o build/aarch64/test_gain.so tests/test_plugin.c
    "$AARCH64_CC" -O2 -Wall -Wextra -fPIC -shared -Ivendor/clap/include \
        -o build/aarch64/test_gain.clap tests/clap_test_plugin.c
    "$AARCH64_CC" -O2 -Wall -Wextra -Iinclude -o build/aarch64/layout_dump tests/layout_dump.c
    "$AARCH64_CC" -O2 -Wall -Wextra -Iinclude -o build/aarch64/fake_guest tests/fake_guest.c
    if command -v "$ARMV7_CC" >/dev/null; then
        echo "== armv7 side (runs under qemu-arm) =="
        mkdir -p build/armv7
        "$ARMV7_CC" -O2 -Wall -Wextra -Iinclude -Isrc/bridge -Ivendor/clap/include \
            -o build/armv7/bridge_armv7 \
            src/bridge/bridge_main.c src/bridge/bridge_clap.c -ldl -lpthread
        "$ARMV7_CC" -O2 -Wall -Wextra -fPIC -shared -Iinclude -o build/armv7/test_gain.so tests/test_plugin.c
        "$ARMV7_CC" -O2 -Wall -Wextra -fPIC -shared -Ivendor/clap/include \
            -o build/armv7/test_gain.clap tests/clap_test_plugin.c
        "$ARMV7_CC" -O2 -Wall -Wextra -Iinclude -o build/armv7/layout_dump tests/layout_dump.c
    else
        echo "== armv7 side skipped ($ARMV7_CC not found) =="
        # Drop stale armv7 binaries: packaging must never ship a bridge
        # built from older sources next to a fresh front-end.
        rm -rf build/armv7
    fi
    echo "== x86_64 side (native) =="
    "$CC" -O2 -Wall -Wextra -fPIC -shared -Iinclude -o build/x86_64/test_gain.so tests/test_plugin.c
    "$CC" -O2 -Wall -Wextra -Iinclude -o build/x86_64/layout_dump tests/layout_dump.c
    "$CXX" -O2 -Wall -Wextra -std=c++17 -Iinclude -Isrc/host \
        -o build/x86_64/test_host tests/test_host.cpp src/host/bridge_instance.cpp -ldl
    "$CXX" -O2 -Wall -Wextra -std=c++17 -Iinclude -Isrc/host -Ivendor/clap/include \
        -o build/x86_64/test_host_clap tests/test_host_clap.cpp src/host/bridge_instance.cpp -ldl
    "$CXX" -O2 -Wall -Wextra -std=c++17 -fPIC -shared -fvisibility=hidden -Iinclude -Isrc/host -Ivendor/clap/include \
        -o build/x86_64/clap-arm64-bridge.clap src/host/clap_entry.cpp src/host/bridge_core.cpp src/host/bridge_instance.cpp -ldl -lpthread
    "$CXX" -O2 -Wall -Wextra -std=c++17 -fPIC -shared -fvisibility=hidden -Iinclude -Isrc/host \
        -o build/x86_64/cab-vst2.so src/host/vst2_entry.cpp src/host/bridge_core.cpp src/host/bridge_instance.cpp -ldl -lpthread
    "$CXX" -O2 -Wall -Wextra -std=c++17 -Iinclude -Isrc/host \
        -o build/x86_64/vst2_host_test tests/vst2_host_test.cpp -ldl
    "$CXX" -O2 -Wall -Wextra -std=c++17 -Ivendor/clap/include \
        -o build/x86_64/clap_host_test tests/clap_host_test.cpp -ldl
    "$CXX" -O2 -Wall -Wextra -std=c++17 -Ivendor/clap/include \
        -o build/x86_64/clap_frontend_clap_test tests/clap_frontend_clap_test.cpp -ldl
    "$CXX" -O2 -Wall -Wextra -std=c++17 -Ivendor/clap/include \
        -o build/x86_64/state_tool tests/state_tool.cpp -ldl
    "$CXX" -O2 -Wall -Wextra -std=c++17 -Ivendor/clap/include \
        -o build/x86_64/multi_instance_test tests/multi_instance_test.cpp -ldl
    "$CXX" -O2 -Wall -Wextra -std=c++17 -Iinclude -Isrc/host \
        -o build/x86_64/mismatch_test tests/mismatch_test.cpp src/host/bridge_instance.cpp -ldl
    "$CXX" -O2 -Wall -Wextra -std=c++17 -Isrc/host \
        -o build/x86_64/sha256_test tests/sha256_test.cpp
    "$CC" -O2 -Wall -Wextra \
        -o build/x86_64/sandbox_probe tests/sandbox_probe.c
    # The .clap looks for bridge_aarch64 next to itself by default.
    cp build/aarch64/bridge_aarch64 build/x86_64/bridge_aarch64
    [ ! -f build/armv7/bridge_armv7 ] || cp build/armv7/bridge_armv7 build/x86_64/bridge_armv7
    echo "== protocol layout check (x86_64 vs aarch64) =="
    ./build/x86_64/layout_dump > build/layout_x86_64.txt
    "$QEMU" -L "$SYSROOT" ./build/aarch64/layout_dump > build/layout_aarch64.txt
    diff build/layout_x86_64.txt build/layout_aarch64.txt \
        && echo "layout identical on both architectures"
    if [ -f build/armv7/layout_dump ]; then
        echo "== protocol layout check (x86_64 vs armv7) =="
        "$QEMU_ARM" -L "$SYSROOT_ARM" ./build/armv7/layout_dump > build/layout_armv7.txt
        diff build/layout_x86_64.txt build/layout_armv7.txt \
            && echo "layout identical on armv7 too"
    fi
}

check_version_consistency() {
    # The version lives in several places; fail the build when they drift.
    local v_pkg v
    v_pkg=$(sed -n 's/^VERSION=//p' packaging/build-packages.sh)
    for v in \
        "$(sed -n 's/#define BRIDGE_VERSION "\(.*\)"/\1/p' src/host/clap_entry.cpp)" \
        "$(grep -o '"[0-9][0-9.]*"' src/bridge/bridge_clap.c | head -1 | tr -d '"')" \
        "$(sed -n 's/^Version: *//p' packaging/clap-arm64-bridge.spec)" \
        "$(sed -n 's/^Version: *//p' packaging/deb/control)" \
        "$(sed -n 's/.*"clap-arm64-bridge \([0-9.]*\)".*/\1/p' packaging/cab-manager.1 | head -1)" \
        "$(sed -n 's/.*"clap-arm64-bridge \([0-9.]*\)".*/\1/p' packaging/clap-arm64-bridge.7 | head -1)"; do
        [ "$v" = "$v_pkg" ] || { echo "FAIL: version mismatch: '$v' != '$v_pkg'" >&2; exit 1; }
    done
    echo "== version consistency: $v_pkg in all places =="
}

run_tests() {
    check_version_consistency
    local BRIDGE_VERSION
    BRIDGE_VERSION=$(sed -n 's/^VERSION=//p' packaging/build-packages.sh)
    export CAB_QEMU="$QEMU" CAB_SYSROOT="$SYSROOT"
    export CAB_PLUGIN="$PWD/build/aarch64/test_gain.so"
    export CAB_BRIDGE="$PWD/build/aarch64/bridge_aarch64"
    echo "== bridge end-to-end test =="
    ./build/x86_64/test_host "$QEMU" "$SYSROOT" "$PWD/build/aarch64/bridge_aarch64" \
        "$PWD/build/aarch64/test_gain.so" "$PWD/build/x86_64/test_gain.so"
    echo "== bridge end-to-end test (polling transport) =="
    rm -f build/poll-shm.bin
    ./build/x86_64/test_host "$QEMU" "$SYSROOT" "$PWD/build/aarch64/bridge_aarch64" \
        "$PWD/build/aarch64/test_gain.so" "$PWD/build/x86_64/test_gain.so" \
        "$PWD/build/poll-shm.bin"
    echo "== bridge end-to-end test (polling transport, guest->host ring) =="
    rm -f build/poll-shm.bin
    CAB_TEST_AUTOMATE=1 ./build/x86_64/test_host "$QEMU" "$SYSROOT" "$PWD/build/aarch64/bridge_aarch64" \
        "$PWD/build/aarch64/test_gain.so" "$PWD/build/x86_64/test_gain.so" \
        "$PWD/build/poll-shm.bin"
    echo "== bridge end-to-end test (guest->host ring) =="
    CAB_TEST_AUTOMATE=1 ./build/x86_64/test_host "$QEMU" "$SYSROOT" \
        "$PWD/build/aarch64/bridge_aarch64" \
        "$PWD/build/aarch64/test_gain.so" "$PWD/build/x86_64/test_gain.so"
    echo "== bridge end-to-end test (ring overflow -> rescan) =="
    CAB_TEST_RING_FLOOD=1 ./build/x86_64/test_host "$QEMU" "$SYSROOT" \
        "$PWD/build/aarch64/bridge_aarch64" \
        "$PWD/build/aarch64/test_gain.so" "$PWD/build/x86_64/test_gain.so"
    echo "== bridge end-to-end test (direct time-info fields) =="
    CAB_TEST_TIMEINFO=1 ./build/x86_64/test_host "$QEMU" "$SYSROOT" \
        "$PWD/build/aarch64/bridge_aarch64" \
        "$PWD/build/aarch64/test_gain.so" "$PWD/build/x86_64/test_gain.so"
    echo "== protocol mismatch marker (guest + host side) =="
    ./build/x86_64/mismatch_test "$QEMU" "$SYSROOT" "$PWD/build/aarch64/bridge_aarch64" \
        "$PWD/build/aarch64/fake_guest"
    echo "== front-end protocol-mismatch handling =="
    if CAB_BRIDGE="$PWD/build/aarch64/fake_guest" \
        ./build/x86_64/clap_host_test ./build/x86_64/clap-arm64-bridge.clap \
        > /dev/null 2>/tmp/cab-mismatch-fe.log; then
        echo "FAIL: front-end opened a foreign-generation guest" >&2; exit 1
    fi
    grep -q "bridge protocol mismatch (guest 34414243, host 33414243)" /tmp/cab-mismatch-fe.log \
        || { echo "FAIL: front-end mismatch message missing" >&2; cat /tmp/cab-mismatch-fe.log >&2; exit 1; }
    echo "== CLAP front-end test =="
    ./build/x86_64/clap_host_test ./build/x86_64/clap-arm64-bridge.clap
    echo "== CLAP front-end test (plug-in automation -> out_events) =="
    CAB_TEST_AUTOMATE=1 ./build/x86_64/clap_host_test ./build/x86_64/clap-arm64-bridge.clap
    echo "== VST2 wrapper test =="
    local vtmp
    vtmp=$(mktemp -d)
    cp build/x86_64/cab-vst2.so "$vtmp/CAB-Test-Gain.so"
    cat > "$vtmp/CAB-Test-Gain.so.conf" <<EOF
plugin = $PWD/build/aarch64/test_gain.so
bridge = $PWD/build/aarch64/bridge_aarch64
sysroot = $SYSROOT
uid = 43414247
name = CAB Test Gain
vendor = clap-arm64-bridge
product = Test Gain
effect_name = CAB Test Gain
vendor_version = 1234
effect_version = 42
vst_version = 2400
category = 1
flags = 10
ins = 2
outs = 2
params = 1
programs = 1
delay = 0
param_defaults = 0000803f
meta_version = 1
EOF
    ./build/x86_64/vst2_host_test "$vtmp/CAB-Test-Gain.so"
    rm -rf "$vtmp"
    echo "== state transfer round trip =="
    ./build/x86_64/state_tool ./build/x86_64/clap-arm64-bridge.clap roundtrip
    echo "== write confinement (Landlock sandbox) =="
    tests/sandbox-test.sh
    echo "== bridge end-to-end test (CLAP guest) =="
    ./build/x86_64/test_host_clap "$QEMU" "$SYSROOT" "$PWD/build/aarch64/bridge_aarch64" \
        "$PWD/build/aarch64/test_gain.clap"
    echo "== bridge end-to-end test (CLAP guest, polling transport) =="
    rm -f build/poll-shm-clap.bin
    ./build/x86_64/test_host_clap "$QEMU" "$SYSROOT" "$PWD/build/aarch64/bridge_aarch64" \
        "$PWD/build/aarch64/test_gain.clap" - "$PWD/build/poll-shm-clap.bin"
    echo "== CLAP front-end test (CLAP guest) =="
    env -u CAB_TYPE -u CAB_DESCRIPTION \
        CAB_PLUGIN="$PWD/build/aarch64/test_gain.clap" \
        CAB_CLAP_ID="dev.clap-arm64-bridge.test-clap" \
        CAB_NAME="Test Gain" \
        CAB_BRIDGE_VERSION="$BRIDGE_VERSION" \
        ./build/x86_64/clap_frontend_clap_test ./build/x86_64/clap-arm64-bridge.clap
    echo "== CLAP front-end test (description: guest's own beats kind) =="
    env \
        CAB_PLUGIN="$PWD/build/aarch64/test_gain.clap" \
        CAB_CLAP_ID="dev.clap-arm64-bridge.test-clap" \
        CAB_NAME="Test Gain" \
        CAB_TYPE="instrument" \
        CAB_DESCRIPTION="Two oscillators and a gain" \
        CAB_BRIDGE_VERSION="$BRIDGE_VERSION" \
        ./build/x86_64/clap_frontend_clap_test ./build/x86_64/clap-arm64-bridge.clap
    echo "== CLAP front-end test (description: kind fallback) =="
    env -u CAB_DESCRIPTION \
        CAB_PLUGIN="$PWD/build/aarch64/test_gain.clap" \
        CAB_CLAP_ID="dev.clap-arm64-bridge.test-clap" \
        CAB_NAME="Test Gain" \
        CAB_TYPE="instrument" \
        CAB_BRIDGE_VERSION="$BRIDGE_VERSION" \
        ./build/x86_64/clap_frontend_clap_test ./build/x86_64/clap-arm64-bridge.clap
    echo "== guest --describe (VST2 + CLAP fixtures) =="
    desc_tmp=$(mktemp -d)
    "$QEMU" -L "$SYSROOT" "$PWD/build/aarch64/bridge_aarch64" --describe \
        "$PWD/build/aarch64/test_gain.so" > "$desc_tmp/vst2.txt"
    "$QEMU" -L "$SYSROOT" "$PWD/build/aarch64/bridge_aarch64" --describe \
        "$PWD/build/aarch64/test_gain.clap" > "$desc_tmp/clap.txt"
    # Record grammar: begin/end markers, format once, metadata keys.
    for pat in "^--cab-describe-begin v1$" "^--cab-describe-end$" "^format: vst2$" \
               "^uid: 43414247$" "^vendor_version: 1234$" "^effect_version: 42$" \
               "^vst_version: 2400$" "^category: 1$" "^flags: 00000010$" \
               "^ins: 2$" "^outs: 2$" "^params: 1$" "^programs: 1$" \
               "^chunk_bank: 4$" "^chunk_program: 8$" \
               "^param_defaults: 0000803f$" "^meta_version: 1$"; do
        grep -q "$pat" "$desc_tmp/vst2.txt" \
            || { echo "FAIL: --describe VST2 missing '$pat'" >&2; cat "$desc_tmp/vst2.txt" >&2; rm -rf "$desc_tmp"; exit 1; }
    done
    grep "^description: Test Gain$" "$desc_tmp/vst2.txt" > /dev/null \
        || { echo "FAIL: --describe VST2 description line" >&2; rm -rf "$desc_tmp"; exit 1; }
    for pat in "^--cab-describe-begin v1$" "^--cab-describe-end$" "^format: clap$" \
               "^id: dev.clap-arm64-bridge.test-clap$" "^feature: audio-effect$" \
               "^feature: stereo$"; do
        grep -q "$pat" "$desc_tmp/clap.txt" \
            || { echo "FAIL: --describe CLAP missing '$pat'" >&2; cat "$desc_tmp/clap.txt" >&2; rm -rf "$desc_tmp"; exit 1; }
    done
    grep "^description: Test plug-in for the CLAP guest mode$" "$desc_tmp/clap.txt" > /dev/null \
        || { echo "FAIL: --describe CLAP description line" >&2; rm -rf "$desc_tmp"; exit 1; }
    # Escaping: '#', backslash, bytes >= 0x80 and a newline come out as \xHH.
    CAB_TEST_DESCRIBE_ESCAPE=1 "$QEMU" -L "$SYSROOT" "$PWD/build/aarch64/bridge_aarch64" \
        --describe "$PWD/build/aarch64/test_gain.so" > "$desc_tmp/esc.txt"
    grep -qF 'product: a\x23b\x5cc\xc3\xa9\x0a' "$desc_tmp/esc.txt" \
        || { echo "FAIL: --describe escaping" >&2; cat "$desc_tmp/esc.txt" >&2; rm -rf "$desc_tmp"; exit 1; }
    rm -rf "$desc_tmp"
    echo "== CLAP front-end test (config file driven) =="
    cfgdir=$(mktemp -d)
    cp ./build/x86_64/clap-arm64-bridge.clap "$cfgdir/wrapper.clap"
    cat > "$cfgdir/wrapper.clap.conf" <<EOF
plugin = $PWD/build/aarch64/test_gain.clap
bridge = $PWD/build/aarch64/bridge_aarch64
sysroot = $SYSROOT
qemu = $QEMU
clap_id = dev.clap-arm64-bridge.test-clap
name = Config Driven
type = instrument
description = Own text from config
EOF
    env -u CAB_PLUGIN -u CAB_QEMU -u CAB_SYSROOT -u CAB_BRIDGE -u CAB_UID \
        -u CAB_ID -u CAB_NAME -u CAB_RUNTIME -u CAB_CLAP_ID -u CAB_TYPE \
        -u CAB_DESCRIPTION -u CAB_BRIDGE_VERSION \
        ./build/x86_64/clap_host_test "$cfgdir/wrapper.clap" smoke \
        | grep -q "description=\[arm64\] Own text from config" \
        || { echo "FAIL: config-file-driven description" >&2; rm -rf "$cfgdir"; exit 1; }
    rm -rf "$cfgdir"
    echo "== state transfer round trip (CLAP guest) =="
    CAB_PLUGIN="$PWD/build/aarch64/test_gain.clap" \
        ./build/x86_64/state_tool ./build/x86_64/clap-arm64-bridge.clap roundtrip
    echo "== SHA-256 self-test (front-end staleness check) =="
    ./build/x86_64/sha256_test
    [ "$(./build/x86_64/sha256_test build/aarch64/bridge_aarch64)" = \
      "$(sha256sum build/aarch64/bridge_aarch64 | cut -d' ' -f1)" ] \
        || { echo "FAIL: sha256 file hash differs from sha256sum" >&2; exit 1; }
    if [ "$(uname -s)" = "Linux" ]; then
        echo "== load-time runtime staleness check =="
        tests/runtime-autorefresh-test.sh
        echo "== macOS DMG creation (libdmg-hfsplus, skips without tools) =="
        tests/macos-dmg-test.sh
    fi
    if [ -x build/armv7/bridge_armv7 ] && command -v "$QEMU_ARM" >/dev/null; then
        echo "== armv7 bridge end-to-end test (qemu-arm) =="
        ./build/x86_64/test_host "$QEMU_ARM" "$SYSROOT_ARM" "$PWD/build/armv7/bridge_armv7" \
            "$PWD/build/armv7/test_gain.so" "$PWD/build/x86_64/test_gain.so"
        echo "== armv7 bridge end-to-end test (polling transport) =="
        rm -f build/poll-shm-armv7.bin
        ./build/x86_64/test_host "$QEMU_ARM" "$SYSROOT_ARM" "$PWD/build/armv7/bridge_armv7" \
            "$PWD/build/armv7/test_gain.so" "$PWD/build/x86_64/test_gain.so" \
            "$PWD/build/poll-shm-armv7.bin"
        echo "== armv7 bridge end-to-end test (CLAP guest, qemu-arm) =="
        ./build/x86_64/test_host_clap "$QEMU_ARM" "$SYSROOT_ARM" "$PWD/build/armv7/bridge_armv7" \
            "$PWD/build/armv7/test_gain.clap"
        echo "== armv7 guest --describe (VST2 + CLAP fixtures) =="
        "$QEMU_ARM" -L "$SYSROOT_ARM" "$PWD/build/armv7/bridge_armv7" --describe \
            "$PWD/build/armv7/test_gain.so" \
            | grep "^description: Test Gain$" > /dev/null \
            || { echo "FAIL: armv7 --describe VST2 description line" >&2; exit 1; }
        "$QEMU_ARM" -L "$SYSROOT_ARM" "$PWD/build/armv7/bridge_armv7" --describe \
            "$PWD/build/armv7/test_gain.clap" \
            | grep "^description: Test plug-in for the CLAP guest mode$" > /dev/null \
            || { echo "FAIL: armv7 --describe CLAP description line" >&2; exit 1; }
        echo "== armv7 CLAP front-end test (config file driven) =="
        cfgdir=$(mktemp -d)
        cp ./build/x86_64/clap-arm64-bridge.clap "$cfgdir/wrapper.clap"
        cp ./build/armv7/bridge_armv7 "$cfgdir/bridge_armv7"
        cat > "$cfgdir/wrapper.clap.conf" <<EOF
plugin = $PWD/build/armv7/test_gain.clap
bridge = $cfgdir/bridge_armv7
sysroot = $SYSROOT_ARM
qemu = $QEMU_ARM
clap_id = dev.clap-arm64-bridge.test-clap
name = Config Driven
type = instrument
description = Own text from config
EOF
        env -u CAB_PLUGIN -u CAB_QEMU -u CAB_SYSROOT -u CAB_BRIDGE -u CAB_UID \
            -u CAB_ID -u CAB_NAME -u CAB_RUNTIME -u CAB_CLAP_ID -u CAB_TYPE \
            -u CAB_DESCRIPTION -u CAB_BRIDGE_VERSION -u CAB_ARCH \
            ./build/x86_64/clap_host_test "$cfgdir/wrapper.clap" smoke \
            | grep -q "description=\[arm32\] Own text from config" \
            || { echo "FAIL: armv7 config-file-driven description" >&2; rm -rf "$cfgdir"; exit 1; }
        # The explicit arch key wins over ELF detection: an aarch64
        # payload with arch = armv7 still gets the [arm32] marker.
        cat > "$cfgdir/wrapper.clap.conf" <<EOF
plugin = $PWD/build/aarch64/test_gain.clap
bridge = $PWD/build/aarch64/bridge_aarch64
sysroot = $SYSROOT
qemu = $QEMU
arch = armv7
clap_id = dev.clap-arm64-bridge.test-clap
name = Config Driven
description = Explicit arch key
EOF
        env -u CAB_PLUGIN -u CAB_QEMU -u CAB_SYSROOT -u CAB_BRIDGE -u CAB_UID \
            -u CAB_ID -u CAB_NAME -u CAB_RUNTIME -u CAB_CLAP_ID -u CAB_TYPE \
            -u CAB_DESCRIPTION -u CAB_BRIDGE_VERSION -u CAB_ARCH \
            ./build/x86_64/clap_host_test "$cfgdir/wrapper.clap" smoke \
            | grep -q "description=\[arm32\] Explicit arch key" \
            || { echo "FAIL: explicit arch key precedence" >&2; rm -rf "$cfgdir"; exit 1; }
        rm -rf "$cfgdir"
    else
        echo "== armv7 tests skipped (no build/armv7/bridge_armv7 or qemu-arm) =="
    fi
}

build_manager() {
    # Single-file executable CLI (python zipapp): build/cab-manager
    command -v python3 >/dev/null || { echo "python3 needed for the manager" >&2; exit 1; }
    mkdir -p build
    local tmp
    tmp=$(mktemp -d)
    cp tools/cab_manager.py "$tmp/__main__.py"
    python3 -m zipapp "$tmp" -o build/cab-manager -p "/usr/bin/env python3"
    rm -rf "$tmp"
    chmod +x build/cab-manager
    echo "built build/cab-manager (single-file CLI: search / info / install / update / list / remove)"
}

# MinGW cross-build of the Windows side: the front-end (a plain DLL named
# .clap, the CLAP convention on Windows) and the win-test harness. Static
# libgcc/libstdc++ so nothing but Windows system DLLs is needed at runtime.
build_windows() {
    local mx="x86_64-w64-mingw32-g++"
    command -v "$mx" >/dev/null || { echo "windows: $mx (MinGW) not found" >&2; exit 1; }
    mkdir -p build/windows
    echo "== windows side (MinGW cross-build) =="
    "$mx" -O2 -Wall -Wextra -std=c++17 -static -static-libgcc -static-libstdc++ -fvisibility=hidden \
        -Iinclude -Isrc/host -Ivendor/clap/include -shared \
        -o build/windows/clap-arm64-bridge.clap \
        src/host/clap_entry.cpp src/host/bridge_core.cpp src/host/bridge_instance.cpp -lws2_32
    "$mx" -O2 -Wall -Wextra -std=c++17 -static -static-libgcc -static-libstdc++ \
        -Iinclude -Isrc/host \
        -o build/windows/win-test.exe tests/test_host.cpp src/host/bridge_instance.cpp -lws2_32
    "$mx" -O2 -Wall -Wextra -std=c++17 -static -static-libgcc -static-libstdc++ \
        -Iinclude -Isrc/host -Ivendor/clap/include \
        -o build/windows/test_host_clap.exe tests/test_host_clap.cpp src/host/bridge_instance.cpp -lws2_32
    x86_64-w64-mingw32-gcc -O2 -Wall -Wextra -Iinclude \
        -o build/windows/layout_dump.exe tests/layout_dump.c
    # The protocol struct must lay out identically on Windows too; run the
    # MinGW layout dump under Wine and diff against the native one.
    if command -v wine >/dev/null && [ -f build/layout_x86_64.txt ]; then
        wine ./build/windows/layout_dump.exe 2>/dev/null | tr -d '\r' > build/layout_windows.txt
        [ -s build/layout_windows.txt ] \
            || { echo "windows: layout dump under wine produced no output" >&2; exit 1; }
        diff build/layout_x86_64.txt build/layout_windows.txt \
            && echo "layout identical on Windows (MinGW)"
    else
        echo "windows: layout diff skipped (needs wine and a prior ./build.sh local)"
    fi
}

# zig cross-build of the macOS side: the front-end as a universal2
# (x86_64 + arm64) Mach-O inside a .clap bundle (Contents/MacOS binary +
# Contents/Info.plist, the structure strict hosts require), plus a
# universal2 clap_host_test for smoke tests. Needs zig and llvm-lipo.
# Override: ZIG, LIPO, MACOS_VERSION.
build_macos() {
    local zig="${ZIG:-zig}" lipo="${LIPO:-llvm-lipo}"
    local version="${MACOS_VERSION:-$(sed -n 's/^VERSION=//p' packaging/build-packages.sh)}"
    [ -n "$version" ] || { echo "macos: cannot read VERSION" >&2; exit 1; }
    command -v "$zig" >/dev/null || { echo "macos: zig not found" >&2; exit 1; }
    command -v "$lipo" >/dev/null || { echo "macos: llvm-lipo not found (LLVM)" >&2; exit 1; }
    local out=build/macos
    rm -rf "$out"
    mkdir -p "$out"
    echo "== macOS side (zig cross-build, universal2) =="
    # Persistent zig caches inside gitignored build/: a fresh mktemp
    # cache forced a cold libc++ rebuild on every run. The default
    # ~/.cache/zig paths would embed the builder's home in symbol
    # tables; the in-tree location cannot leak either, because the
    # link-time strip below removes the symbol table (verified: no
    # builder strings in the artifacts).
    export ZIG_LOCAL_CACHE_DIR="$PWD/build/.zig-cache/local"
    export ZIG_GLOBAL_CACHE_DIR="$PWD/build/.zig-cache/global"
    local slice
    for slice in x86_64-macos aarch64-macos; do
        # -Wl,-s strips at link time: the symbol table (embedding
        # builder paths) is gone before zig ad-hoc signs the arm64
        # slice, so the signature covers the final bytes. Stripping
        # after lipo would invalidate that signature.
        "$zig" c++ -target "$slice" -O2 -Wall -Wextra -std=c++17 -fPIC -dynamiclib -fvisibility=hidden -Wl,-s \
            -Iinclude -Isrc/host -Ivendor/clap/include \
            -o "$out/front-$slice.dylib" \
            src/host/clap_entry.cpp src/host/bridge_core.cpp src/host/bridge_instance.cpp
        "$zig" c++ -target "$slice" -O2 -Wall -Wextra -std=c++17 -Wl,-s \
            -Ivendor/clap/include \
            -o "$out/clap_host_test-$slice" tests/clap_host_test.cpp
    done
    local bundle="$out/clap-arm64-bridge.clap"
    mkdir -p "$bundle/Contents/MacOS" "$bundle/Contents/Resources"
    "$lipo" -create "$out/front-x86_64-macos.dylib" "$out/front-aarch64-macos.dylib" \
        -output "$bundle/Contents/MacOS/clap-arm64-bridge"
    "$lipo" -create "$out/clap_host_test-x86_64-macos" "$out/clap_host_test-aarch64-macos" \
        -output "$out/clap_host_test"
    rm -f "$out"/front-*.dylib "$out"/clap_host_test-*
    cat > "$bundle/Contents/Info.plist" <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>CFBundleExecutable</key>
    <string>clap-arm64-bridge</string>
    <key>CFBundleIdentifier</key>
    <string>dev.clap-arm64-bridge</string>
    <key>CFBundleName</key>
    <string>clap-arm64-bridge</string>
    <key>CFBundlePackageType</key>
    <string>BNDL</string>
    <key>CFBundleShortVersionString</key>
    <string>$version</string>
    <key>CFBundleVersion</key>
    <string>$version</string>
</dict>
</plist>
EOF
    "$lipo" -info "$bundle/Contents/MacOS/clap-arm64-bridge"
    echo "built $bundle (universal2) and $out/clap_host_test"
}

# The exported sysroot is a runtime prefix (qemu-user -L, guest images,
# packages), not a build toolchain: keep the ELF loader and the
# versioned shared libraries, drop headers, user-space binaries,
# static libraries, dev symlinks and build-time-only runtimes.
# Idempotent; safe to re-run on an already-trimmed sysroot.
# Usage: trim_sysroot <dir>
trim_sysroot() {
    local s="$1"
    [ -d "$s/lib" ] || return 0
    rm -rf "$s/bin" "$s/include"
    find "$s/lib" -maxdepth 1 -name '*.a' -delete
    find "$s/lib" -maxdepth 1 -name '*.o' -delete
    # Unversioned libNAME.so dev symlinks (runtime sonames are
    # versioned; real unversioned files like libmemusage.so stay).
    find "$s/lib" -maxdepth 1 -type l -name '*.so' -delete
    # Linker scripts (ASCII text, build-time only).
    for f in "$s/lib"/*.so; do
        [ -f "$f" ] && [ ! -L "$f" ] && head -c 2 "$f" | grep -q '/\*' && rm -f "$f"
    done
    rm -f "$s/lib"/libasan.so* "$s/lib"/libtsan.so* "$s/lib"/libubsan.so* \
          "$s/lib"/libhwasan.so* "$s/lib"/liblsan.so* "$s/lib"/libitm.so*
    # libgomp stays: an execution-time OpenMP runtime some plug-ins may need.
}

build_podman() {
    podman build -t localhost/clap-arm64-bridge-build -f Containerfile .
    podman run --rm -v "$PWD":/src:Z -w /src localhost/clap-arm64-bridge-build ./build.sh local
    # Export the sysroots so ./build.sh test can run the bridged
    # binaries on the host against the same libraries they were built with.
    podman run --rm -v "$PWD":/src:Z -w /src localhost/clap-arm64-bridge-build \
        bash -c 'rm -rf build/aarch64-sysroot && cp -r /usr/aarch64-linux-gnu build/aarch64-sysroot'
    trim_sysroot "$PWD/build/aarch64-sysroot"
    podman run --rm -v "$PWD":/src:Z -w /src localhost/clap-arm64-bridge-build \
        bash -c 'rm -rf build/armv7-sysroot && cp -r /usr/arm-linux-gnueabihf build/armv7-sysroot'
    trim_sysroot "$PWD/build/armv7-sysroot"
}

case "${1:-auto}" in
    local)  build_local ;;
    podman) build_podman ;;
    manager) build_manager ;;
    windows) build_windows ;;
    macos)   build_macos ;;
    wintest) tests/win-test.sh "${@:2}" ;;
    test)   run_tests ;;
    real)   tests/real-plugins.sh "${@:2}" ;;
    validate)
        [ -x build/x86_64/clap-arm64-bridge.clap ] || build_local
        tests/validate.sh "${@:2}"
        ;;
    auto)
        if [ -e "$SYSROOT/lib/ld-linux-aarch64.so.1" ] && command -v "$AARCH64_CC" >/dev/null; then
            build_local
        elif command -v podman >/dev/null; then
            build_podman
        else
            build_local
        fi
        ;;
    *)
        echo "usage: $0 [local|podman|manager|windows|macos|wintest|test|real|validate|auto]" >&2
        exit 2
        ;;
esac
