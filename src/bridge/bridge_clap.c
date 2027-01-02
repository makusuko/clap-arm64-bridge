/* SPDX-License-Identifier: LGPL-3.0-or-later
 * clap-arm64-bridge -- run aarch64 VST2 and CLAP plug-ins on a foreign-arch host.
 *
 * CLAP guest host: loads an aarch64 Linux .clap plug-in inside the
 * bridge process and maps the bridge protocol (bridge_protocol.h) onto
 * the CLAP API, so the native front-end hosts CLAP plug-ins exactly
 * like VST2 ones. Detection is by entry symbol: a dlopened image
 * exporting clap_entry is hosted as CLAP, otherwise as VST2.
 *
 * Limits (also documented in README.md): the first plug-in of a
 * multi-plug-in bundle is hosted; at most one audio port per direction
 * (up to BRIDGE_MAX_CHANNELS channels), because the protocol carries
 * one flat buffer per direction; note outputs and plug-in -> host
 * events (out_events) are not bridged; host extensions beyond
 * params/latency/log/thread-check are absent (no thread-pool, timer or
 * posix-fd support); clap_param_info_t.module strings are dropped; the
 * param cookie travels as opaque bits and is only dereferenced here. */
#define _GNU_SOURCE /* dprintf */
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <clap/audio-buffer.h>
#include <clap/events.h>
#include <clap/fixedpoint.h>
#include <clap/id.h>
#include <clap/plugin.h>
#include <clap/process.h>
#include <clap/stream.h>
#include <clap/version.h>
#include <clap/ext/audio-ports.h>
#include <clap/ext/latency.h>
#include <clap/ext/log.h>
#include <clap/ext/note-ports.h>
#include <clap/ext/params.h>
#include <clap/ext/state.h>
#include <clap/ext/tail.h>
#include <clap/ext/thread-check.h>
#include <clap/factory/plugin-factory.h>
#include <clap/entry.h>
#include <clap/host.h>

#include "bridge_clap.h"

static const clap_plugin_entry_t* entry;
static const clap_plugin_t* plugin;
static const clap_plugin_descriptor_t* desc;
static int entryInitialized; /* entry->init() returned true: deinit is legal */
static const clap_plugin_params_t* paramsExt;
static const clap_plugin_state_t* stateExt;
static const clap_plugin_audio_ports_t* audioPortsExt;
static const clap_plugin_note_ports_t* notePortsExt;
static const clap_plugin_latency_t* latencyExt;
static const clap_plugin_tail_t* tailExt;
static uint32_t noteInCount = 1; /* default when clap.note-ports is absent */
static int32_t numInputs, numOutputs; /* channel counts of the single ports */
static int activated, processing, inProcess;
static uint32_t pendingRequests;
static int64_t steadyTime;

/* ---- clap_host_t: the plug-in's view of us ---- */

static void CLAP_ABI hostRequestCallback(const clap_host_t* host)
{
    (void)host;
    pendingRequests |= BRIDGE_REQ_CALLBACK;
}

static void CLAP_ABI hostRequestRestart(const clap_host_t* host)
{
    (void)host;
    pendingRequests |= BRIDGE_REQ_RESTART;
}

static void CLAP_ABI hostRequestProcess(const clap_host_t* host)
{
    (void)host;
    pendingRequests |= BRIDGE_REQ_PROCESS;
}

static void CLAP_ABI hostParamsRescan(const clap_host_t* host, clap_param_rescan_flags flags)
{
    (void)host;
    /* Also request a main-thread callback: the front-end performs the
     * rescan in pluginOnMainThread, which the DAW only schedules after
     * request_callback. */
    pendingRequests |= BRIDGE_REQ_CALLBACK;
    if (flags & CLAP_PARAM_RESCAN_ALL) {
        pendingRequests |= BRIDGE_REQ_PARAMS_RESCAN_INFO | BRIDGE_REQ_PARAMS_RESCAN_VALUES;
        return;
    }
    if (flags & CLAP_PARAM_RESCAN_INFO)
        pendingRequests |= BRIDGE_REQ_PARAMS_RESCAN_INFO;
    if (flags & (CLAP_PARAM_RESCAN_VALUES | CLAP_PARAM_RESCAN_TEXT))
        pendingRequests |= BRIDGE_REQ_PARAMS_RESCAN_VALUES;
}

