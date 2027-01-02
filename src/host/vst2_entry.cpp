/* SPDX-License-Identifier: LGPL-3.0-or-later
 * clap-arm64-bridge -- run aarch64 and armv7 VST2/CLAP plug-ins on a
 * foreign-arch host.
 *
 * The VST2 front-end: a native x86_64 VST2 plug-in (VSTPluginMain) that
 * hosts one aarch64 or armv7 VST2 plug-in in a qemu-user bridge process.
 * The DAW sees a native VST2 effect; the audio runs emulated on the other
 * side of the shared-memory protocol (bridge_protocol.h).
 *
 * Configuration: <wrapper>.so.conf next to this module (written by
 * cab-manager), the keys of cab::Settings plus the install-time metadata
 * of the guest (meta_version, vendor, product, vendor_version,
 * effect_version, vst_version, category, flags, ins, outs, params,
 * programs, delay, param_defaults, cando.<string>, effect_name). The
 * CAB_* environment variables override the Settings keys, as in the CLAP
 * front-end.
 *
 * Lazy start: VSTPluginMain fills the effect struct from the config file
 * and starts no guest, so a DAW plug-in scan costs no emulator launch.
 * The guest starts on the first opcode that needs live plug-in state
 * (see dispatch()). Without complete metadata (hand-rolled installs) the
 * guest starts eagerly in VSTPluginMain and the struct is filled live.
 *
 * Threads: dispatcher opcodes other than effProcessEvents are treated as
 * main-thread calls (the VST2 convention); processReplacing,
 * processAccumulating, effProcessEvents and setParameter may run on the
 * audio thread and never start the guest, never trace and never call
 * audioMasterIOChanged. Audio-thread observations are handed to the next
 * main-thread dispatcher call through atomic bit words. */
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#endif

#include "bridge_core.h"
#include "bridge_instance.h"
#include "bridge_protocol.h"
#include "vst2_abi.h"

#ifdef _WIN32
#define CAB_VST2_EXPORT extern "C" __declspec(dllexport)
#else
#define CAB_VST2_EXPORT extern "C" __attribute__((visibility("default")))
#endif

namespace {

enum { kPlugCategoryShell = 10 };

/* String clamps: UTF-8 byte counts INCLUDING the NUL, sized to the
 * tightest surveyed host buffer (a larger clamp would overwrite DAW
 * memory, a smaller one only truncates). */
constexpr size_t kClampEffectName = 32;
constexpr size_t kClampVendor = 64;
constexpr size_t kClampProduct = 64;
constexpr size_t kClampParamName = 32;
constexpr size_t kClampParamLabel = 32;
constexpr size_t kClampParamDisplay = 32;
constexpr size_t kClampProgramName = 24;

/* Upper bound for effProcessEvents lists: Vst2Events is variable-length
 * in the real ABI; a garbage count must not walk unbounded memory. */
constexpr int32_t kMaxHostEventList = 4096;

enum StartState { kIdle = 0, kStarted = 1, kFailed = 2 };

/* Audio-thread observations traced later from the main thread. */
enum DeferredTrace : uint32_t {
    kTraceProcessBeforeStart = 1u << 0,
    kTraceProcessAfterFailure = 1u << 1,
    kTraceEventsDropped = 1u << 2,
};

/* Request bits that need main-thread work (bridge commands, host calls
 * that VST2 hosts only accept on the main thread). */
constexpr uint32_t kMainThreadReqBits =
    BRIDGE_REQ_PARAMS_RESCAN_VALUES | BRIDGE_REQ_PARAMS_RESCAN_INFO |
    BRIDGE_REQ_PARAMS_CLEAR | BRIDGE_REQ_LATENCY_CHANGED |
    BRIDGE_REQ_IO_CHANGED | BRIDGE_REQ_UPDATE_DISPLAY;

/* ---- install-time metadata (config keys beyond cab::Settings) ---- */

struct Meta {
    bool complete = false; /* all keys lazy start needs are present and valid */
    std::string incompleteReason;
    std::string effectName, vendor, product;
    int32_t vendorVersion = 0, effectVersion = 0, vstVersion = VST2_HOST_VERSION_2_4;
    int32_t category = 0;
    uint32_t flags = 0;
    int32_t ins = 0, outs = 0, params = 0, programs = 0, delay = 0;
    uint32_t uid = 0;
    std::vector<float> paramDefaults;
    std::map<std::string, std::string> cando; /* "cando.<s>" values, raw */
};

static bool parseInt(const std::string& s, long lo, long hi, int32_t& out)
{
    if (s.empty())
        return false;
    char* end = nullptr;
    errno = 0;
    long v = strtol(s.c_str(), &end, 10);
    if (errno != 0 || end == s.c_str() || *end != '\0' || v < lo || v > hi)
        return false;
    out = (int32_t)v;
    return true;
}

static bool parseHex32(const std::string& s, uint32_t& out)
{
    if (s.empty() || s.size() > 8)
        return false;
    /* Pure hex digits only: strtoul would accept "-1" (wraps),
     * "0x" prefixes, '+' and leading whitespace. */
    for (char c : s)
        if (!isxdigit((unsigned char)c))
            return false;
    char* end = nullptr;
    errno = 0;
    unsigned long v = strtoul(s.c_str(), &end, 16);
    if (errno != 0 || end == s.c_str() || *end != '\0')
        return false;
    out = (uint32_t)v;
    return true;
}

static int hexNibble(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* param_defaults: 4 bytes little-endian per parameter, hex-encoded.
 * Stops at the first malformed byte; indices past the decoded prefix
 * default to 0 (describe caps the blob at 4096 parameters). */
static std::vector<float> parseParamDefaults(const std::string& hex)
{
    std::vector<float> out;
    for (size_t i = 0; i + 8 <= hex.size(); i += 8) {
        uint32_t bits = 0;
        for (int b = 0; b < 4; b++) {
            int hi = hexNibble(hex[i + 2 * b]), lo = hexNibble(hex[i + 2 * b + 1]);
            if (hi < 0 || lo < 0)
                return out;
            bits |= (uint32_t)(hi << 4 | lo) << (8 * b);
        }
        float v;
        memcpy(&v, &bits, 4);
        out.push_back(std::isfinite(v) ? v : 0.0f);
    }
    return out;
}

/* Free-text values: control characters make the value count as empty
 * (invalid strings go down the fallback chain, never fail). */
static std::string validText(const std::string& s)
{
    for (unsigned char c : s)
        if (c < 0x20 || c == 0x7f)
            return "";
    return s;
}

/* Same line grammar as cab::loadConfig: '#' starts a comment anywhere,
 * key = value, both trimmed; values may contain '='. */
static bool loadMeta(const std::string& path, Meta& m)
{
    FILE* f = fopen(path.c_str(), "r");
    if (!f)
        return false;
    std::map<std::string, std::string> kv;
    std::string line;
    int c;
    auto flushLine = [&] {
        size_t hash = line.find('#');
        if (hash != std::string::npos)
            line.resize(hash);
        size_t eq = line.find('=');
        if (eq != std::string::npos)
            kv[cab::trim(line.substr(0, eq))] = cab::trim(line.substr(eq + 1));
        line.clear();
    };
    while ((c = fgetc(f)) != EOF) {
        if (c == '\n')
            flushLine();
        else
            line.push_back((char)c);
    }
    flushLine();
    fclose(f);

    auto get = [&](const char* k) -> std::string {
        auto it = kv.find(k);
        return it == kv.end() ? std::string() : it->second;
    };
    for (const auto& p : kv)
        if (p.first.compare(0, 6, "cando.") == 0)
            m.cando[p.first.substr(6)] = p.second;
    m.effectName = validText(get("effect_name"));
    m.vendor = validText(get("vendor"));
    m.product = validText(get("product"));
    int32_t tmp;
    if (parseInt(get("vendor_version"), INT32_MIN, INT32_MAX, tmp)) m.vendorVersion = tmp;
    if (parseInt(get("effect_version"), INT32_MIN, INT32_MAX, tmp)) m.effectVersion = tmp;
    if (parseInt(get("vst_version"), INT32_MIN, INT32_MAX, tmp)) m.vstVersion = tmp;
    if (parseInt(get("category"), INT32_MIN, INT32_MAX, tmp)) m.category = tmp;
    if (parseInt(get("delay"), 0, INT32_MAX, tmp)) m.delay = tmp;
    m.paramDefaults = parseParamDefaults(get("param_defaults"));

    /* Lazy start needs every value the effect struct carries; anything
     * missing or out of range selects the eager fallback. */
    int32_t metaVersion = 0;
    if (!parseInt(get("meta_version"), 0, INT32_MAX, metaVersion) || metaVersion != 1) {
        m.incompleteReason = "no known meta_version";
        return true;
    }
    if (!parseHex32(get("uid"), m.uid) || m.uid == 0) {
        m.incompleteReason = "missing or invalid uid";
        return true;
    }
    if (!parseHex32(get("flags"), m.flags)) {
        m.incompleteReason = "missing or invalid flags";
        return true;
    }
    if (!parseInt(get("ins"), 0, BRIDGE_MAX_CHANNELS, m.ins) ||
        !parseInt(get("outs"), 0, BRIDGE_MAX_CHANNELS, m.outs) ||
        !parseInt(get("params"), 0, cab::MAX_GUEST_COUNT, m.params) ||
        !parseInt(get("programs"), 0, cab::MAX_GUEST_COUNT, m.programs)) {
        m.incompleteReason = "missing or out-of-range ins/outs/params/programs";
        return true;
    }
    m.complete = true;
    return true;
}

/* ---- module state (one installed plug-in per wrapper module) ---- */

static std::once_flag g_moduleOnce;
static cab::Settings g_settings;
static Meta g_meta;
static std::string g_modulePath, g_confPath, g_fileBase;
static std::atomic<bool> g_catchAllSeen[129]; /* [128]: opcodes outside 0..127 */
static std::atomic<bool> g_eagerWarned { false };

static std::string modulePath()
{
#ifdef _WIN32
    char path[MAX_PATH];
    HMODULE self;
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<const char*>(&modulePath), &self) &&
        GetModuleFileNameA(self, path, MAX_PATH))
        return path;
    return "";
#else
    Dl_info info {};
    if (dladdr((void*)&modulePath, &info) && info.dli_fname)
        return info.dli_fname;
    return "";
#endif
}

