/* SPDX-License-Identifier: LGPL-3.0-or-later
 * clap-arm64-bridge -- run aarch64 VST2 and CLAP plug-ins on a foreign-arch host.
 *
 * Bridge end-to-end test for the CLAP guest mode: drives
 * tests/clap_test_plugin.c (aarch64) through BridgeInstance, the same
 * way test_host.cpp drives the VST2 test plug-in.
 *
 * usage: test_host_clap QEMU SYSROOT BRIDGE_BIN PLUGIN_AARCH64 [REF_PLUGIN] [SHM_PATH]
 * The argument layout mirrors test_host.cpp so the VM test scripts can
 * invoke both the same way; REF_PLUGIN is accepted but unused (there is
 * no native x86_64 CLAP reference build). SHM_PATH selects the polling
 * transport (a named file both sides map). The VM transports are
 * selected through the same CAB_VM_LAUNCH / CAB_RAM_BASE /
 * CAB_SHM_ADDR_FILE / CAB_WAKE_PORT / CAB_READY_PORT env vars. */
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include <clap/events.h>
#include <clap/ext/note-ports.h>
#include <clap/ext/params.h>

#include "bridge_instance.h"
#include "bridge_protocol.h"

static int failures = 0;

#define CHECK(cond, msg) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL: %s (line %d)\n", msg, __LINE__); \
        failures++; \
    } \
} while (0)

/* Mirrors the state blob layout of tests/clap_test_plugin.c. */
struct TestState {
    double gain;
    uint32_t mode;
    int32_t lastKey;
    double lastVelocity;
    uint32_t noteOns;
};

static bool parseState(const std::vector<uint8_t>& blob, TestState& out)
{
    static const uint8_t magic[8] = { 'C', 'A', 'B', 'T', 'E', 'S', 'T', 1 };
    if (blob.size() != 40 || memcmp(blob.data(), magic, 8) != 0)
        return false;
    uint32_t version;
    memcpy(&version, blob.data() + 8, 4);
    if (version != 1)
        return false;
    memcpy(&out.gain, blob.data() + 12, 8);
    memcpy(&out.mode, blob.data() + 20, 4);
    memcpy(&out.lastKey, blob.data() + 24, 4);
    memcpy(&out.lastVelocity, blob.data() + 28, 8);
    memcpy(&out.noteOns, blob.data() + 36, 4);
    return true;
}

