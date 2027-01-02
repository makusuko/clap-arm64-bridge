/* SPDX-License-Identifier: LGPL-3.0-or-later
 * clap-arm64-bridge -- run aarch64 and armv7 VST2/CLAP plug-ins on a
 * foreign-arch host.
 *
 * The CLAP front-end: a native x86_64 CLAP plug-in that hosts one
 * aarch64 or armv7 plug-in (VST2 or CLAP, detected by the guest on OPEN)
 * in a qemu-user bridge process. The DAW sees a native CLAP; the audio runs
 * emulated on the other side of the shared-memory protocol
 * (bridge_protocol.h). CLAP guests keep their own parameter ids,
 * ranges, note ids and state blobs; VST2 guests are translated
 * (normalized params, 4-byte MIDI events, programs as presets).
 *
 * Configuration, through environment variables (a bridged plug-in has
 * no GUI of its own to ask for paths yet):
 *   CAB_PLUGIN   path of the aarch64/armv7 VST2 .so to host (required)
 *   CAB_QEMU     qemu-user binary (default: qemu-aarch64, qemu-arm for armv7)
 *   CAB_SYSROOT  library prefix (default: /usr/aarch64-linux-gnu,
 *                /usr/arm-linux-gnueabihf for armv7)
 *   CAB_BRIDGE   bridge executable (default: bridge_aarch64 next to this
 *                .clap, bridge_armv7 for armv7)
 *   CAB_ARCH     guest arch: aarch64 or armv7; when unset, the plug-in's
 *                ELF header decides (aarch64 when undetectable)
 *
 * Linux only: at module init the front-end also checks the per-user
 * runtime's freshness against the .runtime-source marker cab-manager
 * writes and spawns `cab-manager [--root R] runtime --if-stale
 * --from <source>` when stale (see checkRuntimeFreshness in
 * bridge_core.cpp), so a package upgrade reaches running DAW sessions
 * without a manual command. */
#include <clap/clap.h>
#include <clap/ext/audio-ports.h>
#include <clap/ext/latency.h>
#include <clap/ext/note-ports.h>
#include <clap/ext/params.h>
#include <clap/ext/preset-load.h>
#include <clap/ext/state.h>
#include <clap/ext/tail.h>
#include <clap/factory/plugin-factory.h>
#include <clap/factory/preset-discovery.h>
#include <clap/fixedpoint.h>
#include <clap/universal-plugin-id.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <limits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

#include "bridge_instance.h"
#include "bridge_protocol.h"
#include "bridge_core.h"

/* Bump with every release; keep in sync with the host version string in
 * src/bridge/bridge_clap.c and packaging/build-packages.sh VERSION. */
#define BRIDGE_VERSION "0.8.2"

namespace {

static cab::Settings g_settings;
static int g_initCount = 0;
const char* const pluginFeatures[] = {
    CLAP_PLUGIN_FEATURE_AUDIO_EFFECT,
    CLAP_PLUGIN_FEATURE_INSTRUMENT,
    nullptr
};

/* The descriptor is filled in entryInit: a config file with an `id` makes each
 * installed copy of the .clap a distinct CLAP plug-in for the DAW. */
static clap_plugin_descriptor g_descriptor {};
static std::string g_descriptorId, g_descriptorName, g_descriptorDescription;
static std::string g_idSuffix;          // uid or catalog id, "" for the generic front-end
static std::string g_presetLocation;   // PLUGIN-kind location URI for preset discovery/load
static std::string g_presetLocationName;
static std::string g_providerId, g_providerName;
static clap_preset_discovery_provider_descriptor g_providerDescriptor {};

static void initDescriptor()
{
    /* Identity: a CLAP guest keeps its own CLAP id (config key clap_id,
     * filled by cab-manager from the plug-in descriptor) so projects
     * transfer with the exact identity; VST2 guests use the uid-derived
     * scheme, which carries the MPC plug-in's uniqueId. */
    if (!g_settings.clapId.empty()) {
        g_idSuffix = g_settings.clapId;
        g_descriptorId = g_settings.clapId;
    } else {
        g_idSuffix = !g_settings.uid.empty() ? g_settings.uid : g_settings.id;
        g_descriptorId = g_idSuffix.empty() ? "dev.clap-arm64-bridge"
                                            : "dev.clap-arm64-bridge." + g_idSuffix;
    }
    g_descriptorName = !g_settings.name.empty() ? g_settings.name
                       : !g_settings.id.empty()  ? g_settings.id
                                                 : "clap-arm64-bridge";
    /* The description carries the marker as a prefix. The guest's own
     * description wins (config key description, extracted by cab-manager at
     * install time; the descriptor is static, so a live query cannot
     * work); when the guest has none, generic information: the name, the
     * catalog kind, or the bridge itself. The id, the display name and
     * the file names stay 1:1 with the device, so project formats that
     * resolve plug-ins by name (.flp, .dawproject imports matching by
     * name) keep working; no format resolves by description. */
    /* Without a config file or CAB_NAME the name is the bridge itself;
     * drop it from the generic tiers so the text does not read
     * "clap-arm64-bridge, bridged by clap-arm64-bridge". */
    const std::string namePrefix = g_descriptorName == "clap-arm64-bridge"
        ? "" : g_descriptorName + ", ";
    const std::string marker = g_settings.arch == "armv7" ? "[arm32] " : "[arm64] ";
    if (!g_settings.description.empty())
        g_descriptorDescription = marker + g_settings.description;
    else if (!g_settings.type.empty())
        g_descriptorDescription = marker + namePrefix + "bridged, " + g_settings.type;
    else
        g_descriptorDescription = marker + namePrefix
            + "bridged by clap-arm64-bridge " BRIDGE_VERSION;
    g_descriptor.clap_version = CLAP_VERSION;
    g_descriptor.id = g_descriptorId.c_str();
    g_descriptor.name = g_descriptorName.c_str();
    g_descriptor.vendor = "clap-arm64-bridge";
    g_descriptor.url = "";
    g_descriptor.manual_url = "";
    g_descriptor.support_url = "";
    g_descriptor.version = BRIDGE_VERSION;
    g_descriptor.description = g_descriptorDescription.c_str();
    g_descriptor.features = pluginFeatures;

    /* Presets: the plug-in's VST2 programs, exposed through a PLUGIN-kind
     * discovery location and clap.preset-load. */
    g_presetLocation = "clap-arm64-bridge://presets/" + (g_idSuffix.empty() ? "default" : g_idSuffix);
    g_presetLocationName = g_descriptorName + " programs";
    g_providerId = g_descriptorId + ".presets";
    g_providerName = g_descriptorName + " presets";
    g_providerDescriptor.clap_version = CLAP_VERSION;
    g_providerDescriptor.id = g_providerId.c_str();
    g_providerDescriptor.name = g_providerName.c_str();
    g_providerDescriptor.vendor = "clap-arm64-bridge";
}

struct ParamCache {
    std::string name;
    float defaultValue = 0.0f; /* VST2 mode (normalized) */
    /* CLAP mode: real ids, ranges and flags from the guest. */
    uint32_t id = 0;
    uint32_t flags = 0;
    double minValue = 0.0, maxValue = 1.0, defaultValueClap = 0.0;
    uint64_t cookie = 0; /* opaque bits; only the guest dereferences them */
};

struct Plugin {
    clap_plugin clapPlugin {};
    cab::BridgeInstance* bridge = nullptr;
    std::string vmTempDir; /* macOS: per-instance VM temp dir to remove */
    cab::BridgeInfo info;
    bool clapMode = false; /* info.format == BRIDGE_FORMAT_CLAP */
    std::vector<ParamCache> params;
    /* CLAP mode: note input ports mirrored from the guest. */
    std::vector<cab::NotePortInfo> notePorts;
    /* Main-thread work queued by the audio thread (rescan/latency bits
     * cannot be performed on the audio thread). Atomic: the audio
     * thread or-s in bits while the main thread exchanges them out. */
    std::atomic<uint32_t> pendingMainRequests { 0 };
    /* Lazily built display-text -> value maps, for plug-ins that cannot
     * parse their own enum texts (effString2Parameter returns 0). */
    std::vector<std::map<std::string, double>> textMaps;
    std::vector<bool> textMapsRefined;
    bool activated = false;
    bool processing = false;
    const clap_host* host = nullptr;
    bool rescanPending = false;
    /* VST2 mode: parameters with an open edit gesture (begin/edit
     * without end), so a ring overflow can close them. Sized at init,
     * then only read/written on the audio thread. */
    std::vector<bool> openGestures;
    /* Notes we emitted note-ons for: wildcard note-off expansion (CLAP
     * -1 channel/key/note_id) and reset(). Bounded; oldest dropped. */
    struct ActiveNote { int channel, key, noteId; };
    std::vector<ActiveNote> activeNotes;
    bool resetPending = false;

