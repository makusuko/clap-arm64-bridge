/* SPDX-License-Identifier: LGPL-3.0-or-later
 * clap-arm64-bridge -- run aarch64 and armv7 VST2/CLAP plug-ins on a
 * foreign-arch host.
 *
 * A minimal VST2 host that loads the VST2 wrapper (.so), scans it the way
 * a DAW does, starts the bridged plug-in and processes audio through it.
 * The bridged plug-in is configured through the wrapper's <name>.so.conf
 * or the CAB_* environment variables. Usage:
 *
 *   vst2_host_test WRAPPER.so [smoke]
 *
 * smoke: only generic checks (real plug-ins); without it the test-gain
 * plug-in's values are checked (tests/test_plugin.c: one "Gain"
 * parameter, 2 in / 2 out, gain applied to the input, 4-byte bank
 * chunk). With install-time metadata in the config file (meta_version =
 * 1) the lazy-start rules are checked too: no guest process before the
 * first live opcode, setParameter queue-only, processReplacing before
 * start outputs silence. Linux only (counts child processes in /proc). */
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <dlfcn.h>
#include <fstream>
#include <map>
#include <string>
#include <unistd.h>
#include <vector>

#include "vst2_abi.h"

static int failures = 0;

static void check(bool ok, const char* msg)
{
    printf("%s %s\n", ok ? "PASS" : "FAIL", msg);
    if (!ok) failures++;
}

/* ---- config file (mirrors the wrapper's parsing: '#' comments, trim) ---- */

static std::string trimConf(const std::string& s)
{
    const size_t b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos)
        return "";
    const size_t e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1);
}

static std::map<std::string, std::string> readConf(const std::string& path)
{
    std::map<std::string, std::string> kv;
    std::ifstream f(path);
    std::string line;
    while (std::getline(f, line)) {
        const size_t hash = line.find('#');
        if (hash != std::string::npos)
            line.resize(hash);
        const size_t eq = line.find('=');
        if (eq == std::string::npos)
            continue;
        kv[trimConf(line.substr(0, eq))] = trimConf(line.substr(eq + 1));
    }
    return kv;
}

static std::string confGet(const std::map<std::string, std::string>& kv, const char* k)
{
    auto it = kv.find(k);
    return it == kv.end() ? std::string() : it->second;
}

/* The wrapper starts lazily only with complete metadata. */
static bool confComplete(const std::map<std::string, std::string>& kv)
{
    for (const char* k : { "uid", "flags", "ins", "outs", "params", "programs" })
        if (confGet(kv, k).empty())
            return false;
    return confGet(kv, "meta_version") == "1";
}

static bool decodeDefault0(const std::string& hex, float& out)
{
    if (hex.size() < 8)
        return false;
    uint32_t bits = (uint32_t)strtoul(hex.substr(0, 8).c_str(), nullptr, 16);
    /* Little-endian bytes in the blob. */
    bits = ((bits & 0xffu) << 24) | ((bits & 0xff00u) << 8) |
           ((bits >> 8) & 0xff00u) | (bits >> 24);
    memcpy(&out, &bits, 4);
    return true;
}

static std::string fileBase(const std::string& path)
{
    size_t slash = path.find_last_of('/');
    std::string base = slash == std::string::npos ? path : path.substr(slash + 1);
    if (base.size() > 3 && base.compare(base.size() - 3, 3, ".so") == 0)
        base.resize(base.size() - 3);
    return base;
}

/* ---- guest process observation ---- */

/* Live (non-zombie) child processes of this process: the bridge child
 * (qemu-user or qemu-system) is forked from the wrapper. */
