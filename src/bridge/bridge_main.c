/* SPDX-License-Identifier: LGPL-3.0-or-later
 * clap-arm64-bridge -- run aarch64 VST2 plug-ins on a foreign-arch host.
 *
 * bridge_aarch64: runs one aarch64 VST2 plug-in for a
 * foreign-architecture host. Built for aarch64 and started by the
 * host through qemu-user:
 *
 *   qemu-aarch64 -L SYSROOT bridge_aarch64 FD
 *
 * FD is the host's memfd holding a BridgeShared (bridge_protocol.h).
 * No CLAP, no JUCE here: only the plug-in, the VST2 ABI declarations
 * and libc, so the emulated side stays small. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#include "vst2_abi.h"
#include "bridge_protocol.h"
#include "bridge_sync.h"

static BridgeShared* sh;
static Vst2Effect* effect;
static void* library;
static float sampleRate = 44100.0f;
static int32_t blockSize = 512;
static double samplePos;
static double ppqPos;
static int ppqValid; /* host sent a beats timeline; else extrapolated */
static double tempo = 120.0;
static int playing;
static Vst2TimeInfo timeInfo;
static Vst2MidiEvent midiEvents[BRIDGE_MAX_EVENTS];
static Vst2Events vstEvents;
static float* inPtrs[BRIDGE_MAX_CHANNELS];
static float* outPtrs[BRIDGE_MAX_CHANNELS];

static void fillTimeInfo(void)
{
    memset(&timeInfo, 0, sizeof(timeInfo));
    timeInfo.samplePos = samplePos;
    timeInfo.sampleRate = sampleRate;
    timeInfo.ppqPos = ppqPos;
    timeInfo.tempo = tempo;
    timeInfo.timeSigNumerator = 4;
    timeInfo.timeSigDenominator = 4;
    timeInfo.flags = (ppqValid ? VST2_TIME_PPQ_VALID : 0)
                   | VST2_TIME_TEMPO_VALID | VST2_TIME_TIMESIG_VALID
                   | (playing ? VST2_TIME_PLAYING : 0);
}

static intptr_t hostCallback(Vst2Effect* e, int32_t opcode, int32_t index, intptr_t value,
                             void* ptr, float opt)
{
    (void)e; (void)index; (void)value; (void)ptr; (void)opt;
    switch (opcode) {
    case VST2_HOST_VERSION: return VST2_HOST_VERSION_2_4;
    case VST2_HOST_IDLE: return 0;
    case VST2_HOST_GET_TIME: fillTimeInfo(); return (intptr_t)&timeInfo;
    case VST2_HOST_GET_SAMPLE_RATE: return (intptr_t)(int32_t)sampleRate;
    case VST2_HOST_GET_BLOCK_SIZE: return blockSize;
    case VST2_HOST_GET_CURRENT_PROCESS_LEVEL: return 2; /* realtime */
    case VST2_HOST_GET_AUTOMATION_STATE: return 0; /* unsupported */
    case VST2_HOST_UPDATE_DISPLAY: return 0;
    case VST2_HOST_CAN_DO: return 0; /* "no" to everything, for now */
    default: return 0;
    }
}