static std::string fileBase(const std::string& path)
{
    size_t slash = path.find_last_of("\\/");
    std::string base = slash == std::string::npos ? path : path.substr(slash + 1);
    for (const char* ext : { ".so", ".dll" }) {
        size_t n = strlen(ext);
        if (base.size() > n && base.compare(base.size() - n, n, ext) == 0) {
            base.resize(base.size() - n);
            break;
        }
    }
    return base;
}

static void moduleInit()
{
    cab::Settings s;
    g_modulePath = modulePath();
    g_fileBase = fileBase(g_modulePath);
    /* <wrapper>.so.conf beside the module; when the host loaded the
     * wrapper through a symlink, also try beside the resolved file. */
    if (!g_modulePath.empty()) {
        std::string conf = g_modulePath + ".conf";
        if (cab::loadConfig(conf, s)) {
            g_confPath = conf;
        } else {
#ifndef _WIN32
            char* real = realpath(g_modulePath.c_str(), nullptr);
            if (real) {
                conf = std::string(real) + ".conf";
                free(real);
                if (cab::loadConfig(conf, s))
                    g_confPath = conf;
            }
#endif
        }
    }
    cab::finalizeSettings(s);
    g_settings = s;
    cab::traceInit(s);
#ifdef __linux__
    cab::checkRuntimeFreshness(s);
#endif
    if (!g_confPath.empty())
        loadMeta(g_confPath, g_meta);
    else
        g_meta.incompleteReason = "no config file";
    cab::traceEvent("module-init", std::string("vst2 plugin=") + s.pluginPath +
                    (s.runtime.empty() ? " transport=qemu-user" : " transport=vm") +
                    (g_meta.complete ? " start=lazy" : " start=eager"));
}

/* ---- string helpers ---- */

/* Truncates to clamp-1 bytes on a UTF-8 character boundary (clamp
 * counts the NUL). */
static std::string clampUtf8(const std::string& s, size_t clamp)
{
    if (clamp == 0)
        return "";
    if (s.size() < clamp)
        return s;
    size_t cut = clamp - 1;
    while (cut > 0 && ((unsigned char)s[cut] & 0xC0) == 0x80)
        cut--;
    return s.substr(0, cut);
}

/* Writes s clamped into a host buffer; returns whether a non-empty
 * string was written. A null buffer writes nothing. */
static bool writeStr(void* ptr, const std::string& s, size_t clamp)
{
    if (!ptr)
        return false;
    std::string c = clampUtf8(s, clamp);
    memcpy(ptr, c.c_str(), c.size() + 1);
    return !c.empty();
}

/* Reads a host-supplied C string with an upper bound (hosts pass
 * unterminated buffers in the wild). */
static std::string readStr(const void* ptr, size_t max)
{
    if (!ptr)
        return "";
    const char* p = static_cast<const char*>(ptr);
    size_t n = 0;
    while (n < max && p[n])
        n++;
    return std::string(p, n);
}

/* ---- per-instance state ---- */

/* Identity served by the static opcodes: from the config file (lazy) or
 * from the live guest (eager fallback). Fixed for the instance lifetime
 * so answers never change between scan and run. */
struct Identity {
    std::string effectName, vendor, product; /* product includes the marker */
    int32_t vendorVersion = 0, vstVersion = VST2_HOST_VERSION_2_4, category = 0;
};

struct Instance {
    Vst2Effect effect {};
    Vst2HostCallback host = nullptr;
    /* False until VSTPluginMain returned: the host cannot map host
     * callbacks made during the eager start to an effect yet. */
    bool hostKnowsEffect = false;
    Identity id;

    /* state is published (release) only after the start replay
     * completed; bridge is valid for every reader that observed
     * kStarted (acquire) and is deleted only at close. */
    std::mutex startMutex;
    std::mutex flushMutex;   /* serializes flushParams (M3: reorder) */
    std::mutex harvestMutex; /* serializes harvest (M5: event order) */
    std::atomic<int> state { kIdle };
    cab::BridgeInstance* bridge = nullptr;
    std::string vmTempDir;
    cab::BridgeInfo info;

    int32_t numParams = 0;  /* host-visible count */
    int32_t paramLimit = 0; /* indices forwarded to the guest: min(config, live) */

    /* Recorded program: set before start without starting the guest
     * (JUCE initialises with effSetProgram(0) during scans) and
     * replayed at start. programLimit clamps live indices to
     * min(config, live) once started. */
    int32_t program = 0;
    int32_t programLimit = 0;

    int32_t programCount() const
    {
        return started() ? programLimit : effect.numPrograms;
    }

