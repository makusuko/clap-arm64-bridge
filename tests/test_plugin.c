/* SPDX-License-Identifier: LGPL-3.0-or-later
 * clap-arm64-bridge -- run aarch64 VST2 plug-ins on a foreign-arch host.
 *
 * A tiny VST2 gain plug-in: one parameter, two in, two out, a 4-byte
 * state chunk. Used to test the bridge end to end; built for aarch64
 * (bridged) and x86_64 (direct reference). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vst2_abi.h"

typedef struct {
    float gain;
    uint8_t chunk[4];     /* bank chunk (index 0): the gain */
    uint8_t progChunk[8]; /* program chunk (index 1): gain + tag */
    char progName[24];    /* current program name (op 4 stores, op 5 returns) */
    char timeText[128];   /* last audioMasterGetTime report (CAB_TEST_TIMEINFO) */
} TestGain;

/* Ring-test gating (env, so the other suites are undisturbed):
 * CAB_TEST_AUTOMATE    = begin + automate + automate (duplicate:
 *                        proves coalescing) + end per process block;
 * CAB_TEST_RING_FLOOD  = 30 begin/automate/end cycles per block
 *                        (90 entries, over the 64-entry ring: proves
 *                        the overflow -> rescan path; the gestures
 *                        keep the automates from coalescing).
 * Both also make the plug-in echo automation from host-initiated sets
 * (setParameter, string2parameter, setChunk, setProgram), which the
 * guest must suppress. */
static int ringTestMode(void)
{
    if (getenv("CAB_TEST_RING_FLOOD")) return 2;
    if (getenv("CAB_TEST_AUTOMATE")) return 1;
    return 0;
}

static void echoAutomate(Vst2Effect* e, int32_t index, float value)
{
    Vst2HostCallback host;
    if (!ringTestMode())
        return;
    host = (Vst2HostCallback)e->user;
    if (host)
        host(e, VST2_HOST_AUTOMATE, index, 0, NULL, value);
}

static void echoChunkGestures(Vst2Effect* e, float value)
{
    Vst2HostCallback host;
    if (!ringTestMode())
        return;
    host = (Vst2HostCallback)e->user;
    if (host) {
        host(e, VST2_HOST_BEGIN_EDIT, 0, 0, NULL, 0.0f);
        host(e, VST2_HOST_AUTOMATE, 0, 0, NULL, value);
        host(e, VST2_HOST_END_EDIT, 0, 0, NULL, 0.0f);
    }
}

static intptr_t dispatch(Vst2Effect* e, int32_t opcode, int32_t index, intptr_t value, void* ptr, float opt)
{
    TestGain* g = (TestGain*)e->object;
    (void)opt;
    switch (opcode) {
    case VST2_OP_OPEN:
        /* Echo automation from open (ring-test builds only); the
         * guest suppresses it, and any leak shows up as an extra
         * entry in the first ring take. */
        echoAutomate(e, 0, g->gain);
        return 0;
    case VST2_OP_CLOSE:
        free(g);
        free(e);
        return 1;
    case VST2_OP_SET_SAMPLE_RATE:
    case VST2_OP_SET_BLOCK_SIZE:
    case VST2_OP_MAINS_CHANGED:
    case VST2_OP_START_PROCESS:
    case VST2_OP_STOP_PROCESS:
        return 0;
    case VST2_OP_SET_PROGRAM:
        /* A program change alters parameter values: echo automation
         * (ring-test builds only; the guest must suppress it). */
        echoAutomate(e, 0, g->gain);
        return 0;
    case VST2_OP_SET_PROGRAM_NAME: {
        /* Names the current program; plug-ins copy into 24-byte
         * buffers, so the guest must clamp to 24 incl NUL before
         * op 4. Reject anything longer instead of truncating, so
         * the clamp test can actually fail. */
        size_t len = strlen((char*)ptr);
        if (len > 23)
            return 0;
        memcpy(g->progName, ptr, len + 1);
        return 1;
    }
    case VST2_OP_PROCESS_EVENTS:
        return 0;
    case VST2_OP_GET_PROGRAM:
        return 0;
    case VST2_OP_GET_PROGRAM_NAME:
        /* Current-program name: return 0 (the method is void) while
         * writing a real name -- the guest's empty-buffer fallback
         * must not replace it. */
        strcpy((char*)ptr, g->progName[0] ? g->progName : "Current");
        return 0;
    case VST2_OP_GET_PROGRAM_NAME_INDEXED:
        if (index == 0) {
            strcpy((char*)ptr, "Init");
            return 1;
        }
        return 0;
    case VST2_OP_GET_PLUG_CATEGORY:
        return 1; /* effect */
    case VST2_OP_GET_PARAM_NAME:
        strcpy((char*)ptr, "Gain");
        return 0;
    case VST2_OP_GET_PARAM_LABEL:
        strcpy((char*)ptr, "x");
        return 0;
    case VST2_OP_GET_PARAM_DISPLAY:
        if (g->timeText[0]) {
            strcpy((char*)ptr, g->timeText);
            return 0;
        }
        snprintf((char*)ptr, 64, "%.2f", g->gain);
        return 0;
    case VST2_OP_GET_EFFECT_NAME:
        strcpy((char*)ptr, "CAB Test Gain");
        return 0;
    case VST2_OP_GET_VENDOR_STRING:
        strcpy((char*)ptr, "clap-arm64-bridge");
        return 0;
    case VST2_OP_GET_PRODUCT_STRING:
        if (getenv("CAB_TEST_DESCRIBE_ESCAPE")) {
            /* Describe escaping test: '#', backslash, two bytes
             * >= 0x80 (UTF-8 é) and a newline must come out as \xHH
             * so the line grammar survives them. */
            memcpy(ptr, "a#b\\c\xc3\xa9\n", 9);
            return 0;
        }
        strcpy((char*)ptr, "Test Gain");
        return 0;
    case VST2_OP_GET_VENDOR_VERSION:
        return 1234; /* distinct per INFO_INT selector: swaps must fail */
    case VST2_OP_CAN_DO:
        return 0;
    case VST2_OP_GET_TAIL_SIZE:
        return 0;
    case VST2_OP_GET_VST_VERSION:
        return VST2_HOST_VERSION_2_4;
    case VST2_OP_GET_CHUNK:
        /* Index-dependent chunks -- 0 = bank (4 bytes, the gain,
         * unchanged for the existing tests), 1 = program (8 bytes). */
        if (index == 0) {
            memcpy(g->chunk, &g->gain, 4);
            *(void**)ptr = g->chunk;
            return 4;
        }
        memcpy(g->progChunk, &g->gain, 4);
        memcpy(g->progChunk + 4, "PRG1", 4);
        *(void**)ptr = g->progChunk;
        return 8;
    case VST2_OP_STRING_TO_PARAMETER: {
        /* Per the VST2 SDK the plug-in sets the parameter from the text. */
        float v = (float)strtod((char*)ptr, NULL);
        if (v < 0.0f) v = 0.0f;
        if (v > 1.0f) v = 1.0f;
        g->gain = v;
        echoAutomate(e, index, v);
        return 1;
    }
    case VST2_OP_SET_CHUNK:
        if (index == 0 && value == 4 && ptr) {
            memcpy(&g->gain, ptr, 4);
            echoChunkGestures(e, g->gain);
            return 1;
        }
        if (index == 1 && value == 8 && ptr) {
            memcpy(&g->gain, ptr, 4);
            echoChunkGestures(e, g->gain);
            return 1;
        }
        return 0;
    default:
        return 0;
    }
}

