/* SPDX-License-Identifier: LGPL-3.0-or-later
 * clap-arm64-bridge -- run aarch64 VST2 plug-ins on a foreign-arch host.
 *
 * End-to-end test: run the aarch64 test plug-in through the qemu-user
 * bridge and check it against the same plug-in loaded directly
 * (x86_64). Usage:
 *
 *   test_host QEMU SYSROOT BRIDGE_BIN PLUGIN_AARCH64 [PLUGIN_X86_64] [SHM_PATH]
 *
 * With SHM_PATH the polling transport is exercised (named shared file,
 * both sides spin) instead of the default memfd + futex transport.
 * With CAB_SHM_ADDR_FILE set (plus CAB_RAM_BASE, the guest RAM
 * physical base), the RAM-backed transport is exercised: the guest
 * writes its shared block's physical address to that file and the
 * host maps the block inside the guest-RAM backing file (SHM_PATH) --
 * see tests/ram-test.sh. With CAB_VM_LAUNCH set (space-separated
 * command, double quotes group arguments with spaces, e.g.
 * qemu-system-aarch64 ... -append "console=ttyAMA0 ..."), that command
 * is exec'd instead of the qemu-user exec and PLUGIN_AARCH64 is the
 * in-guest path; the native reference check is skipped. Used by
 * tests/vm-test.sh and tests/ram-test.sh. */
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#ifndef _WIN32
#include <dlfcn.h>
#endif
#include <string>
#include <vector>

#include "bridge_instance.h"
#include "vst2_abi.h"

static int failures = 0;

static void check(bool ok, const char* msg)
{
    printf("%s %s\n", ok ? "PASS" : "FAIL", msg);
    if (!ok) failures++;
}

#ifndef _WIN32
/* The same test plug-in loaded in-process, as the reference. */
struct DirectPlugin {
    void* lib = nullptr;
    Vst2Effect* e = nullptr;

    static intptr_t hostCb(Vst2Effect*, int32_t opcode, int32_t, intptr_t, void*, float)
    {
        switch (opcode) {
        case VST2_HOST_VERSION: return VST2_HOST_VERSION_2_4;
        case VST2_HOST_GET_SAMPLE_RATE: return 48000;
        case VST2_HOST_GET_BLOCK_SIZE: return 256;
        default: return 0;
        }
    }

    bool load(const char* path)
    {
        lib = dlopen(path, RTLD_NOW | RTLD_LOCAL);
        if (!lib) return false;
        Vst2EntryPoint entry = (Vst2EntryPoint)dlsym(lib, "VSTPluginMain");
        if (!entry) return false;
        e = entry(hostCb);
        if (!e || e->magic != VST2_MAGIC) return false;
        e->dispatcher(e, VST2_OP_OPEN, 0, 0, nullptr, 0.0f);
        e->dispatcher(e, VST2_OP_SET_SAMPLE_RATE, 0, 0, nullptr, 48000.0f);
        e->dispatcher(e, VST2_OP_SET_BLOCK_SIZE, 0, 256, nullptr, 0.0f);
        e->dispatcher(e, VST2_OP_MAINS_CHANGED, 0, 1, nullptr, 0.0f);
        e->dispatcher(e, VST2_OP_START_PROCESS, 0, 0, nullptr, 0.0f);
        return true;
    }

    ~DirectPlugin()
    {
        if (e) e->dispatcher(e, VST2_OP_CLOSE, 0, 0, nullptr, 0.0f);
        if (lib) dlclose(lib);
    }
};
#endif

