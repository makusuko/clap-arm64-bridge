/* SPDX-License-Identifier: LGPL-3.0-or-later
 * clap-arm64-bridge -- run aarch64 VST2 and CLAP plug-ins on a foreign-arch host.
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
#include <stddef.h> /* offsetof for the alignment asserts below */

#ifdef __cplusplus
extern "C" {
#endif

/* Version 3: VST2-wrapper support. Adds the info commands, the
 * guest->host automation ring, direct sample-position/time-signature
 * transport fields, chunk-index semantics for GET_STATE, the OPEN
 * flags word and the protocol-mismatch marker; grows the state area
 * to 2 MiB. Bumped from 'CAB2': the state area growth moves every
 * field after `data`, so mixed-version pairs must fail on the magic
 * check instead of corrupting the block. Fields BEFORE `text` keep
 * their v1 offsets forever -- the mismatch marker lives there.
 * cab-manager refreshes installed front-ends on `runtime` runs after
 * a package upgrade. */
#define BRIDGE_MAGIC 0x33414243u /* 'CAB3' */

/* Protocol-mismatch marker: on a bad magic the guest writes its
 * own BRIDGE_MAGIC into i4 and this marker into i5, then exits. i4/i5
 * sit at fixed pre-`text` offsets (72/76) that never move across
 * versions, so the marker reaches the host on every transport through
 * shared memory alone (exit codes do not cross the VM transports).
 * Before any OPEN, i4/i5 are 0 from the host's memset, so the marker
 * is unambiguous. Invariant: the host never writes i4/i5 as request
 * arguments, and the pre-`text` header layout is frozen forever. */
#define BRIDGE_MISMATCH_MARKER 0x4d444142u /* 'BADM' */

/* Written by the guest into the spare i7 word once its magic check has
 * passed (bridge_main.c). The host reads it to tell a launch-time death
 * (a wake-port bind race: retry with fresh ports) from a later death
 * (guest panic or crash mid-command: never retry, that would mask the
 * real error). Mixed-version pairs stay safe: an old guest never writes
 * the word, an old host never reads it, and no payload field is
 * involved, so the magic does not move. */
#define BRIDGE_GUEST_READY 0x52445932 /* 'RDY2' */

/* Guest plug-in formats, reported in OPEN's i6. */
enum BridgeFormat {
    BRIDGE_FORMAT_VST2 = 0,
    BRIDGE_FORMAT_CLAP = 1,
};

/* Deferred guest -> host requests, accumulated in hostRequests while a
 * command runs and published with its reply. The host reads and clears
 * the word after every reply (an atomic exchange), so no request is
 * lost between commands; the protocol itself serializes the access.
 * Bits map to CLAP host callbacks the guest cannot perform itself
 * (the protocol is host-driven, there is no guest -> host command
 * channel). */
enum BridgeHostRequest {
    BRIDGE_REQ_CALLBACK = 1 << 0,            /* clap_host.request_callback */
    BRIDGE_REQ_RESTART = 1 << 1,             /* clap_host.request_restart */
    BRIDGE_REQ_PROCESS = 1 << 2,             /* clap_host.request_process */
    BRIDGE_REQ_PARAMS_RESCAN_VALUES = 1 << 3, /* clap_host_params.rescan(VALUES) */
    BRIDGE_REQ_PARAMS_RESCAN_INFO = 1 << 4,  /* clap_host_params.rescan(INFO...) */
    BRIDGE_REQ_PARAMS_CLEAR = 1 << 5,       /* clap_host_params.clear (host does a values rescan) */
    BRIDGE_REQ_LATENCY_CHANGED = 1 << 6,     /* clap_host_latency.changed */
    /* VST2 mode; the CLAP front-end maps them too: */
    BRIDGE_REQ_AUTOMATE = 1 << 7,           /* audioMasterAutomate; payload in the ring */
    BRIDGE_REQ_IO_CHANGED = 1 << 8,         /* audioMasterIOChanged (latency/io) */
    BRIDGE_REQ_UPDATE_DISPLAY = 1 << 9,     /* audioMasterUpdateDisplay */
    BRIDGE_REQ_BEGIN_EDIT = 1 << 10,        /* audioMasterBeginEdit; index in the ring */
    BRIDGE_REQ_END_EDIT = 1 << 11,          /* audioMasterEndEdit; index in the ring */
};

/* PROCESS i8 flag bits. Bit 0 is protocol-level; the VST2-time bits
 * reuse the Vst2TimeInfo flag positions (BARS 1<<11, TIMESIG 1<<13).
 * Only BRIDGE_TI_SAMPLEPOS_DIRECT, BARS_VALID and TIMESIG_VALID are
 * honored (PPQ validity rides i3, tempo is always flagged valid).
 * i8 == 0 keeps the v2 behavior exactly (fixed 4/4, legacy
 * seconds-derived sample position). */
#define BRIDGE_TI_SAMPLEPOS_DIRECT (1u << 0) /* d3 holds the sample position */
#define BRIDGE_TI_BARS_VALID (1u << 11)      /* d4 holds the bar start (VST2_TIME_BARS_VALID) */
#define BRIDGE_TI_TIMESIG_VALID (1u << 13)   /* i9 holds the time signature (VST2_TIME_TIMESIG_VALID) */

/* Guest -> host ring: automation values and edit gestures that
 * cannot ride the hostRequests bit word. indexAndKind: param index in
 * the low 24 bits, kind in the high 8 bits. Published with the reply;
 * the host exchanges ringCount to 0 after reading (hostRequests
 * pattern). */
#define BRIDGE_RING_MAX 64
#define BRIDGE_RING_KIND_SHIFT 24
enum BridgeRingKind {
    BRIDGE_RING_AUTOMATE = 0,
    BRIDGE_RING_BEGIN_EDIT = 1,
    BRIDGE_RING_END_EDIT = 2,
};

enum {
    BRIDGE_MAX_CHANNELS = 8,
    BRIDGE_MAX_FRAMES = 16384,
    BRIDGE_MAX_EVENTS = 256,
    BRIDGE_MAX_TEXT = 512,
    /* 2 MiB state chunk (was 1 MiB). Survey of 116 catalog
     * plug-ins: max 276 KiB, p99 13 KiB. Sized so sizeof(BridgeShared)
     * stays under 4 MiB: the cab_shm carve-out is one
     * alloc_pages_exact and order 10 (4 MiB, 4K pages) is the maximum
     * on the pinned kernel -- a larger block would break the macOS
     * RAM transport. */
    BRIDGE_MAX_DATA = 2u << 20,
    BRIDGE_MAX_NOTE_PORTS = 16, /* CLAP guest note input ports mirrored to the host */
};

enum BridgeCommand {
    BRIDGE_CMD_NONE = 0,
    BRIDGE_CMD_OPEN,           /* text: plug-in path
                                  -> result: 0 ok, -1 failed
                                     i0: numParams, i1: numInputs, i2: numOutputs, i3: uniqueId
                                     i4: numPrograms, i5: initialDelay
                                     i6: format (BridgeFormat)
                                     u0: effect flags (VST2 mode only; CLAP mode leaves u0 alone)
                                     text: effect name */
    BRIDGE_CMD_SET_RATE_BLOCK, /* f0: sample rate, i0: max block size */
    BRIDGE_CMD_MAINS,          /* i0: 1 on (start process), 0 off (stop process) */
    BRIDGE_CMD_PROCESS,        /* frames, numEvents, events[] (VST2 mode) or
                                  clapEvents[] (CLAP mode), inputs[][]
                                  i1: transport playing, i2: 1 when d2 holds a
                                  valid song position in seconds (may be
                                  negative -- pre-roll/seeks before zero),
                                  i3: 1 when d0 holds a valid beats-timeline
                                  position (else extrapolated, flagged
                                  invalid), d0: ppq position, d1: tempo,
                                  d2: seconds
                                  i8: BRIDGE_TI_* flags (0 = v2 behavior),
                                  d3: sample position when
                                  BRIDGE_TI_SAMPLEPOS_DIRECT, d4: bar start
                                  position when i8 has BARS_VALID (1<<11),
                                  i9: time signature numerator | denominator
                                  << 16 when i8 has TIMESIG_VALID (1<<13)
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
    BRIDGE_CMD_GET_STATE,      /* i0: chunk index (0 = bank, 1 = program;
                                  VST2 effGetChunk semantics)
                                  -> data, dataSize
                                  (result: 0 ok, -1 no chunk, -2 too big) */
    BRIDGE_CMD_SET_STATE,      /* data, dataSize, i0: chunk index (0 = bank,
                                  1 = program) */
    BRIDGE_CMD_PROGRAM_NAME,   /* i0: program index, or -1 for the current
                                  program (effGetProgramName, op 5)
                                  -> text; result 0 ok */
    BRIDGE_CMD_SET_PROGRAM,    /* i0: program index */
    BRIDGE_CMD_GET_PROGRAM,    /* -> result: current program index */
    BRIDGE_CMD_GET_LATENCY,    /* -> result: initialDelay in frames (refreshed
                                  after rate/mains setup; JUCE updates it there) */
    BRIDGE_CMD_TAIL_SIZE,      /* -> result: tail in frames */
    BRIDGE_CMD_CLOSE,          /* the bridge closes the plug-in and exits */

    /* ---- CLAP guest mode (BRIDGE_FORMAT_CLAP) ---- */
    BRIDGE_CMD_CLAP_PARAM_COUNT, /* -> result: parameter count */
    BRIDGE_CMD_CLAP_PARAM_INFO,  /* i0: index
                                   -> i1: id, i2: flags, d0: min, d1: max,
                                      d2: default, u0: cookie (opaque bits),
                                      text: name */
    BRIDGE_CMD_CLAP_PARAM_GET,   /* i0: id -> d0: value, result: 0 ok */
    /* Delivered through the plug-in's params flush, as CLAP defines:
     * plug-ins receive value changes as events, not a setter call. */
    BRIDGE_CMD_CLAP_PARAM_SET,   /* i0: id, d0: value */
    BRIDGE_CMD_CLAP_PARAM_VALUE_TO_TEXT, /* i0: id, d0: value -> text */
    BRIDGE_CMD_CLAP_PARAM_TEXT_TO_VALUE, /* i0: id, text: input
                                           -> d0: value, result: 0 ok */
    BRIDGE_CMD_ACTIVATE,         /* f0: sample rate, i0: min frames,
                                   i1: max frames (CLAP activate) */
    BRIDGE_CMD_DEACTIVATE,       /* CLAP deactivate */
    BRIDGE_CMD_START_PROCESS,    /* CLAP start_processing */
    BRIDGE_CMD_STOP_PROCESS,     /* CLAP stop_processing */
    BRIDGE_CMD_RESET,            /* CLAP reset */
    BRIDGE_CMD_NOTE_PORT_COUNT,  /* i0: 1 input, 0 output -> result: count */
    BRIDGE_CMD_NOTE_PORT_INFO,   /* i0: index, i1: 1 input, 0 output
                                   -> i2: id, i3: supported dialects,
                                      i4: preferred dialect, text: name */
    BRIDGE_CMD_PLUGIN_ID,        /* -> text: the guest plug-in's own id
                                   (CLAP id, or the VST2 uniqueId in hex) */

    /* ---- VST2 wrapper support ---- */
    BRIDGE_CMD_INFO_STRING,     /* i0: 0 = effect name, 1 = vendor,
                                   2 = product -> text */
    BRIDGE_CMD_INFO_INT,        /* i0: 0 = vendor version, 1 = plug-in
                                   category (op 35), 2 = effect version,
                                   3 = VST version -> result */
    BRIDGE_CMD_SET_PARAM_TEXT,  /* i0: index, text: input string,
                                   i1: 1 = NULL-pointer support query
                                   (answered by the guest without
                                   calling the plug-in: forwarding NULL
                                   would crash plug-ins that
                                   dereference it)
                                   -> result: the plug-in's raw return
                                      (1 for the support query),
                                      f0: value after the set (effString2-
                                      Parameter SETS; no restore, unlike
                                      PROBE_PARSE) */
    BRIDGE_CMD_SET_PROGRAM_NAME, /* text: name (clamped to 24 bytes incl
                                   NUL guest-side before op 4)
                                   -> result: the plug-in's raw return */
};

typedef struct {
    int32_t deltaFrames;
    uint8_t data[4]; /* a short MIDI message */
} BridgeMidiEvent;

/* Guest -> host ring entry: automation values, edit gestures.
 * indexAndKind: param index in the low 24 bits, BRIDGE_RING_* kind in
 * the high 8 bits. */
typedef struct {
    uint32_t indexAndKind;
    float value;
} BridgeRingEntry;

/* CLAP guest mode event carrier: one slot per input event of a PROCESS
 * command. Fixed-width fields only; mirrors the CLAP core event structs
 * (clap_event_note, clap_event_param_value, clap_event_midi) closely
 * enough to rebuild them guest-side without loss (note ids, per-note
 * channels, double velocities and param cookies survive, unlike the
 * 4-byte MIDI carrier above). The cookie is the plug-in's own pointer
 * from clap_param_info.cookie, carried opaquely as bits: it is only
 * ever dereferenced inside the guest. */
typedef struct {
    uint32_t time;      /* frames into the block (clap event time) */
    uint32_t type;      /* CLAP_EVENT_* */
    uint32_t flags;     /* clap event flags */
    int32_t note_id;
    uint32_t param_id;
    uint32_t pad0;
    uint64_t cookie;    /* param event cookie, opaque bits */
    int16_t port_index;
    int16_t channel;
    int16_t key;
    int16_t pad1;
    double value;       /* note velocity / param value */
    uint8_t data[4];    /* raw MIDI bytes (CLAP_EVENT_MIDI) */
} BridgeClapEvent;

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
    /* Appended in protocol v2; earlier fields keep their v1 offsets. */
    volatile uint32_t hostRequests; /* guest -> host, BridgeHostRequest bits */
    volatile int32_t i6, i7;        /* i6: OPEN reply format; i7: BRIDGE_GUEST_READY */
    volatile uint64_t u0, u1;       /* u0: OPEN reply flags (VST2) / CLAP_PARAM_INFO cookie; u1: spare */
    BridgeClapEvent clapEvents[BRIDGE_MAX_EVENTS]; /* CLAP mode PROCESS input */
    /* Appended in protocol v3 .Fields after `data` moved when the
     * state area grew; the magic bump covers that. */
    volatile double d3, d4;         /* PROCESS: sample position, bar start */
    volatile int32_t i8, i9;        /* PROCESS: BRIDGE_TI_* flags, packed time signature */
    BridgeRingEntry ring[BRIDGE_RING_MAX]; /* guest -> host automation/gesture ring */
    volatile uint32_t ringCount;    /* ring fill level, published with the reply */
} BridgeShared;

