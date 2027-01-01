/* SPDX-License-Identifier: LGPL-3.0-or-later
 * clap-arm64-bridge -- run aarch64 VST2 and CLAP plug-ins on a foreign-arch host. */
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "bridge_protocol.h"

namespace cab {

struct BridgeInfo {
    int32_t numParams = 0;
    int32_t numInputs = 0;
    int32_t numOutputs = 0;
    int32_t uniqueId = 0;
    int32_t numPrograms = 0;
    int32_t initialDelay = 0;
    int32_t format = BRIDGE_FORMAT_VST2; /* BridgeFormat, from OPEN's i6 */
    std::string name;
};

/* CLAP guest mode parameter info, from BRIDGE_CMD_CLAP_PARAM_INFO. */
struct ClapParamInfo {
    uint32_t id = 0;
    uint32_t flags = 0;
    double minValue = 0.0, maxValue = 1.0, defaultValue = 0.0;
    uint64_t cookie = 0; /* opaque bits; only the guest dereferences them */
    std::string name;
};

/* CLAP guest mode note port info, from BRIDGE_CMD_NOTE_PORT_INFO. */
struct NotePortInfo {
    uint32_t id = 0;
    uint32_t supportedDialects = 0;
    uint32_t preferredDialect = 0;
    std::string name;
};

struct MidiEvent {
    int32_t deltaFrames;
    uint8_t data[4];
};

/* One aarch64 plug-in (VST2 or CLAP) running in a qemu-user bridge
 * process, driven over the shared-memory protocol in
 * bridge_protocol.h. The guest detects the format by entry symbol
 * and reports it in OPEN's i6; the CLAP-mode methods below are only
 * valid when info.format == BRIDGE_FORMAT_CLAP.
 * All methods take the instance lock, so the audio thread and the
 * main thread may call them concurrently (a command round trip is
 * serialized; a lock-free multi-queue protocol is future work). */
class BridgeInstance {
public:
    /* qemu: the qemu-aarch64 binary; sysroot: the aarch64 library
     * prefix passed as qemu's -L; bridgeBin: the aarch64 bridge
     * executable. shmPath empty (default): memfd + futex transport for
     * qemu-user. shmPath set: polling transport -- the shared block is
     * a named file both sides map and both sides spin on the sequence
     * words (the qemu-system/ivshmem path; the guest gets --map PATH).
     * The file is sized for one BridgeShared slot; a multi-instance
     * server carves several slots out of one region.
     * launchCmd non-empty: run this command (e.g. qemu-system-aarch64
     * with -kernel/-initrd/-device ivshmem-plain) instead of the
     * qemu-user exec; implies the polling transport and requires
     * shmPath. The plug-in path passed to open() must then be a path
     * inside the guest.
     * ramBase + shmAddrFile select the RAM-backed transport (for hosts
     * whose qemu has no ivshmem, e.g. macOS): the whole guest RAM is a
     * host-visible backing file (shmPath, pre-sized by the caller), the
     * guest's cab_shm.ko carves the block out of that RAM and writes
     * its physical address to shmAddrFile (a file inside a rw 9p
     * share); the host maps the block at <phys - ramBase> once the
     * address appears and publishes the bridge magic. Requires
     * launchCmd; shmAddrFile must be a fresh path per instance (the
     * constructor unlinks a stale one). Not implemented on Windows.
     * sandboxDir: qemu-user transports only (empty launchCmd). When
     * non-empty, the bridge child is confined pre-exec (Linux Landlock)
     * so every write-class filesystem access stays beneath this
     * directory (the plug-in's own payload tree); reads stay
     * unrestricted. Empty disables the sandbox; CAB_SANDBOX=0 also
     * disables it; kernels without Landlock degrade to no sandbox with
     * a warning. Ignored for system-VM launches (the 9p share is the
     * write boundary there) and on non-Linux hosts. */
    BridgeInstance(const std::string& qemu, const std::string& sysroot,
                   const std::string& bridgeBin, const std::string& shmPath = "",
                   const std::vector<std::string>& launchCmd = {},
                   uint64_t ramBase = 0, const std::string& shmAddrFile = "",
                   uint16_t wakePort = 0, uint16_t readyPort = 0,
                   const std::string& sandboxDir = "");
    /* Serial wake (polling transports): the VM's virtconsole chardev
     * is a UDP socket on localhost — qemu binds wakePort (localport)
     * and connects to readyPort (remote), so it only accepts datagrams
     * from 127.0.0.1:readyPort. The constructor binds its wake socket
     * to readyPort and sends one-byte datagrams to wakePort after every
     * request publish — and every ~10 ms while spinning on the reply
     * word — so the guest blocks on a tty read instead of spinning.
     * Both ports must be in the launch command
     * (-chardev udp,...,port=readyPort,...,localport=wakePort) and the
     * wake tty passed to the guest bridge; both 0 disables the wake
     * (the guest polls). pickUdpPort() returns a currently-free
     * localhost UDP port for the caller to put in the launch command. */
    static uint16_t pickUdpPort();
    ~BridgeInstance();