static void setParameter(Vst2Effect* e, int32_t index, float value)
{
    if (index == 0) {
        ((TestGain*)e->object)->gain = value;
        echoAutomate(e, index, value);
    }
}

static float getParameter(Vst2Effect* e, int32_t index)
{
    return index == 0 ? ((TestGain*)e->object)->gain : 0.0f;
}

static void processReplacing(Vst2Effect* e, float** inputs, float** outputs, int32_t frames)
{
    TestGain* g = (TestGain*)e->object;
    Vst2HostCallback host = (Vst2HostCallback)e->user;
    /* Time-info test (env-gated): report what audioMasterGetTime
     * returned for this block through the parameter display text. */
    if (getenv("CAB_TEST_TIMEINFO") && host) {
        Vst2TimeInfo* ti = (Vst2TimeInfo*)host(e, VST2_HOST_GET_TIME, 0, 0, NULL, 0.0f);
        if (ti)
            snprintf(g->timeText, sizeof g->timeText, "pos=%.1f bar=%.1f tsig=%d/%d flags=%x",
                     ti->samplePos, ti->barStartPos, ti->timeSigNumerator,
                     ti->timeSigDenominator, (unsigned)ti->flags);
    }
    /* Ring test (env-gated so the other suites are undisturbed):
     * plug-in-initiated automation on param 0, automating to the
     * CURRENT value so the audio is unchanged. */
    int mode = ringTestMode();
    if (mode) {
        if (host) {
            if (mode == 2) {
                /* Flood: 30 gesture cycles = 90 entries, over the
                 * 64-entry ring (overflow -> rescan bit). */
                int k;
                for (k = 0; k < 30; k++) {
                    host(e, VST2_HOST_BEGIN_EDIT, 0, 0, NULL, 0.0f);
                    host(e, VST2_HOST_AUTOMATE, 0, 0, NULL, g->gain);
                    host(e, VST2_HOST_END_EDIT, 0, 0, NULL, 0.0f);
                }
            } else {
                /* begin + automate + automate (duplicate: proves
                 * coalescing) + end. */
                host(e, VST2_HOST_BEGIN_EDIT, 0, 0, NULL, 0.0f);
                host(e, VST2_HOST_AUTOMATE, 0, 0, NULL, g->gain);
                host(e, VST2_HOST_AUTOMATE, 0, 0, NULL, g->gain);
                host(e, VST2_HOST_END_EDIT, 0, 0, NULL, 0.0f);
            }
        }
    }
    for (int32_t c = 0; c < e->numOutputs; c++) {
        const float* in = c < e->numInputs ? inputs[c] : NULL;
        float* out = outputs[c];
        for (int32_t i = 0; i < frames; i++)
            out[i] = in ? in[i] * g->gain : 0.0f;
    }
}

Vst2Effect* VSTPluginMain(Vst2HostCallback host)
{
    Vst2Effect* e = (Vst2Effect*)calloc(1, sizeof(Vst2Effect));
    TestGain* g = (TestGain*)calloc(1, sizeof(TestGain));
    g->gain = 1.0f;
    e->magic = VST2_MAGIC;
    e->dispatcher = dispatch;
    e->setParameter = setParameter;
    e->getParameter = getParameter;
    e->numPrograms = 1;
    e->numParams = 1;
    e->numInputs = 2;
    e->numOutputs = 2;
    e->flags = VST2_FLAG_CAN_REPLACING;
    e->uniqueId = 0x43414247; /* 'CABG' */
    e->version = 42;          /* distinct per INFO_INT selector */
    e->processReplacing = processReplacing;
    e->object = g;
    e->user = (void*)host;
    return e;
}