static int cmdOpen(void)
{
    library = dlopen(sh->text, RTLD_NOW | RTLD_LOCAL);
    if (!library) {
        fprintf(stderr, "bridge: dlopen %s: %s\n", sh->text, dlerror());
        return -1;
    }
    Vst2EntryPoint entry = (Vst2EntryPoint)dlsym(library, "VSTPluginMain");
    if (!entry) {
        fprintf(stderr, "bridge: %s has no VSTPluginMain\n", sh->text);
        dlclose(library);
        library = NULL;
        return -1;
    }
    effect = entry(hostCallback);
    if (!effect || effect->magic != VST2_MAGIC) {
        fprintf(stderr, "bridge: %s returned a bad effect\n", sh->text);
        dlclose(library);
        library = NULL;
        effect = NULL;
        return -1;
    }
    effect->dispatcher(effect, VST2_OP_OPEN, 0, 0, NULL, 0.0f);
    /* The shared block carries BRIDGE_MAX_CHANNELS pointer slots per
     * direction; a plug-in declaring more would read past them in
     * processReplacing. Refuse instead of clamping (the clamps below
     * do not change effect->numInputs/numOutputs). */
    if (effect->numInputs > BRIDGE_MAX_CHANNELS || effect->numOutputs > BRIDGE_MAX_CHANNELS) {
        fprintf(stderr, "bridge: %d ins / %d outs exceed the %d-channel limit\n",
                effect->numInputs, effect->numOutputs, BRIDGE_MAX_CHANNELS);
        effect->dispatcher(effect, VST2_OP_CLOSE, 0, 0, NULL, 0.0f);
        dlclose(library);
        library = NULL;
        effect = NULL;
        return -1;
    }
    sh->i0 = effect->numParams;
    sh->i1 = effect->numInputs;
    sh->i2 = effect->numOutputs;
    sh->i3 = effect->uniqueId;
    sh->i4 = effect->numPrograms;
    sh->i5 = effect->initialDelay;
    char name[64] = { 0 };
    effect->dispatcher(effect, VST2_OP_GET_EFFECT_NAME, 0, 0, name, 0.0f);
    snprintf(sh->text, BRIDGE_MAX_TEXT, "%s", name);
    return 0;
}

static int cmdProcess(void)
{
    uint32_t frames = sh->frames;
    if (frames == 0 || frames > BRIDGE_MAX_FRAMES)
        return -1;
    /* Install this block's transport before delivering events: a plug-in
     * calling audioMasterGetTime from processEvents must see the current
     * block's values, not the previous one's. */
    playing = sh->i1;
    /* i3 says d0 holds a real beats-timeline position; without it the
     * per-block advance below extrapolates and the position stays
     * flagged invalid instead of being pinned to the host's zero. */
    if (sh->i3) {
        ppqPos = sh->d0;
        ppqValid = 1;
    }
    tempo = sh->d1;
    /* Host song position in seconds when the i2 flag says it is valid
     * (negative positions are valid: pre-roll, seeks before zero); the
     * per-block advance at the end of cmdProcess covers hosts that send
     * no position. */
    if (sh->i2)
        samplePos = sh->d2 * sampleRate;
    uint32_t n = sh->numEvents;
    if (n > BRIDGE_MAX_EVENTS)
        n = BRIDGE_MAX_EVENTS;
    for (uint32_t k = 0; k < n; k++) {
        Vst2MidiEvent* m = &midiEvents[k];
        memset(m, 0, sizeof(*m));
        m->type = VST2_MIDI_EVENT_TYPE;
        m->byteSize = (int32_t)sizeof(Vst2MidiEvent);
        m->deltaFrames = sh->events[k].deltaFrames;
        memcpy(m->data, sh->events[k].data, 4);
        vstEvents.events[k] = m;
    }
    vstEvents.count = (int32_t)n;
    vstEvents.reserved = 0;
    if (n > 0)
        effect->dispatcher(effect, VST2_OP_PROCESS_EVENTS, 0, 0, &vstEvents, 0.0f);

    int32_t nich = effect->numInputs < BRIDGE_MAX_CHANNELS ? effect->numInputs : BRIDGE_MAX_CHANNELS;
    int32_t noch = effect->numOutputs < BRIDGE_MAX_CHANNELS ? effect->numOutputs : BRIDGE_MAX_CHANNELS;
    for (int32_t c = 0; c < nich; c++) inPtrs[c] = sh->inputs[c];
    for (int32_t c = 0; c < noch; c++) outPtrs[c] = sh->outputs[c];
    effect->processReplacing(effect, inPtrs, outPtrs, (int32_t)frames);

    samplePos += frames;
    ppqPos += (double)frames / sampleRate * (tempo / 60.0);
    return 0;
}