static void CLAP_ABI hostParamsClear(const clap_host_t* host, clap_id paramId,
                                     clap_param_clear_flags flags)
{
    (void)host; (void)paramId; (void)flags;
    /* The front-end cannot clear one DAW-side parameter; a full values
     * rescan is the safe superset. */
    pendingRequests |= BRIDGE_REQ_CALLBACK | BRIDGE_REQ_PARAMS_CLEAR;
}

static void CLAP_ABI hostParamsRequestFlush(const clap_host_t* host)
{
    (void)host;
    /* The front-end cannot push events into the DAW; a main-thread
     * callback at least lets the host re-query the plug-in. */
    pendingRequests |= BRIDGE_REQ_CALLBACK;
}

static const clap_host_params_t hostParams = {
    hostParamsRescan, hostParamsClear, hostParamsRequestFlush
};

static void CLAP_ABI hostLatencyChanged(const clap_host_t* host)
{
    (void)host;
    pendingRequests |= BRIDGE_REQ_CALLBACK | BRIDGE_REQ_LATENCY_CHANGED;
}

static const clap_host_latency_t hostLatency = { hostLatencyChanged };

static void CLAP_ABI hostLog(const clap_host_t* host, clap_log_severity severity, const char* msg)
{
    (void)host;
    fprintf(stderr, "bridge: plug-in log (%d): %s\n", (int)severity, msg ? msg : "");
}

static const clap_host_log_t hostLogExt = { hostLog };

/* The bridge is single-threaded: everything outside plug-in process()
 * is the main thread, process() itself is the audio thread. */
static bool CLAP_ABI hostIsMainThread(const clap_host_t* host)
{
    (void)host;
    return !inProcess;
}

static bool CLAP_ABI hostIsAudioThread(const clap_host_t* host)
{
    (void)host;
    return inProcess;
}

static const clap_host_thread_check_t hostThreadCheck = { hostIsMainThread, hostIsAudioThread };

static const void* CLAP_ABI hostGetExtension(const clap_host_t* host, const char* id)
{
    (void)host;
    if (!strcmp(id, CLAP_EXT_PARAMS)) return &hostParams;
    if (!strcmp(id, CLAP_EXT_LATENCY)) return &hostLatency;
    if (!strcmp(id, CLAP_EXT_LOG)) return &hostLogExt;
    if (!strcmp(id, CLAP_EXT_THREAD_CHECK)) return &hostThreadCheck;
    return NULL;
}

/* Host version the guest reports to the plug-in; keep in sync with
 * BRIDGE_VERSION in src/host/clap_entry.cpp and packaging VERSION. */
static const clap_host_t clapHost = {
    CLAP_VERSION, NULL,
    "clap-arm64-bridge", "clap-arm64-bridge", "", "0.8.2",
    hostGetExtension, hostRequestRestart, hostRequestProcess, hostRequestCallback
};

/* ---- open / close ---- */

