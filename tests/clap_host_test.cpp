/* SPDX-License-Identifier: LGPL-3.0-or-later
 * clap-arm64-bridge -- run aarch64 VST2 plug-ins on a foreign-arch host.
 *
 * A minimal CLAP host that loads the built .clap, instantiates it and
 * processes audio through it -- the same chain a DAW would drive, without
 * needing a DAW. The bridged plug-in is configured through the same
 * CAB_* environment variables a DAW session would use. Usage:
 *
 *   clap_host_test PLUGIN.clap */
#include <clap/clap.h>
#include <clap/ext/params.h>
#include <clap/ext/state.h>
#include <clap/factory/plugin-factory.h>
#include <clap/fixedpoint.h>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <fstream>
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

/* Records out_events pushed by the plug-in. try_push data is
 * transient (the front-end pushes stack locals), so each event is
 * copied during the call, as the CLAP spec requires of hosts. */
static std::vector<std::vector<uint8_t>> g_outEvents;

static bool CLAP_ABI outTryPush(const clap_output_events*, const clap_event_header* h)
{
    if (h && h->size >= sizeof(clap_event_header) && h->size <= 256)
        g_outEvents.emplace_back((const uint8_t*)h, (const uint8_t*)h + h->size);
    return true;
}

static const void* CLAP_ABI hostGetExtension(const clap_host*, const char*)
{
    return nullptr;
}
static void CLAP_ABI hostRequestRestart(const clap_host*) {}
static void CLAP_ABI hostRequestProcess(const clap_host*) {}
static void CLAP_ABI hostRequestCallback(const clap_host*) {}

/* The descriptor id a wrapper must present: the config file next to it
 * declares the identity (clap_id verbatim for CLAP guests, else the
 * uid-derived scheme). The parsing mirrors the front-end's loadConfig
 * (trim, '#' comments; the front-end lets CAB_* env override the conf,
 * which the real-plug-in test clears). Without a conf the in-tree
 * fixture's dev prefix applies. Returns false when no conf exists. */
static std::string trimConf(const std::string& s)
{
    const size_t b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos)
        return "";
    const size_t e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1);
}

