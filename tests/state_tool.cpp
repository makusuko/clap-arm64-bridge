/* SPDX-License-Identifier: LGPL-3.0-or-later
 * clap-arm64-bridge -- run aarch64 VST2 plug-ins on a foreign-arch host.
 *
 * state_tool: export and import a bridged plug-in's state chunk, for
 * project transfer between the host and the MPC. The clap.state blob IS
 * the plug-in's raw VST2 chunk, produced by the same aarch64 binary that
 * runs on the MPC, so the bytes are identical on both sides.
 *
 * Usage:
 *   state_tool PLUGIN.clap params              list parameter names/values
 *   state_tool PLUGIN.clap set INDEX VALUE     set a parameter (0..1)
 *   state_tool PLUGIN.clap save FILE           write the state chunk to FILE
 *   state_tool PLUGIN.clap load FILE           load the state chunk from FILE
 *   state_tool PLUGIN.clap repro               chunk byte-reproducibility check
 *
 * Exit codes: 0 ok, 1 failure, 2 usage, 3 plug-in has no clap.state.
 *
 * The plug-in is configured through its config file (<name>.clap.conf) or the
 * CAB_* environment variables, exactly like in a DAW. */
#include <clap/clap.h>
#include <clap/ext/params.h>
#include <clap/ext/state.h>
#include <clap/factory/plugin-factory.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <string>
#include <vector>

static const void* CLAP_ABI hostGetExtension(const clap_host*, const char*) { return nullptr; }
static void CLAP_ABI hostRequestRestart(const clap_host*) {}
static void CLAP_ABI hostRequestProcess(const clap_host*) {}
static void CLAP_ABI hostRequestCallback(const clap_host*) {}

struct FileOut {
    FILE* f;
    static int64_t CLAP_ABI write(const clap_ostream* s, const void* buffer, uint64_t size)
    {
        return (int64_t)fwrite(buffer, 1, size, ((FileOut*)s->ctx)->f);
    }
};

struct MemIn {
    std::vector<uint8_t> data;
    size_t pos = 0;
    static int64_t CLAP_ABI read(const clap_istream* s, void* buffer, uint64_t size)
    {
        MemIn* self = (MemIn*)s->ctx;
        size_t n = self->data.size() - self->pos;
        if (n > size) n = size;
        memcpy(buffer, self->data.data() + self->pos, n);
        self->pos += n;
        return (int64_t)n;
    }
};

struct MemOut {
    std::vector<uint8_t> data;
    static int64_t CLAP_ABI write(const clap_ostream* s, const void* buffer, uint64_t size)
    {
        MemOut* self = (MemOut*)s->ctx;
        const uint8_t* p = (const uint8_t*)buffer;
        self->data.insert(self->data.end(), p, p + size);
        return (int64_t)size;
    }
};

/* Sends one param-value event through clap.params flush. */
static void setParam(const clap_plugin* plugin, const clap_plugin_params* params,
                     clap_id id, double value)
{
    clap_event_param_value pv {};
    pv.header.size = sizeof(pv);
    pv.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
    pv.header.type = CLAP_EVENT_PARAM_VALUE;
    pv.param_id = id;
    pv.value = value;
    /* Global (not note-addressed) event: CLAP reads 0 as a specific
     * note address and -1 as the wildcard. */
    pv.note_id = -1;
    pv.port_index = -1;
    pv.channel = -1;
    pv.key = -1;
    struct List {
        const clap_event_header* ev;
        static uint32_t CLAP_ABI size(const clap_input_events*) { return 1; }
        static const clap_event_header* CLAP_ABI get(const clap_input_events* l, uint32_t) {
            return ((List*)l->ctx)->ev;
        }
    } list { &pv.header };
    clap_input_events in { &list, List::size, List::get };
    params->flush(plugin, &in, nullptr);
}

