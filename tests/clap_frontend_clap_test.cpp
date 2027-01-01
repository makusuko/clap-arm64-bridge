/* SPDX-License-Identifier: LGPL-3.0-or-later
 * clap-arm64-bridge -- run aarch64 VST2 and CLAP plug-ins on a foreign-arch host.
 *
 * Front-end test for the CLAP guest mode: loads the built front-end
 * .clap as a DAW would, with CAB_PLUGIN pointing at the aarch64 CLAP
 * test plug-in (tests/clap_test_plugin.c), and checks that the CLAP
 * surface passes through: real parameter ids/ranges/flags, text
 * conversion, note ports, latency/tail, lossless note events and state
 * round trip. Configure through the environment, like a DAW session:
 *
 *   CAB_PLUGIN=<aarch64 test_gain.clap> CAB_CLAP_ID=dev.clap-arm64-bridge.test-clap \
 *   CAB_QEMU=... CAB_SYSROOT=... CAB_BRIDGE=... \
 *   clap_frontend_clap_test FRONTEND.clap */
#include <clap/clap.h>
#include <clap/ext/audio-ports.h>
#include <clap/ext/latency.h>
#include <clap/ext/note-ports.h>
#include <clap/ext/params.h>
#include <clap/ext/state.h>
#include <clap/ext/tail.h>
#include <clap/factory/plugin-factory.h>
#include <clap/fixedpoint.h>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <string>
#include <vector>

static int failures = 0;

static void check(bool ok, const char* msg)
{
    printf("%s %s\n", ok ? "PASS" : "FAIL", msg);
    if (!ok) failures++;
}

struct EventList {
    std::vector<const clap_event_header*> events;

    static uint32_t CLAP_ABI size(const clap_input_events* list)
    {
        return (uint32_t)static_cast<EventList*>(list->ctx)->events.size();
    }
    static const clap_event_header* CLAP_ABI get(const clap_input_events* list, uint32_t index)
    {
        return static_cast<EventList*>(list->ctx)->events[index];
    }
};

static bool CLAP_ABI outTryPush(const clap_output_events*, const clap_event_header*)
{
    return true;
}

/* The test host performs main-thread work immediately (CLAP allows
 * both immediate and queued request_callback execution). */
static const clap_plugin* g_plugin = nullptr;

static void CLAP_ABI hostRequestCallback(const clap_host*)
{
    if (g_plugin)
        g_plugin->on_main_thread(g_plugin);
}
static void CLAP_ABI hostRequestRestart(const clap_host*) {}
static void CLAP_ABI hostRequestProcess(const clap_host*) {}
static void CLAP_ABI hostParamsRescan(const clap_host*, clap_param_rescan_flags) {}
static void CLAP_ABI hostParamsClear(const clap_host*, clap_id, clap_param_clear_flags) {}
static void CLAP_ABI hostParamsRequestFlush(const clap_host*) {}
static void CLAP_ABI hostLatencyChanged(const clap_host*) {}

static const clap_host_params hostParams = {
    hostParamsRescan, hostParamsClear, hostParamsRequestFlush
};
static const clap_host_latency hostLatency = { hostLatencyChanged };

static const void* CLAP_ABI hostGetExtension(const clap_host*, const char* id)
{
    if (!strcmp(id, CLAP_EXT_PARAMS)) return &hostParams;
    if (!strcmp(id, CLAP_EXT_LATENCY)) return &hostLatency;
    return nullptr;
}

struct OutStream {
    std::vector<uint8_t> bytes;
    static int64_t CLAP_ABI write(const clap_ostream* s, const void* buffer, uint64_t size)
    {
        OutStream* self = static_cast<OutStream*>(s->ctx);
        const uint8_t* p = static_cast<const uint8_t*>(buffer);
        self->bytes.insert(self->bytes.end(), p, p + size);
        return (int64_t)size;
    }
};

struct InStream {
    const std::vector<uint8_t>* bytes;
    size_t pos = 0;
    static int64_t CLAP_ABI read(const clap_istream* s, void* buffer, uint64_t size)
    {
        InStream* self = static_cast<InStream*>(s->ctx);
        size_t avail = self->bytes->size() - self->pos;
        size_t n = size < avail ? (size_t)size : avail;
        memcpy(buffer, self->bytes->data() + self->pos, n);
        self->pos += n;
        return (int64_t)n;
    }
};