    static Plugin* self(const clap_plugin* p) { return static_cast<Plugin*>(p->plugin_data); }
};

/* Re-pull the CLAP parameter list from the guest (count, ids, ranges,
 * flags, cookies). Used at init and when the guest requests an info
 * rescan; cookies are invalidated by such rescans, so they are
 * refreshed here too. */
static bool refreshClapParams(Plugin* self)
{
    int32_t count = self->bridge->clapParamCount();
    if (count < 0 || count > cab::MAX_GUEST_COUNT)
        return false;
    self->params.resize((size_t)count);
    for (int32_t i = 0; i < count; i++) {
        cab::ClapParamInfo ci;
        if (!self->bridge->clapParamInfo(i, ci))
            return false;
        ParamCache& p = self->params[(size_t)i];
        p.name = ci.name;
        p.id = ci.id;
        p.flags = ci.flags;
        p.minValue = ci.minValue;
        p.maxValue = ci.maxValue;
        p.defaultValueClap = ci.defaultValue;
        p.cookie = ci.cookie;
    }
    return true;
}

/* Request bits that are main-thread work; the audio thread queues
 * them, pluginOnMainThread performs them. VST2-mode guests can
 * raise IO_CHANGED (latency/io) and the rescan bits (ring overflow).
 * AUTOMATE and the edit gestures are NOT main-thread work here: they
 * travel in the ring and are published as CLAP events on out_events
 * in pluginProcess. */
static const uint32_t MAIN_THREAD_REQ_BITS =
    BRIDGE_REQ_PARAMS_RESCAN_VALUES | BRIDGE_REQ_PARAMS_RESCAN_INFO |
    BRIDGE_REQ_PARAMS_CLEAR | BRIDGE_REQ_LATENCY_CHANGED |
    BRIDGE_REQ_IO_CHANGED;

/* After a process call (audio thread): perform the thread-safe host
 * requests directly (CLAP marks request_callback/restart/process
 * [thread-safe]) and queue the rest for the main thread. reqs are the
 * harvested request bits (the caller may have harvested them together
 * with ring entries). */
static void drainAudioThreadRequests(Plugin* self, uint32_t reqs)
{
    if (!self->bridge || !reqs)
        return;
    /* Queue the main-thread bits BEFORE calling request_callback: the
     * host may run on_main_thread reentrantly or concurrently, and the
     * reentered drainMainThreadRequests must already see them. */
    self->pendingMainRequests.fetch_or(reqs & MAIN_THREAD_REQ_BITS,
                                       std::memory_order_relaxed);
    if (self->host) {
        /* Any queued main-thread work needs a host callback to run
         * it: VST2-mode guests raise their bits from plug-in threads
         * outside any command, so the bits alone must trigger the
         * callback (the guest implies CALLBACK only for the bits it
         * publishes itself). UPDATE_DISPLAY maps to request_callback
         * (thread-safe per CLAP). */
        if (reqs & (BRIDGE_REQ_CALLBACK | BRIDGE_REQ_UPDATE_DISPLAY | MAIN_THREAD_REQ_BITS))
            self->host->request_callback(self->host);
        if (reqs & BRIDGE_REQ_RESTART)
            self->host->request_restart(self->host);
        if (reqs & BRIDGE_REQ_PROCESS)
            self->host->request_process(self->host);
    }
}

static void drainAudioThreadRequests(Plugin* self)
{
    if (!self->bridge)
        return;
    drainAudioThreadRequests(self, self->bridge->takeHostRequests());
}

/* Publish harvested ring entries as CLAP events on out (VST2 mode:
 * param id == index). reqs are the request bits harvested with the
 * same replies: a values-rescan bit means the ring overflowed and
 * entries were dropped, so every open gesture is closed to keep the
 * host's automation recording from latching. Gesture tracking runs
 * even when out is null, so the state stays consistent. */
static void publishRingEvents(Plugin* self, const clap_output_events* out, uint32_t reqs)
{
    BridgeRingEntry ring[BRIDGE_RING_MAX];
    uint32_t n = self->bridge->takeRingEntries(ring, BRIDGE_RING_MAX);
    for (uint32_t k = 0; k < n; k++) {
        uint32_t kind = ring[k].indexAndKind >> BRIDGE_RING_KIND_SHIFT;
        uint32_t idx = ring[k].indexAndKind & 0x00ffffffu;
        if (idx >= self->params.size())
            continue;
        if (kind == BRIDGE_RING_AUTOMATE) {
            if (!out)
                continue;
            clap_event_param_value ev;
            memset(&ev, 0, sizeof ev);
            ev.header.size = sizeof ev;
            ev.header.time = 0; /* VST2 automation carries no sample position */
            ev.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
            ev.header.type = CLAP_EVENT_PARAM_VALUE;
            /* flags 0: recordable, not a live user gesture --
             * audioMasterAutomate is the plug-in reporting its own
             * value change, which VST2 hosts record as automation. */
            ev.header.flags = 0;
            ev.param_id = idx;
            ev.cookie = nullptr;
            ev.note_id = -1;
            ev.port_index = -1;
            ev.channel = -1;
            ev.key = -1;
            ev.value = ring[k].value;
            out->try_push(out, &ev.header);
        } else if (kind == BRIDGE_RING_BEGIN_EDIT || kind == BRIDGE_RING_END_EDIT) {
            if (idx < self->openGestures.size())
                self->openGestures[idx] = kind == BRIDGE_RING_BEGIN_EDIT;
            if (!out)
                continue;
            clap_event_param_gesture ev;
            memset(&ev, 0, sizeof ev);
            ev.header.size = sizeof ev;
            ev.header.time = 0;
            ev.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
            ev.header.type = kind == BRIDGE_RING_BEGIN_EDIT
                ? CLAP_EVENT_PARAM_GESTURE_BEGIN : CLAP_EVENT_PARAM_GESTURE_END;
            ev.param_id = idx;
            out->try_push(out, &ev.header);
        }
    }
    if (reqs & BRIDGE_REQ_PARAMS_RESCAN_VALUES) {
        /* Overflow dropped entries (possibly an END); close every
         * open gesture so the host does not stay latched. */
        for (size_t i = 0; i < self->openGestures.size(); i++) {
            if (!self->openGestures[i])
                continue;
            self->openGestures[i] = false;
            if (!out)
                continue;
            clap_event_param_gesture ev;
            memset(&ev, 0, sizeof ev);
            ev.header.size = sizeof ev;
            ev.header.time = 0;
            ev.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
            ev.header.type = CLAP_EVENT_PARAM_GESTURE_END;
            ev.param_id = (clap_id)i;
            out->try_push(out, &ev.header);
        }
    }
}

/* Main thread: perform the deferred guest requests. request_callback
 * may reenter pluginOnMainThread (CLAP allows both immediate and
 * queued execution); the pending words are cleared first, so the
 * reentry is a no-op. */
static void drainMainThreadRequests(Plugin* self)
{
    uint32_t reqs = self->pendingMainRequests.exchange(0, std::memory_order_acq_rel);
    if (self->bridge)
        reqs |= self->bridge->takeHostRequests();
    if (!reqs)
        return;
    if (self->host) {
        if (reqs & BRIDGE_REQ_CALLBACK)
            self->host->request_callback(self->host);
        if (reqs & BRIDGE_REQ_RESTART)
            self->host->request_restart(self->host);
        if (reqs & BRIDGE_REQ_PROCESS)
            self->host->request_process(self->host);
        /* UPDATE_DISPLAY is thread-safe host work (request_
         * callback); BEGIN/END_EDIT travel in the ring and are
         * published as gesture events in pluginProcess. */
        if (reqs & BRIDGE_REQ_UPDATE_DISPLAY)
            self->host->request_callback(self->host);
    }
    /* AUTOMATE is deliberately NOT a rescan trigger here -- the
     * ring carries the exact (index, value) pairs and pluginProcess
     * publishes them as CLAP_PARAM_VALUE events on out_events. A
     * rescan would cost one bridge command per parameter on the main
     * thread, competing with audio under emulation. */
    bool rescanValues = (reqs & (BRIDGE_REQ_PARAMS_RESCAN_VALUES | BRIDGE_REQ_PARAMS_CLEAR)) != 0;
    bool rescanInfo = (reqs & BRIDGE_REQ_PARAMS_RESCAN_INFO) != 0;
    if (rescanInfo && self->clapMode && self->bridge &&
        !refreshClapParams(self))
        fprintf(stderr, "clap-arm64-bridge: warning: param info rescan failed (bridge dead?)\n");
    if ((rescanValues || rescanInfo) && self->host) {
        const clap_host_params* hp =
            (const clap_host_params*)self->host->get_extension(self->host, CLAP_EXT_PARAMS);
        clap_param_rescan_flags flags = 0;
        if (rescanValues)
            flags |= CLAP_PARAM_RESCAN_VALUES;
        if (rescanInfo)
            flags |= CLAP_PARAM_RESCAN_INFO;
        if (hp && hp->rescan)
            hp->rescan(self->host, flags);
    }
    /* IO_CHANGED announces latency/io changes from VST2-mode guests;
     * handle it like LATENCY_CHANGED. CLAP requires the latency to
     * stay constant while active: an unchanged latency needs no
     * action (plug-ins call ioChanged on every resume), a changed one
     * while active restarts the plug-in (activate re-reads the
     * latency), and only while inactive may the value be updated and
     * latency.changed be called. */
    if ((reqs & (BRIDGE_REQ_LATENCY_CHANGED | BRIDGE_REQ_IO_CHANGED)) && self->bridge) {
        int32_t latency = self->bridge->latency();
        if (latency >= 0 && latency != self->info.initialDelay) {
            if (self->activated) {
                if (self->host)
                    self->host->request_restart(self->host);
            } else {
                self->info.initialDelay = latency;
                if (self->host) {
                    const clap_host_latency* hl =
                        (const clap_host_latency*)self->host->get_extension(self->host, CLAP_EXT_LATENCY);
                    if (hl && hl->changed)
                        hl->changed(self->host);
                }
            }
        }
    }
}

bool CLAP_ABI pluginInit(const clap_plugin* plugin)
{
    Plugin* self = Plugin::self(plugin);
    if (g_settings.pluginPath.empty()) {
        fprintf(stderr, "clap-arm64-bridge: no plug-in configured (set CAB_PLUGIN or write a <name>.clap.conf)\n");
        return false;
    }
    const auto t0 = std::chrono::steady_clock::now();
    auto elapsedMs = [&t0] {
        return (long long)std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0).count();
    };
    cab::traceEvent("instance-init-start", g_settings.pluginPath);
    self->bridge = cab::openBridge(g_settings, self->info, self->vmTempDir);
    if (!self->bridge)
        return false;
    /* Guest-reported counts and strings are plug-in-controlled: clamp
     * them and never let an exception escape this C ABI callback into
     * the DAW. */
    try {
        self->clapMode = self->info.format == BRIDGE_FORMAT_CLAP;
        if (self->clapMode) {
            if (!refreshClapParams(self)) {
                fprintf(stderr, "clap-arm64-bridge: failed to read the CLAP parameter list\n");
                return false;
            }
            int32_t np = self->bridge->notePortCount(true);
            if (np < 0)
                fprintf(stderr, "clap-arm64-bridge: warning: note port query failed (bridge dead?)\n");
            if (np > BRIDGE_MAX_NOTE_PORTS)
                np = BRIDGE_MAX_NOTE_PORTS;
            if (np > 0) {
                self->notePorts.resize((size_t)np);
                for (int32_t i = 0; i < np; i++) {
                    if (!self->bridge->notePortInfo(i, true, self->notePorts[(size_t)i])) {
                        self->notePorts.resize((size_t)i);
                        break;
                    }
                }
            }
            /* Identity check: the config key clap_id should match the guest. */
            std::string guestId = self->bridge->pluginId();
            if (!g_settings.clapId.empty() && !guestId.empty() && guestId != g_settings.clapId)
                fprintf(stderr, "clap-arm64-bridge: warning: config clap_id %s but %s reports id %s\n",
                        g_settings.clapId.c_str(), g_settings.pluginPath.c_str(), guestId.c_str());
            cab::traceEvent("instance-init-ok", std::to_string(elapsedMs()) + " ms clap");
            return true;
        }
        if (self->info.numParams < 0 || self->info.numParams > cab::MAX_GUEST_COUNT) {
            fprintf(stderr, "clap-arm64-bridge: bogus parameter count %d\n", self->info.numParams);
            return false;
        }
        self->params.resize((size_t)self->info.numParams);
        self->textMaps.resize((size_t)self->info.numParams);
        self->textMapsRefined.resize((size_t)self->info.numParams, false);
        self->openGestures.assign((size_t)self->info.numParams, false);
        for (size_t i = 0; i < self->params.size(); i++) {
            self->params[i].name = self->bridge->paramText((int32_t)i, 0);
            self->params[i].defaultValue = self->bridge->getParam((int32_t)i);
        }
        cab::warnUidMismatch(g_settings, self->info);
    } catch (const std::exception& e) {
        fprintf(stderr, "clap-arm64-bridge: init failed: %s\n", e.what());
        cab::traceEvent("instance-init-fail", std::string("setup: ") + e.what());
        return false;
    }
    cab::traceEvent("instance-init-ok", std::to_string(elapsedMs()) + " ms vst2");
    return true;
}