int clap_open(void* library, const char* path)
{
    entry = (const clap_plugin_entry_t*)dlsym(library, "clap_entry");
    if (!entry)
        return -1;
    if (!clap_version_is_compatible(entry->clap_version)) {
        fprintf(stderr, "bridge: %s: incompatible CLAP version\n", path);
        goto fail;
    }
    if (!entry->init(path)) {
        fprintf(stderr, "bridge: %s: CLAP entry init failed\n", path);
        goto fail;
    }
    entryInitialized = 1;
    const clap_plugin_factory_t* factory =
        (const clap_plugin_factory_t*)entry->get_factory(CLAP_PLUGIN_FACTORY_ID);
    if (!factory || factory->get_plugin_count(factory) == 0) {
        fprintf(stderr, "bridge: %s: no CLAP plug-in factory\n", path);
        goto fail;
    }
    if (factory->get_plugin_count(factory) > 1)
        fprintf(stderr, "bridge: warning: %s holds %u plug-ins; hosting the first\n",
                path, factory->get_plugin_count(factory));
    desc = factory->get_plugin_descriptor(factory, 0);
    if (!desc || !desc->id) {
        fprintf(stderr, "bridge: %s: bad plug-in descriptor\n", path);
        goto fail;
    }
    plugin = factory->create_plugin(factory, &clapHost, desc->id);
    if (!plugin) {
        fprintf(stderr, "bridge: %s: create_plugin failed\n", path);
        goto fail;
    }
    if (!plugin->init(plugin)) {
        fprintf(stderr, "bridge: %s: plug-in init failed\n", path);
        goto fail;
    }
    paramsExt = (const clap_plugin_params_t*)plugin->get_extension(plugin, CLAP_EXT_PARAMS);
    stateExt = (const clap_plugin_state_t*)plugin->get_extension(plugin, CLAP_EXT_STATE);
    audioPortsExt = (const clap_plugin_audio_ports_t*)plugin->get_extension(plugin, CLAP_EXT_AUDIO_PORTS);
    notePortsExt = (const clap_plugin_note_ports_t*)plugin->get_extension(plugin, CLAP_EXT_NOTE_PORTS);
    latencyExt = (const clap_plugin_latency_t*)plugin->get_extension(plugin, CLAP_EXT_LATENCY);
    tailExt = (const clap_plugin_tail_t*)plugin->get_extension(plugin, CLAP_EXT_TAIL);

    /* Audio ports: the protocol carries one flat channel buffer per
     * direction, so anything else must be refused at open instead of
     * being silently mis-wired. */
    if (!audioPortsExt) {
        fprintf(stderr, "bridge: %s: no clap.audio-ports extension\n", path);
        goto fail;
    }
    uint32_t nin = audioPortsExt->count(plugin, true);
    uint32_t nout = audioPortsExt->count(plugin, false);
    if (nin > 1 || nout > 1) {
        fprintf(stderr, "bridge: %s: %u in / %u out audio ports; at most one per direction is bridged\n",
                path, nin, nout);
        goto fail;
    }
    clap_audio_port_info_t portInfo;
    numInputs = numOutputs = 0;
    if (nin) {
        memset(&portInfo, 0, sizeof portInfo);
        if (!audioPortsExt->get(plugin, 0, true, &portInfo) ||
            portInfo.channel_count == 0 || portInfo.channel_count > BRIDGE_MAX_CHANNELS) {
            fprintf(stderr, "bridge: %s: bad audio input port (channels %u)\n",
                    path, portInfo.channel_count);
            goto fail;
        }
        numInputs = (int32_t)portInfo.channel_count;
    }
    if (nout) {
        memset(&portInfo, 0, sizeof portInfo);
        if (!audioPortsExt->get(plugin, 0, false, &portInfo) ||
            portInfo.channel_count == 0 || portInfo.channel_count > BRIDGE_MAX_CHANNELS) {
            fprintf(stderr, "bridge: %s: bad audio output port (channels %u)\n",
                    path, portInfo.channel_count);
            goto fail;
        }
        numOutputs = (int32_t)portInfo.channel_count;
    }

    if (notePortsExt) {
        uint32_t noteOuts = notePortsExt->count(plugin, false);
        if (noteOuts)
            fprintf(stderr, "bridge: warning: %s: %u note output ports are not bridged\n",
                    path, noteOuts);
        noteInCount = notePortsExt->count(plugin, true);
        if (noteInCount > BRIDGE_MAX_NOTE_PORTS) {
            fprintf(stderr, "bridge: %s: %u note input ports exceed the %d limit\n",
                    path, noteInCount, BRIDGE_MAX_NOTE_PORTS);
            goto fail;
        }
    }

    /* OPEN reply. i5 stays 0: clap.latency.get is only legal while
     * activated, the front-end queries it after activate. */
    sh->i0 = paramsExt ? (int32_t)paramsExt->count(plugin) : 0;
    sh->i1 = numInputs;
    sh->i2 = numOutputs;
    sh->i3 = 0; /* no VST2 uniqueId in CLAP mode */
    sh->i4 = 0; /* no programs: presets travel as state blobs */
    sh->i5 = 0;
    sh->i6 = BRIDGE_FORMAT_CLAP;
    sh_text_out(desc->name ? desc->name : desc->id);
    steadyTime = 0;
    return 0;

fail:
    if (plugin) {
        plugin->destroy(plugin);
        plugin = NULL;
    }
    /* entry.h: after a failed init() the DSO is uninitialized and
     * deinit() must not be called. */
    if (entry && entryInitialized) {
        entry->deinit();
        entryInitialized = 0;
    }
    entry = NULL;
    return -1;
}

/* ---- events ---- */

