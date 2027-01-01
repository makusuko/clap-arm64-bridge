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
    sh->i6 = BRIDGE_FORMAT_VST2;
    char name[64] = { 0 };
    effect->dispatcher(effect, VST2_OP_GET_EFFECT_NAME, 0, 0, name, 0.0f);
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
    char buf[128] = { 0 };
    effect->dispatcher(effect, opcode, sh->i0, 0, buf, 0.0f);
    sh_text_out(buf);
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
    if (poll_transport)
        shm_write(sh->data, chunk, (size_t)size);
    else
        memcpy(sh->data, chunk, (size_t)size);
    sh->dataSize = (uint32_t)size;
    return 0;
}

/* --describe PLUGIN: print the plug-in's format, identity and
 * description, then exit. Used by the tests, for manual inspection, and
 * by cab-manager at install time on Linux to fill the config file's
 * description key (opt-out: CAB_DESCRIBE=0; format verification itself
 * scans the ELF symbol table instead, so it also works on hosts without
 * qemu-user). No shared memory involved. */
static int describePlugin(const char* path)
{
    void* lib = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!lib) {
        fprintf(stderr, "bridge: dlopen %s: %s\n", path, dlerror());
        return 1;
    }
    int rc = 1;
    if (dlsym(lib, "clap_entry")) {
        rc = clap_describe(lib, path) == 0 ? 0 : 1;
    } else {
        Vst2EntryPoint entryPt = (Vst2EntryPoint)dlsym(lib, "VSTPluginMain");
        if (entryPt) {
            Vst2Effect* e = entryPt(hostCallback);
            if (e && e->magic == VST2_MAGIC) {
                char name[64] = { 0 }, product[64] = { 0 }, vendor[64] = { 0 };
                e->dispatcher(e, VST2_OP_OPEN, 0, 0, NULL, 0.0f);
                e->dispatcher(e, VST2_OP_GET_EFFECT_NAME, 0, 0, name, 0.0f);
                /* VST2 has no description field; the product string is
                 * the plug-in's own descriptive text, but it is often the
                 * suite or vendor product ("MPC Plugins"), which carries
                 * less information than the kind fallback: print it only
                 * when it differs from both the effect name and the
                 * vendor string. */
                e->dispatcher(e, VST2_OP_GET_PRODUCT_STRING, 0, 0, product, 0.0f);
                e->dispatcher(e, VST2_OP_GET_VENDOR_STRING, 0, 0, vendor, 0.0f);
                name[sizeof name - 1] = 0;   /* a plug-in writing a full
                 * buffer without a terminator must not overread the stack */
                product[sizeof product - 1] = 0;
                vendor[sizeof vendor - 1] = 0;
                const char* desc = (strcmp(product, name) && strcmp(product, vendor))
                    ? product : "";
                printf("format: vst2\nuid: %08x\nname: %s\ndescription: %s\n",
                       (uint32_t)e->uniqueId, name, desc);
                e->dispatcher(e, VST2_OP_CLOSE, 0, 0, NULL, 0.0f);
                rc = 0;
            }
        }
    }
    dlclose(lib);
    if (rc)
        fprintf(stderr, "bridge: %s: neither a CLAP nor a VST2 plug-in\n", path);
    return rc;
}

int main(int argc, char** argv)
{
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
        int fd = open(argv[2], O_RDWR);
        if (fd < 0) {
            perror("bridge: open");
            return 1;
        }
        sh = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        close(fd);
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
        int fd = atoi(argv[1]);
        sh = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    }
    if (sh == MAP_FAILED) {
        perror("bridge: mmap");
        return 1;
    }
    if (sh->magic != BRIDGE_MAGIC) {
        fprintf(stderr, "bridge: bad magic in the shared block\n");
        return 1;
    }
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
            uint32_t n = sh->dataSize;
            if (n > BRIDGE_MAX_DATA)
                n = BRIDGE_MAX_DATA;
            const void* chunk = sh->data;
            if (poll_transport) {
                shm_read(bounceData, sh->data, n);
                chunk = bounceData;
            }
            effect->dispatcher(effect, VST2_OP_SET_CHUNK, sh->i0,
                               n, (void*)chunk, 0.0f);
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
            sh_text_out(buf);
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
            sh_text_out(buf);
            effect->setParameter(effect, sh->i0, old);
            result = 0;
        }
        break;
    case BRIDGE_CMD_PROBE_PARSE:
        if (effect) {
            /* Atomic text parse: effString2Parameter sets the parameter
             * as a side effect; read value + display, then restore. */
            const char* input = sh_text_in();
            float old = effect->getParameter(effect, sh->i0);
            intptr_t r = effect->dispatcher(effect, VST2_OP_STRING_TO_PARAMETER,
                                            sh->i0, 0, (void*)input, 0.0f);
            sh->f1 = effect->getParameter(effect, sh->i0);
            char buf[128] = { 0 };
            effect->dispatcher(effect, VST2_OP_GET_PARAM_DISPLAY, sh->i0, 0, buf, 0.0f);
            sh_text_out(buf);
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
        result = 0;
        break;
    default:
        break;
    }
    return result;
}