void CLAP_ABI pluginDestroy(const clap_plugin* plugin)
{
    Plugin* self = Plugin::self(plugin);
    cab::traceEvent("instance-destroy");
    if (self->bridge) {
        self->bridge->close();
        delete self->bridge;
    }
    cab::removeVmTemp(self->vmTempDir);
    delete self;
}

bool CLAP_ABI pluginActivate(const clap_plugin* plugin, double sampleRate,
                             uint32_t minFrames, uint32_t maxFrames)
{
    Plugin* self = Plugin::self(plugin);
    if (!self->bridge) return false;
    if (maxFrames > BRIDGE_MAX_FRAMES) {
        /* Activation commits to the negotiated range; processing cannot
         * honor larger blocks, so refuse instead of truncating audio. */
        fprintf(stderr, "clap-arm64-bridge: host block size %u exceeds the %d-frame limit\n",
                maxFrames, BRIDGE_MAX_FRAMES);
        return false;
    }
    if (self->clapMode) {
        if (!self->bridge->activate(sampleRate, (int32_t)minFrames, (int32_t)maxFrames)) {
            fprintf(stderr, "clap-arm64-bridge: activate failed (bridge dead?)\n");
            return false;
        }
    } else {
        if (!self->bridge->setRateAndBlock((float)sampleRate, (int32_t)maxFrames)) {
            fprintf(stderr, "clap-arm64-bridge: rate/block setup failed (bridge dead?)\n");
            return false;
        }
        /* Resume here, not in start_processing: JUCE-style plug-ins finalize
         * initialDelay during resume, and CLAP requires the latency to be
         * final and constant while active -- the host may query it right
         * after activate(). Suspension pairs with deactivate(). */
        if (!self->bridge->setMains(true)) {
            fprintf(stderr, "clap-arm64-bridge: resume failed (bridge dead?)\n");
            return false;
        }
    }
    /* Plug-in code ran above (rate/mains); perform any requests it
     * raised while still being-activated (a latency change is legal
     * here and notifies the host; request_restart only once active).
     * The read afterwards also catches latency changes the plug-in
     * made without announcing them (JUCE updates initialDelay during
     * resume). */
    drainMainThreadRequests(self);
    int32_t latency = self->bridge->latency();
    if (latency >= 0)
        self->info.initialDelay = latency;
    self->activated = true;
    cab::traceEvent("activate", std::to_string((long long)sampleRate) + " Hz");
    return true;
}

void CLAP_ABI pluginDeactivate(const clap_plugin* plugin)
{
    Plugin* self = Plugin::self(plugin);
    cab::traceEvent("deactivate");
    self->activated = false;
    self->processing = false;
    if (self->bridge) {
        if (self->clapMode)
            self->bridge->deactivate();
        else
            self->bridge->setMains(false);
    }
}

bool CLAP_ABI pluginStartProcessing(const clap_plugin* plugin)
{
    Plugin* self = Plugin::self(plugin);
    if (!self->bridge || !self->activated) return false;
    if (self->processing)
        return true; /* start_processing is [active & !processing] */
    if (self->clapMode) {
        if (!self->bridge->startProcess())
            return false;
        self->processing = true;
        return true;
    }
    /* VST resume/suspend is paired with activate/deactivate (see
     * pluginActivate); start/stop only track the CLAP processing state. */
    self->processing = true;
    return true;
}

void CLAP_ABI pluginStopProcessing(const clap_plugin* plugin)
{
    Plugin* self = Plugin::self(plugin);
    if (self->clapMode && self->bridge)
        self->bridge->stopProcess();
    self->processing = false;
}