static int liveChildren()
{
    int count = 0;
    DIR* d = opendir("/proc");
    if (!d)
        return -1;
    const long self = (long)getpid();
    while (dirent* ent = readdir(d)) {
        char* end = nullptr;
        long pid = strtol(ent->d_name, &end, 10);
        if (!end || *end || pid <= 0)
            continue;
        std::ifstream f(std::string("/proc/") + ent->d_name + "/stat");
        std::string stat;
        if (!std::getline(f, stat))
            continue;
        /* comm may contain spaces and parentheses: fields follow the
         * last ')'. */
        size_t rp = stat.rfind(')');
        if (rp == std::string::npos || rp + 4 >= stat.size())
            continue;
        char state = stat[rp + 2];
        long ppid = strtol(stat.c_str() + rp + 4, nullptr, 10);
        if (ppid == self && state != 'Z')
            count++;
    }
    closedir(d);
    return count;
}

static bool waitChildren(int want, int timeoutMs)
{
    for (int waited = 0;; waited += 50) {
        if (liveChildren() == want)
            return true;
        if (waited >= timeoutMs)
            return false;
        usleep(50 * 1000);
    }
}

/* ---- host side ---- */

static Vst2TimeInfo g_time;
static int g_automations = 0;

static intptr_t hostCallback(Vst2Effect*, int32_t opcode, int32_t index, intptr_t value,
                             void* ptr, float opt)
{
    (void)index;
    (void)value;
    (void)ptr;
    (void)opt;
    switch (opcode) {
    case VST2_HOST_VERSION:
        return VST2_HOST_VERSION_2_4;
    case VST2_HOST_GET_TIME:
        return (intptr_t)&g_time;
    case VST2_HOST_AUTOMATE:
        g_automations++;
        return 0;
    case VST2_HOST_IO_CHANGED:
        return 1;
    case VST2_HOST_GET_SAMPLE_RATE:
        return 48000;
    case VST2_HOST_GET_BLOCK_SIZE:
        return 512;
    default:
        return 0;
    }
}

static Vst2Effect* g_effect = nullptr;

static intptr_t dispatch(int32_t op, int32_t index = 0, intptr_t value = 0, void* ptr = nullptr,
                         float opt = 0.0f)
{
    return g_effect->dispatcher(g_effect, op, index, value, ptr, opt);
}

static std::string dispatchStr(int32_t op, int32_t index = 0, intptr_t* ret = nullptr)
{
    char buf[256];
    memset(buf, 0, sizeof buf);
    intptr_t r = dispatch(op, index, 0, buf);
    if (ret)
        *ret = r;
    buf[sizeof buf - 1] = 0;
    return buf;
}

static const char* const kCanDoRows[] = {
    "cabBridged", "receiveVstEvents", "receiveVstMidiEvent", "receiveVstMidiEvents",
    "receiveVstTimeInfo", "sendVstEvents", "sendVstMidiEvent", "sendVstMidiEvents",
    "midiProgramNames", "bypass", "offline", "noRealTime", "cabUnknownQuery",
};

static std::vector<intptr_t> canDoAll()
{
    std::vector<intptr_t> out;
    for (const char* q : kCanDoRows)
        out.push_back(dispatch(VST2_OP_CAN_DO, 0, 0, (void*)q));
    return out;
}