#if defined(__cplusplus)
static_assert(sizeof(BridgeMidiEvent) == 8, "BridgeMidiEvent must stay 8 bytes on every arch");
static_assert(sizeof(BridgeClapEvent) == 56, "BridgeClapEvent must stay 56 bytes on every arch");
static_assert(sizeof(BridgeRingEntry) == 8, "BridgeRingEntry must stay 8 bytes on every arch");
/* Version-handshake words at frozen v1 offsets: a guest of any
 * generation must find the magic at 0 and write the mismatch marker
 * where a host of any generation reads it. The cross-arch layout diff
 * proves equality between architectures, not these absolute values,
 * so pin them here. Fields after `text` may move (the magic bump
 * covers that). */
static_assert(offsetof(BridgeShared, magic) == 0, "magic must stay at offset 0");
static_assert(offsetof(BridgeShared, request) == 4, "request must stay at offset 4");
static_assert(offsetof(BridgeShared, reply) == 8, "reply must stay at offset 8");
static_assert(offsetof(BridgeShared, i4) == 72, "i4 (mismatch guest magic) must stay at offset 72");
static_assert(offsetof(BridgeShared, i5) == 76, "i5 (mismatch marker) must stay at offset 76");
/* The block must fit the 4 MiB region: the cab_shm carve-out is one
 * alloc_pages_exact and order 10 (4K pages) is the maximum on the
 * pinned kernel, and the ivshmem region is the next power of two. */