    /* Recorded for the start replay; forwarded live once started.
     * sampleRate is atomic: dispatch writes it on the main thread
     * while processImpl reads it on the audio thread. */
    std::atomic<float> sampleRate { 44100.0f };
    int32_t blockSize = 512;
    bool mainsOn = false;

    /* getParameter cache and the setParameter queue: lock-free, one
     * slot per index, last value wins. */
    std::unique_ptr<std::atomic<float>[]> cache;
    std::unique_ptr<std::atomic<float>[]> pending;
    std::unique_ptr<std::atomic<uint8_t>[]> dirty;
    std::unique_ptr<std::atomic<uint8_t>[]> openGestures;
    std::atomic<bool> anyDirty { false };

    /* effProcessEvents -> next PROCESS; audio thread only. */
    cab::MidiEvent events[BRIDGE_MAX_EVENTS];
    int32_t numEvents = 0;

    std::atomic<uint32_t> pendingMain { 0 };
    std::atomic<uint32_t> deferredTrace { 0 };

    /* effGetChunk result, valid until the next getChunk or close. */
    std::vector<uint8_t> chunk;
    std::mutex chunkMutex;
    bool chunkWarned = false; /* the chunk-drop warning prints once */
    /* processAccumulating scratch: outs x BRIDGE_MAX_FRAMES, allocated
     * at start (main thread). */
    std::vector<float> scratch;

    void allocParams(int32_t n)
    {
        numParams = n;
        size_t sz = (size_t)(n > 0 ? n : 0);
        cache.reset(new std::atomic<float>[sz]);
        pending.reset(new std::atomic<float>[sz]);
        dirty.reset(new std::atomic<uint8_t>[sz]);
        openGestures.reset(new std::atomic<uint8_t>[sz]);
        for (size_t i = 0; i < sz; i++) {
            cache[i].store(0.0f, std::memory_order_relaxed);
            pending[i].store(0.0f, std::memory_order_relaxed);
            dirty[i].store(0, std::memory_order_relaxed);
            openGestures[i].store(0, std::memory_order_relaxed);
        }
    }

    bool started() const { return state.load(std::memory_order_acquire) == kStarted; }

    intptr_t callHost(int32_t opcode, int32_t index, intptr_t value, void* ptr, float opt)
    {
        if (!host || !hostKnowsEffect)
            return 0;
        return host(&effect, opcode, index, value, ptr, opt);
    }
};

static Instance* instanceOf(Vst2Effect* e)
{
    return e ? static_cast<Instance*>(e->object) : nullptr;
}

/* ---- guest -> host requests and ring ---- */

/* Publishes ring entries (automation values, edit gestures) to the host
 * and queues main-thread request bits. Any thread; no tracing, no
 * allocation. */
static void harvest(Instance* in)
{
    if (!in->bridge)
        return;
    /* Try-lock only: a contested harvest (audio vs main thread, or a
     * host callback re-entering the dispatcher from inside a host
     * callback made here) skips; the ring entries stay pending in the
     * transport for the next call, so nothing is lost, only reordered
     * across threads is avoided. */
    std::unique_lock<std::mutex> g(in->harvestMutex, std::try_to_lock);
    if (!g.owns_lock())
        return;
    uint32_t reqs = in->bridge->takeHostRequests();
    BridgeRingEntry ring[BRIDGE_RING_MAX];
    uint32_t n = in->bridge->takeRingEntries(ring, BRIDGE_RING_MAX);
    for (uint32_t k = 0; k < n; k++) {
        uint32_t kind = ring[k].indexAndKind >> BRIDGE_RING_KIND_SHIFT;
        int32_t idx = (int32_t)(ring[k].indexAndKind & 0x00ffffffu);
        if (idx >= in->paramLimit)
            continue;
        if (kind == BRIDGE_RING_AUTOMATE) {
            in->cache[idx].store(ring[k].value, std::memory_order_relaxed);
            in->callHost(VST2_HOST_AUTOMATE, idx, 0, nullptr, ring[k].value);
        } else if (kind == BRIDGE_RING_BEGIN_EDIT) {
            in->openGestures[idx].store(1, std::memory_order_relaxed);
            in->callHost(VST2_HOST_BEGIN_EDIT, idx, 0, nullptr, 0.0f);
        } else if (kind == BRIDGE_RING_END_EDIT) {
            in->openGestures[idx].store(0, std::memory_order_relaxed);
            in->callHost(VST2_HOST_END_EDIT, idx, 0, nullptr, 0.0f);
        }
    }
    if (reqs & BRIDGE_REQ_PARAMS_RESCAN_VALUES) {
        /* Ring overflow dropped entries, possibly an end-edit: close
         * every open gesture so the host does not stay in touch mode. */
        for (int32_t i = 0; i < in->paramLimit; i++)
            if (in->openGestures[i].exchange(0, std::memory_order_relaxed))
                in->callHost(VST2_HOST_END_EDIT, i, 0, nullptr, 0.0f);
    }
    if (reqs & kMainThreadReqBits)
        in->pendingMain.fetch_or(reqs & kMainThreadReqBits, std::memory_order_relaxed);
}

/* Sends queued setParameter values to the guest. Any thread; callers
 * run only after observing kStarted, or inside doStart. tryOnly (the
 * audio-thread caller in processImpl) skips when the flush mutex is
 * contested: the values stay dirty for the next flush, so a main-thread
 * flush can never be reordered behind an audio-thread one. */
static void flushParams(Instance* in, bool tryOnly = false)
{
    if (!in->bridge || !in->anyDirty.load(std::memory_order_acquire))
        return;
    std::unique_lock<std::mutex> g(in->flushMutex, std::defer_lock);
    if (tryOnly) {
        if (!g.try_lock())
            return;
    } else {
        g.lock();
    }
    if (!in->anyDirty.exchange(false, std::memory_order_acq_rel))
        return;
    for (int32_t i = 0; i < in->numParams; i++) {
        if (!in->dirty[i].exchange(0, std::memory_order_acq_rel))
            continue;
        if (i < in->paramLimit)
            in->bridge->setParam(i, in->pending[i].load(std::memory_order_relaxed));
    }
}

/* Re-reads live values into the cache after program/chunk loads and
 * rescan requests. A value the host set meanwhile wins: queued indices
 * are skipped and the store is a compare-exchange against the value seen
 * before the read. Main thread. */
static void refreshCache(Instance* in)
{
    if (!in->bridge)
        return;
    for (int32_t i = 0; i < in->paramLimit; i++) {
        if (in->dirty[i].load(std::memory_order_acquire))
            continue;
        float before = in->cache[i].load(std::memory_order_relaxed);
        float live = in->bridge->getParam(i);
        if (!in->bridge->isOpen())
            return;
        in->cache[i].compare_exchange_strong(before, live, std::memory_order_relaxed);
    }
}

/* GET_LATENCY; on a change, updates initialDelay and tells the host.
 * Main thread. */
static void updateLatency(Instance* in)
{
    int32_t lat = in->bridge->latency();
    if (!in->bridge->isOpen() || lat < 0)
        return;
    if (lat != in->effect.initialDelay) {
        in->effect.initialDelay = lat;
        in->callHost(VST2_HOST_IO_CHANGED, 0, 0, nullptr, 0.0f);
    }
}

static void flushDeferredTraces(Instance* in)
{
    uint32_t t = in->deferredTrace.exchange(0, std::memory_order_acq_rel);
    if (t & kTraceProcessBeforeStart)
        cab::traceEvent("vst2-process-before-start", "silence");
    if (t & kTraceProcessAfterFailure)
        cab::traceEvent("vst2-process-after-failure", "silence");
    if (t & kTraceEventsDropped)
        cab::traceEvent("vst2-events-dropped", "event list over capacity");
}