/* One 64-byte slot per input event, 8-aligned for the doubles. The
 * static_asserts below pin the largest bridged core events to the slot
 * size: a vendored CLAP update that grows one past it must fail the
 * build, not overflow eventSlots in buildEvents. */
#define CLAP_EVENT_SLOT 64
_Static_assert(sizeof(clap_event_note_t) <= CLAP_EVENT_SLOT, "event slot too small for clap_event_note");
_Static_assert(sizeof(clap_event_param_value_t) <= CLAP_EVENT_SLOT, "event slot too small for clap_event_param_value");
_Static_assert(sizeof(clap_event_midi_t) <= CLAP_EVENT_SLOT, "event slot too small for clap_event_midi");
static uint64_t eventSlots[BRIDGE_MAX_EVENTS * (CLAP_EVENT_SLOT / sizeof(uint64_t))];
static const clap_event_header_t* eventPtrs[BRIDGE_MAX_EVENTS];
static uint32_t eventCount;

static uint32_t CLAP_ABI eventListSize(const clap_input_events_t* list)
{
    (void)list;
    return eventCount;
}

static const clap_event_header_t* CLAP_ABI eventListGet(const clap_input_events_t* list, uint32_t index)
{
    (void)list;
    return index < eventCount ? eventPtrs[index] : NULL;
}

static clap_input_events_t eventList = { NULL, eventListSize, eventListGet };

static void fillHeader(clap_event_header_t* h, uint32_t size, const BridgeClapEvent* e)
{
    h->size = size;
    h->time = e->time;
    h->space_id = CLAP_CORE_EVENT_SPACE_ID;
    h->type = (uint16_t)e->type;
    h->flags = e->flags;
}

static void buildEvents(void)
{
    eventCount = 0;
    uint32_t n = sh->numEvents;
    if (n > BRIDGE_MAX_EVENTS)
        n = BRIDGE_MAX_EVENTS;
    for (uint32_t k = 0; k < n; k++) {
        BridgeClapEvent e;
        if (poll_transport)
            shm_read(&e, &sh->clapEvents[k], sizeof e);
        else
            memcpy(&e, (const void*)&sh->clapEvents[k], sizeof e);
        uint8_t* slot = (uint8_t*)&eventSlots[k * (CLAP_EVENT_SLOT / sizeof(uint64_t))];
        const clap_event_header_t* h = NULL;
        switch (e.type) {
        case CLAP_EVENT_NOTE_ON:
        case CLAP_EVENT_NOTE_OFF:
        case CLAP_EVENT_NOTE_CHOKE: {
            clap_event_note_t* ev = (clap_event_note_t*)slot;
            memset(ev, 0, sizeof *ev);
            fillHeader(&ev->header, sizeof *ev, &e);
            ev->note_id = e.note_id;
            ev->port_index = e.port_index;
            ev->channel = e.channel;
            ev->key = e.key;
            ev->velocity = e.value;
            h = &ev->header;
            break;
        }
        case CLAP_EVENT_PARAM_VALUE: {
            clap_event_param_value_t* ev = (clap_event_param_value_t*)slot;
            memset(ev, 0, sizeof *ev);
            fillHeader(&ev->header, sizeof *ev, &e);
            ev->param_id = e.param_id;
            ev->cookie = (void*)(uintptr_t)e.cookie;
            ev->note_id = e.note_id;
            ev->port_index = e.port_index;
            ev->channel = e.channel;
            ev->key = e.key;
            ev->value = e.value;
            h = &ev->header;
            break;
        }
        case CLAP_EVENT_MIDI: {
            clap_event_midi_t* ev = (clap_event_midi_t*)slot;
            memset(ev, 0, sizeof *ev);
            fillHeader(&ev->header, sizeof *ev, &e);
            ev->port_index = (uint16_t)e.port_index;
            memcpy(ev->data, e.data, 3);
            h = &ev->header;
            break;
        }
        default:
            /* Note expressions, gestures, transports and other event
             * kinds are not bridged. */
            continue;
        }
        eventPtrs[eventCount++] = h;
    }
}

/* One-event list for delivering a parameter change through
 * clap_plugin_params_t.flush (CLAP plug-ins receive value changes as
 * events; there is no setter call). */
static const clap_event_header_t* singlePtr;

static uint32_t CLAP_ABI singleSize(const clap_input_events_t* list)
{
    (void)list;
    return 1;
}