static bool expectedId(const char* clapPath, std::string& out)
{
    std::ifstream f(std::string(clapPath) + ".conf");
    if (!f)
        return false;
    std::string clapId, uid, id, line;
    while (std::getline(f, line)) {
        const size_t hash = line.find('#');
        if (hash != std::string::npos)
            line.resize(hash);
        const size_t eq = line.find('=');
        if (eq == std::string::npos)
            continue;
        const std::string key = trimConf(line.substr(0, eq));
        const std::string val = trimConf(line.substr(eq + 1));
        if (key == "clap_id") clapId = val;
        else if (key == "uid") uid = val;
        else if (key == "id") id = val;
    }
    if (!clapId.empty())
        out = clapId;
    else {
        const std::string& suffix = !uid.empty() ? uid : id;
        out = suffix.empty() ? "dev.clap-arm64-bridge"
                             : "dev.clap-arm64-bridge." + suffix;
    }
    return true;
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

int main(int argc, char** argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: clap_host_test PLUGIN.clap [smoke]\n");
        return 2;
    }
    /* smoke: only check that the plug-in loads, activates and processes
     * without crashing -- skip the test-gain-specific value checks. */
    const bool smoke = argc > 2 && strcmp(argv[2], "smoke") == 0;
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
    check(factory->get_plugin_count(factory) == 1, "factory lists one plug-in");
    const clap_plugin_descriptor* desc = factory->get_plugin_descriptor(factory, 0);
    std::string wantId;
    if (expectedId(argv[1], wantId))
        check(desc && wantId == desc->id, "plug-in descriptor id (config file)");
    else
        check(desc && strncmp(desc->id, "dev.clap-arm64-bridge", 21) == 0, "plug-in descriptor id");
    if (desc) {
        printf("     id=%s name=%s\n", desc->id, desc->name);
        if (desc->description)
            printf("     description=%s\n", desc->description);
    }

    clap_host host = {
        CLAP_VERSION, nullptr,
        "clap-host-test", "clap-arm64-bridge", "", "0.1",
        hostGetExtension, hostRequestRestart, hostRequestProcess, hostRequestCallback
    };
    const clap_plugin* plugin = factory->create_plugin(factory, &host, desc->id);
    check(plugin != nullptr, "create plug-in instance");
    if (!plugin) return 1;
    check(plugin->init(plugin), "plug-in init (CAB_PLUGIN must point at an aarch64 .so)");

    const clap_plugin_params* params =
        (const clap_plugin_params*)plugin->get_extension(plugin, CLAP_EXT_PARAMS);
    check(params != nullptr, "clap.params extension");
    if (params) {
        if (!smoke) {
            check(params->count(plugin) == 1, "one parameter");
            clap_param_info info {};
            check(params->get_info(plugin, 0, &info) && strcmp(info.name, "Gain") == 0,
                  "parameter name comes from the bridged plug-in");
            double value = 0.0;
            check(params->get_value(plugin, 0, &value) && std::fabs(value - 1.0) < 1e-6,
                  "default parameter value is 1.0");
        } else {
            printf("     %u parameters\n", params->count(plugin));
        }
    }

    check(plugin->activate(plugin, 48000.0, 32, 512), "activate");
    check(plugin->start_processing(plugin), "start processing");

    const int frames = 256;
    std::vector<float> inL(frames), inR(frames), outL(frames, 0.0f), outR(frames, 0.0f);
    for (int i = 0; i < frames; i++) {
        inL[i] = (float)i / (float)frames;
        inR[i] = 0.25f;
    }
    float* inChans[2] = { inL.data(), inR.data() };
    float* outChans[2] = { outL.data(), outR.data() };
    clap_audio_buffer inBuf = { inChans, nullptr, 2, 0, 0 };
    clap_audio_buffer outBuf = { outChans, nullptr, 2, 0, 0 };

    clap_event_note note {};
    note.header.size = sizeof(note);
    note.header.time = 0;
    note.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
    note.header.type = CLAP_EVENT_NOTE_ON;
    note.channel = 0;
    note.key = 60;
    note.velocity = 1.0;

    clap_event_param_value pv {};
    pv.header.size = sizeof(pv);
    pv.header.time = 0;
    pv.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
    pv.header.type = CLAP_EVENT_PARAM_VALUE;
    pv.param_id = 0;
    pv.value = 0.5;

    EventList list;
    list.events = { &note.header, &pv.header };
    clap_input_events inEvents = { &list, EventList::size, EventList::get };
    clap_output_events outEvents = { nullptr, outTryPush };

    clap_event_transport transport {};
    transport.header.size = sizeof(transport);
    transport.flags = CLAP_TRANSPORT_IS_PLAYING | CLAP_TRANSPORT_HAS_TEMPO | CLAP_TRANSPORT_HAS_BEATS_TIMELINE | CLAP_TRANSPORT_HAS_SECONDS_TIMELINE;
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

    if (getenv("CAB_TEST_AUTOMATE")) {
        /* The ring-armed test plug-in automated param 0 during
         * process; the front-end must publish it as CLAP events on
         * out_events (gesture begin, value, gesture end). */
        bool sawBegin = false, sawValue = false, sawEnd = false;
        for (auto& e : g_outEvents) {
            const clap_event_header* h = (const clap_event_header*)e.data();
            if (h->space_id != CLAP_CORE_EVENT_SPACE_ID)
                continue;
            if ((h->type == CLAP_EVENT_PARAM_GESTURE_BEGIN || h->type == CLAP_EVENT_PARAM_GESTURE_END) &&
                h->size >= sizeof(clap_event_param_gesture)) {
                const clap_event_param_gesture* g = (const clap_event_param_gesture*)e.data();
                if (g->param_id != 0)
                    continue;
                if (h->type == CLAP_EVENT_PARAM_GESTURE_BEGIN) sawBegin = true;
                else sawEnd = true;
            } else if (h->type == CLAP_EVENT_PARAM_VALUE && h->size >= sizeof(clap_event_param_value)) {
                const clap_event_param_value* pv = (const clap_event_param_value*)e.data();
                if (pv->param_id == 0 && std::fabs(pv->value - 0.5) < 1e-9)
                    sawValue = true;
            }
        }
        check(sawBegin && sawValue && sawEnd,
              "plug-in automation is published as CLAP events on out_events");
    }

    if (!smoke) {
        bool audioOk = true;
        for (int i = 0; i < frames; i++) {
            /* NaN fails every tolerance comparison, so check finiteness
             * explicitly before comparing. */
            if (!std::isfinite(outL[i]) || !std::isfinite(outR[i])) audioOk = false;
            if (std::fabs(outL[i] - inL[i] * 0.5f) > 1e-6f) audioOk = false;
            if (std::fabs(outR[i] - inR[i] * 0.5f) > 1e-6f) audioOk = false;
        }
        check(audioOk, "audio through the CLAP front-end is input * 0.5 (param event applied)");
    } else {
        bool finite = true;
        for (int i = 0; i < frames; i++)
            if (!std::isfinite(outL[i]) || !std::isfinite(outR[i])) finite = false;
        check(finite, "processed audio is finite (no NaN/inf from the bridged plug-in)");
    }

    const clap_plugin_state* state =
        (const clap_plugin_state*)plugin->get_extension(plugin, CLAP_EXT_STATE);
    check(state != nullptr, "clap.state extension");
    if (state) {
        OutStream out;
        clap_ostream stream = { &out, OutStream::write };
        bool saved = state->save(plugin, &stream);
        if (smoke)
            /* Real plug-ins may legitimately have no state chunk. */
            printf("     state save: %s (%zu bytes)\n", saved ? "ok" : "no chunk", out.bytes.size());
        else
            check(saved && out.bytes.size() == 4, "state save returns the 4-byte chunk");
    }

    plugin->stop_processing(plugin);
    plugin->deactivate(plugin);
    plugin->destroy(plugin);
    entry->deinit();
    dlclose(lib);

    if (failures) {
        printf("RESULT: %d FAILURES\n", failures);
        return 1;
    }
    printf("RESULT: ALL PASS\n");
    return 0;
}
