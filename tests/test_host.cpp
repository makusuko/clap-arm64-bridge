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

    bridge.setMains(false);
    bridge.close();

    if (failures) {
        printf("RESULT: %d FAILURES\n", failures);
        return 1;
    }
    printf("RESULT: ALL PASS\n");
    return 0;
}
