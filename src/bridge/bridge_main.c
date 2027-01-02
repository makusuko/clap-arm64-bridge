/* SPDX-License-Identifier: LGPL-3.0-or-later
 * clap-arm64-bridge -- run aarch64 VST2 and CLAP plug-ins on a foreign-arch host.
 *
 * bridge_aarch64: runs one aarch64 plug-in (VST2 or CLAP, detected by
 * entry symbol) for a foreign-architecture host. Built for aarch64 and
 * started by the host through qemu-user:
 *
 *   qemu-aarch64 -L SYSROOT bridge_aarch64 FD
 *
 * FD is the host's memfd holding a BridgeShared (bridge_protocol.h).
 * No CLAP host framework, no JUCE here: only the plug-in, the ABI
 * declarations (vst2_abi.h, the vendored CLAP headers) and libc, so
 * the emulated side stays small. The CLAP guest host lives in
 * bridge_clap.c; this file owns the transport and the VST2 host.
 *
 * Alternative transport for qemu-system (the Windows path): the host
 * shares the block through an ivshmem PCI BAR, which the guest maps
 * from sysfs. Futexes cannot cross that boundary, so both sides poll
 * the sequence words instead. The BAR maps as device memory on arm64,
 * so bulk data bounces through normal-memory buffers (see below).
 *
 *   bridge_aarch64 --map /sys/bus/pci/devices/0000:00:01.0/resource2 [WAKE_TTY]
 *
 * With WAKE_TTY (a virtconsole, /dev/hvc0) the guest blocks on a
 * read() instead of spinning: the host sends one byte per command
 * through the serial chardev, which reaches the guest as a tty
 * interrupt. The request word is still re-checked before every block
 * and after every wake, so a lost wake byte is never fatal (the host
 * re-sends while it spins on the reply word). Without WAKE_TTY, or
 * when the open fails, the guest polls as before.
 *
 * (A plain file works too -- same code path, handy for tests. The
 * RAM-backed transport maps the cab_shm chardev instead; see
 * tools/guest/cab_shm.c.) */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <poll.h>
#include <termios.h>
#include <unistd.h>

#include "vst2_abi.h"
#include "bridge_protocol.h"
#include "bridge_sync.h"
#include "bridge_clap.h"

BridgeShared* sh;
int poll_transport; /* --map mode: poll sequence words, no futexes */
static int wakefd = -1;     /* --map mode with WAKE_TTY: block on read */
static int clapMode;        /* the open plug-in is hosted as CLAP */
static Vst2Effect* effect;
static void* library;
float sampleRate = 44100.0f;
int32_t blockSize = 512;
double samplePos;
double ppqPos;
int ppqValid; /* host sent a beats timeline; else extrapolated */
double tempo = 120.0;
int playing;
static Vst2TimeInfo timeInfo;
static Vst2MidiEvent midiEvents[BRIDGE_MAX_EVENTS];
static Vst2Events vstEvents;
static float* inPtrs[BRIDGE_MAX_CHANNELS];
static float* outPtrs[BRIDGE_MAX_CHANNELS];

/* VST2-mode guest -> host requests. Plug-in threads call
 * audioMaster* outside any command, so bits accumulate in a private
 * atomic word and ring entries in a private buffer (lock below); the
 * command loop publishes both with the reply, preserving the
 * bridge_main.c invariant (the shared words are written only by the
 * command loop). The lock is never held while calling into the
 * plug-in. */
static volatile uint32_t vst2PendingReqs;
static BridgeRingEntry vst2Ring[BRIDGE_RING_MAX];
static uint32_t vst2RingCount;
static pthread_mutex_t vst2RingLock = PTHREAD_MUTEX_INITIALIZER;
/* Written by the command loop, read by plug-in threads in
 * hostCallback: atomic accesses on both sides (a plain int would be a
 * data race). suppressAutomate drops plug-in-initiated automation AND
 * edit gestures during host-initiated set commands, so host actions
 * do not echo back as phantom automation or orphan begin/end pairs.
 * Only the command-loop thread is suppressed: host echoes are
 * synchronous on that thread, while events from the plug-in's own
 * threads are genuine and must not be dropped. Echoes a plug-in
 * defers to its own threads leak through; that is inherent to a
 * flag, not a lock. */
static int suppressAutomate;
static pthread_t cmdThread; /* the command-loop thread */

static void suppressAutomateSet(int v)
{
    __atomic_store_n(&suppressAutomate, v, __ATOMIC_RELAXED);
}

static int suppressAutomateGet(void)
{
    return __atomic_load_n(&suppressAutomate, __ATOMIC_RELAXED)
        && pthread_equal(pthread_self(), cmdThread);
}

/* Time-info fields of the current block (set by cmdProcess, read by
 * fillTimeInfo from audioMasterGetTime). i8 == 0 keeps the v2
 * behavior: fixed 4/4, seconds-derived sample position. */
static uint32_t tiFlags;
static double tiBarStart;
static int32_t tiSigPacked;

static void vst2Request(uint32_t bit)
{
    __atomic_fetch_or(&vst2PendingReqs, bit, __ATOMIC_RELAXED);
}