/* Main-thread work queued by audio-thread harvests. */
static void drainMain(Instance* in)
{
    flushDeferredTraces(in);
    uint32_t reqs = in->pendingMain.exchange(0, std::memory_order_acq_rel);
    if (!reqs || !in->started())
        return;
    if (reqs & (BRIDGE_REQ_IO_CHANGED | BRIDGE_REQ_LATENCY_CHANGED))
        updateLatency(in);
    const uint32_t rescan = BRIDGE_REQ_PARAMS_RESCAN_VALUES | BRIDGE_REQ_PARAMS_RESCAN_INFO |
                            BRIDGE_REQ_PARAMS_CLEAR;
    if (reqs & rescan)
        refreshCache(in);
    if (reqs & (rescan | BRIDGE_REQ_UPDATE_DISPLAY))
        in->callHost(VST2_HOST_UPDATE_DISPLAY, 0, 0, nullptr, 0.0f);
    /* Entries raised by the commands above; their main-thread bits wait
     * for the next drain (no recursion). */
    harvest(in);
}

/* Harvest after a main-thread command, then perform the queued work. */
static void afterCommand(Instance* in)
{
    harvest(in);
    drainMain(in);
}

/* ---- guest start ---- */

static void warnMismatch(const char* what, const std::string& cfg, const std::string& live)
{
    fprintf(stderr, "clap-arm64-bridge: warning: %s: %s is %s live, %s in the install-time metadata\n",
            g_settings.pluginPath.c_str(), what, live.c_str(), cfg.c_str());
    cab::traceEvent("vst2-meta-mismatch", std::string(what) + " live=" + live + " config=" + cfg);
}

static std::string hex32(uint32_t v)
{
    char buf[16];
    snprintf(buf, sizeof buf, "%08x", v);
    return buf;
}

static void dropBridge(Instance* in)
{
    if (in->bridge) {
        in->bridge->close();
        delete in->bridge;
        in->bridge = nullptr;
    }
    cab::removeVmTemp(in->vmTempDir);
    in->vmTempDir.clear();
}

/* Verifies the live plug-in against the install-time metadata (lazy
 * mode). uniqueId mismatch fails; numParams clamps (in doStart); the
 * rest warns and keeps the config values. */
static bool verifyLive(Instance* in)
{
    const cab::BridgeInfo& li = in->info;
    if ((uint32_t)li.uniqueId != g_meta.uid) {
        fprintf(stderr, "clap-arm64-bridge: %s reports uniqueId %08x but the install-time "
                "metadata says %08x; refusing to run it (reinstall with cab-manager)\n",
                g_settings.pluginPath.c_str(), (uint32_t)li.uniqueId, g_meta.uid);
        cab::traceEvent("instance-init-fail", "uid mismatch live=" + hex32((uint32_t)li.uniqueId) +
                        " config=" + hex32(g_meta.uid));
        return false;
    }
    if (li.numParams != g_meta.params)
        warnMismatch("params", std::to_string(g_meta.params), std::to_string(li.numParams));
    if (li.numInputs != g_meta.ins)
        warnMismatch("ins", std::to_string(g_meta.ins), std::to_string(li.numInputs));
    if (li.numOutputs != g_meta.outs)
        warnMismatch("outs", std::to_string(g_meta.outs), std::to_string(li.numOutputs));
    if (li.numPrograms != g_meta.programs)
        warnMismatch("programs", std::to_string(g_meta.programs), std::to_string(li.numPrograms));
    if (li.flags != g_meta.flags)
        warnMismatch("flags", hex32(g_meta.flags), hex32(li.flags));
    /* Strings compare after the same clamp the config value went
     * through (product: 55 content bytes, the marker takes the rest);
     * an empty config value has nothing to compare against. */
    struct { int32_t selector; const char* what; const std::string* cfg; size_t clamp; } strs[] = {
        { 0, "effect name", &g_meta.effectName, kClampEffectName },
        { 1, "vendor", &g_meta.vendor, kClampVendor },
        { 2, "product", &g_meta.product, kClampProduct - 8 },
    };
    for (const auto& s : strs) {
        std::string live;
        if (s.cfg->empty() || !in->bridge->infoString(s.selector, live))
            continue;
        if (clampUtf8(live, s.clamp) != clampUtf8(*s.cfg, s.clamp))
            warnMismatch(s.what, *s.cfg, live);
    }
    return true;
}

static uint32_t maskFlags(uint32_t flags)
{
    /* No editor (GUI is not bridged), no double processing; replacing
     * always; chunks and synth pass through. */
    return (flags & (VST2_FLAG_PROGRAM_CHUNKS | VST2_FLAG_IS_SYNTH)) | VST2_FLAG_CAN_REPLACING;
}

static std::string markerFor(const cab::Settings& s)
{
    return s.arch == "armv7" ? "[arm32] " : "[arm64] ";
}

/* Eager fallback: fills the effect struct and identity from the live
 * guest. */
static void fillFromLive(Instance* in)
{
    const cab::BridgeInfo& li = in->info;
    Vst2Effect& e = in->effect;
    e.numPrograms = std::max(0, std::min(li.numPrograms, cab::MAX_GUEST_COUNT));
    e.numParams = std::max(0, std::min(li.numParams, cab::MAX_GUEST_COUNT));
    e.numInputs = std::max(0, std::min(li.numInputs, (int32_t)BRIDGE_MAX_CHANNELS));
    e.numOutputs = std::max(0, std::min(li.numOutputs, (int32_t)BRIDGE_MAX_CHANNELS));
    e.flags = (int32_t)maskFlags(li.flags);
    e.uniqueId = li.uniqueId;
    e.initialDelay = std::max(0, li.initialDelay);
    int32_t v = 0;
    if (in->bridge->infoInt(2, v)) e.version = v;
    if (in->bridge->infoInt(0, v)) in->id.vendorVersion = v;
    if (in->bridge->infoInt(1, v)) in->id.category = v;
    if (in->bridge->infoInt(3, v)) in->id.vstVersion = v;
    std::string name, vendor, product;
    in->bridge->infoString(0, name);
    in->bridge->infoString(1, vendor);
    in->bridge->infoString(2, product);
    name = validText(name);
    if (name.empty()) name = validText(g_settings.name);
    if (name.empty()) name = g_fileBase;
    in->id.effectName = clampUtf8(name, kClampEffectName);
    in->id.vendor = clampUtf8(validText(vendor), kClampVendor);
    product = validText(product);
    in->id.product = clampUtf8(markerFor(g_settings) + (product.empty() ? name : product),
                               kClampProduct);
}

/* Starts the guest and replays the recorded setup: OPEN (inside
 * openBridge) -> SET_RATE_BLOCK -> MAINS if on -> queued params. The
 * triggering call runs after this returns. Publishes kStarted as its
 * last step; every failure path drops the bridge before returning.
 * Caller holds startMutex. */