static const clap_event_header_t* CLAP_ABI singleGet(const clap_input_events_t* list, uint32_t index)
{
    (void)list;
    return index == 0 ? singlePtr : NULL;
}

static int sendParamValue(uint32_t id, double value)
{
    if (!paramsExt)
        return -1;
    clap_event_param_value_t ev;
    memset(&ev, 0, sizeof ev);
    ev.header.size = sizeof ev;
    ev.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
    ev.header.type = CLAP_EVENT_PARAM_VALUE;
    ev.param_id = id;
    ev.cookie = NULL; /* the plug-in must handle a null cookie */
    ev.note_id = -1;
    ev.port_index = -1;
    ev.channel = -1;
    ev.key = -1;
    ev.value = value;
    singlePtr = &ev.header;
    clap_input_events_t list = { NULL, singleSize, singleGet };
    paramsExt->flush(plugin, &list, NULL);
    return 0;
}

/* ---- process ---- */

/* Plug-in -> host events are not bridged, but out_events must not be
 * NULL: plug-ins call try_push unconditionally. A stub that refuses
 * every event (accepted and dropped) keeps them alive. */
static bool CLAP_ABI outTryPush(const clap_output_events_t* list,
                                const clap_event_header_t* event)
{
    (void)list; (void)event;
    return false;
}

static const clap_output_events_t outEventsStub = { NULL, outTryPush };

static int clapProcess(void)
{
    uint32_t frames = sh->frames;
    if (frames == 0 || frames > BRIDGE_MAX_FRAMES)
        return -1;
    if (!activated || !processing)
        return -1;
    /* Transport, same shared fields as the VST2 mode. */
    playing = sh->i1;
    if (sh->i3) {
        ppqPos = sh->d0;
        ppqValid = 1;
    }
    tempo = sh->d1;
    int haveSeconds = sh->i2;
    if (haveSeconds)
        samplePos = sh->d2 * sampleRate;

    clap_event_transport_t transport;
    memset(&transport, 0, sizeof transport);
    transport.header.size = sizeof transport;
    transport.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
    transport.header.type = CLAP_EVENT_TRANSPORT;
    transport.flags = CLAP_TRANSPORT_HAS_TEMPO | CLAP_TRANSPORT_HAS_TIME_SIGNATURE;
    transport.tempo = tempo;
    transport.tsig_num = 4;
    transport.tsig_denom = 4;
    if (playing)
        transport.flags |= CLAP_TRANSPORT_IS_PLAYING;
    if (ppqValid) {
        transport.flags |= CLAP_TRANSPORT_HAS_BEATS_TIMELINE;
        transport.song_pos_beats = (clap_beattime)(ppqPos * (double)CLAP_BEATTIME_FACTOR);
    }
    if (haveSeconds) {
        transport.flags |= CLAP_TRANSPORT_HAS_SECONDS_TIMELINE;
        transport.song_pos_seconds = (clap_sectime)(sh->d2 * (double)CLAP_SECTIME_FACTOR);
    }

    /* Audio: direct pointers into the block, or bounce buffers when
     * the block is device memory (--map mode). */
    static float* inPtrs[BRIDGE_MAX_CHANNELS];
    static float* outPtrs[BRIDGE_MAX_CHANNELS];
    if (!poll_transport) {
        for (int32_t c = 0; c < numInputs; c++)
            inPtrs[c] = (float*)sh->inputs[c];
        for (int32_t c = 0; c < numOutputs; c++)
            outPtrs[c] = (float*)sh->outputs[c];
    } else {
        for (int32_t c = 0; c < numInputs; c++) {
            shm_read(bounceIn[c], sh->inputs[c], (size_t)frames * 4);
            inPtrs[c] = bounceIn[c];
        }
        for (int32_t c = 0; c < numOutputs; c++) {
            memset(bounceOut[c], 0, (size_t)frames * 4);
            outPtrs[c] = bounceOut[c];
        }
    }
    clap_audio_buffer_t inBuf = { inPtrs, NULL, (uint32_t)numInputs, 0, 0 };
    clap_audio_buffer_t outBuf = { outPtrs, NULL, (uint32_t)numOutputs, 0, 0 };

    buildEvents();

    clap_process_t proc;
    memset(&proc, 0, sizeof proc);
    proc.steady_time = steadyTime;
    proc.frames_count = frames;
    proc.transport = &transport;
    proc.audio_inputs = numInputs ? &inBuf : NULL;
    proc.audio_inputs_count = numInputs ? 1 : 0;
    proc.audio_outputs = numOutputs ? &outBuf : NULL;
    proc.audio_outputs_count = numOutputs ? 1 : 0;
    proc.in_events = &eventList;
    proc.out_events = &outEventsStub; /* accepted and dropped: not bridged */

    inProcess = 1;
    clap_process_status status = plugin->process(plugin, &proc);
    inProcess = 0;

    if (poll_transport)
        for (int32_t c = 0; c < numOutputs; c++)
            shm_write(sh->outputs[c], bounceOut[c], (size_t)frames * 4);

    steadyTime += frames;
    samplePos += frames;
    ppqPos += (double)frames / sampleRate * (tempo / 60.0);
    return status == CLAP_PROCESS_ERROR ? -1 : 0;
}