int main(int argc, char** argv)
{
    if (argc < 3) {
        fprintf(stderr, "usage: state_tool PLUGIN.clap params | set INDEX VALUE | save FILE | load FILE | roundtrip | repro\n");
        return 2;
    }
    const char* command = argv[2];

    void* lib = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (!lib) { fprintf(stderr, "dlopen: %s\n", dlerror()); return 1; }
    const clap_plugin_entry* entry = (const clap_plugin_entry*)dlsym(lib, "clap_entry");
    if (!entry || !entry->init(argv[1])) { fprintf(stderr, "entry init failed\n"); return 1; }
    const clap_plugin_factory* factory =
        (const clap_plugin_factory*)entry->get_factory(CLAP_PLUGIN_FACTORY_ID);
    if (!factory) { fprintf(stderr, "no plugin factory\n"); return 1; }
    const clap_plugin_descriptor* desc = factory->get_plugin_descriptor(factory, 0);
    clap_host host = {
        CLAP_VERSION, nullptr, "state-tool", "clap-arm64-bridge", "", "0.1",
        hostGetExtension, hostRequestRestart, hostRequestProcess, hostRequestCallback
    };
    const clap_plugin* plugin = factory->create_plugin(factory, &host, desc->id);
    if (!plugin || !plugin->init(plugin)) { fprintf(stderr, "plug-in init failed\n"); return 1; }
    printf("plug-in: %s (%s)\n", desc->name, desc->id);

    const clap_plugin_params* params =
        (const clap_plugin_params*)plugin->get_extension(plugin, CLAP_EXT_PARAMS);
    const clap_plugin_state* state =
        (const clap_plugin_state*)plugin->get_extension(plugin, CLAP_EXT_STATE);

    int rc = 0;
    if (!strcmp(command, "params")) {
        if (!params) { fprintf(stderr, "no clap.params\n"); rc = 1; }
        else {
            uint32_t n = params->count(plugin);
            for (uint32_t i = 0; i < n; i++) {
                clap_param_info info {};
                double value = 0.0;
                params->get_info(plugin, i, &info);
                params->get_value(plugin, info.id, &value);
                printf("%u\t%s\t%.6f\n", info.id, info.name, value);
            }
        }
    } else if (!strcmp(command, "set") && argc == 5) {
        if (!params) { fprintf(stderr, "no clap.params\n"); rc = 1; }
        else {
            setParam(plugin, params, (clap_id)strtoul(argv[3], nullptr, 10), strtod(argv[4], nullptr));
            printf("set %s = %s\n", argv[3], argv[4]);
        }
    } else if (!strcmp(command, "roundtrip")) {
        /* save -> change a parameter -> load -> the value must be back.
         * Exercises the same chunk bytes a DAW project would carry. */
        if (!params || !state) { fprintf(stderr, "need clap.params and clap.state\n"); rc = state ? 1 : 3; }
        else {
            MemOut out;
            clap_ostream ostream { &out, MemOut::write };
            double before = 0.0, changed = 0.0, after = 0.0;
            /* The first parameter's real id: VST2 guests use indices,
             * CLAP guests arbitrary ids. */
            clap_param_info info0 {};
            clap_id pid = params->get_info(plugin, 0, &info0) ? info0.id : 0;
            params->get_value(plugin, pid, &before);
            bool ok = state->save(plugin, &ostream);
            setParam(plugin, params, pid, before > 0.5 ? 0.25 : 0.75);
            params->get_value(plugin, pid, &changed);
            MemIn in { out.data, 0 };
            clap_istream istream { &in, MemIn::read };
            ok = ok && state->load(plugin, &istream);
            params->get_value(plugin, pid, &after);
            bool restored = ok && changed != before && after == before;
            printf("%s state round trip: %g -> %g -> %g (%zu bytes)\n",
                   restored ? "PASS" : "FAIL", before, changed, after, out.data.size());
            if (!restored) rc = 1;
        }
    } else if (!strcmp(command, "repro")) {
        /* Chunk byte-reproducibility: save twice without loading in
         * between (catches non-deterministic plug-in chunks), then
         * save -> load -> save (catches load-path corruption). Reports
         * only; real plug-ins may legitimately be non-deterministic. */
        if (!state) { fprintf(stderr, "no clap.state\n"); rc = 3; }
        else {
            MemOut a, b, c;
            clap_ostream oa { &a, MemOut::write };
            clap_ostream ob { &b, MemOut::write };
            clap_ostream oc { &c, MemOut::write };
            bool ok = state->save(plugin, &oa) && state->save(plugin, &ob);
            MemIn in { a.data, 0 };
            clap_istream is { &in, MemIn::read };
            ok = ok && state->load(plugin, &is) && state->save(plugin, &oc);
            if (!ok) { fprintf(stderr, "state save/load failed\n"); rc = 1; }
            else {
                auto firstDiff = [](const std::vector<uint8_t>& x, const std::vector<uint8_t>& y) {
                    size_t n = x.size() < y.size() ? x.size() : y.size(), i = 0;
                    while (i < n && x[i] == y[i]) i++;
                    return i;
                };
                printf("save+save:      %s (%zu vs %zu bytes, first diff at %zu)\n",
                       a.data == b.data ? "identical" : "DIFFER",
                       a.data.size(), b.data.size(), firstDiff(a.data, b.data));
                printf("save+load+save: %s (%zu vs %zu bytes, first diff at %zu)\n",
                       a.data == c.data ? "identical" : "DIFFER",
                       a.data.size(), c.data.size(), firstDiff(a.data, c.data));
            }
        }
    } else if (!strcmp(command, "save") && argc == 4) {
        if (!state) { fprintf(stderr, "no clap.state\n"); rc = 3; }
        else {
            FILE* f = fopen(argv[3], "wb");
            if (!f) { perror(argv[3]); rc = 1; }
            else {
                FileOut out { f };
                clap_ostream stream { &out, FileOut::write };
                if (!state->save(plugin, &stream)) { fprintf(stderr, "state save failed\n"); rc = 1; }
                /* fclose flushes the stdio buffer; a failed flush means
                 * the export is incomplete even when save succeeded. */
                if (fclose(f) != 0) { perror(argv[3]); rc = 1; }
                if (!rc) printf("saved state to %s\n", argv[3]);
            }
        }
    } else if (!strcmp(command, "load") && argc == 4) {
        if (!state) { fprintf(stderr, "no clap.state\n"); rc = 3; }
        else {
            FILE* f = fopen(argv[3], "rb");
            if (!f) { perror(argv[3]); rc = 1; }
            else {
                MemIn in;
                uint8_t buf[8192];
                size_t n;
                while ((n = fread(buf, 1, sizeof buf, f)) > 0)
                    in.data.insert(in.data.end(), buf, buf + n);
                fclose(f);
                clap_istream stream { &in, MemIn::read };
                if (!state->load(plugin, &stream)) { fprintf(stderr, "state load failed\n"); rc = 1; }
                else printf("loaded state from %s (%zu bytes)\n", argv[3], in.data.size());
            }
        }
    } else {
        fprintf(stderr, "unknown command\n");
        rc = 2;
    }

    plugin->destroy(plugin);
    entry->deinit();
    dlclose(lib);
    return rc;
}