/* Append a ring entry and set its request bit, both under the ring
 * lock: the command loop publishes bits and entries under the same
 * lock, so an entry and its bit always land in the same reply.
 * Consecutive automates of the same index coalesce (only the last
 * value matters). Sets the rescan bit when the ring is full (the host
 * re-reads live values and closes any open gestures on the overflow
 * bit). */
static void vst2RingPush(uint32_t index, uint32_t kind, float value, uint32_t bit)
{
    uint32_t tag = (index & 0x00ffffffu) | (kind << BRIDGE_RING_KIND_SHIFT);
    pthread_mutex_lock(&vst2RingLock);
    if (kind == BRIDGE_RING_AUTOMATE && vst2RingCount > 0 &&
        vst2Ring[vst2RingCount - 1].indexAndKind == tag) {
        vst2Ring[vst2RingCount - 1].value = value;
    } else if (vst2RingCount < BRIDGE_RING_MAX) {
        vst2Ring[vst2RingCount].indexAndKind = tag;
        vst2Ring[vst2RingCount].value = value;
        vst2RingCount++;
    } else {
        __atomic_fetch_or(&vst2PendingReqs, BRIDGE_REQ_PARAMS_RESCAN_VALUES,
                          __ATOMIC_RELAXED);
    }
    __atomic_fetch_or(&vst2PendingReqs, bit, __ATOMIC_RELAXED);
    pthread_mutex_unlock(&vst2RingLock);
}

/* In --map mode the shared block can be device memory (an ivshmem BAR
 * mapped through sysfs): wide, unaligned or SIMD accesses fault there
 * (observed: alignment fault in ld-linux reading the plug-in path at
 * sh->text, offset 92 -- 4-byte aligned only). Scalar field accesses
 * are aligned 32/64-bit loads/stores and stay direct, but no pointer
 * into the block may escape to libc or plug-in code: bulk data goes
 * through these normal-memory bounce buffers with aligned 32-bit
 * copies (byte tails use single-byte accesses, also legal there). */
char bounceText[BRIDGE_MAX_TEXT] __attribute__((aligned(4))); /* shm_read writes 32-bit words */
uint8_t bounceData[BRIDGE_MAX_DATA];
float bounceIn[BRIDGE_MAX_CHANNELS][BRIDGE_MAX_FRAMES];
float bounceOut[BRIDGE_MAX_CHANNELS][BRIDGE_MAX_FRAMES];

void shm_read(void* dst, const volatile void* src, size_t bytes)
{
    size_t n = bytes / 4, i;
    uint32_t* d = dst;
    const volatile uint32_t* s = src;
    for (i = 0; i < n; i++)
        d[i] = s[i];
    for (i = n * 4; i < bytes; i++)
        ((uint8_t*)dst)[i] = ((const volatile uint8_t*)src)[i];
}

void shm_write(volatile void* dst, const void* src, size_t bytes)
{
    size_t n = bytes / 4, i;
    volatile uint32_t* d = dst;
    const uint32_t* s = src;
    for (i = 0; i < n; i++)
        d[i] = s[i];
    for (i = n * 4; i < bytes; i++)
        ((volatile uint8_t*)dst)[i] = ((const uint8_t*)src)[i];
}

/* Normal-memory view of the block's text field. */
const char* sh_text_in(void)
{
    if (!poll_transport)
        return sh->text;
    shm_read(bounceText, sh->text, BRIDGE_MAX_TEXT);
    bounceText[BRIDGE_MAX_TEXT - 1] = '\0';
    return bounceText;
}

void sh_text_out(const char* s)
{
    if (!poll_transport) {
        snprintf(sh->text, BRIDGE_MAX_TEXT, "%s", s);
        return;
    }
    snprintf(bounceText, sizeof bounceText, "%s", s);
    shm_write(sh->text, bounceText, BRIDGE_MAX_TEXT);
}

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
    if (tiFlags & BRIDGE_TI_BARS_VALID) { /* d4 holds the bar start */
        timeInfo.barStartPos = tiBarStart;
        timeInfo.flags |= VST2_TIME_BARS_VALID;
    }
    if (tiFlags & BRIDGE_TI_TIMESIG_VALID) { /* i9 holds the signature */
        int32_t num = tiSigPacked & 0xffff;
        int32_t den = (tiSigPacked >> 16) & 0xffff;
        /* A zero numerator or denominator is invalid; keep the 4/4
         * default rather than handing it to the plug-in. */
        if (num > 0 && den > 0) {
            timeInfo.timeSigNumerator = num;
            timeInfo.timeSigDenominator = den;
        }
    }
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
    case VST2_HOST_UPDATE_DISPLAY:
        vst2Request(BRIDGE_REQ_UPDATE_DISPLAY);
        return 0;
    case VST2_HOST_IO_CHANGED:
        /* Plug-ins announce latency and io changes through this opcode. */
        vst2Request(BRIDGE_REQ_IO_CHANGED | BRIDGE_REQ_LATENCY_CHANGED);
        return 1;
    case VST2_HOST_AUTOMATE:
        if (suppressAutomateGet())
            return 0; /* host-initiated set: no phantom automation echo */
        if (!effect || index < 0 || index >= effect->numParams)
            return 0; /* out of range: the ring mask would mis-map it */
        vst2RingPush((uint32_t)index, BRIDGE_RING_AUTOMATE, opt, BRIDGE_REQ_AUTOMATE);
        return 0;
    case VST2_HOST_BEGIN_EDIT:
        if (suppressAutomateGet())
            return 0; /* host-initiated set: no orphan gestures */
        if (effect && index >= 0 && index < effect->numParams)
            vst2RingPush((uint32_t)index, BRIDGE_RING_BEGIN_EDIT, 0.0f,
                         BRIDGE_REQ_BEGIN_EDIT);
        return 0;
    case VST2_HOST_END_EDIT:
        if (suppressAutomateGet())
            return 0;
        if (effect && index >= 0 && index < effect->numParams)
            vst2RingPush((uint32_t)index, BRIDGE_RING_END_EDIT, 0.0f,
                         BRIDGE_REQ_END_EDIT);
        return 0;
    case VST2_HOST_CAN_DO: return 0; /* 0 = maybe (don't know): the honest answer for an emulated host */
    default: return 0;
    }
}