int main(int argc, char** argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: vst2_host_test WRAPPER.so [smoke]\n");
        return 2;
    }
    const bool smoke = argc > 2 && strcmp(argv[2], "smoke") == 0;
    const auto conf = readConf(std::string(argv[1]) + ".conf");
    const bool lazy = confComplete(conf);
    printf("     config: %s\n", conf.empty() ? "none (eager start)"
                                             : lazy ? "complete (lazy start)"
                                                    : "incomplete (eager start)");

    void* lib = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (!lib) {
        fprintf(stderr, "dlopen: %s\n", dlerror());
        return 1;
    }
    Vst2EntryPoint entry = (Vst2EntryPoint)dlsym(lib, "VSTPluginMain");
    if (!entry) {
        fprintf(stderr, "no VSTPluginMain symbol\n");
        return 1;
    }
    g_effect = entry(hostCallback);
    check(g_effect != nullptr, "VSTPluginMain returns an effect");
    if (!g_effect) return 1;

    /* ---- scan: static answers ---- */
    Vst2Effect* e = g_effect;
    check(e->magic == VST2_MAGIC, "effect magic");
    check(e->dispatcher && e->setParameter && e->getParameter && e->processReplacing,
          "callbacks present");
    check(e->processDoubleReplacing == nullptr, "processDoubleReplacing is NULL");
    check(e->processAccumulating != nullptr, "processAccumulating shim present");
    check((e->flags & VST2_FLAG_HAS_EDITOR) == 0, "HAS_EDITOR cleared");
    check((e->flags & VST2_FLAG_CAN_DOUBLE_REPLACING) == 0, "CAN_DOUBLE_REPLACING cleared");
    check((e->flags & VST2_FLAG_CAN_REPLACING) != 0, "CAN_REPLACING set");
    if (lazy) {
        check(liveChildren() == 0, "no guest process after VSTPluginMain (lazy start)");
        uint32_t uid = (uint32_t)strtoul(confGet(conf, "uid").c_str(), nullptr, 16);
        check((uint32_t)e->uniqueId == uid, "uniqueId from the config file");
        check(e->numParams == atoi(confGet(conf, "params").c_str()), "numParams from the config file");
        check(e->numInputs == atoi(confGet(conf, "ins").c_str()) &&
              e->numOutputs == atoi(confGet(conf, "outs").c_str()),
              "channel counts from the config file");
    }
    if (!smoke) {
        check(e->numParams == 1 && e->numInputs == 2 && e->numOutputs == 2,
              "test plug-in shape: 1 param, 2 in, 2 out");
        check((uint32_t)e->uniqueId == 0x43414247u, "test plug-in uniqueId 'CABG'");
    }
    printf("     uid=%08x params=%d ins=%d outs=%d programs=%d flags=%08x\n",
           (uint32_t)e->uniqueId, e->numParams, e->numInputs, e->numOutputs,
           e->numPrograms, (uint32_t)e->flags);

    const std::string name = dispatchStr(VST2_OP_GET_EFFECT_NAME);
    const std::string vendor = dispatchStr(VST2_OP_GET_VENDOR_STRING);
    const std::string product = dispatchStr(VST2_OP_GET_PRODUCT_STRING);
    printf("     name=%s vendor=%s product=%s\n", name.c_str(), vendor.c_str(), product.c_str());
    check(!name.empty(), "effect name is never empty");
    check(name.size() < 32 && vendor.size() < 64 && product.size() < 64,
          "strings within the clamp (32/64/64 bytes incl NUL)");
    const std::string marker = confGet(conf, "arch") == "armv7" ? "[arm32] " : "[arm64] ";
    check(product.compare(0, marker.size(), marker) == 0, "product string carries the arch marker");
    if (lazy) {
        std::string want = confGet(conf, "effect_name");
        if (want.empty()) want = confGet(conf, "name");
        if (want.empty()) want = fileBase(argv[1]);
        check(name == want.substr(0, 31), "effect name follows effect_name -> name -> basename");
        if (!confGet(conf, "vendor").empty())
            check(vendor == confGet(conf, "vendor"), "vendor from the config file");
        if (!confGet(conf, "product").empty())
            check(product == marker + confGet(conf, "product"), "product = marker + config product");
        if (!confGet(conf, "category").empty() && confGet(conf, "category") != "10")
            check(dispatch(VST2_OP_GET_PLUG_CATEGORY) == atoi(confGet(conf, "category").c_str()),
                  "category from the config file");
    }
    if (!smoke) {
        check(name == "CAB Test Gain" || lazy, "effect name of the test plug-in");
        check(dispatch(VST2_OP_GET_PLUG_CATEGORY) == 1, "test plug-in category 1 (effect)");
    }

    const std::vector<intptr_t> canDoBefore = canDoAll();
    check(canDoBefore[0] == 1, "canDo cabBridged = 1");
    bool binary = true;
    for (size_t i = 1; i < 5; i++)
        binary = binary && (canDoBefore[i] == 0 || canDoBefore[i] == 1);
    check(binary, "canDo receive* rows answer 1 or 0, never -1");
    bool zeros = true;
    for (size_t i = 5; i < sizeof kCanDoRows / sizeof kCanDoRows[0]; i++)
        zeros = zeros && canDoBefore[i] == 0;
    check(zeros, "canDo send*/midiProgramNames/bypass/unknown = 0");
    check(dispatch(VST2_OP_VENDOR_SPECIFIC) == 0, "effVendorSpecific answered 0");
    check(dispatch(VST2_OP_GET_PARAMETER_PROPERTIES, 0) == 0, "effGetParameterProperties unsupported");

    check(dispatch(VST2_OP_CAN_BE_AUTOMATED, -1) == 0, "canBeAutomated(-1) = 0");
    check(dispatch(VST2_OP_CAN_BE_AUTOMATED, e->numParams) == 0, "canBeAutomated(numParams) = 0");
    if (e->numParams > 0)
        check(dispatch(VST2_OP_CAN_BE_AUTOMATED, 0) == 1, "canBeAutomated(0) = 1");

    /* Canary around the pin struct: the wrapper must not write past
     * the 128-byte ABI struct (a larger memset would corrupt the
     * host's stack). */
    struct { VstPinProperties pin; uint8_t canary[64]; } pinBuf;
    memset(&pinBuf, 0xff, sizeof pinBuf);
    VstPinProperties& pin = pinBuf.pin;
    if (e->numInputs > 0)
        check(dispatch(VST2_OP_GET_INPUT_PROPERTIES, 0, 0, &pin) == 1 && (pin.flags & 1) &&
              pin.label[0] != 0, "input pin 0 properties");
    check(dispatch(VST2_OP_GET_INPUT_PROPERTIES, e->numInputs, 0, &pin) == 0, "input pin index bounds");
    if (e->numOutputs > 0)
        check(dispatch(VST2_OP_GET_OUTPUT_PROPERTIES, 0, 0, &pin) == 1 && (pin.flags & 1),
              "output pin 0 properties");
    check(dispatch(VST2_OP_GET_OUTPUT_PROPERTIES, e->numOutputs, 0, &pin) == 0, "output pin index bounds");
    if (e->numOutputs >= 2) {
        dispatch(VST2_OP_GET_OUTPUT_PROPERTIES, 1, 0, &pin);
        check((pin.flags & 2) != 0, "output pins 0/1 form a stereo pair");
    }
    {
        bool intact = true;
        for (size_t i = 0; i < sizeof pinBuf.canary; i++)
            intact = intact && pinBuf.canary[i] == 0xff;
        check(intact, "pin properties stay inside the 128-byte ABI struct");
    }
    check(dispatch(VST2_OP_GET_VST_VERSION) == VST2_HOST_VERSION_2_4,
          "effGetVstVersion answers 2400 (the wrapper's own version)");

    if (lazy && e->numParams > 0) {
        float def = 0.0f;
        if (decodeDefault0(confGet(conf, "param_defaults"), def))
            check(std::fabs(e->getParameter(e, 0) - def) < 1e-6f,
                  "getParameter before start returns the install-time default");
    }
    if (lazy)
        check(liveChildren() == 0, "static scan started no guest");

    /* ---- host setup: recorded, no start ---- */
    dispatch(VST2_OP_OPEN);
    dispatch(VST2_OP_SET_SAMPLE_RATE, 0, 0, nullptr, 48000.0f);
    dispatch(VST2_OP_SET_BLOCK_SIZE, 0, 512);
    if (lazy) {
        /* Mains-off before start only records (hosts suspend before
         * closing; starting the guest there would defeat the scan). */
        dispatch(VST2_OP_MAINS_CHANGED, 0, 0);
        check(liveChildren() == 0, "effMainsChanged(0) before start starts no guest");
        /* effSetProgram before start only records (JUCE initialises
         * with it during scans); effGetProgram answers the record. */
        if (e->numPrograms > 0) {
            dispatch(VST2_OP_SET_PROGRAM, 0, 0);
            check(liveChildren() == 0, "effSetProgram before start starts no guest");
            check(dispatch(VST2_OP_GET_PROGRAM) == 0,
                  "effGetProgram before start answers the recorded index");
        }
    }
    if (e->numParams > 0)
        e->setParameter(e, 0, 0.5f);

    const int frames = 256;
    std::vector<float> inL(frames), inR(frames), outL(frames), outR(frames);
    for (int i = 0; i < frames; i++) {
        inL[i] = (float)i / (float)frames;
        inR[i] = 0.25f;
    }
    float* ins[8] = { inL.data(), inR.data() };
    float* outs[8] = { outL.data(), outR.data() };
    std::vector<std::vector<float>> extraIn, extraOut;
    for (int c = 2; c < 8; c++) {
        extraIn.emplace_back(frames, 0.0f);
        extraOut.emplace_back(frames, 0.0f);
        ins[c] = extraIn.back().data();
        outs[c] = extraOut.back().data();
    }

    if (lazy) {
        if (e->numParams > 0)
            check(std::fabs(e->getParameter(e, 0) - 0.5f) < 1e-6f,
                  "setParameter before start updates the cache");
        std::fill(outL.begin(), outL.end(), 1.0f);
        std::fill(outR.begin(), outR.end(), 1.0f);
        e->processReplacing(e, ins, outs, frames);
        bool silent = true;
        for (int i = 0; i < frames; i++)
            silent = silent && outL[i] == 0.0f && outR[i] == 0.0f;
        check(silent, "processReplacing before start outputs silence");
        check(liveChildren() == 0, "open/rate/block/setParameter/process started no guest");
    }

    /* ---- start: a live opcode ---- */
    dispatch(VST2_OP_MAINS_CHANGED, 0, 1);
    check(liveChildren() > 0, "effMainsChanged(1) started the guest");
    dispatch(VST2_OP_START_PROCESS);
    check(canDoAll() == canDoBefore, "canDo answers identical before and after start");

    if (!smoke) {
        check(dispatchStr(VST2_OP_GET_PARAM_NAME, 0) == "Gain", "param name from the guest");
        check(dispatchStr(VST2_OP_GET_PARAM_DISPLAY, 0) == "0.50",
              "queued setParameter replayed at start (display 0.50)");
    }

    Vst2MidiEvent note;
    memset(&note, 0, sizeof note);
    note.type = VST2_MIDI_EVENT_TYPE;
    note.byteSize = sizeof note;
    note.data[0] = 0x90;
    note.data[1] = 60;
    note.data[2] = 100;
    Vst2Events evs;
    memset(&evs, 0, sizeof evs);
    evs.count = 1;
    evs.events[0] = &note;
    check(dispatch(VST2_OP_PROCESS_EVENTS, 0, 0, &evs) == 1, "effProcessEvents accepted");

    memset(&g_time, 0, sizeof g_time);
    g_time.sampleRate = 48000.0;
    g_time.samplePos = 48000.0;
    g_time.tempo = 120.0;
    g_time.ppqPos = 2.0;
    g_time.timeSigNumerator = 4;
    g_time.timeSigDenominator = 4;
    g_time.flags = VST2_TIME_PLAYING | VST2_TIME_TEMPO_VALID | VST2_TIME_PPQ_VALID |
                   VST2_TIME_TIMESIG_VALID;

    e->processReplacing(e, ins, outs, frames);
    if (!smoke) {
        bool ok = true;
        for (int i = 0; i < frames; i++) {
            if (!std::isfinite(outL[i]) || !std::isfinite(outR[i])) ok = false;
            if (std::fabs(outL[i] - inL[i] * 0.5f) > 1e-6f) ok = false;
            if (std::fabs(outR[i] - inR[i] * 0.5f) > 1e-6f) ok = false;
        }
        check(ok, "audio through the wrapper is input * 0.5");
    } else {
        bool finite = true;
        for (int i = 0; i < frames; i++)
            finite = finite && std::isfinite(outL[i]) && std::isfinite(outR[i]);
        check(finite, "processed audio is finite");
    }

    /* ---- parameter round trip ---- */
    if (e->numParams > 0) {
        e->setParameter(e, 0, 0.25f);
        check(std::fabs(e->getParameter(e, 0) - 0.25f) < 1e-6f, "getParameter returns the set value");
        e->processReplacing(e, ins, outs, frames);
        if (!smoke) {
            check(std::fabs(outR[0] - 0.25f * 0.25f) < 1e-6f,
                  "queued setParameter flushed before PROCESS");
            check(dispatch(VST2_OP_STRING_TO_PARAMETER, 0, 0, (void*)"0.75") != 0,
                  "effString2Parameter accepted");
            check(std::fabs(e->getParameter(e, 0) - 0.75f) < 1e-6f,
                  "effString2Parameter updates the cache");
            check(dispatch(VST2_OP_STRING_TO_PARAMETER, 0, 0, nullptr) == 1 &&
                  std::fabs(e->getParameter(e, 0) - 0.75f) < 1e-6f,
                  "effString2Parameter NULL query answers 1 and leaves the value");
        }
    }

    /* ---- program name round trip ---- */
    if (e->numPrograms > 0) {
        intptr_t r = 0;
        std::string indexed = dispatchStr(VST2_OP_GET_PROGRAM_NAME_INDEXED, 0, &r);
        check(r == 1 && !indexed.empty(), "indexed program name returns 1 with a name");
        if (!smoke)
            check(indexed == "Init", "indexed program name from the guest");
        check(dispatchStr(VST2_OP_GET_PROGRAM_NAME_INDEXED, e->numPrograms, &r).empty() && r == 0,
              "indexed program name bounds");
        dispatch(VST2_OP_SET_PROGRAM_NAME, 0, 0, (void*)"CAB Renamed");
        std::string current = dispatchStr(VST2_OP_GET_PROGRAM_NAME, 0, &r);
        if (!smoke)
            check(r == 1 && current == "CAB Renamed", "program name round trip");
        else
            printf("     program name after rename: %s\n", current.c_str());
        check(current.size() < 24, "program name within the 24-byte clamp");
    }

    /* ---- chunk and accumulating shim (test plug-in) ---- */
    if (!smoke) {
        void* chunk = nullptr;
        intptr_t size = dispatch(VST2_OP_GET_CHUNK, 0, 0, &chunk);
        float gain = 0.0f;
        if (size == 4 && chunk)
            memcpy(&gain, chunk, 4);
        check(size == 4 && std::fabs(gain - 0.75f) < 1e-6f, "bank chunk carries the gain");

        std::fill(outL.begin(), outL.end(), 1.0f);
        std::fill(outR.begin(), outR.end(), 1.0f);
        typedef void (*AccFn)(Vst2Effect*, float**, float**, int32_t);
        AccFn acc = reinterpret_cast<AccFn>(e->processAccumulating);
        acc(e, ins, outs, frames);
        bool ok = true;
        for (int i = 0; i < frames; i++)
            if (std::fabs(outL[i] - (1.0f + inL[i] * 0.75f)) > 1e-6f) ok = false;
        check(ok, "processAccumulating adds the processed block");
    }

    printf("     %d automation callbacks\n", g_automations);

    dispatch(VST2_OP_STOP_PROCESS);
    dispatch(VST2_OP_MAINS_CHANGED, 0, 0);
    check(dispatch(VST2_OP_CLOSE) == 1, "effClose");
    g_effect = nullptr;
    check(waitChildren(0, 5000), "effClose stopped the guest");
    dlclose(lib);

    if (failures) {
        printf("RESULT: %d FAILURES\n", failures);
        return 1;
    }
    printf("RESULT: ALL PASS\n");
    return 0;
}