static bool doStart(Instance* in, bool eager)
{
    const auto t0 = std::chrono::steady_clock::now();
    cab::traceEvent("instance-init-start", g_settings.pluginPath);
    in->bridge = cab::openBridge(g_settings, in->info, in->vmTempDir);
    if (!in->bridge)
        return false;
    if (in->info.format != BRIDGE_FORMAT_VST2) {
        fprintf(stderr, "clap-arm64-bridge: %s is not a VST2 plug-in; the VST2 wrapper "
                "hosts VST2 guests only\n", g_settings.pluginPath.c_str());
        cab::traceEvent("instance-init-fail", "guest format is not VST2");
        dropBridge(in);
        return false;
    }
    if (in->info.numParams < 0 || in->info.numParams > cab::MAX_GUEST_COUNT) {
        fprintf(stderr, "clap-arm64-bridge: bogus parameter count %d\n", in->info.numParams);
        cab::traceEvent("instance-init-fail", "bogus parameter count");
        dropBridge(in);
        return false;
    }
    if (eager) {
        cab::warnUidMismatch(g_settings, in->info);
        in->allocParams(in->info.numParams);
        fillFromLive(in);
    } else if (!verifyLive(in)) {
        dropBridge(in);
        return false;
    }
    in->paramLimit = std::min(in->numParams, in->info.numParams);
    /* Live program count clamps the indices forwarded to the guest; a
     * plug-in update that reduced numPrograms must not receive
     * out-of-range indices (the config count stays host-visible). */
    in->programLimit = in->info.numPrograms > 0
        ? std::min(in->effect.numPrograms, in->info.numPrograms)
        : in->effect.numPrograms;

    bool ok = in->bridge->setRateAndBlock(in->sampleRate, in->blockSize);
    if (ok && in->mainsOn)
        ok = in->bridge->setMains(true);
    if (ok && in->program > 0 && in->program < in->programLimit)
        ok = in->bridge->setProgram(in->program);
    if (ok) {
        flushParams(in);
        ok = in->bridge->isOpen();
    }
    if (!ok) {
        fprintf(stderr, "clap-arm64-bridge: setup replay failed for %s (bridge dead?)\n",
                g_settings.pluginPath.c_str());
        cab::traceEvent("instance-init-fail", "replay");
        dropBridge(in);
        return false;
    }
    /* Published before the host-facing calls below: updateLatency and
     * harvest call into the host, and a host that re-enters a live
     * opcode from those callbacks must see kStarted (ensureStarted
     * returns before taking startMutex) instead of self-deadlocking
     * on the start lock. processReplacing still sees silence until
     * the replay above has completed. */
    in->state.store(kStarted, std::memory_order_release);
    if (eager) {
        for (int32_t i = 0; i < in->paramLimit; i++)
            in->cache[i].store(in->bridge->getParam(i), std::memory_order_relaxed);
        in->effect.initialDelay = std::max(0, in->bridge->latency());
    } else {
        updateLatency(in);
        refreshCache(in);
    }
    in->scratch.assign((size_t)in->effect.numOutputs * BRIDGE_MAX_FRAMES, 0.0f);
    harvest(in);
    long long ms = (long long)std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t0).count();
    cab::traceEvent("instance-init-ok", std::to_string(ms) + " ms vst2" + (eager ? " eager" : ""));
    return true;
}

/* Run-once start; a failed start or uid mismatch stays failed. Never
 * called from the audio thread. */
static bool ensureStarted(Instance* in, bool eager = false)
{
    int s = in->state.load(std::memory_order_acquire);
    if (s == kStarted) return true;
    if (s == kFailed) return false;
    std::lock_guard<std::mutex> g(in->startMutex);
    s = in->state.load(std::memory_order_acquire);
    if (s != kIdle)
        return s == kStarted;
    bool ok = false;
    try {
        ok = doStart(in, eager);
    } catch (const std::exception& ex) {
        fprintf(stderr, "clap-arm64-bridge: start failed: %s\n", ex.what());
        cab::traceEvent("instance-init-fail", std::string("exception: ") + ex.what());
    }
    if (!ok) {
        /* Not published: no other thread can hold the bridge. */
        dropBridge(in);
        in->state.store(kFailed, std::memory_order_release);
    }
    return ok;
}

/* ---- canDo (fixed table; never forwarded) ---- */

static intptr_t canDoFromConfig(const char* query)
{
    auto it = g_meta.cando.find(query);
    if (it == g_meta.cando.end())
        return 0;
    int32_t v = 0;
    /* Normalized to 1/0: hosts testing != 0 must never read -1 as yes. */
    return parseInt(it->second, -1, 1, v) && v == 1 ? 1 : 0;
}

static intptr_t canDo(const char* query)
{
    if (!strcmp(query, "cabBridged"))
        return 1;
    if (!strcmp(query, "receiveVstEvents") || !strcmp(query, "receiveVstMidiEvent") ||
        !strcmp(query, "receiveVstMidiEvents") || !strcmp(query, "receiveVstTimeInfo"))
        return canDoFromConfig(query);
    /* sendVst*: MIDI out is not bridged; midiProgramNames: ops 62-66
     * are not implemented; bypass: effSetBypass is a no-op; everything
     * else is not definitively yes. */
    return 0;
}

/* ---- audio ---- */

static void zeroOutputs(float** outputs, int32_t numOutputs, int32_t frames)
{
    if (!outputs)
        return;
    for (int32_t c = 0; c < numOutputs; c++)
        if (outputs[c])
            memset(outputs[c], 0, sizeof(float) * (size_t)frames);
}

/* processReplacing body. Splits host blocks larger than
 * BRIDGE_MAX_FRAMES into sub-blocks (never truncates); events go to the
 * sub-block their deltaFrames falls in. */
static void processImpl(Instance* in, float** inputs, float** outputs, int32_t frames)
{
    const int32_t hostIns = in->effect.numInputs, hostOuts = in->effect.numOutputs;
    if (frames <= 0)
        return;
    int s = in->state.load(std::memory_order_acquire);
    if (s != kStarted) {
        /* Never start from the audio thread: silence, traced later. */
        zeroOutputs(outputs, hostOuts, frames);
        in->numEvents = 0;
        in->deferredTrace.fetch_or(s == kFailed ? kTraceProcessAfterFailure
                                                : kTraceProcessBeforeStart,
                                   std::memory_order_relaxed);
        return;
    }
    flushParams(in, true); /* audio thread: skip when contested */

    bool playing = false, ppqValid = false;
    double ppq = 0.0, tempo = 120.0;
    double seconds = std::numeric_limits<double>::quiet_NaN();
    const float sr = in->sampleRate.load(std::memory_order_relaxed);
    double rate = sr > 0.0f ? (double)sr : 44100.0;
    cab::TimeInfo ti;
    const intptr_t mask = VST2_TIME_PPQ_VALID | VST2_TIME_TEMPO_VALID |
                          VST2_TIME_BARS_VALID | VST2_TIME_TIMESIG_VALID;
    const Vst2TimeInfo* t = reinterpret_cast<const Vst2TimeInfo*>(
        in->callHost(VST2_HOST_GET_TIME, 0, mask, nullptr, 0.0f));
    if (t) {
        if (t->sampleRate > 0.0)
            rate = t->sampleRate;
        playing = (t->flags & VST2_TIME_PLAYING) != 0;
        ti.samplePos = t->samplePos;
        ti.samplePosDirect = true;
        seconds = t->samplePos / rate;
        if (t->flags & VST2_TIME_TEMPO_VALID)
            tempo = t->tempo;
        if (t->flags & VST2_TIME_PPQ_VALID) {
            ppq = t->ppqPos;
            ppqValid = true;
        }
        if (t->flags & VST2_TIME_BARS_VALID) {
            ti.barStartBeats = t->barStartPos;
            ti.barStartValid = true;
        }
        if ((t->flags & VST2_TIME_TIMESIG_VALID) && t->timeSigNumerator > 0 &&
            t->timeSigDenominator > 0 && t->timeSigNumerator <= 0xffff &&
            t->timeSigDenominator <= 0xffff) {
            ti.tsigNum = (uint16_t)t->timeSigNumerator;
            ti.tsigDenom = (uint16_t)t->timeSigDenominator;
        }
    }

    cab::MidiEvent sub[BRIDGE_MAX_EVENTS];
    for (int32_t off = 0; off < frames; off += BRIDGE_MAX_FRAMES) {
        const int32_t n = std::min<int32_t>(frames - off, BRIDGE_MAX_FRAMES);
        const float* inPtrs[BRIDGE_MAX_CHANNELS] = {};
        float* outPtrs[BRIDGE_MAX_CHANNELS] = {};
        for (int32_t c = 0; c < hostIns && c < BRIDGE_MAX_CHANNELS; c++)
            if (inputs && inputs[c])
                inPtrs[c] = inputs[c] + off;
        for (int32_t c = 0; c < hostOuts && c < BRIDGE_MAX_CHANNELS; c++)
            if (outputs && outputs[c])
                outPtrs[c] = outputs[c] + off;
        int32_t ns = 0;
        for (int32_t k = 0; k < in->numEvents; k++) {
            int32_t d = std::max(0, std::min(in->events[k].deltaFrames, frames - 1));
            if (d >= off && d < off + n) {
                sub[ns] = in->events[k];
                sub[ns].deltaFrames = d - off;
                ns++;
            }
        }
        cab::TimeInfo tiSub = ti;
        tiSub.samplePos += off;
        const double dt = (double)off / rate;
        in->bridge->process(inPtrs, outPtrs, n, sub, ns, playing,
                            ppq + dt * tempo / 60.0, ppqValid, tempo,
                            seconds + dt, t ? &tiSub : nullptr);
        /* Host outputs the guest does not fill stay silent. */
        for (int32_t c = std::max(0, in->info.numOutputs); c < hostOuts; c++)
            if (outPtrs[c])
                memset(outPtrs[c], 0, sizeof(float) * (size_t)n);
    }
    in->numEvents = 0;
    harvest(in);
}