static int32_t vst2Command(uint32_t cmd);

static int cmdOpen(void)
{
    char path[BRIDGE_MAX_TEXT];
    snprintf(path, sizeof path, "%s", sh_text_in());
    library = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!library) {
        fprintf(stderr, "bridge: dlopen %s: %s\n", path, dlerror());
        return -1;
    }
    /* Format detection by entry symbol: clap_entry means a CLAP
     * plug-in (bridge_clap.c), VSTPluginMain a VST2 one. An image
     * exporting both is hosted as CLAP. */
    if (dlsym(library, "clap_entry")) {
        if (clap_open(library, path) == 0) {
            clapMode = 1;
            return 0;
        }
        dlclose(library);
        library = NULL;
        return -1;
    }
    Vst2EntryPoint entry = (Vst2EntryPoint)dlsym(library, "VSTPluginMain");
    if (!entry) {
        fprintf(stderr, "bridge: %s has no VSTPluginMain or clap_entry\n", path);
        dlclose(library);
        library = NULL;
        return -1;
    }
    effect = entry(hostCallback);
    if (!effect || effect->magic != VST2_MAGIC) {
        fprintf(stderr, "bridge: %s returned a bad effect\n", path);
        dlclose(library);
        library = NULL;
        effect = NULL;
        return -1;
    }
    /* Automation during open is meaningless (the host reads all
     * parameter values right after init); suppress the echo. */
    suppressAutomateSet(1);
    effect->dispatcher(effect, VST2_OP_OPEN, 0, 0, NULL, 0.0f);
    suppressAutomateSet(0);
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
    sh->i6 = BRIDGE_FORMAT_VST2;
    sh->u0 = (uint32_t)effect->flags; /* OPEN flags word (VST2 mode) */
    char name[256] = { 0 };
    effect->dispatcher(effect, VST2_OP_GET_EFFECT_NAME, 0, 0, name, 0.0f);
    name[sizeof name - 1] = 0; /* a plug-in writing a full buffer without a
                                 * terminator must not overread the stack */
    sh_text_out(name);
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
    tiFlags = (uint32_t)sh->i8;
    tiBarStart = sh->d4;
    tiSigPacked = sh->i9;
    /* i3: d0 holds a real beats-timeline position; without it the
     * per-block advance below extrapolates and the position stays
     * flagged invalid instead of being pinned to the host's zero. */
    if (sh->i3) {
        ppqPos = sh->d0;
        ppqValid = 1;
    }
    tempo = sh->d1;
    /* A direct sample position (d3) wins over the seconds-derived
     * one; i8 == 0 keeps the v2 behavior exactly. i2 marks d2 (seconds)
     * valid; negative positions are valid (pre-roll, seeks before
     * zero), and the per-block advance at the end covers hosts that
     * send no position. */
    if (tiFlags & BRIDGE_TI_SAMPLEPOS_DIRECT)
        samplePos = sh->d3;
    else if (sh->i2)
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
        if (poll_transport) {
            uint32_t w;
            shm_read(&w, sh->events[k].data, 4);
            memcpy(m->data, &w, 4);
        } else {
            memcpy(m->data, sh->events[k].data, 4);
        }
        vstEvents.events[k] = m;
    }
    vstEvents.count = (int32_t)n;
    vstEvents.reserved = 0;
    if (n > 0)
        effect->dispatcher(effect, VST2_OP_PROCESS_EVENTS, 0, 0, &vstEvents, 0.0f);

    int32_t nich = effect->numInputs < BRIDGE_MAX_CHANNELS ? effect->numInputs : BRIDGE_MAX_CHANNELS;
    int32_t noch = effect->numOutputs < BRIDGE_MAX_CHANNELS ? effect->numOutputs : BRIDGE_MAX_CHANNELS;
    if (!poll_transport) {
        for (int32_t c = 0; c < nich; c++) inPtrs[c] = sh->inputs[c];
        for (int32_t c = 0; c < noch; c++) outPtrs[c] = sh->outputs[c];
    } else {
        /* Device-memory block: the plug-in must not get pointers into
         * it (its DSP uses wide/SIMD accesses). Bounce through normal
         * memory; the host pre-zeroes the block's outputs, and the
         * bounce outputs are zeroed to match. */
        for (int32_t c = 0; c < nich; c++) {
            shm_read(bounceIn[c], sh->inputs[c], (size_t)frames * 4);
            inPtrs[c] = bounceIn[c];
        }
        for (int32_t c = 0; c < noch; c++) {
            memset(bounceOut[c], 0, (size_t)frames * 4);
            outPtrs[c] = bounceOut[c];
        }
    }
    effect->processReplacing(effect, inPtrs, outPtrs, (int32_t)frames);
    if (poll_transport)
        for (int32_t c = 0; c < noch; c++)
            shm_write(sh->outputs[c], bounceOut[c], (size_t)frames * 4);

    samplePos += frames;
    ppqPos += (double)frames / sampleRate * (tempo / 60.0);
    return 0;
}