/* ---- state ---- */

/* Guest-internal fallback format for plug-ins without clap.state:
 * magic, version, count, then (id u32, value double) pairs. Recognized
 * on load and applied through param flush events. */
static const uint8_t CLAP_STATE_MAGIC[8] = { 'C', 'A', 'B', 'C', 'L', 'A', 'P', 1 };

static int64_t CLAP_ABI stateWrite(const clap_ostream_t* stream, const void* buffer, uint64_t size)
{
    size_t* len = (size_t*)stream->ctx;
    /* Written as a subtraction: *len + size could wrap for a
     * plugin-supplied size near UINT64_MAX. */
    if (size > BRIDGE_MAX_DATA - *len)
        return -1;
    memcpy(bounceData + *len, buffer, (size_t)size);
    *len += (size_t)size;
    return (int64_t)size;
}

static int clapGetState(void)
{
    size_t len = 0;
    if (stateExt) {
        clap_ostream_t stream = { &len, stateWrite };
        if (!stateExt->save(plugin, &stream))
            return -1;
    } else {
        if (!paramsExt)
            return -1; /* nothing to persist */
        uint32_t count = paramsExt->count(plugin);
        len = 16 + (size_t)count * 12;
        if (len > BRIDGE_MAX_DATA)
            return -2;
        memcpy(bounceData, CLAP_STATE_MAGIC, 8);
        uint32_t version = 1;
        memcpy(bounceData + 8, &version, 4);
        memcpy(bounceData + 12, &count, 4);
        for (uint32_t i = 0; i < count; i++) {
            clap_param_info_t info;
            memset(&info, 0, sizeof info);
            double v = 0.0;
            if (!paramsExt->get_info(plugin, i, &info) ||
                !paramsExt->get_value(plugin, info.id, &v))
                return -1;
            size_t off = 16 + (size_t)i * 12;
            memcpy(bounceData + off, &info.id, 4);
            memcpy(bounceData + off + 4, &v, 8);
        }
    }
    if (len > BRIDGE_MAX_DATA)
        return -2;
    if (poll_transport)
        shm_write(sh->data, bounceData, len);
    else
        memcpy((void*)sh->data, bounceData, len);
    sh->dataSize = (uint32_t)len;
    return 0;
}

struct StateReader {
    const uint8_t* data;
    size_t len;
    size_t pos;
};

static int64_t CLAP_ABI stateRead(const clap_istream_t* stream, void* buffer, uint64_t size)
{
    struct StateReader* r = (struct StateReader*)stream->ctx;
    size_t avail = r->len - r->pos;
    size_t n = size < avail ? (size_t)size : avail;
    memcpy(buffer, r->data + r->pos, n);
    r->pos += n;
    return (int64_t)n;
}

static int clapSetState(void)
{
    uint32_t n = sh->dataSize;
    if (n > BRIDGE_MAX_DATA)
        n = BRIDGE_MAX_DATA;
    if (poll_transport)
        shm_read(bounceData, sh->data, n);
    else
        memcpy(bounceData, (const void*)sh->data, n);
    if (n >= 16 && !memcmp(bounceData, CLAP_STATE_MAGIC, 8)) {
        uint32_t version, count;
        memcpy(&version, bounceData + 8, 4);
        memcpy(&count, bounceData + 12, 4);
        if (version != 1 || !paramsExt || n != 16 + (size_t)count * 12 ||
            count > paramsExt->count(plugin))
            return -1;
        for (uint32_t i = 0; i < count; i++) {
            uint32_t id;
            double v;
            memcpy(&id, bounceData + 16 + (size_t)i * 12, 4);
            memcpy(&v, bounceData + 16 + (size_t)i * 12 + 4, 8);
            if (sendParamValue(id, v) != 0)
                return -1;
        }
        return 0;
    }
    if (!stateExt)
        return -1;
    struct StateReader reader = { bounceData, n, 0 };
    clap_istream_t stream = { &reader, stateRead };
    return stateExt->load(plugin, &stream) ? 0 : -1;
}