void processReplacing(Vst2Effect* e, float** inputs, float** outputs, int32_t frames)
{
    Instance* in = instanceOf(e);
    if (!in)
        return;
    try {
        processImpl(in, inputs, outputs, frames);
    } catch (...) {
        zeroOutputs(outputs, in->effect.numOutputs, frames);
    }
}

/* Deprecated accumulating entry: replace into scratch, add to outputs. */
void processAccumulating(Vst2Effect* e, float** inputs, float** outputs, int32_t frames)
{
    Instance* in = instanceOf(e);
    if (!in || frames <= 0)
        return;
    try {
        const int32_t hostIns = in->effect.numInputs, hostOuts = in->effect.numOutputs;
        if (!in->started() || in->scratch.size() < (size_t)hostOuts * BRIDGE_MAX_FRAMES) {
            /* Adds silence; processImpl records the trace bit. */
            float* none[BRIDGE_MAX_CHANNELS] = {};
            processImpl(in, inputs, none, frames);
            return;
        }
        for (int32_t off = 0; off < frames; off += BRIDGE_MAX_FRAMES) {
            const int32_t n = std::min<int32_t>(frames - off, BRIDGE_MAX_FRAMES);
            float* inAdj[BRIDGE_MAX_CHANNELS] = {};
            float* tmp[BRIDGE_MAX_CHANNELS] = {};
            for (int32_t c = 0; c < hostIns && c < BRIDGE_MAX_CHANNELS; c++)
                if (inputs && inputs[c])
                    inAdj[c] = inputs[c] + off;
            for (int32_t c = 0; c < hostOuts && c < BRIDGE_MAX_CHANNELS; c++)
                tmp[c] = in->scratch.data() + (size_t)c * BRIDGE_MAX_FRAMES;
            processImpl(in, inAdj, tmp, n);
            for (int32_t c = 0; c < hostOuts && c < BRIDGE_MAX_CHANNELS; c++) {
                if (!outputs || !outputs[c])
                    continue;
                float* dst = outputs[c] + off;
                for (int32_t i = 0; i < n; i++)
                    dst[i] += tmp[c][i];
            }
        }
    } catch (...) {
        /* Accumulating: leave the host's buffer as it was. */
    }
}

/* ---- parameters ---- */

/* Queue-only: never starts the guest, never blocks (audio thread during
 * automation playback). Flushed before PROCESS and before synchronous
 * param-touching commands. */
void setParameter(Vst2Effect* e, int32_t index, float value)
{
    Instance* in = instanceOf(e);
    if (!in || index < 0 || index >= in->numParams || !std::isfinite(value))
        return;
    in->cache[index].store(value, std::memory_order_relaxed);
    in->pending[index].store(value, std::memory_order_relaxed);
    in->dirty[index].store(1, std::memory_order_release);
    in->anyDirty.store(true, std::memory_order_release);
}

/* Served from the cache: install-time defaults before start, live
 * values after. */
float getParameter(Vst2Effect* e, int32_t index)
{
    Instance* in = instanceOf(e);
    if (!in || index < 0 || index >= in->numParams)
        return 0.0f;
    return in->cache[index].load(std::memory_order_relaxed);
}

/* ---- dispatcher ---- */

static void traceCatchAllOnce(int32_t op)
{
    size_t slot = op >= 0 && op < 128 ? (size_t)op : 128;
    if (!g_catchAllSeen[slot].exchange(true, std::memory_order_relaxed))
        cab::traceEvent("vst2-opcode-unhandled", std::to_string(op));
}

static intptr_t pinProperties(Instance* in, int32_t index, void* ptr, bool input)
{
    /* Clamped here as well as at config/load time: the 8-byte
     * shortLabel must always fit ("Out8" worst case). */
    const int32_t count = std::min(input ? in->effect.numInputs : in->effect.numOutputs,
                                   (int32_t)BRIDGE_MAX_CHANNELS);
    if (!ptr || index < 0 || index >= count)
        return 0;
    VstPinProperties* p = static_cast<VstPinProperties*>(ptr);
    memset(p, 0, sizeof *p);
    snprintf(p->label, sizeof p->label, "%s %d", input ? "Input" : "Output", index + 1);
    snprintf(p->shortLabel, sizeof p->shortLabel, "%s%d", input ? "In" : "Out", index + 1);
    p->flags = VST2_PIN_IS_ACTIVE;
    /* Channels pair up (0,1), (2,3), ...; both channels of a complete
     * pair carry the stereo flag, an odd trailing channel is mono. */
    const int32_t first = index & ~1;
    if (first + 1 < count)
        p->flags |= VST2_PIN_IS_STEREO;
    return 1;
}

static void closeInstance(Instance* in)
{
    flushDeferredTraces(in);
    cab::traceEvent("instance-destroy");
    dropBridge(in);
    delete in;
}

/* One-time loud warning when a chunk op is dropped because the guest
 * never started: returning 0 makes the host save or restore nothing,
 * silently losing project state. */
static void warnChunkDropped(Instance* in, const char* what)
{
    if (in->chunkWarned)
        return;
    in->chunkWarned = true;
    fprintf(stderr, "clap-arm64-bridge: %s: %s dropped (the guest never started); "
            "project state would be lost -- see the start failure above\n",
            g_settings.pluginPath.c_str(), what);
    cab::traceEvent("vst2-chunk-dropped", what);
}