static int cmdParamText(int32_t opcode)
{
    char buf[256] = { 0 };
    effect->dispatcher(effect, opcode, sh->i0, 0, buf, 0.0f);
    buf[sizeof buf - 1] = 0; /* plug-ins may write a full buffer without
                               * a terminator (JUCE writes 65 bytes) */
    sh_text_out(buf);
    return 0;
}

static int cmdGetState(void)
{
    /* i0 selects the chunk -- 0 = bank, 1 = program (VST2
     * effGetChunk semantics). v2 hardcoded 0. */
    void* chunk = NULL;
    intptr_t size = effect->dispatcher(effect, VST2_OP_GET_CHUNK, sh->i0, 0, &chunk, 0.0f);
    if (size <= 0 || !chunk)
        return -1; /* no chunk: the host falls back to parameters */
    if (size > BRIDGE_MAX_DATA)
        return -2; /* too large for the shared block: the save must fail */
    if (poll_transport)
        shm_write(sh->data, chunk, (size_t)size);
    else
        memcpy(sh->data, chunk, (size_t)size);
    sh->dataSize = (uint32_t)size;
    return 0;
}

/* ---- --describe output ----
 *
 * Metadata fd: stdout is duplicated before dlopen and fd 1 is pointed
 * at stderr, so plug-in code running in this process (dlopen
 * constructors, the entry point) cannot forge metadata lines with an
 * accidental printf. Never restored; the process exits after
 * --describe. A deliberately malicious same-process plug-in can still
 * write to the saved fd (the payload already runs as the user). */
int describeFd = -1; /* extern for bridge_clap.c (bridge_clap.h) */

static int describeOutputBegin(void)
{
    fflush(stdout);
    describeFd = dup(STDOUT_FILENO);
    if (describeFd < 0) {
        perror("bridge: dup stdout");
        return -1;
    }
    if (dup2(STDERR_FILENO, STDOUT_FILENO) < 0) {
        perror("bridge: dup2 stderr");
        close(describeFd);
        describeFd = -1;
        return -1;
    }
    return 0;
}

/* Escape one string into dst (cap bytes): control characters, '#',
 * '\\' and every byte >= 0x80 become \xHH, so the line-based record
 * grammar survives any plug-in string and the parser can rebuild the
 * exact bytes. The output is pure ASCII. */
static void describeEscape(char* dst, size_t cap, const char* s)
{
    static const char hex[] = "0123456789abcdef";
    size_t n = 0;
    for (const unsigned char* p = (const unsigned char*)s; *p && n + 4 < cap; p++) {
        unsigned char c = *p;
        if (c < 0x20 || c == 0x7f || c == '#' || c == '\\' || c >= 0x80) {
            dst[n++] = '\\';
            dst[n++] = 'x';
            dst[n++] = hex[c >> 4];
            dst[n++] = hex[c & 0xf];
        } else {
            dst[n++] = (char)c;
        }
    }
    dst[n] = '\0';
}

void describeKey(const char* key, const char* value)
{
    char esc[2048];
    describeEscape(esc, sizeof esc, value ? value : "");
    dprintf(describeFd, "%s: %s\n", key, esc);
}

void describeInt(const char* key, long long value)
{
    dprintf(describeFd, "%s: %lld\n", key, value);
}

/* Upper bound for the param_defaults blob (4 bytes hex-encoded per
 * parameter): keeps the describe output bounded for plug-ins with
 * extreme parameter counts; the parser sees param_defaults_partial. */
#define DESCRIBE_MAX_PARAMS 4096

/* VST2 metadata record. The guest only reports values; cab-manager
 * validates and rejects (uid 0, ins/outs over the channel limit,
 * negative counts) with the stated reason. */
