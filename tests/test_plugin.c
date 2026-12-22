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
    uint8_t chunk[4];
} TestGain;

static intptr_t dispatch(Vst2Effect* e, int32_t opcode, int32_t index, intptr_t value, void* ptr, float opt)
{
    TestGain* g = (TestGain*)e->object;
    (void)index; (void)opt;
    switch (opcode) {
    case VST2_OP_OPEN:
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
    case VST2_OP_SET_PROGRAM:
    case VST2_OP_PROCESS_EVENTS:
        return 0;
    case VST2_OP_GET_PROGRAM:
        return 0;
    case VST2_OP_GET_PARAM_NAME:
        strcpy((char*)ptr, "Gain");
        return 0;
    case VST2_OP_GET_PARAM_LABEL:
        strcpy((char*)ptr, "x");
        return 0;
    case VST2_OP_GET_PARAM_DISPLAY:
        snprintf((char*)ptr, 64, "%.2f", g->gain);
        return 0;
    case VST2_OP_GET_EFFECT_NAME:
        strcpy((char*)ptr, "CAB Test Gain");
        return 0;
    case VST2_OP_GET_VENDOR_STRING:
        strcpy((char*)ptr, "clap-arm64-bridge");
        return 0;
    case VST2_OP_GET_PRODUCT_STRING:
        strcpy((char*)ptr, "Test Gain");
        return 0;
    case VST2_OP_GET_VENDOR_VERSION:
        return 1;
    case VST2_OP_CAN_DO:
        return 0;
    case VST2_OP_GET_TAIL_SIZE:
        return 0;
    case VST2_OP_GET_VST_VERSION:
        return VST2_HOST_VERSION_2_4;
    case VST2_OP_GET_CHUNK:
        memcpy(g->chunk, &g->gain, 4);
        *(void**)ptr = g->chunk;
        return 4;
    case VST2_OP_STRING_TO_PARAMETER: {
        /* Per the VST2 SDK the plug-in sets the parameter from the text. */
        float v = (float)strtod((char*)ptr, NULL);
        if (v < 0.0f) v = 0.0f;
        if (v > 1.0f) v = 1.0f;
        g->gain = v;
        return 1;
    }
    case VST2_OP_SET_CHUNK:
        if (value == 4 && ptr) {
            memcpy(&g->gain, ptr, 4);
            return 1;
        }
        return 0;
    default:
        return 0;
    }
}

static void setParameter(Vst2Effect* e, int32_t index, float value)
{
    if (index == 0)
        ((TestGain*)e->object)->gain = value;
}

static float getParameter(Vst2Effect* e, int32_t index)
{
    return index == 0 ? ((TestGain*)e->object)->gain : 0.0f;
}

static void processReplacing(Vst2Effect* e, float** inputs, float** outputs, int32_t frames)
{
    TestGain* g = (TestGain*)e->object;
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
    e->version = 1;
    e->processReplacing = processReplacing;
    e->object = g;
    e->user = (void*)host;
    return e;
}