static intptr_t dispatch(Instance* in, int32_t op, int32_t index, intptr_t value, void* ptr, float opt)
{
    /* effProcessEvents runs on the audio thread; effClose tears down. */
    if (op != VST2_OP_PROCESS_EVENTS && op != VST2_OP_CLOSE)
        drainMain(in);

    switch (op) {
    /* ---- recorded + replayed ---- */
    case VST2_OP_OPEN:
        return 0; /* OPEN is part of every guest start */
    case VST2_OP_SET_SAMPLE_RATE:
        if (opt > 0.0f)
            in->sampleRate = opt;
        if (in->started())
            in->bridge->setRateAndBlock(in->sampleRate, in->blockSize);
        return 0;
    case VST2_OP_SET_BLOCK_SIZE:
    case VST2_OP_SET_BLOCK_SIZE_AND_SAMPLE_RATE:
        /* The reported block size is clamped to the bridge limit;
         * larger host blocks are split in processImpl. */
        if (value > 0)
            in->blockSize = (int32_t)std::min<intptr_t>(value, BRIDGE_MAX_FRAMES);
        if (op == VST2_OP_SET_BLOCK_SIZE_AND_SAMPLE_RATE && opt > 0.0f)
            in->sampleRate = opt;
        if (in->started())
            in->bridge->setRateAndBlock(in->sampleRate, in->blockSize);
        return 0;
    case VST2_OP_PROCESS_EVENTS: {
        /* Merged into the next PROCESS; never starts the guest. */
        const Vst2Events* ev = static_cast<const Vst2Events*>(ptr);
        if (!ev)
            return 0;
        const int32_t count = std::max(0, std::min(ev->count, kMaxHostEventList));
        Vst2MidiEvent* const* list = ev->events;
        for (int32_t k = 0; k < count; k++) {
            const Vst2MidiEvent* m = list[k];
            if (!m || m->type != VST2_MIDI_EVENT_TYPE)
                continue;
            if (in->numEvents >= BRIDGE_MAX_EVENTS) {
                in->deferredTrace.fetch_or(kTraceEventsDropped, std::memory_order_relaxed);
                break;
            }
            cab::MidiEvent& out = in->events[in->numEvents++];
            out.deltaFrames = m->deltaFrames;
            memcpy(out.data, m->data, 4);
        }
        return 1;
    }

    /* ---- live: starts the guest on first use ---- */
    case VST2_OP_MAINS_CHANGED: {
        const bool on = value != 0;
        /* Mains-off before start only records: hosts suspend before
         * closing (Ardour's scanner sends it unconditionally), and
         * starting the guest for a suspend would defeat the lazy scan.
         * The replay sends MAINS only when it is on. */
        if (!on && !in->started()) {
            in->mainsOn = false;
            return 0;
        }
        if (!ensureStarted(in))
            return 0;
        if (in->bridge->setMains(on)) {
            in->mainsOn = on;
            if (on)
                updateLatency(in);
        }
        afterCommand(in);
        return 0;
    }
    case VST2_OP_SET_PROGRAM:
        if (value < 0 || value >= in->programCount())
            return 0;
        /* Before start only record: JUCE selects program 0 while
         * scanning, and starting the guest there would defeat the
         * lazy scan. The recorded program is replayed in doStart. */
        if (!in->started()) {
            in->program = (int32_t)value;
            return 0;
        }
        flushParams(in);
        in->bridge->setProgram((int32_t)value);
        in->program = (int32_t)value;
        refreshCache(in);
        afterCommand(in);
        return 0;
    case VST2_OP_GET_PROGRAM: {
        /* Before start the recorded index answers, without a guest. */
        if (!in->started())
            return in->program;
        int32_t p = in->bridge->currentProgram();
        afterCommand(in);
        if (p >= 0)
            in->program = p;
        return p < 0 ? in->program : p;
    }
    case VST2_OP_SET_PROGRAM_NAME: {
        if (!ptr || !ensureStarted(in))
            return 0;
        int32_t r = in->bridge->setProgramName(clampUtf8(readStr(ptr, 256), kClampProgramName));
        afterCommand(in);
        return r < 0 ? 0 : r;
    }
    case VST2_OP_GET_PROGRAM_NAME:
    case VST2_OP_GET_PROGRAM_NAME_INDEXED: {
        if (!ptr)
            return 0;
        writeStr(ptr, "", kClampProgramName);
        const bool indexed = op == VST2_OP_GET_PROGRAM_NAME_INDEXED;
        if (indexed && (index < 0 || index >= in->programCount()))
            return 0;
        if (!ensureStarted(in))
            return 0;
        std::string name = in->bridge->programName(indexed ? index : -1);
        afterCommand(in);
        /* 1 whenever a name is written (hosts treat the indexed query
         * as valid only on 1). */
        return writeStr(ptr, name, kClampProgramName) ? 1 : 0;
    }
    case VST2_OP_GET_PARAM_NAME:
    case VST2_OP_GET_PARAM_LABEL:
    case VST2_OP_GET_PARAM_DISPLAY: {
        if (!ptr)
            return 0;
        const size_t clamp = op == VST2_OP_GET_PARAM_NAME ? kClampParamName
                           : op == VST2_OP_GET_PARAM_LABEL ? kClampParamLabel
                                                           : kClampParamDisplay;
        writeStr(ptr, "", clamp);
        if (index < 0 || index >= in->numParams || !ensureStarted(in) || index >= in->paramLimit)
            return 0;
        if (op == VST2_OP_GET_PARAM_DISPLAY)
            flushParams(in); /* the display must reflect queued values */
        const int which = op == VST2_OP_GET_PARAM_NAME ? 0 : op == VST2_OP_GET_PARAM_LABEL ? 1 : 2;
        writeStr(ptr, in->bridge->paramText(index, which), clamp);
        afterCommand(in);
        return 0;
    }
    case VST2_OP_STRING_TO_PARAMETER: {
        if (index < 0 || index >= in->numParams || !ensureStarted(in) || index >= in->paramLimit)
            return 0;
        flushParams(in);
        const bool nullQuery = ptr == nullptr;
        float v = 0.0f;
        int32_t r = in->bridge->setParamText(index, readStr(ptr, BRIDGE_MAX_TEXT - 1), &v, nullQuery);
        if (!nullQuery && r >= 0 && std::isfinite(v))
            in->cache[index].store(v, std::memory_order_relaxed);
        afterCommand(in);
        return r < 0 ? 0 : r;
    }
    case VST2_OP_GET_TAIL_SIZE: {
        if (!ensureStarted(in))
            return 0;
        int32_t t = in->bridge->tailSize();
        afterCommand(in);
        return t;
    }
    case VST2_OP_GET_CHUNK: {
        if (!ptr)
            return 0;
        *static_cast<void**>(ptr) = nullptr;
        if (!ensureStarted(in)) {
            warnChunkDropped(in, "state save");
            return 0;
        }
        flushParams(in);
        std::lock_guard<std::mutex> g(in->chunkMutex);
        int rc = in->bridge->getState(in->chunk, index == 1 ? 1 : 0);
        afterCommand(in);
        if (rc < 0) {
            /* Bridge failure or a chunk too large for the shared block:
             * returning 0 makes the host save a parameter dump instead,
             * so the failure must be loud. */
            fprintf(stderr, "clap-arm64-bridge: %s: state save failed (bridge error %d or chunk "
                    "too large); the saved project would lose plug-in state\n",
                    g_settings.pluginPath.c_str(), rc);
            cab::traceEvent("vst2-getchunk-fail", std::to_string(rc));
            return 0;
        }
        if (rc != 0 || in->chunk.empty())
            return 0;
        /* Lifetime: valid until the next GET_CHUNK or effClose; hosts
         * are expected to copy it inside this call (single-threaded
         * contract -- concurrent GET_CHUNK callers serialize on
         * chunkMutex but the returned pointer is still shared). */
        *static_cast<void**>(ptr) = in->chunk.data();
        return (intptr_t)in->chunk.size();
    }
    case VST2_OP_SET_CHUNK: {
        if (!ptr || value <= 0)
            return 0;
        if ((uintptr_t)value > BRIDGE_MAX_DATA) {
            fprintf(stderr, "clap-arm64-bridge: %s: state restore refused: chunk of %ld bytes "
                    "exceeds the %u-byte bridge limit\n",
                    g_settings.pluginPath.c_str(), (long)value, (unsigned)BRIDGE_MAX_DATA);
            cab::traceEvent("vst2-setchunk-refused", std::to_string((long)value));
            return 0;
        }
        if (!ensureStarted(in)) {
            warnChunkDropped(in, "state restore");
            return 0;
        }
        flushParams(in);
        bool ok = in->bridge->setState(static_cast<const uint8_t*>(ptr), (size_t)value,
                                       index == 1 ? 1 : 0);
        refreshCache(in);
        afterCommand(in);
        return ok ? 1 : 0;
    }

    /* ---- static: config answers, no guest ---- */
    case VST2_OP_GET_EFFECT_NAME:
        return writeStr(ptr, in->id.effectName, kClampEffectName) ? 1 : 0;
    case VST2_OP_GET_VENDOR_STRING:
        return writeStr(ptr, in->id.vendor, kClampVendor) ? 1 : 0;
    case VST2_OP_GET_PRODUCT_STRING:
        return writeStr(ptr, in->id.product, kClampProduct) ? 1 : 0;
    case VST2_OP_GET_VENDOR_VERSION:
        return in->id.vendorVersion;
    case VST2_OP_GET_VST_VERSION:
        /* The wrapper implements VST 2.4 regardless of what the guest
         * reports: answering the guest's version could make hosts treat
         * the wrapper as pre-2.0 and skip 2.x opcodes. */
        return VST2_HOST_VERSION_2_4;
    case VST2_OP_GET_PLUG_CATEGORY:
        /* A shell cannot be wrapped (install rejects it); answer
         * unknown rather than advertise sub-plug-ins. */
        return in->id.category == kPlugCategoryShell ? 0 : in->id.category;
    case VST2_OP_CAN_DO:
        return ptr ? canDo(readStr(ptr, 256).c_str()) : 0;
    case VST2_OP_CAN_BE_AUTOMATED:
        return index >= 0 && index < in->numParams ? 1 : 0;
    case VST2_OP_GET_INPUT_PROPERTIES:
        return pinProperties(in, index, ptr, true);
    case VST2_OP_GET_OUTPUT_PROPERTIES:
        return pinProperties(in, index, ptr, false);
    case VST2_OP_GET_PARAMETER_PROPERTIES:
        return 0; /* not supported */
    case VST2_OP_VENDOR_SPECIFIC:
        return 0; /* pointer arguments cannot cross the bridge */

    /* ---- no-op ---- */
    case VST2_OP_START_PROCESS:
    case VST2_OP_STOP_PROCESS:
        return 0; /* MAINS covers both */
    case VST2_OP_SET_BYPASS:
        return 0; /* canDo bypass answers 0 */
    case VST2_OP_EDIT_GET_RECT:
    case VST2_OP_EDIT_OPEN:
    case VST2_OP_EDIT_CLOSE:
    case VST2_OP_EDIT_IDLE:
        return 0; /* no editor: HAS_EDITOR is cleared */

    case VST2_OP_CLOSE:
        closeInstance(in);
        return 1;

    default:
        traceCatchAllOnce(op);
        return 0;
    }
}

