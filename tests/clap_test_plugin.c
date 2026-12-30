/* SPDX-License-Identifier: LGPL-3.0-or-later
 * clap-arm64-bridge -- run aarch64 VST2 and CLAP plug-ins on a foreign-arch host.
 *
 * Test plug-in for the CLAP guest mode, built for aarch64 and loaded
 * through the bridge. Mirrors tests/test_plugin.c (stereo gain) and
 * adds the CLAP-specific surface the guest host must carry: real
 * parameter ids and ranges, a stepped enum parameter with custom
 * value_to_text/text_to_value, note input tracking (verified through
 * the state blob), clap.state, latency and tail extensions. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <clap/audio-buffer.h>
#include <clap/entry.h>
#include <clap/events.h>
#include <clap/host.h>
#include <clap/id.h>
#include <clap/plugin.h>
#include <clap/process.h>
#include <clap/stream.h>
#include <clap/version.h>
#include <clap/ext/audio-ports.h>
#include <clap/ext/latency.h>
#include <clap/ext/note-ports.h>
#include <clap/ext/params.h>
#include <clap/ext/state.h>
#include <clap/ext/tail.h>
#include <clap/factory/plugin-factory.h>

#define TEST_CLAP_ID "dev.clap-arm64-bridge.test-clap"
#define PARAM_GAIN 100
#define PARAM_MODE 101

/* State blob layout (host-internal, little-endian):
 * magic[8], version u32, gain double, mode u32, lastKey i32,
 * lastVelocity double, noteOns u32. */
static const uint8_t STATE_MAGIC[8] = { 'C', 'A', 'B', 'T', 'E', 'S', 'T', 1 };
#define STATE_SIZE (8 + 4 + 8 + 4 + 4 + 8 + 4)

typedef struct {
    clap_plugin_t plugin;
    double gain;
    uint32_t mode;
    int32_t lastKey;
    double lastVelocity;
    uint32_t noteOns;
} TestPlugin;

static void applyParam(TestPlugin* p, uint32_t id, double value)
{
    if (id == PARAM_GAIN) {
        if (value < 0.0) value = 0.0;
        if (value > 1.0) value = 1.0;
        p->gain = value;
    } else if (id == PARAM_MODE) {
        int m = (int)(value + 0.5);
        if (m < 0) m = 0;
        if (m > 2) m = 2;
        p->mode = (uint32_t)m;
    }
}

/* ---- clap.params ---- */

static uint32_t CLAP_ABI paramsCount(const clap_plugin_t* plugin)
{
    (void)plugin;
    return 2;
}

static bool CLAP_ABI paramsGetInfo(const clap_plugin_t* plugin, uint32_t index,
                                   clap_param_info_t* info)
{
    (void)plugin;
    memset(info, 0, sizeof *info);
    if (index == 0) {
        info->id = PARAM_GAIN;
        info->flags = CLAP_PARAM_IS_AUTOMATABLE;
        snprintf(info->name, sizeof info->name, "Gain");
        info->min_value = 0.0;
        info->max_value = 1.0;
        info->default_value = 1.0;
        return true;
    }
    if (index == 1) {
        info->id = PARAM_MODE;
        info->flags = CLAP_PARAM_IS_AUTOMATABLE | CLAP_PARAM_IS_STEPPED | CLAP_PARAM_IS_ENUM;
        snprintf(info->name, sizeof info->name, "Mode");
        info->min_value = 0.0;
        info->max_value = 2.0;
        info->default_value = 0.0;
        return true;
    }
    return false;
}

static bool CLAP_ABI paramsGetValue(const clap_plugin_t* plugin, clap_id id, double* out)
{
    TestPlugin* p = (TestPlugin*)plugin->plugin_data;
    if (id == PARAM_GAIN) { *out = p->gain; return true; }
    if (id == PARAM_MODE) { *out = (double)p->mode; return true; }
    return false;
}

static const char* const modeNames[3] = { "Off", "Half", "Full" };