static int cmdParamText(int32_t opcode)
{
    char buf[128] = { 0 };
    effect->dispatcher(effect, opcode, sh->i0, 0, buf, 0.0f);
    snprintf(sh->text, BRIDGE_MAX_TEXT, "%s", buf);
    return 0;
}

static int cmdGetState(void)
{
    void* chunk = NULL;
    intptr_t size = effect->dispatcher(effect, VST2_OP_GET_CHUNK, 0, 0, &chunk, 0.0f);
    if (size <= 0 || !chunk)
        return -1; /* no chunk: the host falls back to parameters */
    if (size > BRIDGE_MAX_DATA)
        return -2; /* too large for the shared block: the save must fail */
    memcpy(sh->data, chunk, (size_t)size);
    sh->dataSize = (uint32_t)size;
    return 0;
}

int main(int argc, char** argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: bridge_aarch64 FD\n");
        return 2;
    }
    int fd = atoi(argv[1]);
    size_t size = sizeof(BridgeShared);
    sh = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (sh == MAP_FAILED) {
        perror("bridge: mmap");
        return 1;
    }
    if (sh->magic != BRIDGE_MAGIC) {
        fprintf(stderr, "bridge: bad magic in the shared block\n");
        return 1;
    }

    uint32_t handled = 0;
    for (;;) {
        uint32_t req;
        while ((req = __atomic_load_n(&sh->request, __ATOMIC_ACQUIRE)) == handled)
            bridge_futex_wait(&sh->request, handled, 100);
        handled = req;

        int32_t result = -1;
        uint32_t cmd = sh->command;
        switch (cmd) {
        case BRIDGE_CMD_OPEN:
            result = cmdOpen();
            break;
        case BRIDGE_CMD_SET_RATE_BLOCK:
            sampleRate = sh->f0;
            blockSize = sh->i0;
            if (effect) {
                effect->dispatcher(effect, VST2_OP_SET_SAMPLE_RATE, 0, 0, NULL, sampleRate);
                effect->dispatcher(effect, VST2_OP_SET_BLOCK_SIZE, 0, blockSize, NULL, 0.0f);
            }
            result = 0;
            break;
        case BRIDGE_CMD_MAINS:
            if (effect) {
                if (sh->i0) {
                    effect->dispatcher(effect, VST2_OP_MAINS_CHANGED, 0, 1, NULL, 0.0f);
                    effect->dispatcher(effect, VST2_OP_START_PROCESS, 0, 0, NULL, 0.0f);
                } else {
                    effect->dispatcher(effect, VST2_OP_STOP_PROCESS, 0, 0, NULL, 0.0f);
                    effect->dispatcher(effect, VST2_OP_MAINS_CHANGED, 0, 0, NULL, 0.0f);
                }
            }
            result = 0;
            break;
        case BRIDGE_CMD_PROCESS:
            if (effect) result = cmdProcess();
            break;
        case BRIDGE_CMD_GET_PARAM:
            if (effect) { sh->f0 = effect->getParameter(effect, sh->i0); result = 0; }
            break;
        case BRIDGE_CMD_SET_PARAM:
            if (effect) { effect->setParameter(effect, sh->i0, sh->f0); result = 0; }
            break;
        case BRIDGE_CMD_PARAM_NAME:
            if (effect) result = cmdParamText(VST2_OP_GET_PARAM_NAME);
            break;
        case BRIDGE_CMD_PARAM_LABEL:
            if (effect) result = cmdParamText(VST2_OP_GET_PARAM_LABEL);
            break;
        case BRIDGE_CMD_PARAM_DISPLAY:
            if (effect) result = cmdParamText(VST2_OP_GET_PARAM_DISPLAY);
            break;
        case BRIDGE_CMD_GET_STATE:
            if (effect) result = cmdGetState();
            break;
        case BRIDGE_CMD_SET_STATE:
            if (effect) {
                /* VST2 defines no reliable verdict for effSetChunk:
                 * JUCE plug-ins apply the chunk and return 0. Report
                 * delivery success; the host rescan picks up values. */
                effect->dispatcher(effect, VST2_OP_SET_CHUNK, sh->i0,
                                   sh->dataSize, sh->data, 0.0f);
                result = 0;
            }
            break;
        case BRIDGE_CMD_PROGRAM_NAME:
            if (effect) {
                char buf[64] = { 0 };
                intptr_t r = effect->dispatcher(effect, VST2_OP_GET_PROGRAM_NAME_INDEXED,
                                                sh->i0, 0, buf, 0.0f);
                if (r <= 0 || !buf[0])
                    snprintf(buf, sizeof buf, "Program %d", (int)sh->i0 + 1);
                snprintf(sh->text, BRIDGE_MAX_TEXT, "%s", buf);
                result = 0;
            }
            break;
        case BRIDGE_CMD_SET_PROGRAM:
            if (effect) {
                effect->dispatcher(effect, VST2_OP_SET_PROGRAM, 0, sh->i0, NULL, 0.0f);
                result = 0;
            }
            break;
        case BRIDGE_CMD_GET_PROGRAM:
            if (effect)
                result = (int32_t)effect->dispatcher(effect, VST2_OP_GET_PROGRAM,
                                                     0, 0, NULL, 0.0f);
            break;
        case BRIDGE_CMD_GET_LATENCY:
            /* Read live: JUCE plug-ins update initialDelay during
             * prepareToPlay/resume, after OPEN. */
            if (effect)
                result = effect->initialDelay;
            break;
        case BRIDGE_CMD_PROBE_TEXT:
            if (effect) {
                /* Atomic display-text probe: set, read back, read display,
                 * restore -- all inside this one command, so no other
                 * command (automation, processing) can interleave. */
                float old = effect->getParameter(effect, sh->i0);
                effect->setParameter(effect, sh->i0, sh->f0);
                sh->f1 = effect->getParameter(effect, sh->i0);
                char buf[128] = { 0 };
                effect->dispatcher(effect, VST2_OP_GET_PARAM_DISPLAY, sh->i0, 0, buf, 0.0f);
                snprintf(sh->text, BRIDGE_MAX_TEXT, "%s", buf);
                effect->setParameter(effect, sh->i0, old);
                result = 0;
            }
            break;
        case BRIDGE_CMD_PROBE_PARSE:
            if (effect) {
                /* Atomic text parse: effString2Parameter sets the parameter
                 * as a side effect; read value + display, then restore. */
                char input[BRIDGE_MAX_TEXT];
                snprintf(input, sizeof input, "%s", sh->text);
                float old = effect->getParameter(effect, sh->i0);
                intptr_t r = effect->dispatcher(effect, VST2_OP_STRING_TO_PARAMETER,
                                                sh->i0, 0, input, 0.0f);
                sh->f1 = effect->getParameter(effect, sh->i0);
                char buf[128] = { 0 };
                effect->dispatcher(effect, VST2_OP_GET_PARAM_DISPLAY, sh->i0, 0, buf, 0.0f);
                snprintf(sh->text, BRIDGE_MAX_TEXT, "%s", buf);
                effect->setParameter(effect, sh->i0, old);
                result = (int32_t)r;
            }
            break;
        case BRIDGE_CMD_TAIL_SIZE:
            if (effect)
                result = (int32_t)effect->dispatcher(effect, VST2_OP_GET_TAIL_SIZE,
                                                     0, 0, NULL, 0.0f);
            break;
        case BRIDGE_CMD_CLOSE:
            if (effect) {
                effect->dispatcher(effect, VST2_OP_CLOSE, 0, 0, NULL, 0.0f);
                effect = NULL;
            }
            if (library) { dlclose(library); library = NULL; }
            result = 0;
            break;
        default:
            break;
        }

        sh->result = result;
        __atomic_store_n(&sh->reply, handled, __ATOMIC_RELEASE);
        bridge_futex_wake(&sh->reply);
        if (cmd == BRIDGE_CMD_CLOSE)
            break;
    }

    munmap(sh, size);
    return 0;
}
