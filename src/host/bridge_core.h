/* SPDX-License-Identifier: LGPL-3.0-or-later
 * clap-arm64-bridge -- run aarch64 and armv7 VST2/CLAP plug-ins on a
 * foreign-arch host.
 *
 * Core host-side bridge machinery shared by the format front-ends
 * (CLAP today; the older-standard wrapper follows): per-install
 * settings, config/env finalization, tracing, the runtime freshness
 * check, VM launch and bridge open with retry. Extracted from
 * clap_entry.cpp; no behavior change. Functions
 * take the Settings explicitly (no global Settings) so each front-end
 * module owns its settings. */
#pragma once

#include <cstdint>
#include <string>

#include "bridge_instance.h"
#include "bridge_protocol.h"

namespace cab {

/* Per-install configuration. A copied front-end (one per installed
 * plug-in, see tools/cab_manager.py) reads a config file next to
 * itself, `<name>.clap.conf`, with `key = value` lines:
 *
 *   plugin = /abs/path/to/plugin.aarch64.so   (required)
 *   arch = armv7               (guest arch: aarch64 or armv7; default:
 *                               detected from the plug-in's ELF header)
 *   bridge = /abs/path/to/bridge_aarch64   (default: bridge_aarch64 next
 *                               to this front-end; bridge_armv7 for armv7)
 *   sysroot = /abs/path/to/aarch64/sysroot (default: /usr/aarch64-linux-gnu;
 *                               /usr/arm-linux-gnueabihf for armv7)
 *   qemu = qemu-aarch64        (default: qemu-aarch64; qemu-arm for armv7)
 *   uid = 54365736            (the plug-in's real VST2 uniqueId, hex; makes
 *                              the CLAP plug-in id match the MPC identity so
 *                              projects transfer)
 *   clap_id = com.example.p   (CLAP guest: the plug-in's own CLAP id, used
 *                              verbatim as the front-end id; cab-manager
 *                              fills it from the guest descriptor)
 *   id = catalog-id           (fallback id suffix when uid is absent)
 *   name = Display Name      (overrides the CLAP plug-in name)
 *   type = instrument         (catalog kind; feeds the description
 *                              fallback when the guest has no description)
 *   description = <text>      (the guest's own description, extracted by
 *                              cab-manager at install time; the front-end
 *                              prefixes it with "[arm64] " or "[arm32] ")
 *   runtime = C:\\...\\ClapARMBridge\\runtime   (Windows: dir with
 *                             qemu-system-aarch64.exe, vmlinuz,
 *                             initramfs.cpio.gz; selects the system-VM
 *                             transport instead of qemu-user)
 *   runtime = /.../ClapARMBridge/runtime       (macOS: same role, RAM-
 *                             backed transport; qemu-system-aarch64,
 *                             vmlinuz, initramfs.cpio.gz)
 *   trace = 1 | <path>        opt-in lifecycle trace (Phase 0
 *                             measurement); 1/true/on picks the default
 *                             path <tmp>/cab-trace-<pid>.log, any other
 *                             value is the file path. Off by default.
 *
 * The CAB_* environment variables override the config file, which keeps the
 * single-plug-in test setup working without any files. */
struct Settings {
    std::string pluginPath, qemu, sysroot, bridgeBin, uid, clapId, id, name, runtime,
        type, description, trace, arch;
};

/* Guest-reported counts are plug-in-controlled: clamp them before they
 * reach vector::resize or loop bounds (a bad count must not throw out
 * of a C ABI callback into the DAW). */
constexpr int32_t MAX_GUEST_COUNT = 65536;

std::string ownDir();
std::string trim(const std::string& s);
std::string detectPluginArch(const std::string& path);
bool loadConfig(const std::string& path, Settings& out);
void applyEnv(const char* name, std::string& field);

/* Environment overrides, relative plugin-path resolution, arch
 * validation/detection and the qemu/sysroot/bridge defaults.
 * Extracted from clap_entry.cpp entryInit; the config file load stays
 * with the front-end (its path discovery is format-specific). */
void finalizeSettings(Settings& s);

/* CAB_TRACE lifecycle trace; see bridge_core.cpp for the full comment.
 * Never called from audio-thread callbacks. */
void traceInit(const Settings& s);
void traceEvent(const char* event, const std::string& detail = "");

std::string pathDir(const std::string& p);

/* Per-instance VM temp dir cleanup (macOS RAM-backed transport); no-op
 * elsewhere. Front-ends call this when the bridge is destroyed. */
void removeVmTemp(const std::string& dir);

/* Open retry loop extracted from clap_entry.cpp pluginInit: makes the
 * bridge, opens the guest, retries only on an observed guest death
 * before its ready marker (VM wake-port bind race). Returns nullptr on
 * failure. quiet suppresses the stderr/trace messages (the CLAP preset
 * provider stays silent on failure, as before the extraction). */
BridgeInstance* openBridge(const Settings& s, BridgeInfo& info,
                           std::string& vmTempDir, bool quiet = false);

/* uid identity warning; the call site stays where it was (pluginInit
 * VST2 branch) so stderr ordering is unchanged. */
void warnUidMismatch(const Settings& s, const BridgeInfo& info);

#ifdef __linux__
/* Load-time runtime staleness check (Linux qemu-user transport); see
 * bridge_core.cpp for the full comment. */
void checkRuntimeFreshness(const Settings& s);
#endif

} // namespace cab