static bool CLAP_ABI paramsValueToText(const clap_plugin_t* plugin, clap_id id, double value,
                                       char* out, uint32_t cap)
{
    (void)plugin;
    if (id == PARAM_GAIN) {
        snprintf(out, cap, "%.2f", value);
        return true;
    }
    if (id == PARAM_MODE) {
        int m = (int)(value + 0.5);
        if (m < 0 || m > 2)
            return false;
        snprintf(out, cap, "%s", modeNames[m]);
        return true;
    }
    return false;
}

static bool CLAP_ABI paramsTextToValue(const clap_plugin_t* plugin, clap_id id,
                                       const char* text, double* out)
{
    (void)plugin;
    if (id == PARAM_GAIN) {
        char* end = NULL;
        double v = strtod(text, &end);
        if (end == text)
            return false;
        if (v < 0.0) v = 0.0;
        if (v > 1.0) v = 1.0;
        *out = v;
        return true;
    }
    if (id == PARAM_MODE) {
        for (int m = 0; m < 3; m++) {
            if (!strcmp(text, modeNames[m])) {
                *out = (double)m;
                return true;
            }
        }
        return false;
    }
    return false;
}

static void CLAP_ABI paramsFlush(const clap_plugin_t* plugin, const clap_input_events_t* in,
                                 const clap_output_events_t* out)
{
    TestPlugin* p = (TestPlugin*)plugin->plugin_data;
    (void)out;
    if (!in)
        return;
    uint32_t n = in->size(in);
    for (uint32_t i = 0; i < n; i++) {
        const clap_event_header_t* h = in->get(in, i);
        if (h && h->space_id == CLAP_CORE_EVENT_SPACE_ID && h->type == CLAP_EVENT_PARAM_VALUE) {
            const clap_event_param_value_t* pv = (const clap_event_param_value_t*)h;
            applyParam(p, pv->param_id, pv->value);
        }
    }
}

static const clap_plugin_params_t paramsExt = {
    paramsCount, paramsGetInfo, paramsGetValue, paramsValueToText, paramsTextToValue, paramsFlush
};

/* ---- clap.state ---- */

static bool CLAP_ABI stateSave(const clap_plugin_t* plugin, const clap_ostream_t* stream)
{
    TestPlugin* p = (TestPlugin*)plugin->plugin_data;
    uint8_t buf[STATE_SIZE];
    uint32_t version = 1;
    memcpy(buf + 0, STATE_MAGIC, 8);
    memcpy(buf + 8, &version, 4);
    memcpy(buf + 12, &p->gain, 8);
    memcpy(buf + 20, &p->mode, 4);
    memcpy(buf + 24, &p->lastKey, 4);
    memcpy(buf + 28, &p->lastVelocity, 8);
    memcpy(buf + 36, &p->noteOns, 4);
    return stream->write(stream, buf, sizeof buf) == (int64_t)sizeof buf;
}

static bool CLAP_ABI stateLoad(const clap_plugin_t* plugin, const clap_istream_t* stream)
{
    TestPlugin* p = (TestPlugin*)plugin->plugin_data;
    uint8_t buf[STATE_SIZE];
    size_t off = 0;
    while (off < sizeof buf) {
        int64_t n = stream->read(stream, buf + off, sizeof buf - off);
        if (n <= 0)
            return false;
        off += (size_t)n;
    }
    /* Refuse trailing garbage: one more byte must be EOF. */
    uint8_t extra;
    if (stream->read(stream, &extra, 1) != 0)
        return false;
    uint32_t version;
    memcpy(&version, buf + 8, 4);
    if (memcmp(buf, STATE_MAGIC, 8) != 0 || version != 1)
        return false;
    memcpy(&p->gain, buf + 12, 8);
    memcpy(&p->mode, buf + 20, 4);
    memcpy(&p->lastKey, buf + 24, 4);
    memcpy(&p->lastVelocity, buf + 28, 8);
    memcpy(&p->noteOns, buf + 36, 4);
    return true;
}

static const clap_plugin_state_t stateExt = { stateSave, stateLoad };

/* ---- clap.audio-ports / clap.note-ports ---- */

static uint32_t CLAP_ABI audioPortsCount(const clap_plugin_t* plugin, bool isInput)
{
    (void)plugin; (void)isInput;
    return 1;
}

