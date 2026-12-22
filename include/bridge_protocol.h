/* SPDX-License-Identifier: LGPL-3.0-or-later
 * clap-arm64-bridge -- run aarch64 VST2 plug-ins on a foreign-arch host.
 *
 * The shared memory between the native host (x86_64) and the aarch64
 * bridge process running under qemu-user.
 *
 * The host creates the block with memfd_create, passes the descriptor
 * to the bridge, and from then on writes a command, bumps `request`
 * and waits until `reply` equals it. The bridge waits on `request`,
 * runs the command against the plug-in and stores the same sequence
 * number in `reply`. Both words are futexes in shared (non-private)
 * memory: both processes map the same memfd, so the kernel keys the
 * futex on the file page and a wake on one side reaches the other,
 * even across the qemu-user boundary.
 *
 * Only fixed-width fields: the struct must lay out the same on
 * x86_64 and aarch64. No pointers, no bools, no enums. tests/layout_dump.c
 * prints the layout on both architectures and build.sh diffs them. */
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define BRIDGE_MAGIC 0x31424143u /* 'CAB1' */

enum {
    BRIDGE_MAX_CHANNELS = 8,
    BRIDGE_MAX_FRAMES = 16384,
    BRIDGE_MAX_EVENTS = 256,
    BRIDGE_MAX_TEXT = 512,
    BRIDGE_MAX_DATA = 1 << 20, /* 1 MiB state chunk */
};

enum BridgeCommand {
    BRIDGE_CMD_NONE = 0,
    BRIDGE_CMD_OPEN,           /* text: plug-in path
                                  -> result: 0 ok, -1 failed
                                     i0: numParams, i1: numInputs, i2: numOutputs, i3: uniqueId
                                     i4: numPrograms, i5: initialDelay
                                     text: effect name */
    BRIDGE_CMD_SET_RATE_BLOCK, /* f0: sample rate, i0: max block size */
    BRIDGE_CMD_MAINS,          /* i0: 1 on (start process), 0 off (stop process) */
    BRIDGE_CMD_PROCESS,        /* frames, numEvents, events[], inputs[][]
                                  i1: transport playing, i2: 1 when d2 holds a
                                  valid song position in seconds (may be
                                  negative -- pre-roll/seeks before zero),
                                  i3: 1 when d0 holds a valid beats-timeline
                                  position (else extrapolated, flagged
                                  invalid), d0: ppq position, d1: tempo,
                                  d2: seconds
                                  -> outputs[][] */
    BRIDGE_CMD_GET_PARAM,      /* i0: index -> f0: value */
    BRIDGE_CMD_SET_PARAM,      /* i0: index, f0: value */
    BRIDGE_CMD_PARAM_NAME,     /* i0: index -> text */
    BRIDGE_CMD_PARAM_LABEL,    /* i0: index -> text */
    BRIDGE_CMD_PARAM_DISPLAY,  /* i0: index -> text */
    /* Atomic display-text probe: the child sets the value, reads the
     * display text and the read-back value, and restores the old value
     * before replying -- all inside this one command, so no other
     * command (automation, processing) can interleave. */
    BRIDGE_CMD_PROBE_TEXT,     /* i0: index, f0: value
                                  -> text: display, f1: value actually read back */
    /* Atomic text parse: the child runs effString2Parameter, reads back
     * the value and display text, and restores the old value. */
    BRIDGE_CMD_PROBE_PARSE,    /* i0: index, text: input string
                                  -> result: the plug-in's raw return,
                                     f1: parsed value, text: display after parse */
    BRIDGE_CMD_GET_STATE,      /* -> data, dataSize
                                  (result: 0 ok, -1 no chunk, -2 too big) */
    BRIDGE_CMD_SET_STATE,      /* data, dataSize, i0: chunk index */
    BRIDGE_CMD_PROGRAM_NAME,   /* i0: program index -> text */
    BRIDGE_CMD_SET_PROGRAM,    /* i0: program index */
    BRIDGE_CMD_GET_PROGRAM,    /* -> result: current program index */
    BRIDGE_CMD_GET_LATENCY,    /* -> result: initialDelay in frames (refreshed
                                  after rate/mains setup; JUCE updates it there) */
    BRIDGE_CMD_TAIL_SIZE,      /* -> result: tail in frames */
    BRIDGE_CMD_CLOSE,          /* the bridge closes the plug-in and exits */
};

typedef struct {
    int32_t deltaFrames;
    uint8_t data[4]; /* a short MIDI message */
} BridgeMidiEvent;

typedef struct {
    uint32_t magic;
    /* Sequence words are published with __ATOMIC_RELEASE by the writer
     * and observed with __ATOMIC_ACQUIRE by the reader (command() in
     * bridge_instance.cpp, the dispatch loop in bridge_main.c), which
     * orders the payload fields below against them. The futex words
     * double as the wait/ wake words. */
    volatile uint32_t request; /* host -> bridge, futex word */
    volatile uint32_t reply;   /* bridge -> host, futex word */
    volatile uint32_t command;
    volatile int32_t result;
    volatile float f0, f1;
    volatile double d0, d1, d2;
    volatile int32_t i0, i1, i2, i3, i4, i5;
    volatile uint32_t frames;
    volatile uint32_t numEvents;
    volatile uint32_t dataSize;
    char text[BRIDGE_MAX_TEXT];
    BridgeMidiEvent events[BRIDGE_MAX_EVENTS];
    float inputs[BRIDGE_MAX_CHANNELS][BRIDGE_MAX_FRAMES];
    float outputs[BRIDGE_MAX_CHANNELS][BRIDGE_MAX_FRAMES];
    uint8_t data[BRIDGE_MAX_DATA];
} BridgeShared;

#if defined(__cplusplus)
static_assert(sizeof(BridgeMidiEvent) == 8, "BridgeMidiEvent must stay 8 bytes on every arch");
#elif defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(sizeof(BridgeMidiEvent) == 8, "BridgeMidiEvent must stay 8 bytes on every arch");
#endif

#ifdef __cplusplus
}
#endif