void CLAP_ABI pluginReset(const clap_plugin* plugin)
{
    Plugin* self = Plugin::self(plugin);
    if (self->clapMode) {
        /* CLAP reset goes straight to the guest plug-in. reset is
         * [audio-thread]: queue any requests it raised for the main
         * thread instead of performing them here. */
        if (self->activated && self->bridge && self->bridge->isOpen()) {
            self->bridge->reset();
            drainAudioThreadRequests(self);
        }
        return;
    }
    /* CLAP reset: clear processing state, kill voices, keep parameters.
     * VST2 has no reset opcode; the closest is a suspend/resume cycle,
     * which makes plug-ins release and re-prepare their DSP state
     * (delay/reverb buffers included). */
    if (self->activated && self->bridge && self->bridge->isOpen()) {
        self->bridge->setMains(false);
        if (self->bridge->setMains(true)) {
            int32_t latency = self->bridge->latency();
            if (latency >= 0)
                self->info.initialDelay = latency;
        }
    }
    /* Note-offs + all-notes-off go out with the next process call
     * (events only travel with process). */
    self->resetPending = true;
    /* The suspend/resume cycle above ran plug-in code on this (audio)
     * thread; queue any requests it raised for the main thread. */
    drainAudioThreadRequests(self);
}

/* Records (or forgets) a note we emitted, for wildcard note-off
 * expansion and reset(). Matching follows CLAP: channel, key and
 * note_id, where -1 on either side means unspecified. */
static void trackNote(Plugin* self, int channel, int key, int noteId, bool on)
{
    auto& v = self->activeNotes;
    for (auto it = v.begin(); it != v.end(); ++it) {
        if (it->channel == channel && it->key == key &&
            (noteId < 0 || it->noteId < 0 || it->noteId == noteId)) {
            if (!on) v.erase(it);
            return;
        }
    }
    if (on) {
        if (v.size() >= 128) v.erase(v.begin());
        v.push_back({channel, key, noteId});
    }
}

clap_process_status CLAP_ABI pluginProcess(const clap_plugin* plugin, const clap_process* process)
{
    Plugin* self = Plugin::self(plugin);
    if (!self->bridge || !self->activated)
        return CLAP_PROCESS_ERROR;

    uint32_t frames = process->frames_count;
    if (frames > BRIDGE_MAX_FRAMES)
        /* activate() refuses such blocks; a non-conforming host must
         * get an error, never silently truncated audio. */
        return CLAP_PROCESS_ERROR;

    const float* inPtrs[BRIDGE_MAX_CHANNELS] = {};
    float* outPtrs[BRIDGE_MAX_CHANNELS] = {};
    if (process->audio_inputs_count > 0 && process->audio_inputs[0].data32) {
        uint32_t n = std::min<uint32_t>(process->audio_inputs[0].channel_count, BRIDGE_MAX_CHANNELS);
        for (uint32_t c = 0; c < n; c++)
            inPtrs[c] = process->audio_inputs[0].data32[c];
    }
    if (process->audio_outputs_count > 0 && process->audio_outputs[0].data32) {
        uint32_t n = std::min<uint32_t>(process->audio_outputs[0].channel_count, BRIDGE_MAX_CHANNELS);
        for (uint32_t c = 0; c < n; c++)
            outPtrs[c] = process->audio_outputs[0].data32[c];
    }

    /* Transport, shared by both guest formats. */
    bool playing = false, beatsValid = false;
    double ppq = 0.0, tempo = 120.0;
    double seconds = std::numeric_limits<double>::quiet_NaN(); /* no timeline */
    /* Direct time-info fields for VST2 guests (the guest reads them
     * via audioMasterGetTime): bar start and time signature from the
     * CLAP transport. */
    cab::TimeInfo ti;
    const cab::TimeInfo* tiPtr = nullptr;
    if (process->transport) {
        const clap_event_transport* tr = process->transport;
        playing = (tr->flags & CLAP_TRANSPORT_IS_PLAYING) != 0;
        if (tr->flags & CLAP_TRANSPORT_HAS_BEATS_TIMELINE) {
            /* clap_beattime is fixed-point: CLAP_BEATTIME_FACTOR per beat. */
            ppq = (double)tr->song_pos_beats / (double)CLAP_BEATTIME_FACTOR;
            beatsValid = true;
            /* bar_start rides the same beats timeline (CLAP has no
             * separate validity flag for it). */
            ti.barStartBeats = (double)tr->bar_start / (double)CLAP_BEATTIME_FACTOR;
            ti.barStartValid = true;
        }
        if (tr->flags & CLAP_TRANSPORT_HAS_SECONDS_TIMELINE)
            /* clap_sectime is fixed-point: CLAP_SECTIME_FACTOR per second.
             * Negative positions (pre-roll, seeks before zero) are valid. */
            seconds = (double)tr->song_pos_seconds / (double)CLAP_SECTIME_FACTOR;
        if (tr->flags & CLAP_TRANSPORT_HAS_TEMPO)
            tempo = tr->tempo;
        if (tr->flags & CLAP_TRANSPORT_HAS_TIME_SIGNATURE) {
            ti.tsigNum = tr->tsig_num;
            ti.tsigDenom = tr->tsig_denom;
        }
        tiPtr = &ti;
    }

    if (self->clapMode) {
        /* CLAP guest: events cross losslessly (note ids, per-note
         * channels, double velocities, param ids and cookies); no MIDI
         * translation, no wildcard expansion. */
        BridgeClapEvent cev[BRIDGE_MAX_EVENTS];
        int nc = 0;
        const clap_input_events* evs = process->in_events;
        uint32_t ne = evs ? evs->size(evs) : 0;
        for (uint32_t i = 0; i < ne && nc < BRIDGE_MAX_EVENTS; i++) {
            const clap_event_header* h = evs->get(evs, i);
            if (!h || h->space_id != CLAP_CORE_EVENT_SPACE_ID)
                continue;
            BridgeClapEvent* e = &cev[nc];
            memset(e, 0, sizeof *e);
            e->time = h->time;
            e->type = h->type;
            e->flags = h->flags;
            switch (h->type) {
            case CLAP_EVENT_NOTE_ON:
            case CLAP_EVENT_NOTE_OFF:
            case CLAP_EVENT_NOTE_CHOKE: {
                if (h->size < sizeof(clap_event_note))
                    continue; /* malformed event from the host */
                const clap_event_note* n = reinterpret_cast<const clap_event_note*>(h);
                e->note_id = n->note_id;
                e->port_index = n->port_index;
                e->channel = n->channel;
                e->key = n->key;
                e->value = n->velocity;
                break;
            }
            case CLAP_EVENT_PARAM_VALUE: {
                if (h->size < sizeof(clap_event_param_value))
                    continue;
                const clap_event_param_value* pv = reinterpret_cast<const clap_event_param_value*>(h);
                e->param_id = pv->param_id;
                e->cookie = (uint64_t)(uintptr_t)pv->cookie;
                e->note_id = pv->note_id;
                e->port_index = pv->port_index;
                e->channel = pv->channel;
                e->key = pv->key;
                e->value = pv->value;
                break;
            }
            case CLAP_EVENT_MIDI: {
                if (h->size < sizeof(clap_event_midi))
                    continue;
                const clap_event_midi* m = reinterpret_cast<const clap_event_midi*>(h);
                e->port_index = m->port_index;
                memcpy(e->data, m->data, 3);
                break;
            }
            default:
                continue; /* note expressions, gestures: not bridged */
            }
            nc++;
        }
        self->bridge->processClap(inPtrs, outPtrs, (int32_t)frames, cev, nc,
                                  playing, ppq, beatsValid, tempo, seconds);
        drainAudioThreadRequests(self);
        /* Check after the call: the process command itself may have
         * killed the bridge (timeout); processClap zeroes the outputs
         * in that case. */
        return self->bridge->isOpen() ? CLAP_PROCESS_CONTINUE : CLAP_PROCESS_ERROR;
    }

    cab::MidiEvent midi[BRIDGE_MAX_EVENTS];
    int nm = 0;
    /* reset(): release every active note at the top of this block, then
     * all-notes-off (CC 123) on every channel -- the latter also silences
     * voices started through raw MIDI events, which are not tracked.
     * VST2 has no buffer-reset opcode, so delay/reverb tails are
     * plug-in-side. */
    if (self->resetPending) {
        self->resetPending = false;
        for (auto& nt : self->activeNotes) {
            if (nm >= BRIDGE_MAX_EVENTS) break;
            midi[nm].deltaFrames = 0;
            midi[nm].data[0] = (uint8_t)(0x80 | (nt.channel & 0x0F));
            midi[nm].data[1] = (uint8_t)nt.key;
            midi[nm].data[2] = 64;
            midi[nm].data[3] = 0;
            nm++;
        }
        self->activeNotes.clear();
        for (int ch = 0; ch < 16 && nm < BRIDGE_MAX_EVENTS; ch++) {
            midi[nm].deltaFrames = 0;
            midi[nm].data[0] = (uint8_t)(0xB0 | ch);
            midi[nm].data[1] = 123;
            midi[nm].data[2] = 0;
            midi[nm].data[3] = 0;
            nm++;
        }
    }
    const clap_input_events* evs = process->in_events;
    uint32_t ne = evs ? evs->size(evs) : 0;
    /* Iterate ALL events: only the MIDI branches consume event slots, so
     * a full MIDI array must not drop parameter events. */
    for (uint32_t i = 0; i < ne; i++) {
        const clap_event_header* h = evs->get(evs, i);
        if (!h || h->space_id != CLAP_CORE_EVENT_SPACE_ID)
            continue;
        if (h->type == CLAP_EVENT_NOTE_ON || h->type == CLAP_EVENT_NOTE_OFF || h->type == CLAP_EVENT_NOTE_CHOKE) {
            const clap_event_note* note = reinterpret_cast<const clap_event_note*>(h);
            /* Classify by event type: a CLAP NOTE_ON stays a MIDI note-on
             * even at velocity 0 (MIDI velocity is clamped to 1..127 so it
             * cannot round down to a note-off at the receiver). CLAP uses
             * -1 channel/key/note_id as "any": expand wildcard
             * terminations to one note-off per matching active note.
             * Tracking follows emission: a note that did not fit the MIDI
             * array is not tracked as delivered. */
            const bool on = h->type == CLAP_EVENT_NOTE_ON;
            if (on) {
                int ch = note->channel >= 0 ? note->channel : 0;
                int key = note->key >= 0 ? note->key : 60;
                if (nm < BRIDGE_MAX_EVENTS) {
                    int vel = (int)std::lround((float)note->velocity * 127.0f);
                    if (vel < 1) vel = 1;
                    if (vel > 127) vel = 127;
                    midi[nm].deltaFrames = (int32_t)h->time;
                    midi[nm].data[0] = (uint8_t)(0x90 | (ch & 0x0F));
                    midi[nm].data[1] = (uint8_t)key;
                    midi[nm].data[2] = (uint8_t)vel;
                    midi[nm].data[3] = 0;
                    nm++;
                    trackNote(self, ch, key, note->note_id, true);
                }
            } else if (note->channel >= 0 && note->key >= 0) {
                /* A MIDI note-off carries no note id: emit only when no
                 * tracked note on this channel/key contradicts the
                 * event's note_id, so a delayed off cannot release a
                 * newer note that reused the same key. */
                bool contradicted = false;
                for (auto& t : self->activeNotes) {
                    if (t.channel == note->channel && t.key == note->key &&
                        t.noteId >= 0 && note->note_id >= 0 && t.noteId != note->note_id) {
                        contradicted = true;
                        break;
                    }
                }
                if (!contradicted && nm < BRIDGE_MAX_EVENTS) {
                    midi[nm].deltaFrames = (int32_t)h->time;
                    midi[nm].data[0] = (uint8_t)(0x80 | (note->channel & 0x0F));
                    midi[nm].data[1] = (uint8_t)note->key;
                    midi[nm].data[2] = 64;
                    midi[nm].data[3] = 0;
                    nm++;
                    trackNote(self, note->channel, note->key, note->note_id, false);
                }
            } else {
                for (auto it = self->activeNotes.begin();
                     it != self->activeNotes.end() && nm < BRIDGE_MAX_EVENTS;) {
                    bool chMatch = note->channel < 0 || note->channel == it->channel;
                    bool keyMatch = note->key < 0 || note->key == it->key;
                    bool idMatch = note->note_id < 0 || it->noteId < 0 || note->note_id == it->noteId;
                    if (chMatch && keyMatch && idMatch) {
                        midi[nm].deltaFrames = (int32_t)h->time;
                        midi[nm].data[0] = (uint8_t)(0x80 | (it->channel & 0x0F));
                        midi[nm].data[1] = (uint8_t)it->key;
                        midi[nm].data[2] = 64;
                        midi[nm].data[3] = 0;
                        nm++;
                        it = self->activeNotes.erase(it);
                    } else {
                        ++it;
                    }
                }
            }
        } else if (h->type == CLAP_EVENT_MIDI) {
            if (nm < BRIDGE_MAX_EVENTS) {
                const clap_event_midi* m = reinterpret_cast<const clap_event_midi*>(h);
                midi[nm].deltaFrames = (int32_t)h->time;
                memcpy(midi[nm].data, m->data, 3);
                midi[nm].data[3] = 0;
                nm++;
            }
        } else if (h->type == CLAP_EVENT_PARAM_VALUE) {
            /* Applied at the top of the block, not sample-accurately. */
            const clap_event_param_value* pv = reinterpret_cast<const clap_event_param_value*>(h);
            if (pv->param_id < self->params.size())
                self->bridge->setParam((int32_t)pv->param_id, (float)pv->value);
        }
    }

    self->bridge->process(inPtrs, outPtrs, (int32_t)frames, midi, nm, playing, ppq, beatsValid,
                          tempo, seconds, tiPtr);
    /* Plug-in-initiated automation arrived as ring entries with the
     * process reply; publish it as CLAP events on out_events. */
    {
        uint32_t reqs = self->bridge->takeHostRequests();
        publishRingEvents(self, process->out_events, reqs);
        drainAudioThreadRequests(self, reqs);
    }
    /* Check after the call: the process command itself may have killed the
     * bridge (timeout); process() zeroes the outputs in that case. */
    return self->bridge->isOpen() ? CLAP_PROCESS_CONTINUE : CLAP_PROCESS_ERROR;
}