static int describeVst2(Vst2EntryPoint entryPt, const char* path)
{
    Vst2Effect* e = entryPt(hostCallback);
    if (!e || e->magic != VST2_MAGIC) {
        fprintf(stderr, "bridge: %s: bad VST2 effect\n", path);
        return 1;
    }
    /* 256-byte buffers with a forced NUL: JUCE plug-ins write 65
     * bytes into 64-byte buffers. */
    char name[256] = { 0 }, product[256] = { 0 }, vendor[256] = { 0 };
    e->dispatcher(e, VST2_OP_OPEN, 0, 0, NULL, 0.0f);
    e->dispatcher(e, VST2_OP_GET_EFFECT_NAME, 0, 0, name, 0.0f);
    /* VST2 has no description field; the product string is the
     * plug-in's own descriptive text, but it is often the suite or
     * vendor product ("MPC Plugins"), which carries less information
     * than the kind fallback: print it only when it differs from both
     * the effect name and the vendor string. */
    e->dispatcher(e, VST2_OP_GET_PRODUCT_STRING, 0, 0, product, 0.0f);
    e->dispatcher(e, VST2_OP_GET_VENDOR_STRING, 0, 0, vendor, 0.0f);
    name[sizeof name - 1] = 0;
    product[sizeof product - 1] = 0;
    vendor[sizeof vendor - 1] = 0;
    const char* desc = (strcmp(product, name) && strcmp(product, vendor))
        ? product : "";
    dprintf(describeFd, "format: vst2\n");
    dprintf(describeFd, "uid: %08x\n", (uint32_t)e->uniqueId);
    describeKey("name", name);
    describeKey("vendor", vendor);
    describeKey("product", product);
    describeKey("description", desc);
    describeInt("vendor_version",
                e->dispatcher(e, VST2_OP_GET_VENDOR_VERSION, 0, 0, NULL, 0.0f));
    describeInt("effect_version", e->version);
    describeInt("vst_version",
                e->dispatcher(e, VST2_OP_GET_VST_VERSION, 0, 0, NULL, 0.0f));
    describeInt("category",
                e->dispatcher(e, VST2_OP_GET_PLUG_CATEGORY, 0, 0, NULL, 0.0f));
    dprintf(describeFd, "flags: %08x\n", (uint32_t)e->flags);
    describeInt("ins", e->numInputs);
    describeInt("outs", e->numOutputs);
    describeInt("params", e->numParams);
    describeInt("programs", e->numPrograms);
    describeInt("delay", e->initialDelay);
    /* Chunk sizes: effGetChunk index 0 = bank, 1 = program; a
     * non-positive return means no chunk. Only the sizes are read --
     * the second call may invalidate the first chunk's pointer. */
    void* chunk = NULL;
    intptr_t bank = e->dispatcher(e, VST2_OP_GET_CHUNK, 0, 0, &chunk, 0.0f);
    chunk = NULL;
    intptr_t prog = e->dispatcher(e, VST2_OP_GET_CHUNK, 1, 0, &chunk, 0.0f);
    describeInt("chunk_bank", bank > 0 ? (long long)bank : -1);
    describeInt("chunk_program", prog > 0 ? (long long)prog : -1);
    /* param_defaults: 4 bytes little-endian per parameter index --
     * the wrapper's pre-start getParameter cache (no stall, no faked
     * zeros before the guest starts). */
    int32_t nparams = e->numParams;
    if (nparams < 0)
        nparams = 0;
    int32_t listed = nparams > DESCRIBE_MAX_PARAMS ? DESCRIBE_MAX_PARAMS : nparams;
    dprintf(describeFd, "param_defaults: ");
    for (int32_t i = 0; i < listed; i++) {
        float v = e->getParameter(e, i);
        uint32_t bits;
        memcpy(&bits, &v, 4);
        dprintf(describeFd, "%02x%02x%02x%02x",
                bits & 0xff, (bits >> 8) & 0xff, (bits >> 16) & 0xff, (bits >> 24) & 0xff);
    }
    dprintf(describeFd, "\n");
    if (listed < nparams)
        describeInt("param_defaults_partial", 1);
    describeInt("meta_version", 1);
    e->dispatcher(e, VST2_OP_CLOSE, 0, 0, NULL, 0.0f);
    return 0;
}

/* --describe PLUGIN: print the plug-in's format, identity and
 * description, then exit. Used by the tests, for manual inspection, and
 * by cab-manager at install time on Linux to fill the config file's
 * description key (opt-out: CAB_DESCRIBE=0; format verification itself
 * scans the ELF symbol table instead, so it also works on hosts without
 * qemu-user). No shared memory involved.
 *
 * Output grammar: one "--cab-describe-begin v1" / "--cab-describe-end"
 * pair around the whole output, "format:" once at the top, and one
 * "--cab-describe-record" separator between descriptors (the CLAP path
 * loops). Values are \xHH-escaped (see describeEscape). */
static int describePlugin(const char* path)
{
    if (describeOutputBegin() != 0)
        return 1;
    void* lib = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!lib) {
        fprintf(stderr, "bridge: dlopen %s: %s\n", path, dlerror());
        return 1;
    }
    /* Format detection by entry symbol, as in cmdOpen: clap_entry
     * means a CLAP plug-in, VSTPluginMain a VST2 one. */
    int isClap = dlsym(lib, "clap_entry") != NULL;
    Vst2EntryPoint entryPt = isClap ? NULL
        : (Vst2EntryPoint)dlsym(lib, "VSTPluginMain");
    if (!isClap && !entryPt) {
        fprintf(stderr, "bridge: %s: neither a CLAP nor a VST2 plug-in\n", path);
        dlclose(lib);
        return 1;
    }
    dprintf(describeFd, "--cab-describe-begin v1\n");
    int rc = isClap ? (clap_describe(lib, path) == 0 ? 0 : 1)
                    : describeVst2(entryPt, path);
    if (rc == 0)
        dprintf(describeFd, "--cab-describe-end\n");
    dlclose(lib);
    return rc;
}

