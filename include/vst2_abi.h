/* SPDX-License-Identifier: LGPL-3.0-or-later
 * clap-arm64-bridge -- run aarch64 VST2 plug-ins on a foreign-arch host.
 *
 * Minimal VST 2.4 binary interface declarations for a headless host:
 * the effect struct a plug-in's VSTPluginMain returns, the opcodes a
 * host sends it, the ones a plug-in sends back, and the MIDI event
 * layout. Written from the interface's public, long-documented layout
 * (as reimplemented by VeSTige and FST). Steinberg's VST2 SDK is not
 * used: it was withdrawn and may not be redistributed. */
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct Vst2Effect Vst2Effect;

typedef intptr_t (*Vst2HostCallback)(Vst2Effect* effect, int32_t opcode, int32_t index,
                                     intptr_t value, void* ptr, float opt);
typedef intptr_t (*Vst2Dispatcher)(Vst2Effect* effect, int32_t opcode, int32_t index,
                                   intptr_t value, void* ptr, float opt);
typedef void (*Vst2ProcessFloat)(Vst2Effect* effect, float** inputs, float** outputs, int32_t frames);
typedef void (*Vst2ProcessDouble)(Vst2Effect* effect, double** inputs, double** outputs, int32_t frames);
typedef void (*Vst2SetParameter)(Vst2Effect* effect, int32_t index, float value);
typedef float (*Vst2GetParameter)(Vst2Effect* effect, int32_t index);
typedef Vst2Effect* (*Vst2EntryPoint)(Vst2HostCallback host);

#define VST2_MAGIC 0x56737450 /* 'VstP' */

struct Vst2Effect {
    int32_t magic;
    Vst2Dispatcher dispatcher;
    void* processAccumulating; /* deprecated in 2.4 */
    Vst2SetParameter setParameter;
    Vst2GetParameter getParameter;
    int32_t numPrograms, numParams, numInputs, numOutputs, flags;
    intptr_t reserved1, reserved2;
    int32_t initialDelay, realQualities, offQualities;
    float ioRatio;
    void* object;
    void* user;
    int32_t uniqueId, version;
    Vst2ProcessFloat processReplacing;
    Vst2ProcessDouble processDoubleReplacing;
    char future[56];
};

/* Vst2Effect::flags */
enum {
    VST2_FLAG_HAS_EDITOR = 1 << 0,
    VST2_FLAG_CAN_REPLACING = 1 << 4,
    VST2_FLAG_PROGRAM_CHUNKS = 1 << 5,
    VST2_FLAG_IS_SYNTH = 1 << 8,
    VST2_FLAG_CAN_DOUBLE_REPLACING = 1 << 12,
};

/* Host to plug-in (Vst2Effect::dispatcher). */
enum {
    VST2_OP_OPEN = 0, VST2_OP_CLOSE = 1, VST2_OP_SET_PROGRAM = 2, VST2_OP_GET_PROGRAM = 3,
    VST2_OP_SET_PROGRAM_NAME = 4, VST2_OP_GET_PROGRAM_NAME = 5,
    VST2_OP_GET_PARAM_LABEL = 6, VST2_OP_GET_PARAM_DISPLAY = 7, VST2_OP_GET_PARAM_NAME = 8,
    VST2_OP_SET_SAMPLE_RATE = 10, VST2_OP_SET_BLOCK_SIZE = 11, VST2_OP_MAINS_CHANGED = 12,
    VST2_OP_EDIT_GET_RECT = 13, VST2_OP_EDIT_OPEN = 14, VST2_OP_EDIT_CLOSE = 15,
    VST2_OP_EDIT_IDLE = 19,
    VST2_OP_GET_CHUNK = 23, VST2_OP_SET_CHUNK = 24, VST2_OP_PROCESS_EVENTS = 25,
    VST2_OP_CAN_BE_AUTOMATED = 26, VST2_OP_STRING_TO_PARAMETER = 27,
    VST2_OP_GET_PROGRAM_NAME_INDEXED = 29,
    VST2_OP_GET_INPUT_PROPERTIES = 33, VST2_OP_GET_OUTPUT_PROPERTIES = 34,
    VST2_OP_GET_PLUG_CATEGORY = 35, /* INFO_INT selector 1; value cross-checked
                                      * against vst-rs (GetCategory) and vst2-sys
                                      * (GET_PLUG_CATEGORY), both permissive */
    VST2_OP_SET_BLOCK_SIZE_AND_SAMPLE_RATE = 43, /* deprecated; recorded like 10/11 */
    VST2_OP_SET_BYPASS = 44,
    VST2_OP_GET_EFFECT_NAME = 45, VST2_OP_GET_VENDOR_STRING = 47, VST2_OP_GET_PRODUCT_STRING = 48,
    VST2_OP_GET_VENDOR_VERSION = 49, VST2_OP_VENDOR_SPECIFIC = 50, VST2_OP_CAN_DO = 51,
    VST2_OP_GET_TAIL_SIZE = 52, VST2_OP_GET_PARAMETER_PROPERTIES = 56,
    VST2_OP_GET_VST_VERSION = 58,
    VST2_OP_BEGIN_SET_PROGRAM = 67, VST2_OP_END_SET_PROGRAM = 68,
    VST2_OP_START_PROCESS = 71, VST2_OP_STOP_PROCESS = 72,
};