/* ---- clap.params ---- */

uint32_t CLAP_ABI paramsCount(const clap_plugin* plugin)
{
    return (uint32_t)Plugin::self(plugin)->params.size();
}

bool CLAP_ABI paramsGetInfo(const clap_plugin* plugin, uint32_t index, clap_param_info* info)
{
    Plugin* self = Plugin::self(plugin);
    if (index >= self->params.size())
        return false;
    memset(info, 0, sizeof(*info));
    if (self->clapMode) {
        const ParamCache& p = self->params[index];
        info->id = p.id;
        /* Advertise only what the bridge delivers: per-note/key/
         * channel/port automation travels in the event carrier, but
         * modulation (note expressions) is not bridged. */
        info->flags = p.flags & (CLAP_PARAM_IS_STEPPED | CLAP_PARAM_IS_PERIODIC |
                                 CLAP_PARAM_IS_HIDDEN | CLAP_PARAM_IS_READONLY |
                                 CLAP_PARAM_IS_BYPASS | CLAP_PARAM_IS_AUTOMATABLE |
                                 CLAP_PARAM_IS_AUTOMATABLE_PER_NOTE_ID |
                                 CLAP_PARAM_IS_AUTOMATABLE_PER_KEY |
                                 CLAP_PARAM_IS_AUTOMATABLE_PER_CHANNEL |
                                 CLAP_PARAM_IS_AUTOMATABLE_PER_PORT |
                                 CLAP_PARAM_IS_ENUM);
        snprintf(info->name, CLAP_NAME_SIZE, "%s", p.name.c_str());
        info->module[0] = '\0'; /* module strings are not bridged */
        info->min_value = p.minValue;
        info->max_value = p.maxValue;
        info->default_value = p.defaultValueClap;
        info->cookie = (void*)(uintptr_t)p.cookie;
        return true;
    }
    info->id = index;
    info->flags = CLAP_PARAM_IS_AUTOMATABLE;
    snprintf(info->name, CLAP_NAME_SIZE, "%s", self->params[index].name.c_str());
    info->min_value = 0.0;
    info->max_value = 1.0;
    info->default_value = self->params[index].defaultValue;
    return true;
}

bool CLAP_ABI paramsGetValue(const clap_plugin* plugin, clap_id id, double* outValue)
{
    Plugin* self = Plugin::self(plugin);
    if (!self->bridge)
        return false;
    if (self->clapMode) {
        double v;
        if (!self->bridge->clapParamGet(id, v))
            return false;
        *outValue = v;
        return true;
    }
    if (id >= self->params.size())
        return false;
    *outValue = self->bridge->getParam((int32_t)id);
    return true;
}