int main(int argc, char** argv)
{
    cmdThread = pthread_self(); /* suppressAutomate applies to this thread only */
    if (argc < 2) {
        fprintf(stderr, "usage: bridge_aarch64 FD | --map PATH [WAKE_TTY] | --describe PLUGIN\n");
        return 2;
    }
    if (!strcmp(argv[1], "--describe")) {
        if (argc < 3) {
            fprintf(stderr, "usage: bridge_aarch64 --describe PLUGIN\n");
            return 2;
        }
        return describePlugin(argv[2]) ? 1 : 0;
    }
    size_t size = sizeof(BridgeShared);
    int fd;
    if (!strcmp(argv[1], "--map")) {
        /* Polling transport: the shared block lives in a file the host
         * also maps (an ivshmem BAR via sysfs under qemu-system, the
         * cab_shm chardev of the RAM-backed transport, or a plain
         * file). No futexes cross this boundary -- both sides poll the
         * sequence words, unless a wake tty replaces the guest spin. */
        if (argc < 3) {
            fprintf(stderr, "usage: bridge_aarch64 --map PATH [WAKE_TTY]\n");
            return 2;
        }
        fd = open(argv[2], O_RDWR);
        if (fd < 0) {
            perror("bridge: open");
            return 1;
        }
        poll_transport = 1;
        if (argc >= 4) {
            /* Serial wake: block on the tty instead of spinning. Raw
             * mode so single wake bytes are delivered immediately; if
             * the terminal cannot be configured the tty may stay in
             * canonical mode (read would wait for a newline that never
             * comes), so any failure falls back to polling. */
            wakefd = open(argv[3], O_RDWR | O_NOCTTY);
            if (wakefd >= 0) {
                struct termios tio;
                if (tcgetattr(wakefd, &tio) != 0 ||
                    (cfmakeraw(&tio), tcsetattr(wakefd, TCSANOW, &tio) != 0)) {
                    perror("bridge: wake tty config (polling instead)");
                    close(wakefd);
                    wakefd = -1;
                }
            } else {
                perror("bridge: wake tty open (polling instead)");
            }
        }
    } else {
        fd = atoi(argv[1]);
    }
    /* Map page 0 first and check the magic before mapping the full
     * block: a sysfs resource2 (the ivshmem BAR) refuses an mmap
     * larger than the BAR with EINVAL, which would lose the mismatch
     * marker exactly when the block outgrows the region (CAB3 ->
     * CAB4). Only page-0 fields are touched on the mismatch path, so
     * a newer guest never faults past an older, smaller host block. */
    sh = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (sh == MAP_FAILED) {
        perror("bridge: mmap");
        return 1;
    }
    if (sh->magic != BRIDGE_MAGIC) {
        /* Protocol-mismatch marker: i4/i5 sit at fixed pre-text
         * offsets (72/76) that never move across versions, so the
         * marker reaches the host on every transport through shared
         * memory alone (exit codes do not cross the VM transports).
         * Aligned 32-bit scalar stores, safe on the device-memory BAR. */
        fprintf(stderr, "bridge: protocol mismatch (guest %08x, block %08x); restart the host DAW\n",
                BRIDGE_MAGIC, sh->magic);
        sh->i4 = (int32_t)BRIDGE_MAGIC;
        sh->i5 = (int32_t)BRIDGE_MISMATCH_MARKER;
        return 1;
    }
    munmap(sh, 4096);
    sh = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (sh == MAP_FAILED) {
        perror("bridge: mmap");
        return 1;
    }
    if (poll_transport)
        close(fd);
    /* Publish that the magic check passed (spare word i7, written once):
     * the host limits its launch-race retry to guests that died before
     * this marker; a guest that died later panicked or crashed
     * mid-command and must not be retried. A 32-bit aligned scalar, so
     * the direct access is safe on the ivshmem device-memory BAR. */
    __atomic_store_n(&sh->i7, BRIDGE_GUEST_READY, __ATOMIC_RELEASE);

    uint32_t handled = 0;
    for (;;) {
        uint32_t req = __atomic_load_n(&sh->request, __ATOMIC_ACQUIRE);
        if (req == handled) {
            if (wakefd >= 0) {
                /* Serial wake: wait for the host's signal, but bound
                 * the wait: on timeout the request word is re-checked,
                 * so a lost datagram or a host that never sends wakes
                 * degrades to <=1 s extra latency instead of a
                 * deadlock (idle CPU stays ~0 either way; normal wakes
                 * arrive in <=10 ms via the host's resend). */
                struct pollfd pfd = { wakefd, POLLIN, 0 };
                if (poll(&pfd, 1, 1000) > 0 && (pfd.revents & POLLIN)) {
                    char buf[64];
                    if (read(wakefd, buf, sizeof buf) <= 0) {
                        close(wakefd);
                        wakefd = -1; /* tty gone: fall back to polling */
                    }
                } else if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
                    close(wakefd);
                    wakefd = -1;
                }
                continue;
            }
            if (poll_transport)
                __asm__ volatile("yield" ::: "memory"); /* dedicated vCPU */
            else
                bridge_futex_wait(&sh->request, handled, 100);
            continue;
        }
        handled = req;

        uint32_t cmd = sh->command;
        int32_t result = clapMode ? clap_command(cmd) : vst2Command(cmd);
        /* Deferred guest -> host requests (CLAP host callbacks) ride
         * along with the reply. Invariant: the guest ORs bits only while
         * executing a command (after acquire-loading the new request),
         * and the host exchanges the word to zero only after
         * acquire-observing that command's reply and before publishing
         * the next request -- so the two never overlap and the
         * non-atomic RMW here is safe. Any future out-of-band harvester
         * would break this and must make the access atomic. */
        uint32_t reqs = clap_take_requests();
        if (!clapMode) {
            /* VST2 mode: plug-in threads accumulated bits and ring
             * entries in the private word/buffer during the command.
             * Publish both under the ring lock -- plug-in threads push
             * entry + bit under the same lock, so the two always land
             * in the same reply. The host exchanges ringCount to 0
             * after reading (hostRequests pattern). */
            pthread_mutex_lock(&vst2RingLock);
            reqs |= __atomic_exchange_n(&vst2PendingReqs, 0, __ATOMIC_ACQ_REL);
            uint32_t n = vst2RingCount;
            vst2RingCount = 0;
            if (n > BRIDGE_RING_MAX)
                n = BRIDGE_RING_MAX;
            if (poll_transport) {
                if (n)
                    shm_write(sh->ring, vst2Ring, n * sizeof(BridgeRingEntry));
            } else if (n) {
                memcpy((void*)sh->ring, vst2Ring, n * sizeof(BridgeRingEntry));
            }
            sh->ringCount = n;
            pthread_mutex_unlock(&vst2RingLock);
            /* Bits that need main-thread work on the host imply
             * CALLBACK: VST2 plug-in threads raise them outside any
             * command, and the front-end only performs main-thread
             * work after a request_callback. AUTOMATE and the edit
             * gestures travel in the ring (published as CLAP events
             * on out_events) and need no main-thread work. */
            if (reqs & (BRIDGE_REQ_IO_CHANGED | BRIDGE_REQ_LATENCY_CHANGED |
                        BRIDGE_REQ_PARAMS_RESCAN_VALUES | BRIDGE_REQ_PARAMS_RESCAN_INFO |
                        BRIDGE_REQ_PARAMS_CLEAR))
                reqs |= BRIDGE_REQ_CALLBACK;
        }
        if (reqs)
            sh->hostRequests |= reqs;
        if (cmd == BRIDGE_CMD_CLOSE && library) {
            dlclose(library);
            library = NULL;
        }
        sh->result = result;
        __atomic_store_n(&sh->reply, handled, __ATOMIC_RELEASE);
        if (!poll_transport)
            bridge_futex_wake(&sh->reply);
        if (cmd == BRIDGE_CMD_CLOSE)
            break;
    }

    munmap(sh, size);
    return 0;
}