intptr_t dispatcher(Vst2Effect* e, int32_t opcode, int32_t index, intptr_t value, void* ptr, float opt)
{
    Instance* in = instanceOf(e);
    if (!in)
        return 0;
    try {
        return dispatch(in, opcode, index, value, ptr, opt);
    } catch (...) {
        return 0;
    }
}

/* ---- instance creation ---- */

static Vst2Effect* createInstance(Vst2HostCallback host)
{
    std::call_once(g_moduleOnce, moduleInit);
    if (g_settings.pluginPath.empty()) {
        fprintf(stderr, "clap-arm64-bridge: no plug-in configured (set CAB_PLUGIN or write a "
                "<name>.so.conf)\n");
        return nullptr;
    }
    std::unique_ptr<Instance> in(new Instance());
    in->host = host;
    Vst2Effect& e = in->effect;
    e.magic = VST2_MAGIC;
    e.dispatcher = dispatcher;
    e.processAccumulating = reinterpret_cast<void*>(&processAccumulating);
    e.setParameter = setParameter;
    e.getParameter = getParameter;
    e.processReplacing = processReplacing;
    e.processDoubleReplacing = nullptr;
    e.ioRatio = 1.0f;
    e.object = in.get();
    cab::traceEvent("instance-create", g_fileBase);

    if (g_meta.complete) {
        e.numPrograms = g_meta.programs;
        e.numParams = g_meta.params;
        e.numInputs = g_meta.ins;
        e.numOutputs = g_meta.outs;
        e.flags = (int32_t)maskFlags(g_meta.flags);
        e.initialDelay = g_meta.delay;
        e.uniqueId = (int32_t)g_meta.uid;
        e.version = g_meta.effectVersion;
        in->allocParams(g_meta.params);
        for (int32_t i = 0; i < g_meta.params && (size_t)i < g_meta.paramDefaults.size(); i++)
            in->cache[i].store(g_meta.paramDefaults[(size_t)i], std::memory_order_relaxed);
        /* Effect name never empty: effect_name, then name, then the
         * file basename (an empty name makes Ardour show the product
         * string, marker included). */
        std::string name = g_meta.effectName;
        if (name.empty()) name = validText(g_settings.name);
        if (name.empty()) name = g_fileBase;
        in->id.effectName = clampUtf8(name, kClampEffectName);
        in->id.vendor = clampUtf8(g_meta.vendor, kClampVendor);
        in->id.product = clampUtf8(markerFor(g_settings) +
                                   (g_meta.product.empty() ? name : g_meta.product),
                                   kClampProduct);
        in->id.vendorVersion = g_meta.vendorVersion;
        in->id.vstVersion = g_meta.vstVersion;
        in->id.category = g_meta.category;
    } else {
        if (!g_eagerWarned.exchange(true))
            fprintf(stderr, "clap-arm64-bridge: warning: %s: %s; starting the plug-in at load "
                    "(reinstall with cab-manager for lazy start)\n",
                    g_confPath.empty() ? g_modulePath.c_str() : g_confPath.c_str(),
                    g_meta.incompleteReason.c_str());
        if (!ensureStarted(in.get(), true))
            return nullptr;
    }
    in->hostKnowsEffect = true;
    return &in.release()->effect;
}

} // namespace

CAB_VST2_EXPORT Vst2Effect* VSTPluginMain(Vst2HostCallback host)
{
    try {
        return createInstance(host);
    } catch (const std::exception& ex) {
        fprintf(stderr, "clap-arm64-bridge: VSTPluginMain failed: %s\n", ex.what());
    } catch (...) {
    }
    return nullptr;
}