bool CLAP_ABI paramsValueToText(const clap_plugin* plugin, clap_id id, double value,
                                char* outBuffer, uint32_t outCapacity)
{
    Plugin* self = Plugin::self(plugin);
    if (!self->bridge)
        return false;
    if (self->clapMode) {
        /* Direct pass-through: CLAP value_to_text does not mutate the
         * plug-in, so no atomic probe is needed. */
        std::string text = self->bridge->clapParamValueToText(id, value);
        if (text.empty())
            return false;
        snprintf(outBuffer, outCapacity, "%s", text.c_str());
        return true;
    }
    if (id >= self->params.size())
        return false;
    /* Atomic probe: the bridge sets the value, reads the display text and
     * the read-back value, and restores the old value inside one command,
     * so automation and processing cannot interleave. */
    float actual = 0.0f;
    std::string text = self->bridge->probeParamText((int32_t)id, (float)value, &actual);
    snprintf(outBuffer, outCapacity, "%s", text.c_str());
    return true;
}

/* Samples a parameter's value range and caches display-text -> value pairs.
 * Used when the plug-in cannot parse its own display texts (effString2Parameter
 * returns 0, or parses in different units). The grid must be fine enough to
 * hit every distinct display text (note-number params with 128 values need
 * more than 101 samples); a miss triggers one finer rescan. */
static void buildTextMap(Plugin* self, clap_id id, std::map<std::string, double>& map, int points)
{
    for (int k = 0; k <= points; k++) {
        float v = (float)k / (float)points;
        /* Atomic per-point probe; stepped plug-ins snap the value
         * (set 0.25 -> actual 0.0), so store the value actually read
         * back so value_to_text(actual) reproduces the display text. */
        float actual = 0.0f;
        std::string text = self->bridge->probeParamText((int32_t)id, v, &actual);
        if (!text.empty() && map.find(text) == map.end())
            map[text] = actual;
    }
}

bool CLAP_ABI paramsTextToValue(const clap_plugin* plugin, clap_id id,
                                const char* text, double* outValue)
{
    Plugin* self = Plugin::self(plugin);
    if (!self->bridge || !text)
        return false;
    if (self->clapMode) {
        double v;
        if (!self->bridge->clapParamTextToValue(id, text, v))
            return false;
        *outValue = v;
        return true;
    }
    if (id >= self->params.size())
        return false;

    /* 1. Plug-in-native parse (effString2Parameter), accepted when it
     *    round trips back to the same display text. Atomic in the
     *    bridge: the old value is restored inside the same command, so
     *    intervening automation is never clobbered. Plug-in conventions
     *    vary (display units vs normalized), so verify rather than
     *    trust. */
    float parsed = 0.0f;
    std::string display;
    if (self->bridge->probeParamParse((int32_t)id, text, &parsed, &display) != 0 &&
        display == text) {
        *outValue = parsed;
        return true;
    }

    /* 2. Display-text map (cached scan of the value range); consistent by
     *    construction, handles enum texts like "Off" the plug-in cannot
     *    parse itself. A miss triggers one finer rescan before giving up. */
    std::map<std::string, double>& map = self->textMaps[id];
    if (map.empty())
        buildTextMap(self, id, map, 256);
    auto it = map.find(text);
    if (it == map.end() && !self->textMapsRefined[id]) {
        self->textMapsRefined[id] = true;
        buildTextMap(self, id, map, 2048);
        it = map.find(text);
    }
    if (it != map.end()) {
        /* Verify the round trip before trusting the map (some plug-ins
         * have state-dependent displays). */
        char verify[64];
        paramsValueToText(plugin, id, it->second, verify, sizeof verify);
        if (strcmp(verify, text) == 0) {
            *outValue = it->second;
            return true;
        }
        /* Stale entry (the display moved, e.g. after a program change):
         * drop it, rescan finer, and verify the replacement. */
        map.erase(it);
        self->textMapsRefined[id] = true;
        buildTextMap(self, id, map, 2048);
        it = map.find(text);
        if (it != map.end()) {
            paramsValueToText(plugin, id, it->second, verify, sizeof verify);
            if (strcmp(verify, text) == 0) {
                *outValue = it->second;
                return true;
            }
            map.erase(it);
        }
    }

    /* 3. Plain normalized number: complete, finite input only ("nan" and
     * "0.5junk" must not parse as success). Trailing whitespace is ok. */
    char* end = nullptr;
    double v = strtod(text, &end);
    if (end == text)
        return false;
    while (*end == ' ' || *end == '\t')
        end++;
    if (*end != '\0' || !std::isfinite(v))
        return false;
    if (v < 0.0) v = 0.0;
    if (v > 1.0) v = 1.0;
    *outValue = v;
    return true;
}

void CLAP_ABI paramsFlush(const clap_plugin* plugin, const clap_input_events* in,
                          const clap_output_events* out)
{
    Plugin* self = Plugin::self(plugin);
    if (!in || !self->bridge)
        return;
    uint32_t n = in->size(in);
    for (uint32_t i = 0; i < n; i++) {
        const clap_event_header* h = in->get(in, i);
        if (h && h->space_id == CLAP_CORE_EVENT_SPACE_ID && h->type == CLAP_EVENT_PARAM_VALUE &&
            h->size >= sizeof(clap_event_param_value)) {
            const clap_event_param_value* pv = reinterpret_cast<const clap_event_param_value*>(h);
            if (self->clapMode)
                self->bridge->clapParamSet(pv->param_id, pv->value);
            else if (pv->param_id < self->params.size())
                self->bridge->setParam((int32_t)pv->param_id, (float)pv->value);
        }
    }
    if (self->clapMode) {
        drainAudioThreadRequests(self);
    } else {
        /* The set commands above ran plug-in code; publish any ring
         * entries they raised and queue the request bits. */
        uint32_t reqs = self->bridge->takeHostRequests();
        publishRingEvents(self, out, reqs);
        drainAudioThreadRequests(self, reqs);
    }
}

const clap_plugin_params paramsExt = {
    paramsCount, paramsGetInfo, paramsGetValue, paramsValueToText, paramsTextToValue, paramsFlush
};

/* ---- clap.state ---- */

/* Fallback state for plug-ins without a VST2 chunk: 8-byte magic, version,
 * program index, param count, then (param id, float value) pairs.
 * Host-internal format (little-endian, same front-end reads it back).
 * Raw VST2 chunks stay UNWRAPPED -- byte-identity with the MPC is the
 * point of the passthrough -- so the fallback is recognized by its magic
 * plus strict size validation instead of an outer envelope. */
static const uint8_t STATE_FALLBACK_MAGIC[8] = { 'C', 'A', 'B', 'P', 0, 1, 13, 10 };
static const size_t STATE_FALLBACK_HEADER = 8 + 4 + 4 + 4; /* magic, version, program, count */

bool CLAP_ABI stateSave(const clap_plugin* plugin, const clap_ostream* stream)
{
    Plugin* self = Plugin::self(plugin);
    if (!self->bridge)
        return false;
    std::vector<uint8_t> state;
    int gs = self->bridge->getState(state);
    if (gs != 0) {
        /* CLAP guests always return a blob (the guest synthesizes a
         * parameter dump when the plug-in has no clap.state), so a
         * failure here is a real failure, not a fallback case. */
        if (self->clapMode || gs < 0 || !self->bridge->isOpen())
            return false;
        uint32_t version = 1, count = (uint32_t)self->params.size();
        int32_t program = self->bridge->currentProgram();
        state.resize(STATE_FALLBACK_HEADER);
        memcpy(state.data() + 0, STATE_FALLBACK_MAGIC, 8);
        memcpy(state.data() + 8, &version, 4);
        memcpy(state.data() + 12, &program, 4);
        memcpy(state.data() + 16, &count, 4);
        for (uint32_t i = 0; i < count; i++) {
            float v = self->bridge->getParam((int32_t)i);
            uint32_t id = i;
            size_t off = state.size();
            state.resize(off + 8);
            memcpy(state.data() + off, &id, 4);
            memcpy(state.data() + off + 4, &v, 4);
        }
        if (!self->bridge->isOpen())
            return false; /* died mid-read: do not save partial zeros */
    }
    /* The stream may accept only part of a write; loop until it is all out. */
    size_t off = 0;
    while (off < state.size()) {
        int64_t n = stream->write(stream, state.data() + off, state.size() - off);
        if (n <= 0)
            return false;
        off += (size_t)n;
    }
    return true;
}