/* ---- command dispatch (CLAP mode) ---- */

int clap_command(uint32_t cmd)
{
    if (!plugin && cmd != BRIDGE_CMD_CLOSE)
        return -1;
    switch (cmd) {
    case BRIDGE_CMD_PROCESS:
        return clapProcess();
    case BRIDGE_CMD_GET_STATE:
        return clapGetState();
    case BRIDGE_CMD_SET_STATE:
        return clapSetState();
    case BRIDGE_CMD_GET_LATENCY:
        /* clap.latency.get is only legal while activated; the front-end
         * queries it after activate and on latency-changed requests. */
        return (latencyExt && activated) ? (int32_t)latencyExt->get(plugin) : 0;
    case BRIDGE_CMD_TAIL_SIZE: {
        if (!tailExt)
            return 0;
        uint32_t t = tailExt->get(plugin);
        return t >= 0x7fffffffu ? 0x7fffffff : (int32_t)t; /* infinite tail */
    }
    case BRIDGE_CMD_CLAP_PARAM_COUNT:
        return paramsExt ? (int32_t)paramsExt->count(plugin) : 0;
    case BRIDGE_CMD_CLAP_PARAM_INFO: {
        if (!paramsExt)
            return -1;
        clap_param_info_t info;
        memset(&info, 0, sizeof info);
        if (!paramsExt->get_info(plugin, (uint32_t)sh->i0, &info))
            return -1;
        sh->i1 = (int32_t)info.id;
        sh->i2 = (int32_t)info.flags;
        sh->d0 = info.min_value;
        sh->d1 = info.max_value;
        sh->d2 = info.default_value;
        sh->u0 = (uint64_t)(uintptr_t)info.cookie;
        char name[CLAP_NAME_SIZE + 1];
        memcpy(name, info.name, CLAP_NAME_SIZE);
        name[CLAP_NAME_SIZE] = '\0';
        sh_text_out(name);
        return 0;
    }
    case BRIDGE_CMD_CLAP_PARAM_GET: {
        double v;
        if (!paramsExt || !paramsExt->get_value(plugin, (clap_id)sh->i0, &v))
            return -1;
        sh->d0 = v;
        return 0;
    }
    case BRIDGE_CMD_CLAP_PARAM_SET:
        return sendParamValue((uint32_t)sh->i0, sh->d0);
    case BRIDGE_CMD_CLAP_PARAM_VALUE_TO_TEXT: {
        char buf[256];
        if (!paramsExt ||
            !paramsExt->value_to_text(plugin, (clap_id)sh->i0, sh->d0, buf, sizeof buf))
            return -1;
        buf[sizeof buf - 1] = '\0';
        sh_text_out(buf);
        return 0;
    }
    case BRIDGE_CMD_CLAP_PARAM_TEXT_TO_VALUE: {
        const char* input = sh_text_in();
        double v;
        if (!paramsExt || !paramsExt->text_to_value(plugin, (clap_id)sh->i0, input, &v))
            return -1;
        sh->d0 = v;
        return 0;
    }
    case BRIDGE_CMD_ACTIVATE: {
        if (activated) {
            if (processing) {
                plugin->stop_processing(plugin);
                processing = 0;
            }
            plugin->deactivate(plugin);
            activated = 0;
        }
        double rate = sh->f0;
        int32_t minF = sh->i0, maxF = sh->i1;
        if (minF <= 0)
            minF = 1;
        if (maxF < minF)
            maxF = minF;
        if (maxF > BRIDGE_MAX_FRAMES)
            return -1;
        sampleRate = (float)rate;
        blockSize = maxF;
        activated = plugin->activate(plugin, rate, (uint32_t)minF, (uint32_t)maxF) ? 1 : 0;
        return activated ? 0 : -1;
    }
    case BRIDGE_CMD_DEACTIVATE:
        if (processing) {
            plugin->stop_processing(plugin);
            processing = 0;
        }
        if (activated) {
            plugin->deactivate(plugin);
            activated = 0;
        }
        return 0;
    case BRIDGE_CMD_START_PROCESS:
        if (!activated)
            return -1;
        if (processing)
            return 0; /* start_processing is [active & !processing] */
        processing = plugin->start_processing(plugin) ? 1 : 0;
        return processing ? 0 : -1;
    case BRIDGE_CMD_STOP_PROCESS:
        if (processing) {
            plugin->stop_processing(plugin);
            processing = 0;
        }
        return 0;
    case BRIDGE_CMD_RESET:
        if (!activated)
            return -1;
        plugin->reset(plugin);
        return 0;
    case BRIDGE_CMD_NOTE_PORT_COUNT:
        return sh->i0 ? (int32_t)noteInCount : 0;
    case BRIDGE_CMD_NOTE_PORT_INFO: {
        if (!sh->i1 || sh->i0 < 0 || (uint32_t)sh->i0 >= noteInCount)
            return -1;
        clap_note_port_info_t info;
        memset(&info, 0, sizeof info);
        if (notePortsExt) {
            if (!notePortsExt->get(plugin, (uint32_t)sh->i0, true, &info))
                return -1;
        } else {
            info.id = 0;
            info.supported_dialects = CLAP_NOTE_DIALECT_CLAP | CLAP_NOTE_DIALECT_MIDI;
            info.preferred_dialect = CLAP_NOTE_DIALECT_CLAP;
            snprintf(info.name, sizeof info.name, "Note Input");
        }
        sh->i2 = (int32_t)info.id;
        sh->i3 = (int32_t)info.supported_dialects;
        sh->i4 = (int32_t)info.preferred_dialect;
        char name[CLAP_NAME_SIZE + 1];
        memcpy(name, info.name, CLAP_NAME_SIZE);
        name[CLAP_NAME_SIZE] = '\0';
        sh_text_out(name);
        return 0;
    }
    case BRIDGE_CMD_PLUGIN_ID:
        sh_text_out(desc->id);
        return 0;
    case BRIDGE_CMD_CLOSE:
        if (processing) {
            plugin->stop_processing(plugin);
            processing = 0;
        }
        if (activated) {
            plugin->deactivate(plugin);
            activated = 0;
        }
        plugin->destroy(plugin);
        plugin = NULL;
        entry->deinit();
        entry = NULL;
        entryInitialized = 0;
        return 0;
    default:
        /* VST2-only commands (SET_RATE_BLOCK, MAINS, the normalized
         * param commands, programs, text probes) are not used in CLAP
         * mode; the front-end knows the format from OPEN. */
        return -1;
    }
}