/* Plug-in to host (Vst2HostCallback). */
enum {
    VST2_HOST_AUTOMATE = 0, VST2_HOST_VERSION = 1, VST2_HOST_CURRENT_ID = 2, VST2_HOST_IDLE = 3,
    VST2_HOST_PIN_CONNECTED = 4, VST2_HOST_WANT_MIDI = 6, VST2_HOST_GET_TIME = 7,
    VST2_HOST_PROCESS_EVENTS = 8, VST2_HOST_IO_CHANGED = 13,
    VST2_HOST_GET_SAMPLE_RATE = 16, VST2_HOST_GET_BLOCK_SIZE = 17,
    VST2_HOST_GET_CURRENT_PROCESS_LEVEL = 23, VST2_HOST_GET_AUTOMATION_STATE = 24,
    VST2_HOST_GET_VENDOR_STRING = 32, VST2_HOST_GET_PRODUCT_STRING = 33,
    VST2_HOST_GET_VENDOR_VERSION = 34, VST2_HOST_VENDOR_SPECIFIC = 35, VST2_HOST_CAN_DO = 37,
    VST2_HOST_GET_LANGUAGE = 38, VST2_HOST_UPDATE_DISPLAY = 42,
    VST2_HOST_BEGIN_EDIT = 43, VST2_HOST_END_EDIT = 44,
};

enum { VST2_MIDI_EVENT_TYPE = 1 };

typedef struct {
    int32_t type, byteSize, deltaFrames, flags, noteLength, noteOffset;
    uint8_t data[4];
    uint8_t detune, noteOffVelocity, reserved1, reserved2;
} Vst2MidiEvent;

/* Events handed to VST2_OP_PROCESS_EVENTS: a count, then that many
 * pointers. The real interface is variable-length; a fixed capacity
 * is fine for a headless host that builds the list itself. */
#define VST2_MAX_EVENTS 256
typedef struct {
    int32_t count;
    intptr_t reserved;
    Vst2MidiEvent* events[VST2_MAX_EVENTS];
} Vst2Events;

typedef struct {
    double samplePos, sampleRate, nanoSeconds, ppqPos, tempo, barStartPos, cycleStartPos, cycleEndPos;
    int32_t timeSigNumerator, timeSigDenominator, smpteOffset, smpteFrameRate, samplesToNextClock, flags;
} Vst2TimeInfo;

/* Vst2TimeInfo::flags */
enum {
    VST2_TIME_CHANGED = 1 << 0, VST2_TIME_PLAYING = 1 << 1, VST2_TIME_CYCLE_ACTIVE = 1 << 2,
    VST2_TIME_RECORDING = 1 << 3, VST2_TIME_NANOS_VALID = 1 << 8, VST2_TIME_PPQ_VALID = 1 << 9,
    VST2_TIME_TEMPO_VALID = 1 << 10, VST2_TIME_BARS_VALID = 1 << 11, VST2_TIME_CYCLE_VALID = 1 << 12,
    VST2_TIME_TIMESIG_VALID = 1 << 13, VST2_TIME_SMPTE_VALID = 1 << 14, VST2_TIME_CLOCK_VALID = 1 << 15,
};

#define VST2_HOST_VERSION_2_4 2400

/* VstPinProperties for effGetInputProperties/effGetOutputProperties
 * (ops 33/34); public documented layout. */
enum {
    VST2_PIN_IS_ACTIVE = 1 << 0,
    VST2_PIN_IS_STEREO = 1 << 1,
    VST2_PIN_USE_SPEAKER = 1 << 2,
};

typedef struct {
    char label[64];
    int32_t flags;
    int32_t arrangementType;
    char shortLabel[8];
    char future[48];
} VstPinProperties;

typedef char vst2_pin_properties_size_check[(sizeof(VstPinProperties) == 128) ? 1 : -1];

#ifdef __cplusplus
}
#endif