bool CLAP_ABI stateLoad(const clap_plugin* plugin, const clap_istream* stream)
{
    Plugin* self = Plugin::self(plugin);
    if (!self->bridge)
        return false;
    /* Read until EOF: the stream may return only a few bytes per call. */
    std::vector<uint8_t> state;
    uint8_t buf[8192];
    for (;;) {
        int64_t n = stream->read(stream, buf, sizeof buf);
        if (n < 0)
            return false; /* read error, not EOF: refuse the partial state */
        if (n == 0)
            break;
        state.insert(state.end(), buf, buf + n);
        if (state.size() > BRIDGE_MAX_DATA)
            return false;
    }
    if (!self->clapMode && state.size() >= STATE_FALLBACK_HEADER &&
        memcmp(state.data(), STATE_FALLBACK_MAGIC, 8) == 0) {
        uint32_t version, count;
        int32_t program;
        memcpy(&version, state.data() + 8, 4);
        memcpy(&program, state.data() + 12, 4);
        memcpy(&count, state.data() + 16, 4);
        if (version == 1 && count <= self->params.size() &&
            state.size() == STATE_FALLBACK_HEADER + (size_t)count * 8) {
            /* Check every restore step: a dead bridge must not report a
             * completed restore after partial progress. */
            bool ok = true;
            if (program >= 0 && program < self->info.numPrograms)
                ok = self->bridge->setProgram(program) && ok;
            for (uint32_t i = 0; i < count; i++) {
                uint32_t id;
                float v;
                memcpy(&id, state.data() + STATE_FALLBACK_HEADER + i * 8, 4);
                memcpy(&v, state.data() + STATE_FALLBACK_HEADER + i * 8 + 4, 4);
                if (id < self->params.size())
                    ok = self->bridge->setParam((int32_t)id, v) && ok;
            }
            if (!ok)
                return false;
            /* Values changed behind the host's back: rescan. */
            self->rescanPending = true;
            if (self->host)
                self->host->request_callback(self->host);
            return true;
        }
    }
    if (state.empty())
        return false;
    if (!self->bridge->setState(state.data(), state.size()))
        return false;
    /* Loading state can change parameter values behind the host's back:
     * ask for a main-thread callback, then request a values rescan. */
    self->rescanPending = true;
    if (self->host)
        self->host->request_callback(self->host);
    /* The guest may have requested rescans/restarts while loading. */
    drainMainThreadRequests(self);
    return true;
}

const clap_plugin_state stateExt = { stateSave, stateLoad };

/* ---- clap.audio-ports ---- */

uint32_t CLAP_ABI audioPortsCount(const clap_plugin* plugin, bool isInput)
{
    Plugin* self = Plugin::self(plugin);
    if (!self->bridge) return 0;
    int32_t n = isInput ? self->info.numInputs : self->info.numOutputs;
    return n > 0 ? 1 : 0;
}

bool CLAP_ABI audioPortsGet(const clap_plugin* plugin, uint32_t index, bool isInput,
                            clap_audio_port_info* info)
{
    Plugin* self = Plugin::self(plugin);
    if (!self->bridge || index != 0) return false;
    int32_t n = isInput ? self->info.numInputs : self->info.numOutputs;
    if (n <= 0) return false;
    memset(info, 0, sizeof(*info));
    info->id = 0;
    snprintf(info->name, CLAP_NAME_SIZE, "%s", isInput ? "Audio Input" : "Audio Output");
    info->flags = CLAP_AUDIO_PORT_IS_MAIN;
    info->channel_count = (uint32_t)(n < BRIDGE_MAX_CHANNELS ? n : BRIDGE_MAX_CHANNELS);
    info->port_type = info->channel_count == 2 ? CLAP_PORT_STEREO
                    : info->channel_count == 1 ? CLAP_PORT_MONO : nullptr;
    info->in_place_pair = CLAP_INVALID_ID;
    return true;
}

const clap_plugin_audio_ports audioPortsExt = { audioPortsCount, audioPortsGet };

/* ---- clap.note-ports ---- */

uint32_t CLAP_ABI notePortsCount(const clap_plugin* plugin, bool isInput)
{
    Plugin* self = Plugin::self(plugin);
    if (self->clapMode)
        /* Note outputs are not bridged (no guest -> host event channel). */
        return isInput ? (uint32_t)self->notePorts.size() : 0;
    /* One note input (instruments and sidechaining effects); VST2 MIDI
     * out is not bridged, so no note output. */
    return isInput ? 1 : 0;
}

bool CLAP_ABI notePortsGet(const clap_plugin* plugin, uint32_t index, bool isInput,
                           clap_note_port_info* info)
{
    Plugin* self = Plugin::self(plugin);
    if (self->clapMode) {
        if (!isInput || index >= self->notePorts.size())
            return false;
        const cab::NotePortInfo& np = self->notePorts[index];
        memset(info, 0, sizeof(*info));
        info->id = np.id;
        info->supported_dialects = np.supportedDialects;
        info->preferred_dialect = np.preferredDialect;
        snprintf(info->name, CLAP_NAME_SIZE, "%s", np.name.c_str());
        return true;
    }
    if (!isInput || index != 0) return false;
    memset(info, 0, sizeof(*info));
    info->id = 0;
    info->supported_dialects = CLAP_NOTE_DIALECT_CLAP | CLAP_NOTE_DIALECT_MIDI;
    info->preferred_dialect = CLAP_NOTE_DIALECT_CLAP;
    snprintf(info->name, CLAP_NAME_SIZE, "Note Input");
    return true;
}

const clap_plugin_note_ports notePortsExt = { notePortsCount, notePortsGet };

/* ---- clap.latency / clap.tail ---- */

uint32_t CLAP_ABI latencyGet(const clap_plugin* plugin)
{
    Plugin* self = Plugin::self(plugin);
    if (!self->bridge || self->info.initialDelay <= 0) return 0;
    return (uint32_t)self->info.initialDelay;
}

const clap_plugin_latency latencyExt = { latencyGet };

uint32_t CLAP_ABI tailGet(const clap_plugin* plugin)
{
    Plugin* self = Plugin::self(plugin);
    if (!self->bridge) return 0;
    int32_t t = self->bridge->tailSize();
    return t > 0 ? (uint32_t)t : 0;
}

const clap_plugin_tail tailExt = { tailGet };

/* ---- clap.preset-load: load a VST2 program by index ---- */

bool CLAP_ABI presetLoadFromLocation(const clap_plugin* plugin, uint32_t locationKind,
                                     const char* location, const char* loadKey)
{
    Plugin* self = Plugin::self(plugin);
    if (!self->bridge || locationKind != CLAP_PRESET_DISCOVERY_LOCATION_PLUGIN)
        return false;
    /* PLUGIN kind: location is null per spec; also accept our URI form. */
    if (location && g_presetLocation != location)
        return false;
    if (!loadKey)
        return false;
    char* end = nullptr;
    long index = strtol(loadKey, &end, 10);
    if (end == loadKey || *end != '\0' || index < 0 || index >= self->info.numPrograms)
        return false;
    if (!self->bridge->setProgram((int32_t)index))
        return false;
    /* A program change alters parameter values behind the host's back. */
    self->rescanPending = true;
    if (self->host)
        self->host->request_callback(self->host);
    drainMainThreadRequests(self);
    return true;
}

const clap_plugin_preset_load presetLoadExt = { presetLoadFromLocation };

/* ---- clap.preset-discovery-factory/2: enumerate the VST2 programs ---- */

struct PresetProvider {
    const clap_preset_discovery_indexer* indexer = nullptr;
    cab::BridgeInstance* bridge = nullptr;
    std::string vmTempDir; /* macOS: per-instance VM temp dir to remove */
    cab::BridgeInfo info;
    bool opened = false;

    bool ensureOpen()
    {
        if (opened) return true;
        if (g_settings.pluginPath.empty()) return false;
        /* Quiet: the provider stays silent on failure (pre-extraction
         * behavior); the numPrograms clamp is provider policy. */
        bridge = cab::openBridge(g_settings, info, vmTempDir, true);
        if (!bridge)
            return false;
        if (info.numPrograms < 0 || info.numPrograms > cab::MAX_GUEST_COUNT)
            info.numPrograms = 0; /* guest-reported; clamp */
        opened = true;
        return true;
    }
};

bool CLAP_ABI providerInit(const clap_preset_discovery_provider* provider)
{
    PresetProvider* self = (PresetProvider*)provider->provider_data;
    /* CLAP guests have no programs (presets travel as DAW state):
     * declaring a preset location would show an empty, broken entry in
     * the DAW. The config file's clap_id identifies a CLAP payload without
     * booting the guest (which providerGetMetadata would otherwise do
     * anyway on the first crawl). */
    if (!g_settings.clapId.empty())
        return true;
    clap_preset_discovery_location loc {};
    loc.flags = CLAP_PRESET_DISCOVERY_IS_FACTORY_CONTENT;
    loc.name = g_presetLocationName.c_str();
    loc.kind = CLAP_PRESET_DISCOVERY_LOCATION_PLUGIN;
    /* PLUGIN-kind locations carry no location string: the identity is the
     * provider itself, so location stays null. */
    loc.location = nullptr;
    return self->indexer->declare_location(self->indexer, &loc);
}