    BridgeInstance(const BridgeInstance&) = delete;
    BridgeInstance& operator=(const BridgeInstance&) = delete;

    bool isOpen() const;
    /* True when the bridge process was observed dead during a command
     * or wait (e.g. qemu exited at launch — a chardev bind race with a
     * concurrent launch). Timeouts we enforce ourselves do not set it.
     * Lets callers retry a launch with fresh wake ports. */
    bool guestDied() const;
    /* True once the guest published BRIDGE_GUEST_READY in the spare i7
     * word (its magic check passed). Combined with guestDied(): a death
     * before the marker is a launch race (retryable with fresh ports); a
     * death after it is a panic or crash mid-command (never retry). */
    bool guestReady() const;
    bool open(const std::string& pluginPath, BridgeInfo& info);
    /* All returns false when the command failed or the bridge died. */
    bool setRateAndBlock(float sampleRate, int32_t maxBlockSize);
    bool setMains(bool on);
    /* inputs/outputs: channel pointer arrays with at least
     * info.numInputs / info.numOutputs entries; null entries are
     * treated as silence / discarded. songSeconds: host song position
     * in seconds (negative values are valid), NaN when the host sends
     * no seconds timeline. ppqValid: false when the host sends no beats
     * timeline (the bridge then extrapolates the position and marks it
     * invalid). On a dead bridge the output buffers are still zeroed. */
    void process(const float* const* inputs, float* const* outputs, int32_t frames,
                 const MidiEvent* events, int32_t numEvents,
                 bool playing, double ppqPos, bool ppqValid, double tempo,
                 double songSeconds);
    /* CLAP guest mode: same transport fields, but the events are
     * BridgeClapEvent slots (note ids, double velocities, param ids and
     * cookies survive) instead of 4-byte MIDI messages. */
    void processClap(const float* const* inputs, float* const* outputs, int32_t frames,
                     const BridgeClapEvent* events, int32_t numEvents,
                     bool playing, double ppqPos, bool ppqValid, double tempo,
                     double songSeconds);
    float getParam(int32_t index);
    /* Returns false when the command failed or the bridge died. */
    bool setParam(int32_t index, float value);
    /* which: 0 name, 1 label, 2 display */
    std::string paramText(int32_t index, int which);
    /* Atomic display-text probe (one command): sets value, reads the
     * display text and the read-back value, restores the old value.
     * actualOut receives the value the plug-in actually holds. */
    std::string probeParamText(int32_t index, float value, float* actualOut);
    /* Atomic text parse (one command): effString2Parameter + read-back +
     * restore. Returns the plug-in's raw return; parsedOut/displayOut
     * receive the value and display text after the parse. */
    int32_t probeParamParse(int32_t index, const std::string& text,
                            float* parsedOut, std::string* displayOut);
    /* 0 = chunk retrieved, 1 = the plug-in has no chunk (parameter
     * fallback allowed), -1 = bridge failure or a chunk too large for
     * the shared block (the save must fail, not fall back). */
    int getState(std::vector<uint8_t>& out);
    bool setState(const uint8_t* data, size_t size, int32_t chunkIndex = 0);
    std::string programName(int32_t index);
    bool setProgram(int32_t index);
    int32_t currentProgram();
    int32_t latency();
    int32_t tailSize();
    /* effString2Parameter via probeParamParse (atomic variant). */
    void close();

    /* ---- CLAP guest mode (info.format == BRIDGE_FORMAT_CLAP) ---- */
    int32_t clapParamCount();
    bool clapParamInfo(int32_t index, ClapParamInfo& out);
    bool clapParamGet(uint32_t id, double& outValue);
    /* Delivered through the guest plug-in's params flush. */
    bool clapParamSet(uint32_t id, double value);
    std::string clapParamValueToText(uint32_t id, double value);
    bool clapParamTextToValue(uint32_t id, const std::string& text, double& outValue);
    bool activate(double sampleRate, int32_t minFrames, int32_t maxFrames);
    bool deactivate();
    bool startProcess();
    bool stopProcess();
    bool reset();
    int32_t notePortCount(bool isInput);
    bool notePortInfo(int32_t index, bool isInput, NotePortInfo& out);
    /* The guest plug-in's own id (CLAP id string). */
    std::string pluginId();
    /* Deferred guest -> host request bits (BridgeHostRequest) accumulated
     * since the last call; the transport harvests them after every
     * command reply. */
    uint32_t takeHostRequests();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace cab