int main(int argc, char** argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: clap_frontend_clap_test FRONTEND.clap\n");
        return 2;
    }
    void* lib = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (!lib) {
        fprintf(stderr, "dlopen: %s\n", dlerror());
        return 1;
    }
    const clap_plugin_entry* entry = (const clap_plugin_entry*)dlsym(lib, "clap_entry");
    if (!entry) {
        fprintf(stderr, "no clap_entry symbol\n");
        return 1;
    }
    check(entry->init(argv[1]), "clap entry init");
    const clap_plugin_factory* factory =
        (const clap_plugin_factory*)entry->get_factory(CLAP_PLUGIN_FACTORY_ID);
    check(factory != nullptr, "plugin factory");
    if (!factory) return 1;
    const clap_plugin_descriptor* desc = factory->get_plugin_descriptor(factory, 0);
    /* CAB_CLAP_ID must pass through verbatim as the front-end id. */
    const char* wantId = getenv("CAB_CLAP_ID");
    check(desc && wantId && strcmp(desc->id, wantId) == 0, "descriptor id == CAB_CLAP_ID");
    /* The description carries the [arm64] marker as a prefix: the guest's
     * own description (CAB_DESCRIPTION) wins, then the generic fallback
     * with the catalog kind (CAB_TYPE), then the bridge itself. The id
     * and display name stay 1:1; no project format resolves by
     * description. Expectations build from the CAB_* inputs, never from
     * the descriptor under test; the version comes from CAB_BRIDGE_VERSION
     * (build.sh reads it from packaging), so a wrong BRIDGE_VERSION fails.
     * When both CAB_DESCRIPTION and CAB_TYPE are set, the description must
     * win (tier precedence). */
    check(desc && desc->name, "descriptor name present");
    if (desc && desc->name) {
        const char* own = getenv("CAB_DESCRIPTION");
        const char* kind = getenv("CAB_TYPE");
        const char* nameEnv = getenv("CAB_NAME");
        const char* ver = getenv("CAB_BRIDGE_VERSION");
        const std::string base = nameEnv && *nameEnv ? nameEnv : "clap-arm64-bridge";
        /* Mirrors the front-end: the bridge's own name is dropped from
         * the generic tiers. */
        const std::string namePrefix = base == "clap-arm64-bridge" ? "" : base + ", ";
        std::string want;
        if (own && *own)
            want = std::string("[arm64] ") + own;
        else if (kind && *kind)
            want = std::string("[arm64] ") + namePrefix + "bridged, " + kind;
        else
            want = std::string("[arm64] ") + namePrefix + "bridged by clap-arm64-bridge "
                + (ver ? ver : "");
        check(desc->description && want == desc->description,
              "descriptor description carries the [arm64] marker");
    }
    if (desc)
        printf("     id=%s name=%s\n", desc->id, desc->name);

    clap_host host = {
        CLAP_VERSION, nullptr,
        "clap-frontend-clap-test", "clap-arm64-bridge", "", "0.1",
        hostGetExtension, hostRequestRestart, hostRequestProcess, hostRequestCallback
    };
    const clap_plugin* plugin = factory->create_plugin(factory, &host, desc->id);
    check(plugin != nullptr, "create plug-in instance");
    if (!plugin) return 1;
    g_plugin = plugin;
    check(plugin->init(plugin), "plug-in init (CAB_PLUGIN must point at the aarch64 .clap)");

    /* Parameters pass through with real ids, ranges and flags. */
    const clap_plugin_params* params =
        (const clap_plugin_params*)plugin->get_extension(plugin, CLAP_EXT_PARAMS);
    check(params != nullptr, "clap.params extension");
    if (params) {
        check(params->count(plugin) == 2, "two parameters");
        clap_param_info info {};
        check(params->get_info(plugin, 0, &info) && info.id == 100 &&
              strcmp(info.name, "Gain") == 0 && info.min_value == 0.0 &&
              info.max_value == 1.0 && info.default_value == 1.0,
              "param 0: id 100, Gain, range 0..1, default 1");
        check(params->get_info(plugin, 1, &info) && info.id == 101 &&
              (info.flags & CLAP_PARAM_IS_STEPPED) && info.max_value == 2.0,
              "param 1: id 101, stepped, max 2");
        double value = 0.0;
        check(params->get_value(plugin, 100, &value) && std::fabs(value - 1.0) < 1e-9,
              "gain default 1.0 via id");
        char text[64];
        check(params->value_to_text(plugin, 101, 1.0, text, sizeof text) &&
              strcmp(text, "Half") == 0, "mode value_to_text(1.0) == Half");
        check(params->text_to_value(plugin, 101, "Full", &value) && value == 2.0,
              "mode text_to_value(Full) == 2.0");
        /* text_to_value is a pure conversion; applying goes through a
         * param flush event. */
        clap_event_param_value mv {};
        mv.header.size = sizeof(mv);
        mv.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
        mv.header.type = CLAP_EVENT_PARAM_VALUE;
        mv.param_id = 101;
        mv.value = 2.0;
        EventList mlist;
        mlist.events = { &mv.header };
        clap_input_events minEvents = { &mlist, EventList::size, EventList::get };
        params->flush(plugin, &minEvents, nullptr);
        check(params->get_value(plugin, 101, &value) && value == 2.0,
              "mode applied through the front-end");
    }

    /* Note and audio ports mirrored from the guest. */
    const clap_plugin_note_ports* notePorts =
        (const clap_plugin_note_ports*)plugin->get_extension(plugin, CLAP_EXT_NOTE_PORTS);
    check(notePorts && notePorts->count(plugin, true) == 1 &&
          notePorts->count(plugin, false) == 0, "one note input, no outputs");
    if (notePorts) {
        clap_note_port_info npi {};
        check(notePorts->get(plugin, 0, true, &npi) &&
              (npi.supported_dialects & CLAP_NOTE_DIALECT_CLAP) &&
              (npi.supported_dialects & CLAP_NOTE_DIALECT_MIDI), "note port dialects");
    }
    const clap_plugin_audio_ports* audioPorts =
        (const clap_plugin_audio_ports*)plugin->get_extension(plugin, CLAP_EXT_AUDIO_PORTS);
    check(audioPorts && audioPorts->count(plugin, true) == 1 &&
          audioPorts->count(plugin, false) == 1, "one audio port per direction");
    if (audioPorts) {
        clap_audio_port_info api {};
        check(audioPorts->get(plugin, 0, false, &api) && api.channel_count == 2,
              "stereo output port");
    }

    const clap_plugin_latency* latency =
        (const clap_plugin_latency*)plugin->get_extension(plugin, CLAP_EXT_LATENCY);
    const clap_plugin_tail* tail =
        (const clap_plugin_tail*)plugin->get_extension(plugin, CLAP_EXT_TAIL);
    check(latency != nullptr && tail != nullptr, "latency and tail extensions");

    check(plugin->activate(plugin, 48000.0, 32, 512), "activate");
    if (latency)
        check(latency->get(plugin) == 32, "latency 32 through the front-end");
    if (tail)
        check(tail->get(plugin) == 64, "tail 64 through the front-end");
    check(plugin->start_processing(plugin), "start processing");

    const int frames = 256;
    std::vector<float> inL(frames), inR(frames), outL(frames, 0.0f), outR(frames, 0.0f);
    for (int i = 0; i < frames; i++) {
        inL[i] = 0.5f;
        inR[i] = 0.25f;
    }
    float* inChans[2] = { inL.data(), inR.data() };
    float* outChans[2] = { outL.data(), outR.data() };
    clap_audio_buffer inBuf = { inChans, nullptr, 2, 0, 0 };
    clap_audio_buffer outBuf = { outChans, nullptr, 2, 0, 0 };

    /* Lossless note event: note_id and double velocity must survive. */
    clap_event_note note {};
    note.header.size = sizeof(note);
    note.header.time = 0;
    note.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
    note.header.type = CLAP_EVENT_NOTE_ON;
    note.note_id = 7;
    note.channel = 0;
    note.key = 64;
    note.velocity = 0.5;

    clap_event_param_value pv {};
    pv.header.size = sizeof(pv);
    pv.header.time = 0;
    pv.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
    pv.header.type = CLAP_EVENT_PARAM_VALUE;
    pv.param_id = 100;
    pv.value = 0.25;

    EventList list;
    list.events = { &note.header, &pv.header };
    clap_input_events inEvents = { &list, EventList::size, EventList::get };
    clap_output_events outEvents = { nullptr, outTryPush };

    clap_event_transport transport {};
    transport.header.size = sizeof(transport);
    transport.flags = CLAP_TRANSPORT_IS_PLAYING | CLAP_TRANSPORT_HAS_TEMPO |
                      CLAP_TRANSPORT_HAS_BEATS_TIMELINE | CLAP_TRANSPORT_HAS_SECONDS_TIMELINE;
    transport.song_pos_beats = (clap_beattime)(16.0 * (double)CLAP_BEATTIME_FACTOR);
    transport.song_pos_seconds = (clap_sectime)(8.0 * (double)CLAP_SECTIME_FACTOR);
    transport.tempo = 120.0;

    clap_process proc {};
    proc.frames_count = frames;
    proc.transport = &transport;
    proc.audio_inputs = &inBuf;
    proc.audio_outputs = &outBuf;
    proc.audio_inputs_count = 1;
    proc.audio_outputs_count = 1;
    proc.in_events = &inEvents;
    proc.out_events = &outEvents;

    check(plugin->process(plugin, &proc) == CLAP_PROCESS_CONTINUE, "process returns CONTINUE");
    bool audioOk = true;
    for (int i = 0; i < frames; i++) {
        if (!std::isfinite(outL[i]) || !std::isfinite(outR[i])) audioOk = false;
        if (std::fabs(outL[i] - inL[i] * 0.25f) > 1e-6f) audioOk = false;
        if (std::fabs(outR[i] - inR[i] * 0.25f) > 1e-6f) audioOk = false;
    }
    check(audioOk, "audio == input * 0.25 (param event through the front-end)");

    /* State round trip through the front-end; the blob also carries the
     * note tracking, proving the note event arrived intact. */
    const clap_plugin_state* state =
        (const clap_plugin_state*)plugin->get_extension(plugin, CLAP_EXT_STATE);
    check(state != nullptr, "clap.state extension");
    if (state) {
        OutStream out;
        clap_ostream ostream = { &out, OutStream::write };
        check(state->save(plugin, &ostream) && out.bytes.size() == 40,
              "state save returns the 40-byte blob");
        int32_t lastKey = -1;
        double lastVelocity = 0.0;
        if (out.bytes.size() == 40) {
            memcpy(&lastKey, out.bytes.data() + 24, 4);
            memcpy(&lastVelocity, out.bytes.data() + 28, 8);
        }
        check(lastKey == 64, "note key reached the guest through the front-end");
        check(std::fabs(lastVelocity - 0.5) < 1e-9, "note velocity survived as double");

        /* Change gain, then load the saved state back. */
        clap_event_param_value pv2 {};
        pv2.header.size = sizeof(pv2);
        pv2.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
        pv2.header.type = CLAP_EVENT_PARAM_VALUE;
        pv2.param_id = 100;
        pv2.value = 0.75;
        EventList list2;
        list2.events = { &pv2.header };
        clap_input_events inEvents2 = { &list2, EventList::size, EventList::get };
        if (params)
            params->flush(plugin, &inEvents2, nullptr);
        double value = 0.0;
        check(params && params->get_value(plugin, 100, &value) && std::fabs(value - 0.75) < 1e-9,
              "gain changed to 0.75 before load");
        InStream in { &out.bytes, 0 };
        clap_istream istream = { &in, InStream::read };
        check(state->load(plugin, &istream), "state load");
        check(params && params->get_value(plugin, 100, &value) && std::fabs(value - 0.25) < 1e-9,
              "state restore brought gain back to 0.25");
    }

    check(plugin->reset != nullptr, "reset present");
    plugin->reset(plugin);
    plugin->stop_processing(plugin);
    plugin->deactivate(plugin);
    plugin->destroy(plugin);
    entry->deinit();
    dlclose(lib);

    if (failures) {
        printf("RESULT: %d FAILURES\n", failures);
        return 1;
    }
    printf("RESULT: ALL PASS (CLAP guest through the front-end)\n");
    return 0;
}