int main(int argc, char** argv)
{
    if (argc < 5) {
        fprintf(stderr, "usage: %s QEMU SYSROOT BRIDGE_BIN PLUGIN_AARCH64 [REF_PLUGIN] [SHM_PATH]\n",
                argv[0]);
        return 2;
    }
    /* argv[5] is the (unused) reference plug-in slot, argv[6] the shared
     * file -- same positions as test_host.cpp. */
    std::string shmPath = argc > 6 ? argv[6] : "";
    std::vector<std::string> launchCmd;
    const char* vmLaunch = getenv("CAB_VM_LAUNCH");
    if (vmLaunch && *vmLaunch) {
        /* Space-split; quotes group, like test_host.cpp. */
        std::string cur;
        bool inQuote = false;
        for (const char* c = vmLaunch; ; c++) {
            if (*c == '"') { inQuote = !inQuote; continue; }
            if (!*c || (!inQuote && *c == ' ')) {
                if (!cur.empty()) { launchCmd.push_back(cur); cur.clear(); }
                if (!*c) break;
                continue;
            }
            cur += *c;
        }
    }
    uint64_t ramBase = 0;
    std::string shmAddrFile;
    if (const char* rb = getenv("CAB_RAM_BASE")) ramBase = strtoull(rb, nullptr, 0);
    if (const char* af = getenv("CAB_SHM_ADDR_FILE")) shmAddrFile = af;
    uint16_t wakePort = 0, readyPort = 0;
    if (const char* wp = getenv("CAB_WAKE_PORT")) wakePort = (uint16_t)atoi(wp);
    if (const char* rp = getenv("CAB_READY_PORT")) readyPort = (uint16_t)atoi(rp);

    /* qemu-user mode (no launchCmd): confine the child's writes to the
     * plug-in's own payload directory (Landlock, pre-exec). VM mode
     * ignores the directory (the 9p share is the write boundary) and
     * argv[4] is an in-guest path there. */
    std::string sandboxDir;
    if (launchCmd.empty()) {
        std::string p = argv[4];
        size_t slash = p.find_last_of("\\/");
        sandboxDir = slash == std::string::npos ? "."
                     : slash == 0 ? p.substr(0, 1) : p.substr(0, slash);
    }
    cab::BridgeInstance bridge(argv[1], argv[2], argv[3], shmPath, launchCmd,
                               ramBase, shmAddrFile, wakePort, readyPort,
                               sandboxDir);
    cab::BridgeInfo info;
    if (!bridge.open(argv[4], info)) {
        fprintf(stderr, "FAIL: open(%s)\n", argv[4]);
        return 1;
    }
    CHECK(info.format == BRIDGE_FORMAT_CLAP, "format is CLAP");
    CHECK(info.numParams == 2, "numParams == 2");
    CHECK(info.numInputs == 2 && info.numOutputs == 2, "2in/2out");
    CHECK(info.numPrograms == 0, "no programs in CLAP mode");
    CHECK(info.name == "CAB Test CLAP", "plug-in name");
    CHECK(bridge.pluginId() == "dev.clap-arm64-bridge.test-clap", "plug-in id");

    /* Parameters: real ids, ranges, flags, text conversion. */
    CHECK(bridge.clapParamCount() == 2, "clapParamCount == 2");
    cab::ClapParamInfo pi;
    CHECK(bridge.clapParamInfo(0, pi), "param info 0");
    CHECK(pi.id == 100 && pi.name == "Gain", "param 0 id/name");
    CHECK(pi.minValue == 0.0 && pi.maxValue == 1.0 && pi.defaultValue == 1.0, "param 0 range");
    CHECK(bridge.clapParamInfo(1, pi), "param info 1");
    CHECK(pi.id == 101 && pi.name == "Mode", "param 1 id/name");
    CHECK(pi.maxValue == 2.0 && (pi.flags & CLAP_PARAM_IS_STEPPED), "param 1 stepped");
    double v = 0.0;
    CHECK(bridge.clapParamGet(100, v) && v == 1.0, "gain default 1.0");
    CHECK(bridge.clapParamSet(100, 0.5), "set gain 0.5");
    CHECK(bridge.clapParamGet(100, v) && v == 0.5, "gain read back 0.5");
    CHECK(bridge.clapParamValueToText(101, 1.0) == "Half", "mode value_to_text");
    CHECK(bridge.clapParamTextToValue(101, "Full", v) && v == 2.0, "mode text_to_value");
    /* text_to_value is a pure conversion; applying goes through a set. */
    CHECK(bridge.clapParamSet(101, 2.0), "set mode 2 via flush");
    CHECK(bridge.clapParamGet(101, v) && v == 2.0, "mode applied via flush");
    CHECK(!bridge.clapParamTextToValue(101, "Bogus", v), "bogus mode text rejected");

    /* Note ports mirrored from the guest. */
    CHECK(bridge.notePortCount(true) == 1, "one note input");
    CHECK(bridge.notePortCount(false) == 0, "no note outputs");
    cab::NotePortInfo np;
    CHECK(bridge.notePortInfo(0, true, np), "note port info");
    CHECK((np.supportedDialects & CLAP_NOTE_DIALECT_CLAP) &&
          (np.supportedDialects & CLAP_NOTE_DIALECT_MIDI), "note dialects");

    /* Lifecycle + processing. */
    CHECK(bridge.activate(48000.0, 32, 512), "activate");
    CHECK(bridge.startProcess(), "start_process");
    CHECK(bridge.latency() == 32, "latency 32");
    CHECK(bridge.tailSize() == 64, "tail 64");

    const int32_t frames = 256;
    std::vector<float> inBuf[2], outBuf[2];
    for (int c = 0; c < 2; c++) {
        inBuf[c].resize(frames);
        outBuf[c].resize(frames, -1.0f);
        for (int32_t i = 0; i < frames; i++)
            inBuf[c][i] = 0.25f * (float)(c + 1);
    }
    const float* inPtrs[2] = { inBuf[0].data(), inBuf[1].data() };
    float* outPtrs[2] = { outBuf[0].data(), outBuf[1].data() };

    BridgeClapEvent evs[2];
    memset(evs, 0, sizeof evs);
    /* Note-on: key 64, velocity 0.5, note_id 7 -- must survive intact. */
    evs[0].time = 0;
    evs[0].type = CLAP_EVENT_NOTE_ON;
    evs[0].note_id = 7;
    evs[0].channel = 0;
    evs[0].key = 64;
    evs[0].value = 0.5;
    /* Param event: gain 0.25, delivered sample-accurately in-band. */
    evs[1].time = 0;
    evs[1].type = CLAP_EVENT_PARAM_VALUE;
    evs[1].param_id = 100;
    evs[1].value = 0.25;
    bridge.processClap(inPtrs, outPtrs, frames, evs, 2, true, 4.0, true, 120.0, 2.0);

    bool audioOk = true;
    for (int c = 0; c < 2; c++)
        for (int32_t i = 0; i < frames; i++)
            if (std::fabs(outBuf[c][i] - inBuf[c][i] * 0.25f) > 1e-6f)
                audioOk = false;
    CHECK(audioOk, "process output == input * 0.25 (param event applied)");
    CHECK(bridge.isOpen(), "bridge alive after process");

    /* The note-on must have reached the plug-in: verified through the
     * state blob (lastKey/lastVelocity/noteOns). */
    std::vector<uint8_t> state;
    CHECK(bridge.getState(state) == 0, "getState");
    TestState ts {};
    CHECK(parseState(state, ts), "state blob parses");
    CHECK(ts.lastKey == 64, "note key reached the plug-in");
    CHECK(std::fabs(ts.lastVelocity - 0.5) < 1e-9, "note velocity survived as double");
    CHECK(ts.noteOns == 1, "note-on counted");
    CHECK(std::fabs(ts.gain - 0.25) < 1e-9, "gain in state");
    CHECK(ts.mode == 2, "mode in state");

    /* State round trip: change values, load the saved blob back. */
    CHECK(bridge.clapParamSet(100, 0.75), "set gain 0.75");
    CHECK(bridge.setState(state.data(), state.size()), "setState");
    CHECK(bridge.clapParamGet(100, v) && std::fabs(v - 0.25) < 1e-9, "state restore gain");
    CHECK(bridge.clapParamGet(101, v) && v == 2.0, "state restore mode");

    CHECK(bridge.reset(), "reset");
    CHECK(bridge.stopProcess(), "stop_process");
    CHECK(bridge.deactivate(), "deactivate");
    bridge.close();

    if (failures) {
        fprintf(stderr, "RESULT: %d FAILURES\n", failures);
        return 1;
    }
    printf("RESULT: ALL PASS (CLAP guest%s)\n", shmPath.empty() ? "" : ", polling transport");
    return 0;
}