static bool CLAP_ABI audioPortsGet(const clap_plugin_t* plugin, uint32_t index, bool isInput,
                                   clap_audio_port_info_t* info)
{
    (void)plugin;
    if (index != 0)
        return false;
    memset(info, 0, sizeof *info);
    info->id = isInput ? 0 : 1;
    snprintf(info->name, sizeof info->name, "%s", isInput ? "Input" : "Output");
    info->flags = CLAP_AUDIO_PORT_IS_MAIN;
    info->channel_count = 2;
    info->port_type = CLAP_PORT_STEREO;
    info->in_place_pair = CLAP_INVALID_ID;
    return true;
}

static const clap_plugin_audio_ports_t audioPortsExt = { audioPortsCount, audioPortsGet };

static uint32_t CLAP_ABI notePortsCount(const clap_plugin_t* plugin, bool isInput)
{
    (void)plugin;
    return isInput ? 1 : 0;
}

static bool CLAP_ABI notePortsGet(const clap_plugin_t* plugin, uint32_t index, bool isInput,
                                  clap_note_port_info_t* info)
{
    (void)plugin;
    if (!isInput || index != 0)
        return false;
    memset(info, 0, sizeof *info);
    info->id = 0;
    info->supported_dialects = CLAP_NOTE_DIALECT_CLAP | CLAP_NOTE_DIALECT_MIDI;
    info->preferred_dialect = CLAP_NOTE_DIALECT_CLAP;
    snprintf(info->name, sizeof info->name, "Note Input");
    return true;
}

static const clap_plugin_note_ports_t notePortsExt = { notePortsCount, notePortsGet };

/* ---- clap.latency / clap.tail ---- */

static uint32_t CLAP_ABI latencyGet(const clap_plugin_t* plugin)
{
    (void)plugin;
    return 32;
}

static const clap_plugin_latency_t latencyExt = { latencyGet };

static uint32_t CLAP_ABI tailGet(const clap_plugin_t* plugin)
{
    (void)plugin;
    return 64;
}

static const clap_plugin_tail_t tailExt = { tailGet };

/* ---- plugin ---- */

static bool CLAP_ABI testInit(const clap_plugin_t* plugin)
{
    (void)plugin;
    return true;
}

static void CLAP_ABI testDestroy(const clap_plugin_t* plugin)
{
    free(plugin->plugin_data);
}

static bool CLAP_ABI testActivate(const clap_plugin_t* plugin, double rate,
                                  uint32_t minFrames, uint32_t maxFrames)
{
    (void)plugin; (void)rate; (void)minFrames; (void)maxFrames;
    return true;
}

static void CLAP_ABI testDeactivate(const clap_plugin_t* plugin)
{
    (void)plugin;
}

static bool CLAP_ABI testStartProcessing(const clap_plugin_t* plugin)
{
    (void)plugin;
    return true;
}

static void CLAP_ABI testStopProcessing(const clap_plugin_t* plugin)
{
    (void)plugin;
}

static void CLAP_ABI testReset(const clap_plugin_t* plugin)
{
    TestPlugin* p = (TestPlugin*)plugin->plugin_data;
    p->lastKey = -1;
    p->lastVelocity = 0.0;
    p->noteOns = 0;
}

static clap_process_status CLAP_ABI testProcess(const clap_plugin_t* plugin,
                                                const clap_process_t* proc)
{
    TestPlugin* p = (TestPlugin*)plugin->plugin_data;
    const clap_input_events_t* evs = proc->in_events;
    uint32_t n = evs ? evs->size(evs) : 0;
    for (uint32_t i = 0; i < n; i++) {
        const clap_event_header_t* h = evs->get(evs, i);
        if (!h || h->space_id != CLAP_CORE_EVENT_SPACE_ID)
            continue;
        if (h->type == CLAP_EVENT_NOTE_ON) {
            const clap_event_note_t* nt = (const clap_event_note_t*)h;
            p->lastKey = nt->key;
            p->lastVelocity = nt->velocity;
            p->noteOns++;
        } else if (h->type == CLAP_EVENT_PARAM_VALUE) {
            const clap_event_param_value_t* pv = (const clap_event_param_value_t*)h;
            applyParam(p, pv->param_id, pv->value);
        }
    }
    for (uint32_t port = 0; port < proc->audio_outputs_count; port++) {
        clap_audio_buffer_t* out = &proc->audio_outputs[port];
        const clap_audio_buffer_t* in =
            port < proc->audio_inputs_count ? &proc->audio_inputs[port] : NULL;
        for (uint32_t ch = 0; ch < out->channel_count; ch++) {
            float* o = out->data32[ch];
            const float* i = (in && ch < in->channel_count) ? in->data32[ch] : NULL;
            for (uint32_t f = 0; f < proc->frames_count; f++)
                o[f] = i ? i[f] * (float)p->gain : 0.0f;
        }
    }
    return CLAP_PROCESS_CONTINUE;
}