void CLAP_ABI providerDestroy(const clap_preset_discovery_provider* provider)
{
    PresetProvider* self = (PresetProvider*)provider->provider_data;
    cab::traceEvent("provider-destroy");
    if (self->bridge) {
        self->bridge->close();
        delete self->bridge;
    }
    cab::removeVmTemp(self->vmTempDir);
    delete self;
    delete provider;
}

bool CLAP_ABI providerGetMetadata(const clap_preset_discovery_provider* provider,
                                  uint32_t locationKind, const char* location,
                                  const clap_preset_discovery_metadata_receiver* receiver)
{
    PresetProvider* self = (PresetProvider*)provider->provider_data;
    if (locationKind != CLAP_PRESET_DISCOVERY_LOCATION_PLUGIN)
        return false;
    /* PLUGIN kind: location is null per spec; also accept our URI form. */
    if (location && g_presetLocation != location)
        return false;
    /* VST2 guests boot a VM here (preset indexing); CLAP guests skip
     * (providerInit). The scan-storm cost lands on this call. */
    cab::traceEvent("provider-metadata-start");
    if (!self->ensureOpen()) {
        cab::traceEvent("provider-metadata-fail");
        return false;
    }
    cab::traceEvent("provider-metadata-ok", std::to_string(self->info.numPrograms) + " programs");
    clap_universal_plugin_id upid { "clap", g_descriptorId.c_str() };
    for (int32_t i = 0; i < self->info.numPrograms; i++) {
        std::string name = self->bridge->programName(i);
        std::string key = std::to_string(i);
        if (!receiver->begin_preset(receiver, name.c_str(), key.c_str()))
            break;
        receiver->add_plugin_id(receiver, &upid);
        receiver->set_flags(receiver, CLAP_PRESET_DISCOVERY_IS_FACTORY_CONTENT);
    }
    return true;
}

const void* CLAP_ABI providerGetExtension(const clap_preset_discovery_provider*, const char*)
{
    return nullptr;
}

uint32_t CLAP_ABI discoveryFactoryCount(const clap_preset_discovery_factory*)
{
    return 1;
}

const clap_preset_discovery_provider_descriptor* CLAP_ABI
discoveryFactoryGetDescriptor(const clap_preset_discovery_factory*, uint32_t index)
{
    return index == 0 ? &g_providerDescriptor : nullptr;
}

const clap_preset_discovery_provider* CLAP_ABI
discoveryFactoryCreate(const clap_preset_discovery_factory*,
                       const clap_preset_discovery_indexer* indexer, const char* providerId)
{
    if (providerId && g_providerId != providerId)
        return nullptr;
    cab::traceEvent("provider-create", providerId ? providerId : "");
    PresetProvider* self = new PresetProvider();
    self->indexer = indexer;
    clap_preset_discovery_provider* p = new clap_preset_discovery_provider();
    p->desc = &g_providerDescriptor;
    p->provider_data = self;
    p->init = providerInit;
    p->destroy = providerDestroy;
    p->get_metadata = providerGetMetadata;
    p->get_extension = providerGetExtension;
    return p;
}

const clap_preset_discovery_factory discoveryFactory = {
    discoveryFactoryCount, discoveryFactoryGetDescriptor, discoveryFactoryCreate
};

const void* CLAP_ABI pluginGetExtension(const clap_plugin* plugin, const char* id)
{
    Plugin* self = Plugin::self(plugin);
    if (!strcmp(id, CLAP_EXT_PARAMS)) return &paramsExt;
    if (!strcmp(id, CLAP_EXT_STATE)) return &stateExt;
    if (!strcmp(id, CLAP_EXT_AUDIO_PORTS)) return &audioPortsExt;
    if (!strcmp(id, CLAP_EXT_NOTE_PORTS)) return &notePortsExt;
    if (!strcmp(id, CLAP_EXT_LATENCY)) return &latencyExt;
    if (!strcmp(id, CLAP_EXT_TAIL)) return &tailExt;
    if (!strcmp(id, CLAP_EXT_PRESET_LOAD) || !strcmp(id, CLAP_EXT_PRESET_LOAD_COMPAT)) {
        /* No programs (all CLAP guests): advertising preset-load that
         * can never succeed would mislead the host. */
        if (self->info.numPrograms <= 0)
            return nullptr;
        return &presetLoadExt;
    }
    return nullptr;
}

void CLAP_ABI pluginOnMainThread(const clap_plugin* plugin)
{
    Plugin* self = Plugin::self(plugin);
    /* Deferred guest requests (rescans, restarts, latency changes). */
    drainMainThreadRequests(self);
    if (!self->rescanPending || !self->host)
        return;
    self->rescanPending = false;
    const clap_host_params* hp =
        (const clap_host_params*)self->host->get_extension(self->host, CLAP_EXT_PARAMS);
    if (hp && hp->rescan)
        hp->rescan(self->host, CLAP_PARAM_RESCAN_VALUES);
}

/* ---- factory and entry ---- */


uint32_t CLAP_ABI factoryGetCount(const clap_plugin_factory*)
{
    return 1;
}

const clap_plugin_descriptor* CLAP_ABI factoryGetDescriptor(const clap_plugin_factory*, uint32_t index)
{
    return index == 0 ? &g_descriptor : nullptr;
}

const clap_plugin* CLAP_ABI factoryCreatePlugin(const clap_plugin_factory*, const clap_host* host,
                                                const char* pluginId)
{
    if (strcmp(pluginId, g_descriptor.id) != 0)
        return nullptr;
    cab::traceEvent("instance-create", pluginId);
    Plugin* self = new Plugin();
    self->host = host;
    self->clapPlugin.desc = &g_descriptor;
    self->clapPlugin.plugin_data = self;
    self->clapPlugin.init = pluginInit;
    self->clapPlugin.destroy = pluginDestroy;
    self->clapPlugin.activate = pluginActivate;
    self->clapPlugin.deactivate = pluginDeactivate;
    self->clapPlugin.start_processing = pluginStartProcessing;
    self->clapPlugin.stop_processing = pluginStopProcessing;
    self->clapPlugin.reset = pluginReset;
    self->clapPlugin.process = pluginProcess;
    self->clapPlugin.get_extension = pluginGetExtension;
    self->clapPlugin.on_main_thread = pluginOnMainThread;
    return &self->clapPlugin;
}

const clap_plugin_factory pluginFactory = {
    factoryGetCount, factoryGetDescriptor, factoryCreatePlugin
};

bool CLAP_ABI entryInit(const char* pluginPath)
{
    /* CLAP allows matched multiple init/deinit calls; stay defensive:
     * the first init wins, later ones are no-ops until fully
     * deinitialized, so the descriptor identity stays stable. */
    if (g_initCount++ > 0)
        return true;
    cab::Settings s;
    /* Config file next to this .clap: <name>.clap.conf (written by cab-manager).
     * On macOS the host passes the Mach-O inside the bundle
     * (.../Name.clap/Contents/MacOS/Name); cab-manager writes the config file
     * next to the bundle, so also try <bundle>.clap.conf there. */
    if (pluginPath && *pluginPath) {
        std::string path = pluginPath;
        if (!cab::loadConfig(path + ".conf", s)) {
            size_t marker = path.find(".clap/Contents/MacOS/");
            if (marker != std::string::npos)
                cab::loadConfig(path.substr(0, marker + 5) + ".conf", s);
        }
    }
    cab::finalizeSettings(s);
    g_settings = s;
    cab::traceInit(s);
#ifdef __linux__
    cab::checkRuntimeFreshness(s);
#endif
    cab::traceEvent("module-init", std::string("plugin=") + s.pluginPath +
               (s.runtime.empty() ? " transport=qemu-user" : " transport=vm"));
    initDescriptor();
    return true;
}

void CLAP_ABI entryDeinit()
{
    if (g_initCount > 0)
        g_initCount--;
}

const void* CLAP_ABI entryGetFactory(const char* factoryId)
{
    if (strcmp(factoryId, CLAP_PLUGIN_FACTORY_ID) == 0)
        return &pluginFactory;
    if (strcmp(factoryId, CLAP_PRESET_DISCOVERY_FACTORY_ID) == 0 ||
        strcmp(factoryId, CLAP_PRESET_DISCOVERY_FACTORY_ID_COMPAT) == 0)
        return &discoveryFactory;
    return nullptr;
}

} // namespace

extern "C" {
/* The visibility attribute comes from the declaration in clap/entry.h. */
const clap_plugin_entry clap_entry = {
    CLAP_VERSION,
    entryInit,
    entryDeinit,
    entryGetFactory
};
}