static_assert(sizeof(BridgeShared) <= (4u << 20), "BridgeShared must fit the 4 MiB shared region");
/* The 64-bit fields must stay 8-aligned: in --map mode the block can be
 * device memory (an ivshmem BAR), where unaligned 64-bit accesses fault.
 * Cross-arch layout diffs prove equality, not alignment, so pin the
 * offsets here as well. */
static_assert(offsetof(BridgeShared, u0) % 8 == 0, "u0 must stay 8-aligned");
static_assert(offsetof(BridgeShared, u1) % 8 == 0, "u1 must stay 8-aligned");
static_assert(offsetof(BridgeShared, clapEvents) % 8 == 0, "clapEvents must stay 8-aligned");
static_assert(offsetof(BridgeShared, d3) % 8 == 0, "d3 must stay 8-aligned");
static_assert(offsetof(BridgeShared, d4) % 8 == 0, "d4 must stay 8-aligned");
static_assert(offsetof(BridgeShared, ring) % 8 == 0, "ring must stay 8-aligned");
static_assert(offsetof(BridgeShared, hostRequests) % 4 == 0, "hostRequests must stay 4-aligned");
static_assert(offsetof(BridgeShared, ringCount) % 4 == 0, "ringCount must stay 4-aligned");
#elif defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(sizeof(BridgeMidiEvent) == 8, "BridgeMidiEvent must stay 8 bytes on every arch");
_Static_assert(sizeof(BridgeClapEvent) == 56, "BridgeClapEvent must stay 56 bytes on every arch");
_Static_assert(sizeof(BridgeRingEntry) == 8, "BridgeRingEntry must stay 8 bytes on every arch");
_Static_assert(offsetof(BridgeShared, magic) == 0, "magic must stay at offset 0");
_Static_assert(offsetof(BridgeShared, request) == 4, "request must stay at offset 4");
_Static_assert(offsetof(BridgeShared, reply) == 8, "reply must stay at offset 8");
_Static_assert(offsetof(BridgeShared, i4) == 72, "i4 (mismatch guest magic) must stay at offset 72");
_Static_assert(offsetof(BridgeShared, i5) == 76, "i5 (mismatch marker) must stay at offset 76");
_Static_assert(sizeof(BridgeShared) <= (4u << 20), "BridgeShared must fit the 4 MiB shared region");
_Static_assert(offsetof(BridgeShared, u0) % 8 == 0, "u0 must stay 8-aligned");
_Static_assert(offsetof(BridgeShared, u1) % 8 == 0, "u1 must stay 8-aligned");
_Static_assert(offsetof(BridgeShared, clapEvents) % 8 == 0, "clapEvents must stay 8-aligned");
_Static_assert(offsetof(BridgeShared, d3) % 8 == 0, "d3 must stay 8-aligned");
_Static_assert(offsetof(BridgeShared, d4) % 8 == 0, "d4 must stay 8-aligned");
_Static_assert(offsetof(BridgeShared, ring) % 8 == 0, "ring must stay 8-aligned");
_Static_assert(offsetof(BridgeShared, hostRequests) % 4 == 0, "hostRequests must stay 4-aligned");
_Static_assert(offsetof(BridgeShared, ringCount) % 4 == 0, "ringCount must stay 4-aligned");
#endif

#ifdef __cplusplus
}
#endif