/* VST2 command dispatch, extracted from the main loop so CLAP mode
 * dispatches through clap_command() instead. */
static int32_t vst2Command(uint32_t cmd)
{
    int32_t result = -1;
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
        if (effect) {
            suppressAutomateSet(1);
            effect->setParameter(effect, sh->i0, sh->f0);
            suppressAutomateSet(0);
            result = 0;
        }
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
            uint32_t n = sh->dataSize;
            if (n > BRIDGE_MAX_DATA)
                n = BRIDGE_MAX_DATA;
            const void* chunk = sh->data;
            if (poll_transport) {
                shm_read(bounceData, sh->data, n);
                chunk = bounceData;
            }
            suppressAutomateSet(1);
            effect->dispatcher(effect, VST2_OP_SET_CHUNK, sh->i0,
                               n, (void*)chunk, 0.0f);
            suppressAutomateSet(0);
            result = 0;
        }
        break;
    case BRIDGE_CMD_PROGRAM_NAME:
        if (effect) {
            /* i0 = -1 asks for the CURRENT program name (op 5);
             * i0 >= 0 the indexed query (op 29). The fallback applies
             * only when the plug-in left the buffer empty -- op 5
             * returns 0 because the method is void, so the old
             * `r <= 0 || !buf[0]` check would have replaced every real
             * name. */
            char buf[256] = { 0 };
            int32_t prog = sh->i0;
            intptr_t r;
            if (prog < 0) {
                prog = (int32_t)effect->dispatcher(effect, VST2_OP_GET_PROGRAM,
                                                   0, 0, NULL, 0.0f);
                r = effect->dispatcher(effect, VST2_OP_GET_PROGRAM_NAME,
                                       0, 0, buf, 0.0f);
            } else {
                r = effect->dispatcher(effect, VST2_OP_GET_PROGRAM_NAME_INDEXED,
                                        prog, 0, buf, 0.0f);
            }
            (void)r;
            buf[sizeof buf - 1] = 0;
            if (!buf[0])
                snprintf(buf, sizeof buf, "Program %d", prog + 1);
            sh_text_out(buf);
            result = 0;
        }
        break;
    case BRIDGE_CMD_SET_PROGRAM:
        if (effect) {
            suppressAutomateSet(1);
            effect->dispatcher(effect, VST2_OP_SET_PROGRAM, 0, sh->i0, NULL, 0.0f);
            suppressAutomateSet(0);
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
            suppressAutomateSet(1);
            effect->setParameter(effect, sh->i0, sh->f0);
            sh->f1 = effect->getParameter(effect, sh->i0);
            char buf[256] = { 0 };
            effect->dispatcher(effect, VST2_OP_GET_PARAM_DISPLAY, sh->i0, 0, buf, 0.0f);
            buf[sizeof buf - 1] = 0;
            sh_text_out(buf);
            effect->setParameter(effect, sh->i0, old);
            suppressAutomateSet(0);
            result = 0;
        }
        break;
    case BRIDGE_CMD_PROBE_PARSE:
        if (effect) {
            /* Atomic text parse: effString2Parameter sets the parameter
             * as a side effect; read value + display, then restore. */
            const char* input = sh_text_in();
            float old = effect->getParameter(effect, sh->i0);
            suppressAutomateSet(1);
            intptr_t r = effect->dispatcher(effect, VST2_OP_STRING_TO_PARAMETER,
                                            sh->i0, 0, (void*)input, 0.0f);
            sh->f1 = effect->getParameter(effect, sh->i0);
            char buf[256] = { 0 };
            effect->dispatcher(effect, VST2_OP_GET_PARAM_DISPLAY, sh->i0, 0, buf, 0.0f);
            buf[sizeof buf - 1] = 0;
            sh_text_out(buf);
            effect->setParameter(effect, sh->i0, old);
            suppressAutomateSet(0);
            result = (int32_t)r;
        }
        break;
    case BRIDGE_CMD_TAIL_SIZE:
        if (effect)
            result = (int32_t)effect->dispatcher(effect, VST2_OP_GET_TAIL_SIZE,
                                                 0, 0, NULL, 0.0f);
        break;
    case BRIDGE_CMD_INFO_STRING: {
        /* Static identity strings for the VST2 wrapper. */
        if (effect) {
            static const int32_t ops[3] = {
                VST2_OP_GET_EFFECT_NAME, VST2_OP_GET_VENDOR_STRING,
                VST2_OP_GET_PRODUCT_STRING
            };
            int32_t sel = sh->i0;
            if (sel < 0 || sel > 2) { result = -1; break; }
            char buf[256] = { 0 };
            effect->dispatcher(effect, ops[sel], 0, 0, buf, 0.0f);
            buf[sizeof buf - 1] = 0;
            sh_text_out(buf);
            result = 0;
        }
        break;
    }
    case BRIDGE_CMD_INFO_INT:
        /* Static identity integers for the VST2 wrapper. */
        if (effect) {
            switch (sh->i0) {
            case 0:
                result = (int32_t)effect->dispatcher(effect, VST2_OP_GET_VENDOR_VERSION,
                                                     0, 0, NULL, 0.0f);
                break;
            case 1:
                result = (int32_t)effect->dispatcher(effect, VST2_OP_GET_PLUG_CATEGORY,
                                                     0, 0, NULL, 0.0f);
                break;
            case 2:
                result = effect->version;
                break;
            case 3:
                result = (int32_t)effect->dispatcher(effect, VST2_OP_GET_VST_VERSION,
                                                     0, 0, NULL, 0.0f);
                break;
            default:
                result = -1;
                break;
            }
        }
        break;
    case BRIDGE_CMD_SET_PARAM_TEXT:
        /* effString2Parameter SETS the parameter (no restore, unlike
         * PROBE_PARSE). i1 = 1 is the NULL-pointer support query: answer
         * support without setting. */
        if (effect) {
            if (sh->i1) {
                /* NULL-pointer support query: answered here, without
                 * calling the plug-in -- forwarding NULL crashes
                 * plug-ins that dereference it (strtod(NULL)). The
                 * query is a hint; the real verdict comes with the
                 * actual string. */
                sh->f0 = effect->getParameter(effect, sh->i0);
                result = 1;
            } else {
                const char* input = sh_text_in();
                suppressAutomateSet(1);
                intptr_t r = effect->dispatcher(effect, VST2_OP_STRING_TO_PARAMETER,
                                                sh->i0, 0, (void*)input, 0.0f);
                suppressAutomateSet(0);
                sh->f0 = effect->getParameter(effect, sh->i0);
                result = (int32_t)r;
            }
        }
        break;
    case BRIDGE_CMD_SET_PROGRAM_NAME:
        /* effSetProgramName (op 4) names the CURRENT program; the
         * name is clamped to 24 bytes incl NUL because plug-ins copy it
         * into 24-byte buffers. */
        if (effect) {
            char name[24] = { 0 };
            snprintf(name, sizeof name, "%s", sh_text_in());
            suppressAutomateSet(1);
            result = (int32_t)effect->dispatcher(effect, VST2_OP_SET_PROGRAM_NAME,
                                                 0, 0, name, 0.0f);
            suppressAutomateSet(0);
        }
        break;
    case BRIDGE_CMD_CLOSE:
        if (effect) {
            effect->dispatcher(effect, VST2_OP_CLOSE, 0, 0, NULL, 0.0f);
            effect = NULL;
        }
        result = 0;
        break;
    default:
        break;
    }
    return result;
}