uint32_t clap_take_requests(void)
{
    uint32_t r = pendingRequests;
    pendingRequests = 0;
    return r;
}

/* ---- --describe ---- */

int clap_describe(void* library, const char* path)
{
    const clap_plugin_entry_t* e = (const clap_plugin_entry_t*)dlsym(library, "clap_entry");
    if (!e)
        return -1;
    if (!e->init(path)) {
        fprintf(stderr, "bridge: %s: CLAP entry init failed\n", path);
        return -1;
    }
    const clap_plugin_factory_t* f =
        (const clap_plugin_factory_t*)e->get_factory(CLAP_PLUGIN_FACTORY_ID);
    uint32_t n = f ? f->get_plugin_count(f) : 0;
    dprintf(describeFd, "format: clap\n");
    int records = 0;
    for (uint32_t i = 0; i < n; i++) {
        const clap_plugin_descriptor_t* d = f->get_plugin_descriptor(f, i);
        if (!d)
            continue;
        /* One separator between descriptors; the first record follows
         * the format line directly. */
        if (records++)
            dprintf(describeFd, "--cab-describe-record\n");
        describeKey("id", d->id);
        describeKey("name", d->name);
        describeKey("vendor", d->vendor);
        describeKey("version", d->version);
        describeKey("description", d->description);
        if (d->features)
            for (const char* const* feat = d->features; *feat; feat++)
                describeKey("feature", *feat);
    }
    e->deinit();
    return n ? 0 : -1;
}