int main(int argc, char** argv)
{
    if (argc < 5) {
        fprintf(stderr, "usage: test_host QEMU SYSROOT BRIDGE_BIN PLUGIN_AARCH64 [PLUGIN_X86_64] [SHM_PATH]\n");
        return 2;
    }

    /* argv[5] is the native reference plug-in (POSIX only), argv[6] the
     * optional polling-transport shared file (see the header comment). */
#ifndef _WIN32
    const char* refPlugin = nullptr;
#endif
    const char* shmPath = nullptr;
    if (argc >= 6) {
#ifndef _WIN32
        refPlugin = argv[5];
#endif
        if (argc >= 7)
            shmPath = argv[6];
    }
    std::vector<std::string> launchCmd;
    if (const char* vm = getenv("CAB_VM_LAUNCH")) {
        /* Split on spaces; double quotes group spaces into one argument
         * (the quotes are stripped) -- enough for kernel cmdlines and
         * plain paths. */
        std::string s(vm), cur;
        bool inQuote = false;
        for (size_t i = 0; i < s.size(); i++) {
            char c = s[i];
            if (c == '"') {
                inQuote = !inQuote;
                continue;
            }
            if (c == ' ' && !inQuote) {
                if (!cur.empty()) {
                    launchCmd.push_back(cur);
                    cur.clear();
                }
                continue;
            }
            cur += c;
        }
        if (!cur.empty())
            launchCmd.push_back(cur);
#ifndef _WIN32
        if (!launchCmd.empty())
            refPlugin = nullptr;
#endif
    }
    uint64_t ramBase = 0;
    std::string shmAddrFile;
    if (const char* off = getenv("CAB_RAM_BASE"))
        ramBase = strtoull(off, nullptr, 0);
    if (const char* f = getenv("CAB_SHM_ADDR_FILE"))
        shmAddrFile = f;
    uint16_t wakePort = 0, readyPort = 0;
    if (const char* p = getenv("CAB_WAKE_PORT"))
        wakePort = (uint16_t)atoi(p);
    if (const char* p = getenv("CAB_READY_PORT"))
        readyPort = (uint16_t)atoi(p);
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
    cab::BridgeInstance bridge(argv[1], argv[2], argv[3], shmPath ? shmPath : "",
                               launchCmd, ramBase, shmAddrFile, wakePort, readyPort,
                               sandboxDir);
    cab::BridgeInfo info;
    check(bridge.open(argv[4], info), "bridge opens the aarch64 plug-in");
    if (!bridge.isOpen())
        return 1;
    check(info.numParams == 1, "numParams == 1");
    check(info.numInputs == 2 && info.numOutputs == 2, "2 inputs / 2 outputs");
    check(info.name == "CAB Test Gain", "effect name round trip");
    check(bridge.paramText(0, 0) == "Gain", "parameter name round trip");

    bridge.setRateAndBlock(48000.0f, 256);
    bridge.setMains(true);
    bridge.setParam(0, 0.5f);
    check(std::fabs(bridge.getParam(0) - 0.5f) < 1e-6f, "set/get parameter round trip");

    const int frames = 256;
    std::vector<float> inL(frames), inR(frames), outL(frames, -1.0f), outR(frames, -1.0f);
    for (int i = 0; i < frames; i++) {
        inL[i] = (float)i / (float)frames;
        inR[i] = 0.25f;
    }
    const float* inputs[2] = { inL.data(), inR.data() };
    float* outputs[2] = { outL.data(), outR.data() };
    cab::MidiEvent ev { 0, { 0x90, 60, 100, 0 } };
    bridge.process(inputs, outputs, frames, &ev, 1, true, 16.0, true, 120.0, 16.0 * 60.0 / 120.0);

    bool audioOk = true;
    for (int i = 0; i < frames; i++) {
        /* !(fabs(x) <= eps) also rejects NaN output. */
        if (!(std::fabs(outL[i] - inL[i] * 0.5f) <= 1e-6f)) audioOk = false;
        if (!(std::fabs(outR[i] - inR[i] * 0.5f) <= 1e-6f)) audioOk = false;
    }
    check(audioOk, "audio through the bridge is input * gain");

    std::vector<uint8_t> state;
    check(bridge.getState(state) == 0 && state.size() == 4, "getState returns the 4-byte chunk");
    bridge.setParam(0, 0.25f);
    check(bridge.setState(state.data(), state.size()), "setState accepted");
    check(std::fabs(bridge.getParam(0) - 0.5f) < 1e-6f, "state restore brings the parameter back");

#ifndef _WIN32
    if (refPlugin) {
        DirectPlugin ref;
        check(ref.load(refPlugin), "native reference plug-in loads");
        if (ref.e) {
            ref.e->setParameter(ref.e, 0, 0.5f);
            std::vector<float> rL(frames), rR(frames);
            float* rOuts[2] = { rL.data(), rR.data() };
            float* inCopy[2] = { inL.data(), inR.data() };
            ref.e->processReplacing(ref.e, inCopy, rOuts, frames);
            bool same = true;
            for (int i = 0; i < frames; i++)
                if (rL[i] != outL[i] || rR[i] != outR[i]) same = false;
            check(same, "bridged output matches the native build bit for bit");
        }
    }
#endif

    /* ---- protocol v3 ---- */
    check(info.flags == (uint32_t)VST2_FLAG_CAN_REPLACING, "OPEN flags word round trip");
    std::string istr;
    int32_t iint = 0;
    check(bridge.infoString(0, istr) && istr == "CAB Test Gain", "INFO_STRING effect name");
    check(bridge.infoString(1, istr) && istr == "clap-arm64-bridge", "INFO_STRING vendor");
    check(bridge.infoString(2, istr) && istr == "Test Gain", "INFO_STRING product");
    /* Distinct value per selector: swapped selectors must fail. */
    check(bridge.infoInt(0, iint) && iint == 1234, "INFO_INT vendor version");
    check(bridge.infoInt(1, iint) && iint == 1, "INFO_INT category");
    check(bridge.infoInt(2, iint) && iint == 42, "INFO_INT effect version");
    check(bridge.infoInt(3, iint) && iint == VST2_HOST_VERSION_2_4, "INFO_INT VST version");

    /* Chunk index semantics: 0 = bank (4 bytes), 1 = program (8). */
    std::vector<uint8_t> bank, prog;
    check(bridge.getState(bank, 0) == 0 && bank.size() == 4, "GET_STATE bank chunk (i0=0)");
    check(bridge.getState(prog, 1) == 0 && prog.size() == 8 &&
          memcmp(prog.data() + 4, "PRG1", 4) == 0, "GET_STATE program chunk (i0=1)");
    /* Stale-i0 regression: GET_PARAM with a non-zero index leaves
     * i0 = 1; the next GET_STATE must still write i0 = 0 explicitly
     * (a stale 1 would return the 8-byte program chunk). */
    bridge.getParam(1);
    std::vector<uint8_t> again;
    check(bridge.getState(again) == 0 && again.size() == 4, "GET_STATE default index after GET_PARAM");

    check(bridge.programName(0) == "Init", "PROGRAM_NAME indexed");
    /* Op 5 returns 0 while writing a real name: the empty-buffer
     * fallback must not replace it. */
    check(bridge.programName(-1) == "Current", "PROGRAM_NAME current: real name kept (return 0)");
    /* An indexed query the plug-in leaves empty gets the fallback. */
    check(bridge.programName(5) == "Program 6", "PROGRAM_NAME indexed: empty-buffer fallback");

    float parsedValue = 0.0f;
    check(bridge.setParamText(0, "0.75", &parsedValue) == 1 &&
          std::fabs(parsedValue - 0.75f) < 1e-6f &&
          std::fabs(bridge.getParam(0) - 0.75f) < 1e-6f,
          "SET_PARAM_TEXT sets the parameter");
    /* The NULL-pointer support query is answered by the guest without
     * calling the plug-in (forwarding NULL would crash it here:
     * strtod(NULL)). */
    check(bridge.setParamText(0, "", nullptr, true) == 1,
          "SET_PARAM_TEXT NULL query answered guest-side");
    /* Forwarding "" instead of answering would set the parameter to
     * strtod("") = 0; the value must be untouched. */
    check(std::fabs(bridge.getParam(0) - 0.75f) < 1e-6f,
          "SET_PARAM_TEXT NULL query leaves the value untouched");
    /* Raw return carried through; the name round-trips; the guest
     * clamps to 24 bytes incl NUL before op 4. */
    check(bridge.setProgramName("MyProg") == 1, "SET_PROGRAM_NAME raw return");
    check(bridge.programName(-1) == "MyProg", "SET_PROGRAM_NAME round trip");
    check(bridge.setProgramName("ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789") == 1,
          "SET_PROGRAM_NAME long name accepted");
    check(bridge.programName(-1) == "ABCDEFGHIJKLMNOPQRSTUVW",
          "SET_PROGRAM_NAME clamped to 23 chars + NUL");

    if (getenv("CAB_TEST_AUTOMATE") || getenv("CAB_TEST_RING_FLOOD")) {
        BridgeRingEntry ring[BRIDGE_RING_MAX];
        /* The one process call above ran with the ring test armed.
         * Every host-initiated set in between echoed automation from
         * the plug-in, which the guest must have suppressed -- any
         * leak shows up here as extra entries. */
        uint32_t n = bridge.takeRingEntries(ring, BRIDGE_RING_MAX);
        if (getenv("CAB_TEST_RING_FLOOD")) {
            check(n == BRIDGE_RING_MAX, "ring flood: capped at BRIDGE_RING_MAX");
            check((bridge.takeHostRequests() & BRIDGE_REQ_PARAMS_RESCAN_VALUES) != 0,
                  "ring flood: overflow sets the values-rescan bit");
        } else {
            bool seq = n == 3;
            if (seq) {
                seq = (ring[0].indexAndKind >> BRIDGE_RING_KIND_SHIFT) == BRIDGE_RING_BEGIN_EDIT &&
                      (ring[1].indexAndKind >> BRIDGE_RING_KIND_SHIFT) == BRIDGE_RING_AUTOMATE &&
                      (ring[2].indexAndKind >> BRIDGE_RING_KIND_SHIFT) == BRIDGE_RING_END_EDIT;
                for (uint32_t k = 0; k < n; k++)
                    if ((ring[k].indexAndKind & 0x00ffffffu) != 0) seq = false;
            }
            check(seq, "ring: begin-edit + automate (coalesced) + end-edit in order");
            check(n == 3 && std::fabs(ring[1].value - 0.5f) < 1e-6f,
                  "ring: automate carries the value");
        }
        /* Explicit suppression checks: each host-initiated set must
         * produce zero ring entries (the plug-in echoes automate --
         * and begin/end gestures for setChunk -- from every one). */
        bridge.setParam(0, 0.9f);
        check(bridge.takeRingEntries(ring, BRIDGE_RING_MAX) == 0,
              "suppressAutomate: setParam echoes nothing");
        float pv = 0.0f;
        bridge.setParamText(0, "0.3", &pv);
        check(bridge.takeRingEntries(ring, BRIDGE_RING_MAX) == 0,
              "suppressAutomate: setParamText echoes nothing");
        bridge.setState(bank.data(), bank.size());
        check(bridge.takeRingEntries(ring, BRIDGE_RING_MAX) == 0,
              "suppressAutomate: setState echoes nothing (incl. gestures)");
        bridge.setProgram(0);
        check(bridge.takeRingEntries(ring, BRIDGE_RING_MAX) == 0,
              "suppressAutomate: setProgram echoes nothing");
        /* Plug-in-initiated automation still flows afterwards. */
        bridge.process(inputs, outputs, frames, &ev, 1, true, 16.0, true, 120.0, 8.0);
        n = bridge.takeRingEntries(ring, BRIDGE_RING_MAX);
        check(getenv("CAB_TEST_RING_FLOOD") ? n == BRIDGE_RING_MAX : n == 3,
              "ring: plug-in-initiated automation flows after suppressed sets");
        /* Host-side overflow: pending entries across replies fill the
         * fixed buffer; the transport drops the excess and sets the
         * rescan bit. With 3 entries per reply the guest never
         * overflows, so the bit can only come from the host branch
         * (the flood run cannot attribute the bit either way). */
        if (!getenv("CAB_TEST_RING_FLOOD")) {
            bridge.takeRingEntries(ring, BRIDGE_RING_MAX); /* drain */
            bridge.takeHostRequests();
            for (int i = 0; i < 22; i++)
                bridge.process(inputs, outputs, frames, &ev, 1, true, 16.0, true, 120.0, 8.0);
            n = bridge.takeRingEntries(ring, BRIDGE_RING_MAX);
            check(n == BRIDGE_RING_MAX, "ring: host-side overflow caps pending at BRIDGE_RING_MAX");
            check((bridge.takeHostRequests() & BRIDGE_REQ_PARAMS_RESCAN_VALUES) != 0,
                  "ring: host-side overflow sets the values-rescan bit");
        }
    }

    if (getenv("CAB_TEST_TIMEINFO")) {
        /* Direct time-info fields must reach the plug-in's
         * audioMasterGetTime (the display text reports them). */
        cab::TimeInfo ti;
        ti.samplePos = 12345.0;
        ti.samplePosDirect = true;
        ti.barStartBeats = 16.0;
        ti.barStartValid = true;
        ti.tsigNum = 3;
        ti.tsigDenom = 4;
        bridge.process(inputs, outputs, frames, &ev, 1, true, 16.0, true, 120.0, 8.0, &ti);
        std::string disp = bridge.paramText(0, 2);
        check(disp.find("pos=12345.0") != std::string::npos,
              "TIMEINFO: direct sample position reaches the plug-in");
        check(disp.find("bar=16.0") != std::string::npos,
              "TIMEINFO: bar start reaches the plug-in");
        check(disp.find("tsig=3/4") != std::string::npos,
              "TIMEINFO: time signature reaches the plug-in");
        /* Without the fields the v2 behavior applies: seconds-derived
         * position (8 s at 48 kHz), fixed 4/4, no bar start. */
        bridge.process(inputs, outputs, frames, &ev, 1, true, 16.0, true, 120.0, 8.0);
        disp = bridge.paramText(0, 2);
        check(disp.find("pos=384000.0") != std::string::npos,
              "TIMEINFO: without the fields the position is seconds-derived");
        check(disp.find("bar=0.0") != std::string::npos &&
              disp.find("tsig=4/4") != std::string::npos,
              "TIMEINFO: without the fields 4/4 and no bar start apply");
    }

    bridge.setMains(false);
    bridge.close();

    if (failures) {
        printf("RESULT: %d FAILURES\n", failures);
        return 1;
    }
    printf("RESULT: ALL PASS\n");
    return 0;
}