static const void* CLAP_ABI testGetExtension(const clap_plugin_t* plugin, const char* id)
{
    (void)plugin;
    if (!strcmp(id, CLAP_EXT_PARAMS)) return &paramsExt;
    if (!strcmp(id, CLAP_EXT_STATE)) return &stateExt;
    if (!strcmp(id, CLAP_EXT_AUDIO_PORTS)) return &audioPortsExt;
    if (!strcmp(id, CLAP_EXT_NOTE_PORTS)) return &notePortsExt;
    if (!strcmp(id, CLAP_EXT_LATENCY)) return &latencyExt;
    if (!strcmp(id, CLAP_EXT_TAIL)) return &tailExt;
    return NULL;
}

static void CLAP_ABI testOnMainThread(const clap_plugin_t* plugin)
{
    (void)plugin;
}

static const char* const pluginFeatures[] = {
    CLAP_PLUGIN_FEATURE_AUDIO_EFFECT,
    CLAP_PLUGIN_FEATURE_STEREO,
    NULL
};

static const clap_plugin_descriptor_t descriptor = {
    CLAP_VERSION,
    TEST_CLAP_ID,
    "CAB Test CLAP",
    "clap-arm64-bridge",
    "",
    "",
    "",
    "1.0.0",
    "Test plug-in for the CLAP guest mode",
    pluginFeatures
};

static uint32_t CLAP_ABI factoryGetCount(const clap_plugin_factory_t* factory)
{
    (void)factory;
    return 1;
}

static const clap_plugin_descriptor_t* CLAP_ABI factoryGetDescriptor(
    const clap_plugin_factory_t* factory, uint32_t index)
{
    (void)factory;
    return index == 0 ? &descriptor : NULL;
}

static const clap_plugin_t* CLAP_ABI factoryCreatePlugin(const clap_plugin_factory_t* factory,
                                                         const clap_host_t* host,
                                                         const char* pluginId)
{
    (void)factory; (void)host;
    if (strcmp(pluginId, TEST_CLAP_ID) != 0)
        return NULL;
    TestPlugin* p = (TestPlugin*)calloc(1, sizeof(TestPlugin));
    if (!p)
        return NULL;
    p->gain = 1.0;
    p->mode = 0;
    p->lastKey = -1;
    p->plugin.desc = &descriptor;
    p->plugin.plugin_data = p;
    p->plugin.init = testInit;
    p->plugin.destroy = testDestroy;
    p->plugin.activate = testActivate;
    p->plugin.deactivate = testDeactivate;
    p->plugin.start_processing = testStartProcessing;
    p->plugin.stop_processing = testStopProcessing;
    p->plugin.reset = testReset;
    p->plugin.process = testProcess;
    p->plugin.get_extension = testGetExtension;
    p->plugin.on_main_thread = testOnMainThread;
    return &p->plugin;
}

static const clap_plugin_factory_t factory = {
    factoryGetCount, factoryGetDescriptor, factoryCreatePlugin
};

static bool CLAP_ABI entryInit(const char* path)
{
    (void)path;
    return true;
}

static void CLAP_ABI entryDeinit(void)
{
}

static const void* CLAP_ABI entryGetFactory(const char* factoryId)
{
    if (!strcmp(factoryId, CLAP_PLUGIN_FACTORY_ID))
        return &factory;
    return NULL;
}

CLAP_EXPORT const clap_plugin_entry_t clap_entry = {
    CLAP_VERSION, entryInit, entryDeinit, entryGetFactory
};
