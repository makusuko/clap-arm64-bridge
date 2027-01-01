/* SPDX-License-Identifier: LGPL-3.0-or-later
 * clap-arm64-bridge -- run aarch64 and armv7 VST2/CLAP plug-ins on a
 * foreign-arch host.
 *
 * The CLAP front-end: a native x86_64 CLAP plug-in that hosts one
 * aarch64 or armv7 plug-in (VST2 or CLAP, detected by the guest on OPEN)
 * in a qemu-user bridge process. The DAW sees a native CLAP; the audio runs
 * emulated on the other side of the shared-memory protocol
 * (bridge_protocol.h). CLAP guests keep their own parameter ids,
 * ranges, note ids and state blobs; VST2 guests are translated
 * (normalized params, 4-byte MIDI events, programs as presets).
 *
 * Configuration, through environment variables (a bridged plug-in has
 * no GUI of its own to ask for paths yet):
 *   CAB_PLUGIN   path of the aarch64/armv7 VST2 .so to host (required)
 *   CAB_QEMU     qemu-user binary (default: qemu-aarch64, qemu-arm for armv7)
 *   CAB_SYSROOT  library prefix (default: /usr/aarch64-linux-gnu,
 *                /usr/arm-linux-gnueabihf for armv7)
 *   CAB_BRIDGE   bridge executable (default: bridge_aarch64 next to this
 *                .clap, bridge_armv7 for armv7)
 *   CAB_ARCH     guest arch: aarch64 or armv7; when unset, the plug-in's
 *                ELF header decides (aarch64 when undetectable)
 *
 * Linux only: at module init the front-end also checks the per-user
 * runtime's freshness against the .runtime-source marker cab-manager
 * writes and spawns `cab-manager [--root R] runtime --if-stale
 * --from <source>` when stale (see checkRuntimeFreshness), so a package
 * upgrade reaches running DAW sessions without a manual command. */
#include <clap/clap.h>
#include <clap/ext/audio-ports.h>
#include <clap/ext/latency.h>
#include <clap/ext/note-ports.h>
#include <clap/ext/params.h>
#include <clap/ext/preset-load.h>
#include <clap/ext/state.h>
#include <clap/ext/tail.h>
#include <clap/factory/plugin-factory.h>
#include <clap/factory/preset-discovery.h>
#include <clap/fixedpoint.h>
#include <clap/universal-plugin-id.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <limits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#ifdef _WIN32
#include <windows.h>
#include <io.h>
#include <fcntl.h>
#include <sys/stat.h>
#else
#include <dlfcn.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif
#ifdef __linux__
#include <filesystem>
#include <sys/syscall.h>
#include <sys/wait.h>
#include "sha256.h"
#ifndef __NR_close_range
#define __NR_close_range 436
#endif
#endif
#include <fstream>
#include <map>
#include <mutex>
#include <stdexcept>
#include <string>
#include <vector>

#include "bridge_instance.h"
#include "bridge_protocol.h"

/* Bump with every release; keep in sync with the host version string in
 * src/bridge/bridge_clap.c and packaging/build-packages.sh VERSION. */
#define BRIDGE_VERSION "0.8.2"

namespace {

std::string ownDir()
{
#ifdef _WIN32
    char path[MAX_PATH];
    HMODULE self;
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<const char*>(&ownDir), &self) &&
        GetModuleFileNameA(self, path, MAX_PATH)) {
        std::string p = path;
        size_t slash = p.find_last_of("\\/");
        if (slash != std::string::npos)
            return p.substr(0, slash);
    }
    return ".";
#else
    Dl_info info {};
    if (dladdr((void*)&ownDir, &info) && info.dli_fname) {
        std::string p = info.dli_fname;
        size_t slash = p.find_last_of('/');
        if (slash != std::string::npos)
            return p.substr(0, slash);
    }
    return ".";
#endif
}

/* Per-install configuration. A copied .clap (one per installed plug-in,
 * see tools/cab_manager.py) reads a config file next to itself,
 * `<name>.clap.conf`, with `key = value` lines:
 *
 *   plugin = /abs/path/to/plugin.aarch64.so   (required)
 *   arch = armv7               (guest arch: aarch64 or armv7; default:
 *                               detected from the plug-in's ELF header)
 *   bridge = /abs/path/to/bridge_aarch64   (default: bridge_aarch64 next
 *                               to this .clap; bridge_armv7 for armv7)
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

static Settings g_settings;
static int g_initCount = 0;

static std::string trim(const std::string& s)
{
    size_t b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return "";
    size_t e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1);
}

/* The guest arch follows the plug-in's own ELF header when neither the
 * config file nor the environment names one: e_machine EM_ARM (40, ELF32)
 * is a 32-bit armv7 payload, EM_AARCH64 (183, ELF64) a 64-bit aarch64
 * one. Returns "" when the header cannot be read or names another
 * machine. */
static std::string detectPluginArch(const std::string& path)
{
    if (path.empty())
        return "";
    std::ifstream in(path, std::ios::binary);
    char head[20] = {};
    if (!in.read(head, sizeof head))
        return "";
    if (head[0] != '\x7f' || head[1] != 'E' || head[2] != 'L' || head[3] != 'F')
        return "";
    unsigned machine = (unsigned char)head[18] | ((unsigned)(unsigned char)head[19] << 8);
    if (machine == 40 && head[4] == 1)
        return "armv7";
    if (machine == 183 && head[4] == 2)
        return "aarch64";
    return "";
}

static bool loadConfig(const std::string& path, Settings& out)
{
    std::ifstream in(path);
    if (!in)
        return false;
    std::string line;
    while (std::getline(in, line)) {
        size_t hash = line.find('#');
        if (hash != std::string::npos)
            line.resize(hash);
        size_t eq = line.find('=');
        if (eq == std::string::npos)
            continue;
        std::string key = trim(line.substr(0, eq));
        std::string val = trim(line.substr(eq + 1));
        if (key == "plugin") out.pluginPath = val;
        else if (key == "arch") out.arch = val;
        else if (key == "bridge") out.bridgeBin = val;
        else if (key == "sysroot") out.sysroot = val;
        else if (key == "qemu") out.qemu = val;
        else if (key == "uid") out.uid = val;
        else if (key == "clap_id") out.clapId = val;
        else if (key == "id") out.id = val;
        else if (key == "name") out.name = val;
        else if (key == "type") out.type = val;
        else if (key == "description") out.description = val;
        else if (key == "runtime") out.runtime = val;
        else if (key == "trace") out.trace = val;
    }
    return true;
}

static void applyEnv(const char* name, std::string& field)
{
    const char* v = getenv(name);
    if (v && *v)
        field = v;
}

/* ---- CAB_TRACE: opt-in lifecycle trace (Phase 0 measurement) ----
 * Off by default. Enabled by the config file key `trace` or the
 * CAB_TRACE env var (Finder/Dock-launched DAWs inherit no shell
 * environment, hence the config key). Value 1/true/on/yes picks the
 * default path <tmp>/cab-trace-<pid>.log, 0/no/false/off (or empty)
 * disables, any other value is the file path. Never called from
 * audio-thread callbacks (process, start/stop_processing, reset);
 * factory and preset-provider calls may arrive from indexer threads,
 * so appends are mutex-serialized. One file per pid, single write()
 * per line with O_APPEND, 8 MiB size cap, created 0600 with O_NOFOLLOW
 * (a pre-planted symlink disables the trace instead of redirecting
 * it). Home-directory prefixes are redacted (module paths contain the
 * username); do not commit raw traces. */
static bool g_traceEnabled = false;
static std::string g_tracePath;
static std::mutex g_traceMutex;
static const long TRACE_MAX_BYTES = 8 << 20;

static bool traceTruthy(const std::string& v)
{
    return v == "1" || v == "true" || v == "on" || v == "yes";
}

static bool traceFalsy(const std::string& v)
{
    return v.empty() || v == "0" || v == "no" || v == "false" || v == "off";
}

static void traceInit(const Settings& s)
{
    g_traceEnabled = false;
    g_tracePath.clear();
    if (traceFalsy(s.trace))
        return;
    std::string path = s.trace;
    if (traceTruthy(path)) {
#ifdef _WIN32
        char temp[MAX_PATH + 1];
        DWORD n = GetTempPathA(MAX_PATH + 1, temp);
        std::string dir = (n > 0 && n <= MAX_PATH) ? temp : ".";
        path = dir + "cab-trace-" + std::to_string(GetCurrentProcessId()) + ".log";
#else
        const char* tmp = getenv("TMPDIR");
        path = std::string(tmp && *tmp ? tmp : "/tmp") + "/cab-trace-"
             + std::to_string((long)getpid()) + ".log";
#endif
    }
    g_tracePath = path;
    g_traceEnabled = true;
}

static std::string traceRedact(std::string text)
{
#ifdef _WIN32
    const char* home = getenv("USERPROFILE");
#else
    const char* home = getenv("HOME");
#endif
    if (!home || !*home)
        return text;
    std::string h = home;
    while (h.size() > 1 && h.back() == '/')
        h.pop_back();
    if (h == "/")
        return text;
    /* Replace only whole path prefixes: /home/u must not redact
     * /home/user2. */
    size_t pos = 0;
    while ((pos = text.find(h, pos)) != std::string::npos) {
        size_t after = pos + h.size();
        if (after == text.size() || text[after] == '/') {
            text.replace(pos, h.size(), "~");
            pos += 1;
        } else {
            pos = after;
        }
    }
    return text;
}

static void traceEvent(const char* event, const std::string& detail = "")
{
    if (!g_traceEnabled)
        return;
    std::lock_guard<std::mutex> g(g_traceMutex);
#ifdef _WIN32
    int fd = _open(g_tracePath.c_str(),
                   _O_WRONLY | _O_CREAT | _O_APPEND | _O_BINARY | _O_NOINHERIT,
                   _S_IREAD | _S_IWRITE);
#else
    int fd = open(g_tracePath.c_str(),
                  O_WRONLY | O_CREAT | O_APPEND | O_NOFOLLOW | O_CLOEXEC, 0600);
#endif
    if (fd < 0)
        return; /* includes a pre-planted symlink (O_NOFOLLOW) */
    off_t size = lseek(fd, 0, SEEK_END);
    if (size < 0 || size > TRACE_MAX_BYTES) {
        close(fd);
        return; /* size cap: stop appending, keep the baseline readable */
    }
    long long ms = (long long)std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
#ifdef _WIN32
    long pid = (long)GetCurrentProcessId();
#else
    long pid = (long)getpid();
#endif
    char line[1024];
    int n = snprintf(line, sizeof line, "%lld %ld %s %s\n", ms, pid, event,
                     traceRedact(detail).c_str());
    if (n > 0)
        (void)!write(fd, line, (size_t)n < sizeof line ? (size_t)n : sizeof line - 1);
    close(fd);
}

#ifdef __linux__
static std::string pathDir(const std::string& p);  /* defined below */

/* ---- load-time runtime staleness check (Linux qemu-user transport) ----
 * cab-manager refreshes the per-user runtime when its source changes (a
 * package upgrade); this check lets a DAW session pick that up without a
 * manual command. Once per plug-in module at init (each installed wrapper
 * is its own dlopen'ed module, so a DAW with N bridged plug-ins runs the
 * check N times; concurrent refreshes serialize on cab-manager's root
 * lock and only the first copies): compare the core component hash of
 * the installed runtime and of the marker's source against the hash the
 * marker recorded (same construction as cab_manager.runtime_core_hash).
 * When they differ, spawn `cab-manager [--root R] runtime --if-stale
 * --from <source>` double-forked and never waited on: the copy
 * transaction, locking and rollback live in cab-manager. Every failure
 * (no marker, unreadable source, exec failure) keeps the previous
 * behavior: the plug-in runs with the installed runtime.
 * Windows/macOS are excluded (VM-image runtimes, refreshed by
 * cab-manager commands only). */

static bool hashNamedFile(cab_sha256::Ctx& ctx, const std::string& name,
                          const std::string& path)
{
    /* Read fully before feeding: a file that fails mid-read must not
     * leave a half-fed hash behind (cab_manager.runtime_core_hash reads
     * the same way, so both implementations agree even on errors). */
    std::ifstream in(path, std::ios::binary);
    if (!in)
        return false;
    std::string data((std::istreambuf_iterator<char>(in)),
                     std::istreambuf_iterator<char>());
    if (in.bad())
        return false;
    std::string header = name;
    header.push_back('\0');
    cab_sha256::update(ctx, header.data(), header.size());
    cab_sha256::update(ctx, data.data(), data.size());
    return true;
}

static bool runtimeCoreHash(const std::string& dir, char outHex[65])
{
    namespace fs = std::filesystem;
    std::error_code ec;
    std::string bridge, frontend, arm;
    if (fs::exists(dir + "/aarch64/bridge_aarch64", ec)) {
        bridge = dir + "/aarch64/bridge_aarch64";
        frontend = dir + "/x86_64/clap-arm64-bridge.clap";
        arm = dir + "/armv7/bridge_armv7";
    } else {
        bridge = dir + "/bridge_aarch64";
        frontend = dir + "/clap-arm64-bridge.clap";
        arm = dir + "/bridge_armv7";
    }
    cab_sha256::Ctx ctx;
    cab_sha256::init(ctx);
    if (!hashNamedFile(ctx, "bridge_aarch64", bridge))
        return false;
    if (!hashNamedFile(ctx, "clap-arm64-bridge.clap", frontend))
        return false;
    if (fs::exists(arm, ec))
        hashNamedFile(ctx, "bridge_armv7", arm);  /* optional; unreadable -> not fed */
    uint8_t digest[32];
    cab_sha256::final(ctx, digest);
    cab_sha256::hex(digest, outHex);
    return true;
}

static bool parseRuntimeMarker(const std::string& path, std::string& source,
                               std::string& root, std::string& manager,
                               std::string& managerArg, std::string& hash)
{
    std::ifstream in(path);
    if (!in)
        return false;
    std::string line;
    while (std::getline(in, line)) {
        /* Full-line comments only, matching cab_manager.conf_value: a
         * value may contain '#'. */
        size_t first = line.find_first_not_of(" \t\r");
        if (first == std::string::npos || line[first] == '#')
            continue;
        size_t eq = line.find('=');
        if (eq == std::string::npos)
            continue;
        std::string key = trim(line.substr(0, eq));
        std::string val = trim(line.substr(eq + 1));
        if (key == "source") source = val;
        else if (key == "root") root = val;
        else if (key == "manager") manager = val;
        else if (key == "manager_arg") managerArg = val;
        else if (key == "hash") hash = val;
    }
    return true;
}

static void spawnRuntimeRefresh(const std::string& manager, const std::string& managerArg,
                                const std::string& root, const std::string& source)
{
    /* Build the argument vector before forking: between fork and exec
     * only async-signal-safe calls are allowed (the DAW may be
     * multithreaded and hold the malloc/stdio locks at fork time). */
    std::vector<std::string> args = {manager};
    if (!managerArg.empty())
        args.push_back(managerArg);
    if (!root.empty()) {
        args.push_back("--root");
        args.push_back(root);
    }
    args.push_back("runtime");
    args.push_back("--if-stale");
    args.push_back("--from");
    args.push_back(source);
    std::vector<char*> argv;
    for (std::string& a : args)
        argv.push_back(a.data());
    argv.push_back(nullptr);

    pid_t pid = fork();
    if (pid < 0)
        return;
    if (pid == 0) {
        /* First child: fork the grandchild that execs, then exit, so the
         * grandchild is reparented and never becomes a zombie. */
        pid_t pid2 = fork();
        if (pid2 != 0)
            _exit(pid2 < 0 ? 127 : 0);
        /* Grandchild, async-signal-safe calls only: detach from the
         * DAW's session and process group (a SIGHUP or Ctrl-C aimed at
         * the DAW must not kill a refresh mid-commit), point stdio at
         * /dev/null, drop every inherited descriptor (audio devices,
         * other instances' memfds), then exec. */
        setsid();
        int nullfd = open("/dev/null", O_RDWR);
        if (nullfd >= 0) {
            dup2(nullfd, STDIN_FILENO);
            dup2(nullfd, STDOUT_FILENO);
            dup2(nullfd, STDERR_FILENO);
            if (nullfd > STDERR_FILENO)
                close(nullfd);
        }
        if (syscall(__NR_close_range, 3u, ~0u, 0u) != 0)
            for (int fd = 3; fd < 1024; fd++)
                close(fd);
        execv(argv[0], argv.data());
        _exit(127);
    }
    int status;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
}

static void checkRuntimeFreshness(const Settings& s)
{
    static std::once_flag once;
    std::call_once(once, [&] {
        if (s.bridgeBin.empty() || !s.runtime.empty())
            return;
        const std::string runtimeDir = pathDir(s.bridgeBin);
        const std::string markerPath = runtimeDir + "/.runtime-source";
        /* Trust check: the marker names the program this process execs,
         * so accept it only when owned by this user and not writable by
         * group/others. */
        struct stat st;
        if (stat(markerPath.c_str(), &st) != 0
            || st.st_uid != geteuid()
            || (st.st_mode & (S_IWGRP | S_IWOTH)))
            return;
        std::string source, root, manager, managerArg, hash;
        if (!parseRuntimeMarker(markerPath, source, root, manager, managerArg, hash))
            return;
        if (source.empty() || hash.empty() || source[0] != '/')
            return;
        /* The manager must be an absolute executable path (no PATH
         * search inside the DAW); manager_arg (the cab_manager.py script
         * when the marker was written by `python3 tools/cab_manager.py`)
         * must be absolute too. */
        if (manager.empty() || manager[0] != '/' || access(manager.c_str(), X_OK) != 0)
            return;
        if (!managerArg.empty() && managerArg[0] != '/')
            return;
        char srcHash[65], rtHash[65];
        if (!runtimeCoreHash(source, srcHash) || !runtimeCoreHash(runtimeDir, rtHash))
            return;
        if (hash == srcHash && hash == rtHash)
            return;  /* fresh */
        traceEvent("runtime-stale", source);
        spawnRuntimeRefresh(manager, managerArg, root, source);
    });
}
#endif

/* ---- system-VM transport (Windows: ivshmem, macOS: RAM-backed) ----
 * With a runtime dir configured, the front-end launches qemu-system-
 * aarch64 itself: the guest image boots the same bridge_aarch64, and
 * the plug-in reaches the guest through a read-write 9p share of its
 * own payload directory mounted at /plugins. Windows shares the block
 * through an ivshmem BAR backed by a per-instance temp file; macOS qemu
 * has no ivshmem, so the whole guest RAM is the backing file and the
 * guest's cab_shm.ko carves the block out of it (tools/guest/cab_shm.c),
 * handing its physical address back through a rw 9p control share. */
struct VmLaunch {
    std::string shmPath;
    std::string guestPluginPath;
    std::string shareDir; /* host dir exported as the "plugins" 9p share */
    std::vector<std::string> cmd;
    uint16_t wakePort = 0;  /* serial wake: virtconsole chardev localport */
    uint16_t readyPort = 0; /* serial wake: chardev remote = our bound socket */
    /* macOS (RAM-backed) only: */
    std::string addrFile; /* ctl-share file the guest writes the block phys to */
    std::string tempDir;  /* per-instance dir, removed when the bridge dies */
};

static std::string pathDir(const std::string& p)
{
    size_t slash = p.find_last_of("\\/");
    if (slash == std::string::npos)
        return ".";
    return slash == 0 ? p.substr(0, 1) : p.substr(0, slash);
}

#if defined(_WIN32) || defined(__APPLE__)

/* QEMU's key=value suboption syntax separates values on commas; a
 * literal comma is written as ,, (qemu keyval grammar). */
static std::string qemuKV(const std::string& v)
{
    std::string out;
    out.reserve(v.size());
    for (char c : v) {
        if (c == ',')
            out += ',';
        out += c;
    }
    return out;
}

/* Serial wake channel: a virtconsole whose chardev is a UDP socket on
 * localhost. qemu binds wakePort (localport) and connects to readyPort
 * (remote); a connected UDP socket only accepts datagrams from that
 * peer, so the host binds its wake socket to readyPort and sends
 * one-byte wake datagrams to wakePort after each command publish (and
 * every ~10 ms while spinning on reply). The guest bridge blocks on
 * read(/dev/hvc0) instead of spinning on the request word. Without
 * free ports no channel is added and the guest polls as before. */
static void addWakeArgs(VmLaunch& vm)
{
    vm.readyPort = cab::BridgeInstance::pickUdpPort();
    vm.wakePort = cab::BridgeInstance::pickUdpPort();
    while (vm.wakePort && vm.wakePort == vm.readyPort)
        vm.wakePort = cab::BridgeInstance::pickUdpPort();
    if (!vm.wakePort || !vm.readyPort) {
        vm.wakePort = vm.readyPort = 0;
        return;
    }
    vm.cmd.push_back("-chardev");
    vm.cmd.push_back("udp,id=wake,host=127.0.0.1,port=" + std::to_string(vm.readyPort) +
                     ",localaddr=127.0.0.1,localport=" + std::to_string(vm.wakePort));
    vm.cmd.push_back("-device");
    vm.cmd.push_back("virtio-serial-pci,id=wakebus");
    vm.cmd.push_back("-device");
    vm.cmd.push_back("virtconsole,bus=wakebus.0,chardev=wake");
}

/* Maps the host plug-in path to its in-guest path and the host directory
 * to export as the "plugins" share. The share is always the plug-in's
 * own payload directory (the tree the payload ships, data
 * subdirectories included), mounted read-write at /plugins: a plug-in
 * may write inside its own tree and nowhere else on the host, the same
 * confinement the qemu-user transport applies via Landlock. The guest
 * path is /plugins/<file name>. */
static void resolveGuestPlugin(VmLaunch& vm, const std::string& pluginPath)
{
    size_t slash = pluginPath.find_last_of("\\/");
    vm.shareDir = slash == std::string::npos ? "." : pluginPath.substr(0, slash);
    vm.guestPluginPath = "/plugins/" +
        (slash == std::string::npos ? pluginPath : pluginPath.substr(slash + 1));
}
#endif

#ifdef _WIN32
static size_t nextPow2(size_t n)
{
    size_t p = 4096;
    while (p < n)
        p *= 2;
    return p;
}

static VmLaunch vmSetup()
{
    VmLaunch vm;
    char temp[MAX_PATH];
    std::string dir = GetTempPathA(MAX_PATH, temp) ? temp : ".";
    size_t region = nextPow2(sizeof(BridgeShared));
    /* Allocate the backing file exclusively (CREATE_NEW + retry): each
     * installed .clap is its own DLL with its own counter, so two wrappers
     * in one DAW process would otherwise pick the same name, and the
     * second create would truncate the first plug-in's mapped file.
     * CREATE_NEW also skips stale files from crashed runs. */
    static LONG counter = 0;
    HANDLE f = INVALID_HANDLE_VALUE;
    DWORD err = ERROR_SUCCESS;
    for (int attempt = 0; attempt < 100 && f == INVALID_HANDLE_VALUE; attempt++) {
        vm.shmPath = dir + "cab-bridge-" + std::to_string(GetCurrentProcessId()) + "-" +
                     std::to_string(InterlockedIncrement(&counter)) + ".bin";
        f = CreateFileA(vm.shmPath.c_str(), GENERIC_READ | GENERIC_WRITE,
                       FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                       nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (f == INVALID_HANDLE_VALUE) {
            err = GetLastError();
            if (err != ERROR_FILE_EXISTS)
                break;
        }
    }
    if (f == INVALID_HANDLE_VALUE)
        throw std::runtime_error("clap-arm64-bridge: cannot create " + vm.shmPath +
                                 " (" + std::to_string(err) + ")");
    /* Pre-size the backing file to the whole ivshmem region: qemu maps
     * all of it and the guest must never fault past the file end. */
    LARGE_INTEGER off;
    off.QuadPart = (LONGLONG)region;
    if (!SetFilePointerEx(f, off, nullptr, FILE_BEGIN) || !SetEndOfFile(f)) {
        CloseHandle(f);
        throw std::runtime_error("clap-arm64-bridge: cannot size " + vm.shmPath);
    }
    CloseHandle(f);
    const std::string& rt = g_settings.runtime;
    /* The guest sees the plug-in's own payload directory read-write at
     * /plugins (writes stay inside that tree). */
    resolveGuestPlugin(vm, g_settings.pluginPath);

    /* panic=-1 + -no-reboot: a guest kernel panic reboots at once and
     * qemu exits instead of resetting; a reset would re-run the
     * initramfs and re-carve the shared block under the host's feet.
     * The host observes the exit as a dead guest. */
    vm.cmd = {
        rt + "\\qemu-system-aarch64.exe",
        "-machine", "virt", "-cpu", "cortex-a57", "-m", "512M", "-smp", "2",
        "-display", "none", "-serial", "null:", "-nic", "none",
        "-no-reboot",
        "-kernel", rt + "\\vmlinuz",
        "-initrd", rt + "\\initramfs.cpio.gz",
        "-append", "console=ttyAMA0 panic=-1",
        "-object", "memory-backend-file,id=shm,mem-path=" + qemuKV(vm.shmPath) +
                   ",size=" + std::to_string(region) + ",share=on",
        "-device", "ivshmem-plain,memdev=shm",
        "-virtfs", "local,path=" + qemuKV(vm.shareDir) + ",mount_tag=plugins,security_model=none",
    };
    addWakeArgs(vm);
    return vm;
}
#endif

#ifdef __APPLE__
/* RAM-backed vmSetup (macOS): per-instance temp dir holding the guest
 * RAM backing file and the ctl share; the guest carves the block out of
 * its RAM and reports the physical address through the share. */
static const uint64_t kGuestRamBytes = 512ull << 20;
static const uint64_t kGuestRamBase = 0x40000000; /* qemu virt RAM base */

/* Removes a vmSetup temp dir (the bridge already unlinked the backing
 * file itself); missing pieces are fine. */
static void removeVmTemp(const std::string& dir)
{
    if (dir.empty()) return;
    unlink((dir + "/guestram.bin").c_str());
    unlink((dir + "/ctl/addr").c_str());
    unlink((dir + "/ctl/addr.tmp").c_str());
    rmdir((dir + "/ctl").c_str());
    unlink((dir + "/serial.log").c_str());
    rmdir(dir.c_str());
}

static VmLaunch vmSetup()
{
    VmLaunch vm;
    const char* tmp = getenv("TMPDIR");
    std::string base = (tmp && *tmp) ? tmp : "/tmp";
    while (base.size() > 1 && base.back() == '/')
        base.pop_back();
    char tmpl[512];
    snprintf(tmpl, sizeof tmpl, "%s/cab-bridge-XXXXXX", base.c_str());
    if (!mkdtemp(tmpl))
        throw std::runtime_error("clap-arm64-bridge: mkdtemp failed");
    vm.tempDir = tmpl;
    try {
        vm.shmPath = vm.tempDir + "/guestram.bin";
        vm.addrFile = vm.tempDir + "/ctl/addr";
        /* The backing file must exist pre-sized before launch: qemu maps
         * all of it as guest RAM and the guest must never fault past the
         * end. Sparse, so only touched pages cost disk. */
        int fd = open(vm.shmPath.c_str(), O_RDWR | O_CREAT | O_EXCL, 0600);
        if (fd < 0 || ftruncate(fd, (off_t)kGuestRamBytes) != 0) {
            if (fd >= 0) close(fd);
            throw std::runtime_error("clap-arm64-bridge: cannot size " + vm.shmPath);
        }
        close(fd);
        if (mkdir((vm.tempDir + "/ctl").c_str(), 0700) != 0)
            throw std::runtime_error("clap-arm64-bridge: cannot create the ctl share dir");

        const std::string& rt = g_settings.runtime;
        /* The guest sees the plug-in's own payload directory read-write
         * at /plugins (writes stay inside that tree). */
        resolveGuestPlugin(vm, g_settings.pluginPath);

        /* Prefer the runtime dir's qemu; fall back to PATH (Homebrew)
         * when the install script did not copy one in. */
        std::string qemu = rt + "/qemu-system-aarch64";
        if (access(qemu.c_str(), X_OK) != 0)
            qemu = "qemu-system-aarch64";
        vm.cmd = {
            qemu,
            /* accel=hvf:tcg: Apple's hypervisor when the qemu build has
             * it (Apple Silicon), TCG otherwise; -cpu max works under
             * both (named models are rejected by HVF/KVM). */
            "-machine", "virt,accel=hvf:tcg,memory-backend=mem",
            "-cpu", "max", "-m", "512M", "-smp", "2",
            "-display", "none", "-serial", "file:" + vm.tempDir + "/serial.log",
            "-nic", "none",
            /* macOS has no PR_SET_PDEATHSIG: qemu exits when the DAW
             * (its parent) dies, so a crashed DAW leaves no orphan VM
             * (qemu >= 10.2). */
            "-run-with", "exit-with-parent=on",
            /* panic=-1 + -no-reboot: a guest kernel panic reboots at
             * once and qemu exits instead of resetting; a reset would
             * re-run the initramfs and re-carve the shared block under
             * the host's feet (the panic text lands in serial.log). */
            "-no-reboot",
            "-kernel", rt + "/vmlinuz",
            "-initrd", rt + "/initramfs.cpio.gz",
            "-append", "console=ttyAMA0 cab_shm panic=-1",
            "-object", "memory-backend-file,id=mem,mem-path=" + qemuKV(vm.shmPath) +
                       ",size=" + std::to_string(kGuestRamBytes) + ",share=on",
            "-virtfs", "local,path=" + qemuKV(vm.shareDir) + ",mount_tag=plugins,security_model=none",
            "-virtfs", "local,path=" + qemuKV(vm.tempDir + "/ctl") + ",mount_tag=cabctl,security_model=none",
        };
        addWakeArgs(vm);
    } catch (...) {
        removeVmTemp(vm.tempDir);
        throw;
    }
    return vm;
}
#endif

#ifndef __APPLE__
static void removeVmTemp(const std::string&) {} /* VM temp dirs are macOS-only */
#endif

/* Builds the bridge for the configured transport: the system VM when a
 * runtime dir is set (Windows, macOS), else qemu-user. guestPath
 * receives the path to pass to bridge->open() (the in-guest path in VM
 * mode); vmTempDir receives the per-instance temp dir to remove when
 * the bridge is destroyed (macOS). No shared state: concurrent plug-in
 * inits each get their own VM launch. */
static cab::BridgeInstance* makeBridge(std::string& guestPath, std::string& vmTempDir)
{
#ifndef __APPLE__
    (void)vmTempDir; /* VM temp dirs are macOS-only */
#endif
#if defined(_WIN32) || defined(__APPLE__)
    if (!g_settings.runtime.empty()) {
        if (g_settings.arch == "armv7")
            throw std::runtime_error("clap-arm64-bridge: armv7 plug-ins need the "
                                     "qemu-user transport (Linux); the Windows/macOS "
                                     "system VM hosts aarch64 plug-ins only");
        /* The wake ports are embedded in the launch command, so a bind
         * race with a concurrent plug-in launch (two instances picked
         * the same free port) is retried with a fresh pair. */
        for (int attempt = 0;; attempt++) {
            VmLaunch vm = vmSetup();
            guestPath = vm.guestPluginPath;
#ifdef __APPLE__
            vmTempDir = vm.tempDir;
#endif
            try {
#ifdef __APPLE__
                return new cab::BridgeInstance("", "", "", vm.shmPath, vm.cmd,
                                               kGuestRamBase, vm.addrFile,
                                               vm.wakePort, vm.readyPort);
#else
                return new cab::BridgeInstance("", "", "", vm.shmPath, vm.cmd, 0, "",
                                               vm.wakePort, vm.readyPort);
#endif
            } catch (const std::runtime_error& e) {
#ifdef __APPLE__
                removeVmTemp(vm.tempDir);
                vmTempDir.clear();
#endif
                std::string msg = e.what();
                bool portRace = msg.find("wake socket bind") != std::string::npos;
                /* With the wake channel configured, a qemu that dies at
                 * launch is most likely a wakePort bind race with a
                 * concurrent launch (qemu exits immediately); retry
                 * with a fresh port pair. */
                bool guestDiedAtLaunch = vm.wakePort &&
                    msg.find("guest exited before sharing") != std::string::npos;
                if ((!portRace && !guestDiedAtLaunch) || attempt >= 2)
                    throw;
            }
        }
    }
#endif
    guestPath = g_settings.pluginPath;
    /* qemu-user shares the host filesystem: confine the child's writes
     * to the plug-in's own payload directory (Landlock, pre-exec). */
    return new cab::BridgeInstance(g_settings.qemu, g_settings.sysroot, g_settings.bridgeBin,
                                   "", {}, 0, "", 0, 0, pathDir(g_settings.pluginPath));
}

const char* const pluginFeatures[] = {
    CLAP_PLUGIN_FEATURE_AUDIO_EFFECT,
    CLAP_PLUGIN_FEATURE_INSTRUMENT,
    nullptr
};

/* The descriptor is filled in entryInit: a config file with an `id` makes each
 * installed copy of the .clap a distinct CLAP plug-in for the DAW. */
static clap_plugin_descriptor g_descriptor {};
static std::string g_descriptorId, g_descriptorName, g_descriptorDescription;
static std::string g_idSuffix;          // uid or catalog id, "" for the generic front-end
static std::string g_presetLocation;   // PLUGIN-kind location URI for preset discovery/load
static std::string g_presetLocationName;
static std::string g_providerId, g_providerName;
static clap_preset_discovery_provider_descriptor g_providerDescriptor {};

static void initDescriptor()
{
    /* Identity: a CLAP guest keeps its own CLAP id (config key clap_id,
     * filled by cab-manager from the plug-in descriptor) so projects
     * transfer with the exact identity; VST2 guests use the uid-derived
     * scheme, which carries the MPC plug-in's uniqueId. */
    if (!g_settings.clapId.empty()) {
        g_idSuffix = g_settings.clapId;
        g_descriptorId = g_settings.clapId;
    } else {
        g_idSuffix = !g_settings.uid.empty() ? g_settings.uid : g_settings.id;
        g_descriptorId = g_idSuffix.empty() ? "dev.clap-arm64-bridge"
                                            : "dev.clap-arm64-bridge." + g_idSuffix;
    }
    g_descriptorName = !g_settings.name.empty() ? g_settings.name
                       : !g_settings.id.empty()  ? g_settings.id
                                                 : "clap-arm64-bridge";
    /* The description carries the marker as a prefix. The guest's own
     * description wins (config key description, extracted by cab-manager at
     * install time; the descriptor is static, so a live query cannot
     * work); when the guest has none, generic information: the name, the
     * catalog kind, or the bridge itself. The id, the display name and
     * the file names stay 1:1 with the device, so project formats that
     * resolve plug-ins by name (.flp, .dawproject imports matching by
     * name) keep working; no format resolves by description. */
    /* Without a config file or CAB_NAME the name is the bridge itself;
     * drop it from the generic tiers so the text does not read
     * "clap-arm64-bridge, bridged by clap-arm64-bridge". */
    const std::string namePrefix = g_descriptorName == "clap-arm64-bridge"
        ? "" : g_descriptorName + ", ";
    const std::string marker = g_settings.arch == "armv7" ? "[arm32] " : "[arm64] ";
    if (!g_settings.description.empty())
        g_descriptorDescription = marker + g_settings.description;
    else if (!g_settings.type.empty())
        g_descriptorDescription = marker + namePrefix + "bridged, " + g_settings.type;
    else
        g_descriptorDescription = marker + namePrefix
            + "bridged by clap-arm64-bridge " BRIDGE_VERSION;
    g_descriptor.clap_version = CLAP_VERSION;
    g_descriptor.id = g_descriptorId.c_str();
    g_descriptor.name = g_descriptorName.c_str();
    g_descriptor.vendor = "clap-arm64-bridge";
    g_descriptor.url = "";
    g_descriptor.manual_url = "";
    g_descriptor.support_url = "";
    g_descriptor.version = BRIDGE_VERSION;
    g_descriptor.description = g_descriptorDescription.c_str();
    g_descriptor.features = pluginFeatures;

    /* Presets: the plug-in's VST2 programs, exposed through a PLUGIN-kind
     * discovery location and clap.preset-load. */
    g_presetLocation = "clap-arm64-bridge://presets/" + (g_idSuffix.empty() ? "default" : g_idSuffix);
    g_presetLocationName = g_descriptorName + " programs";
    g_providerId = g_descriptorId + ".presets";
    g_providerName = g_descriptorName + " presets";
    g_providerDescriptor.clap_version = CLAP_VERSION;
    g_providerDescriptor.id = g_providerId.c_str();
    g_providerDescriptor.name = g_providerName.c_str();
    g_providerDescriptor.vendor = "clap-arm64-bridge";
}

struct ParamCache {
    std::string name;
    float defaultValue = 0.0f; /* VST2 mode (normalized) */
    /* CLAP mode: real ids, ranges and flags from the guest. */
    uint32_t id = 0;
    uint32_t flags = 0;
    double minValue = 0.0, maxValue = 1.0, defaultValueClap = 0.0;
    uint64_t cookie = 0; /* opaque bits; only the guest dereferences them */
};

struct Plugin {
    clap_plugin clapPlugin {};
    cab::BridgeInstance* bridge = nullptr;
    std::string vmTempDir; /* macOS: per-instance VM temp dir to remove */
    cab::BridgeInfo info;
    bool clapMode = false; /* info.format == BRIDGE_FORMAT_CLAP */
    std::vector<ParamCache> params;
    /* CLAP mode: note input ports mirrored from the guest. */
    std::vector<cab::NotePortInfo> notePorts;
    /* Main-thread work queued by the audio thread (rescan/latency bits
     * cannot be performed on the audio thread). Atomic: the audio
     * thread or-s in bits while the main thread exchanges them out. */
    std::atomic<uint32_t> pendingMainRequests { 0 };
    /* Lazily built display-text -> value maps, for plug-ins that cannot
     * parse their own enum texts (effString2Parameter returns 0). */
    std::vector<std::map<std::string, double>> textMaps;
    std::vector<bool> textMapsRefined;
    bool activated = false;
    bool processing = false;
    const clap_host* host = nullptr;
    bool rescanPending = false;
    /* Notes we emitted note-ons for: wildcard note-off expansion (CLAP
     * -1 channel/key/note_id) and reset(). Bounded; oldest dropped. */
    struct ActiveNote { int channel, key, noteId; };
    std::vector<ActiveNote> activeNotes;
    bool resetPending = false;

    static Plugin* self(const clap_plugin* p) { return static_cast<Plugin*>(p->plugin_data); }
};

/* Guest-reported counts are plug-in-controlled: clamp them before they
 * reach vector::resize or loop bounds (a bad count must not throw out
 * of a C ABI callback into the DAW). */
static const int32_t MAX_GUEST_COUNT = 65536;

/* Re-pull the CLAP parameter list from the guest (count, ids, ranges,
 * flags, cookies). Used at init and when the guest requests an info
 * rescan; cookies are invalidated by such rescans, so they are
 * refreshed here too. */
static bool refreshClapParams(Plugin* self)
{
    int32_t count = self->bridge->clapParamCount();
    if (count < 0 || count > MAX_GUEST_COUNT)
        return false;
    self->params.resize((size_t)count);
    for (int32_t i = 0; i < count; i++) {
        cab::ClapParamInfo ci;
        if (!self->bridge->clapParamInfo(i, ci))
            return false;
        ParamCache& p = self->params[(size_t)i];
        p.name = ci.name;
        p.id = ci.id;
        p.flags = ci.flags;
        p.minValue = ci.minValue;
        p.maxValue = ci.maxValue;
        p.defaultValueClap = ci.defaultValue;
        p.cookie = ci.cookie;
    }
    return true;
}

/* Request bits that are main-thread work; the audio thread queues
 * them, pluginOnMainThread performs them. */
static const uint32_t MAIN_THREAD_REQ_BITS =
    BRIDGE_REQ_PARAMS_RESCAN_VALUES | BRIDGE_REQ_PARAMS_RESCAN_INFO |
    BRIDGE_REQ_PARAMS_CLEAR | BRIDGE_REQ_LATENCY_CHANGED;

/* After a process call (audio thread): perform the thread-safe host
 * requests directly (CLAP marks request_callback/restart/process
 * [thread-safe]) and queue the rest for the main thread. */
static void drainAudioThreadRequests(Plugin* self)
{
    if (!self->bridge)
        return;
    uint32_t reqs = self->bridge->takeHostRequests();
    if (!reqs)
        return;
    /* Queue the main-thread bits BEFORE calling request_callback: the
     * host may run on_main_thread reentrantly or concurrently, and the
     * reentered drainMainThreadRequests must already see them. */
    self->pendingMainRequests.fetch_or(reqs & MAIN_THREAD_REQ_BITS,
                                       std::memory_order_relaxed);
    if (self->host) {
        if (reqs & BRIDGE_REQ_CALLBACK)
            self->host->request_callback(self->host);
        if (reqs & BRIDGE_REQ_RESTART)
            self->host->request_restart(self->host);
        if (reqs & BRIDGE_REQ_PROCESS)
            self->host->request_process(self->host);
    }
}

/* Main thread: perform the deferred guest requests. request_callback
 * may reenter pluginOnMainThread (CLAP allows both immediate and
 * queued execution); the pending words are cleared first, so the
 * reentry is a no-op. */
static void drainMainThreadRequests(Plugin* self)
{
    uint32_t reqs = self->pendingMainRequests.exchange(0, std::memory_order_acq_rel);
    if (self->bridge)
        reqs |= self->bridge->takeHostRequests();
    if (!reqs)
        return;
    if (self->host) {
        if (reqs & BRIDGE_REQ_CALLBACK)
            self->host->request_callback(self->host);
        if (reqs & BRIDGE_REQ_RESTART)
            self->host->request_restart(self->host);
        if (reqs & BRIDGE_REQ_PROCESS)
            self->host->request_process(self->host);
    }
    bool rescanValues = (reqs & (BRIDGE_REQ_PARAMS_RESCAN_VALUES | BRIDGE_REQ_PARAMS_CLEAR)) != 0;
    bool rescanInfo = (reqs & BRIDGE_REQ_PARAMS_RESCAN_INFO) != 0;
    if (rescanInfo && self->clapMode && self->bridge &&
        !refreshClapParams(self))
        fprintf(stderr, "clap-arm64-bridge: warning: param info rescan failed (bridge dead?)\n");
    if ((rescanValues || rescanInfo) && self->host) {
        const clap_host_params* hp =
            (const clap_host_params*)self->host->get_extension(self->host, CLAP_EXT_PARAMS);
        clap_param_rescan_flags flags = 0;
        if (rescanValues)
            flags |= CLAP_PARAM_RESCAN_VALUES;
        if (rescanInfo)
            flags |= CLAP_PARAM_RESCAN_INFO;
        if (hp && hp->rescan)
            hp->rescan(self->host, flags);
    }
    if ((reqs & BRIDGE_REQ_LATENCY_CHANGED) && self->bridge) {
        int32_t latency = self->bridge->latency();
        if (latency >= 0)
            self->info.initialDelay = latency;
        if (self->host) {
            const clap_host_latency* hl =
                (const clap_host_latency*)self->host->get_extension(self->host, CLAP_EXT_LATENCY);
            if (hl && hl->changed)
                hl->changed(self->host);
        }
    }
}

bool CLAP_ABI pluginInit(const clap_plugin* plugin)
{
    Plugin* self = Plugin::self(plugin);
    if (g_settings.pluginPath.empty()) {
        fprintf(stderr, "clap-arm64-bridge: no plug-in configured (set CAB_PLUGIN or write a <name>.clap.conf)\n");
        return false;
    }
    const auto t0 = std::chrono::steady_clock::now();
    auto elapsedMs = [&t0] {
        return (long long)std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0).count();
    };
    traceEvent("instance-init-start", g_settings.pluginPath);
    self->bridge = nullptr;
    std::string guestPath;
    for (int attempt = 0;; attempt++) {
        try {
            self->bridge = makeBridge(guestPath, self->vmTempDir);
        } catch (const std::exception& e) {
            /* memfd/fork/resource failures must not escape into the DAW. */
            fprintf(stderr, "clap-arm64-bridge: cannot start the bridge process: %s\n", e.what());
            traceEvent("instance-init-fail", std::string("bridge-start: ") + e.what());
            return false;
        }
        if (self->bridge->open(guestPath, self->info))
            break;
        /* A qemu chardev bind race with a concurrent launch kills the
         * guest at startup; retry with fresh wake ports (VM transports
         * only). Plug-in errors leave the guest alive and are not
         * retried, and neither are our own command timeouts. A guest
         * that passed its magic check (BRIDGE_GUEST_READY) and died
         * later panicked or crashed mid-command: retrying would mask
         * the real error. */
        bool retry = !g_settings.runtime.empty() && self->bridge->guestDied()
                     && !self->bridge->guestReady() && attempt < 2;
        fprintf(stderr, "clap-arm64-bridge: failed to open %s through the bridge%s\n",
                guestPath.c_str(), retry ? " (retrying)" : "");
        traceEvent(retry ? "instance-init-retry" : "instance-init-fail",
                   std::string("open: guest ") +
                   (self->bridge->guestDied()
                        ? (self->bridge->guestReady() ? "died after ready (panic/crash)"
                                                     : "died before ready (launch race)")
                        : "alive (plug-in error or timeout)"));
        delete self->bridge;
        self->bridge = nullptr;
        removeVmTemp(self->vmTempDir);
        self->vmTempDir.clear();
        if (!retry)
            return false;
    }
    /* Guest-reported counts and strings are plug-in-controlled: clamp
     * them and never let an exception escape this C ABI callback into
     * the DAW. */
    try {
        self->clapMode = self->info.format == BRIDGE_FORMAT_CLAP;
        if (self->clapMode) {
            if (!refreshClapParams(self)) {
                fprintf(stderr, "clap-arm64-bridge: failed to read the CLAP parameter list\n");
                return false;
            }
            int32_t np = self->bridge->notePortCount(true);
            if (np < 0)
                fprintf(stderr, "clap-arm64-bridge: warning: note port query failed (bridge dead?)\n");
            if (np > BRIDGE_MAX_NOTE_PORTS)
                np = BRIDGE_MAX_NOTE_PORTS;
            if (np > 0) {
                self->notePorts.resize((size_t)np);
                for (int32_t i = 0; i < np; i++) {
                    if (!self->bridge->notePortInfo(i, true, self->notePorts[(size_t)i])) {
                        self->notePorts.resize((size_t)i);
                        break;
                    }
                }
            }
            /* Identity check: the config key clap_id should match the guest. */
            std::string guestId = self->bridge->pluginId();
            if (!g_settings.clapId.empty() && !guestId.empty() && guestId != g_settings.clapId)
                fprintf(stderr, "clap-arm64-bridge: warning: config clap_id %s but %s reports id %s\n",
                        g_settings.clapId.c_str(), g_settings.pluginPath.c_str(), guestId.c_str());
            traceEvent("instance-init-ok", std::to_string(elapsedMs()) + " ms clap");
            return true;
        }
        if (self->info.numParams < 0 || self->info.numParams > MAX_GUEST_COUNT) {
            fprintf(stderr, "clap-arm64-bridge: bogus parameter count %d\n", self->info.numParams);
            return false;
        }
        self->params.resize((size_t)self->info.numParams);
        self->textMaps.resize((size_t)self->info.numParams);
        self->textMapsRefined.resize((size_t)self->info.numParams, false);
        for (size_t i = 0; i < self->params.size(); i++) {
            self->params[i].name = self->bridge->paramText((int32_t)i, 0);
            self->params[i].defaultValue = self->bridge->getParam((int32_t)i);
        }
        if (!g_settings.uid.empty()) {
            uint32_t want = (uint32_t)strtoul(g_settings.uid.c_str(), nullptr, 16);
            if ((uint32_t)self->info.uniqueId != want)
                fprintf(stderr, "clap-arm64-bridge: warning: config uid %s but %s reports uniqueId %08x\n",
                        g_settings.uid.c_str(), g_settings.pluginPath.c_str(),
                        (uint32_t)self->info.uniqueId);
        }
    } catch (const std::exception& e) {
        fprintf(stderr, "clap-arm64-bridge: init failed: %s\n", e.what());
        traceEvent("instance-init-fail", std::string("setup: ") + e.what());
        return false;
    }
    traceEvent("instance-init-ok", std::to_string(elapsedMs()) + " ms vst2");
    return true;
}

void CLAP_ABI pluginDestroy(const clap_plugin* plugin)
{
    Plugin* self = Plugin::self(plugin);
    traceEvent("instance-destroy");
    if (self->bridge) {
        self->bridge->close();
        delete self->bridge;
    }
    removeVmTemp(self->vmTempDir);
    delete self;
}

bool CLAP_ABI pluginActivate(const clap_plugin* plugin, double sampleRate,
                             uint32_t minFrames, uint32_t maxFrames)
{
    Plugin* self = Plugin::self(plugin);
    if (!self->bridge) return false;
    if (maxFrames > BRIDGE_MAX_FRAMES) {
        /* Activation commits to the negotiated range; processing cannot
         * honor larger blocks, so refuse instead of truncating audio. */
        fprintf(stderr, "clap-arm64-bridge: host block size %u exceeds the %d-frame limit\n",
                maxFrames, BRIDGE_MAX_FRAMES);
        return false;
    }
    if (self->clapMode) {
        if (!self->bridge->activate(sampleRate, (int32_t)minFrames, (int32_t)maxFrames)) {
            fprintf(stderr, "clap-arm64-bridge: activate failed (bridge dead?)\n");
            return false;
        }
    } else {
        if (!self->bridge->setRateAndBlock((float)sampleRate, (int32_t)maxFrames)) {
            fprintf(stderr, "clap-arm64-bridge: rate/block setup failed (bridge dead?)\n");
            return false;
        }
        /* Resume here, not in start_processing: JUCE-style plug-ins finalize
         * initialDelay during resume, and CLAP requires the latency to be
         * final and constant while active -- the host may query it right
         * after activate(). Suspension pairs with deactivate(). */
        if (!self->bridge->setMains(true)) {
            fprintf(stderr, "clap-arm64-bridge: resume failed (bridge dead?)\n");
            return false;
        }
    }
    int32_t latency = self->bridge->latency();
    if (latency >= 0)
        self->info.initialDelay = latency;
    self->activated = true;
    traceEvent("activate", std::to_string((long long)sampleRate) + " Hz");
    return true;
}

void CLAP_ABI pluginDeactivate(const clap_plugin* plugin)
{
    Plugin* self = Plugin::self(plugin);
    traceEvent("deactivate");
    self->activated = false;
    self->processing = false;
    if (self->bridge) {
        if (self->clapMode)
            self->bridge->deactivate();
        else
            self->bridge->setMains(false);
    }
}

bool CLAP_ABI pluginStartProcessing(const clap_plugin* plugin)
{
    Plugin* self = Plugin::self(plugin);
    if (!self->bridge || !self->activated) return false;
    if (self->processing)
        return true; /* start_processing is [active & !processing] */
    if (self->clapMode) {
        if (!self->bridge->startProcess())
            return false;
        self->processing = true;
        return true;
    }
    /* VST resume/suspend is paired with activate/deactivate (see
     * pluginActivate); start/stop only track the CLAP processing state. */
    self->processing = true;
    return true;
}

void CLAP_ABI pluginStopProcessing(const clap_plugin* plugin)
{
    Plugin* self = Plugin::self(plugin);
    if (self->clapMode && self->bridge)
        self->bridge->stopProcess();
    self->processing = false;
}

void CLAP_ABI pluginReset(const clap_plugin* plugin)
{
    Plugin* self = Plugin::self(plugin);
    if (self->clapMode) {
        /* CLAP reset goes straight to the guest plug-in. */
        if (self->activated && self->bridge && self->bridge->isOpen())
            self->bridge->reset();
        return;
    }
    /* CLAP reset: clear processing state, kill voices, keep parameters.
     * VST2 has no reset opcode; the closest is a suspend/resume cycle,
     * which makes plug-ins release and re-prepare their DSP state
     * (delay/reverb buffers included). */
    if (self->activated && self->bridge && self->bridge->isOpen()) {
        self->bridge->setMains(false);
        if (self->bridge->setMains(true)) {
            int32_t latency = self->bridge->latency();
            if (latency >= 0)
                self->info.initialDelay = latency;
        }
    }
    /* Note-offs + all-notes-off go out with the next process call
     * (events only travel with process). */
    self->resetPending = true;
}

/* Records (or forgets) a note we emitted, for wildcard note-off
 * expansion and reset(). Matching follows CLAP: channel, key and
 * note_id, where -1 on either side means unspecified. */
static void trackNote(Plugin* self, int channel, int key, int noteId, bool on)
{
    auto& v = self->activeNotes;
    for (auto it = v.begin(); it != v.end(); ++it) {
        if (it->channel == channel && it->key == key &&
            (noteId < 0 || it->noteId < 0 || it->noteId == noteId)) {
            if (!on) v.erase(it);
            return;
        }
    }
    if (on) {
        if (v.size() >= 128) v.erase(v.begin());
        v.push_back({channel, key, noteId});
    }
}

clap_process_status CLAP_ABI pluginProcess(const clap_plugin* plugin, const clap_process* process)
{
    Plugin* self = Plugin::self(plugin);
    if (!self->bridge || !self->activated)
        return CLAP_PROCESS_ERROR;

    uint32_t frames = process->frames_count;
    if (frames > BRIDGE_MAX_FRAMES)
        /* activate() refuses such blocks; a non-conforming host must
         * get an error, never silently truncated audio. */
        return CLAP_PROCESS_ERROR;

    const float* inPtrs[BRIDGE_MAX_CHANNELS] = {};
    float* outPtrs[BRIDGE_MAX_CHANNELS] = {};
    if (process->audio_inputs_count > 0 && process->audio_inputs[0].data32) {
        uint32_t n = std::min<uint32_t>(process->audio_inputs[0].channel_count, BRIDGE_MAX_CHANNELS);
        for (uint32_t c = 0; c < n; c++)
            inPtrs[c] = process->audio_inputs[0].data32[c];
    }
    if (process->audio_outputs_count > 0 && process->audio_outputs[0].data32) {
        uint32_t n = std::min<uint32_t>(process->audio_outputs[0].channel_count, BRIDGE_MAX_CHANNELS);
        for (uint32_t c = 0; c < n; c++)
            outPtrs[c] = process->audio_outputs[0].data32[c];
    }

    /* Transport, shared by both guest formats. */
    bool playing = false, beatsValid = false;
    double ppq = 0.0, tempo = 120.0;
    double seconds = std::numeric_limits<double>::quiet_NaN(); /* no timeline */
    if (process->transport) {
        playing = (process->transport->flags & CLAP_TRANSPORT_IS_PLAYING) != 0;
        if (process->transport->flags & CLAP_TRANSPORT_HAS_BEATS_TIMELINE) {
            /* clap_beattime is fixed-point: CLAP_BEATTIME_FACTOR per beat. */
            ppq = (double)process->transport->song_pos_beats / (double)CLAP_BEATTIME_FACTOR;
            beatsValid = true;
        }
        if (process->transport->flags & CLAP_TRANSPORT_HAS_SECONDS_TIMELINE)
            /* clap_sectime is fixed-point: CLAP_SECTIME_FACTOR per second.
             * Negative positions (pre-roll, seeks before zero) are valid. */
            seconds = (double)process->transport->song_pos_seconds / (double)CLAP_SECTIME_FACTOR;
        if (process->transport->flags & CLAP_TRANSPORT_HAS_TEMPO)
            tempo = process->transport->tempo;
    }

    if (self->clapMode) {
        /* CLAP guest: events cross losslessly (note ids, per-note
         * channels, double velocities, param ids and cookies); no MIDI
         * translation, no wildcard expansion. */
        BridgeClapEvent cev[BRIDGE_MAX_EVENTS];
        int nc = 0;
        const clap_input_events* evs = process->in_events;
        uint32_t ne = evs ? evs->size(evs) : 0;
        for (uint32_t i = 0; i < ne && nc < BRIDGE_MAX_EVENTS; i++) {
            const clap_event_header* h = evs->get(evs, i);
            if (!h || h->space_id != CLAP_CORE_EVENT_SPACE_ID)
                continue;
            BridgeClapEvent* e = &cev[nc];
            memset(e, 0, sizeof *e);
            e->time = h->time;
            e->type = h->type;
            e->flags = h->flags;
            switch (h->type) {
            case CLAP_EVENT_NOTE_ON:
            case CLAP_EVENT_NOTE_OFF:
            case CLAP_EVENT_NOTE_CHOKE: {
                if (h->size < sizeof(clap_event_note))
                    continue; /* malformed event from the host */
                const clap_event_note* n = reinterpret_cast<const clap_event_note*>(h);
                e->note_id = n->note_id;
                e->port_index = n->port_index;
                e->channel = n->channel;
                e->key = n->key;
                e->value = n->velocity;
                break;
            }
            case CLAP_EVENT_PARAM_VALUE: {
                if (h->size < sizeof(clap_event_param_value))
                    continue;
                const clap_event_param_value* pv = reinterpret_cast<const clap_event_param_value*>(h);
                e->param_id = pv->param_id;
                e->cookie = (uint64_t)(uintptr_t)pv->cookie;
                e->note_id = pv->note_id;
                e->port_index = pv->port_index;
                e->channel = pv->channel;
                e->key = pv->key;
                e->value = pv->value;
                break;
            }
            case CLAP_EVENT_MIDI: {
                if (h->size < sizeof(clap_event_midi))
                    continue;
                const clap_event_midi* m = reinterpret_cast<const clap_event_midi*>(h);
                e->port_index = m->port_index;
                memcpy(e->data, m->data, 3);
                break;
            }
            default:
                continue; /* note expressions, gestures: not bridged */
            }
            nc++;
        }
        self->bridge->processClap(inPtrs, outPtrs, (int32_t)frames, cev, nc,
                                  playing, ppq, beatsValid, tempo, seconds);
        drainAudioThreadRequests(self);
        /* Check after the call: the process command itself may have
         * killed the bridge (timeout); processClap zeroes the outputs
         * in that case. */
        return self->bridge->isOpen() ? CLAP_PROCESS_CONTINUE : CLAP_PROCESS_ERROR;
    }

    cab::MidiEvent midi[BRIDGE_MAX_EVENTS];
    int nm = 0;
    /* reset(): release every active note at the top of this block, then
     * all-notes-off (CC 123) on every channel -- the latter also silences
     * voices started through raw MIDI events, which are not tracked.
     * VST2 has no buffer-reset opcode, so delay/reverb tails are
     * plug-in-side. */
    if (self->resetPending) {
        self->resetPending = false;
        for (auto& nt : self->activeNotes) {
            if (nm >= BRIDGE_MAX_EVENTS) break;
            midi[nm].deltaFrames = 0;
            midi[nm].data[0] = (uint8_t)(0x80 | (nt.channel & 0x0F));
            midi[nm].data[1] = (uint8_t)nt.key;
            midi[nm].data[2] = 64;
            midi[nm].data[3] = 0;
            nm++;
        }
        self->activeNotes.clear();
        for (int ch = 0; ch < 16 && nm < BRIDGE_MAX_EVENTS; ch++) {
            midi[nm].deltaFrames = 0;
            midi[nm].data[0] = (uint8_t)(0xB0 | ch);
            midi[nm].data[1] = 123;
            midi[nm].data[2] = 0;
            midi[nm].data[3] = 0;
            nm++;
        }
    }
    const clap_input_events* evs = process->in_events;
    uint32_t ne = evs ? evs->size(evs) : 0;
    /* Iterate ALL events: only the MIDI branches consume event slots, so
     * a full MIDI array must not drop parameter events. */
    for (uint32_t i = 0; i < ne; i++) {
        const clap_event_header* h = evs->get(evs, i);
        if (!h || h->space_id != CLAP_CORE_EVENT_SPACE_ID)
            continue;
        if (h->type == CLAP_EVENT_NOTE_ON || h->type == CLAP_EVENT_NOTE_OFF || h->type == CLAP_EVENT_NOTE_CHOKE) {
            const clap_event_note* note = reinterpret_cast<const clap_event_note*>(h);
            /* Classify by event type: a CLAP NOTE_ON stays a MIDI note-on
             * even at velocity 0 (MIDI velocity is clamped to 1..127 so it
             * cannot round down to a note-off at the receiver). CLAP uses
             * -1 channel/key/note_id as "any": expand wildcard
             * terminations to one note-off per matching active note.
             * Tracking follows emission: a note that did not fit the MIDI
             * array is not tracked as delivered. */
            const bool on = h->type == CLAP_EVENT_NOTE_ON;
            if (on) {
                int ch = note->channel >= 0 ? note->channel : 0;
                int key = note->key >= 0 ? note->key : 60;
                if (nm < BRIDGE_MAX_EVENTS) {
                    int vel = (int)std::lround((float)note->velocity * 127.0f);
                    if (vel < 1) vel = 1;
                    if (vel > 127) vel = 127;
                    midi[nm].deltaFrames = (int32_t)h->time;
                    midi[nm].data[0] = (uint8_t)(0x90 | (ch & 0x0F));
                    midi[nm].data[1] = (uint8_t)key;
                    midi[nm].data[2] = (uint8_t)vel;
                    midi[nm].data[3] = 0;
                    nm++;
                    trackNote(self, ch, key, note->note_id, true);
                }
            } else if (note->channel >= 0 && note->key >= 0) {
                /* A MIDI note-off carries no note id: emit only when no
                 * tracked note on this channel/key contradicts the
                 * event's note_id, so a delayed off cannot release a
                 * newer note that reused the same key. */
                bool contradicted = false;
                for (auto& t : self->activeNotes) {
                    if (t.channel == note->channel && t.key == note->key &&
                        t.noteId >= 0 && note->note_id >= 0 && t.noteId != note->note_id) {
                        contradicted = true;
                        break;
                    }
                }
                if (!contradicted && nm < BRIDGE_MAX_EVENTS) {
                    midi[nm].deltaFrames = (int32_t)h->time;
                    midi[nm].data[0] = (uint8_t)(0x80 | (note->channel & 0x0F));
                    midi[nm].data[1] = (uint8_t)note->key;
                    midi[nm].data[2] = 64;
                    midi[nm].data[3] = 0;
                    nm++;
                    trackNote(self, note->channel, note->key, note->note_id, false);
                }
            } else {
                for (auto it = self->activeNotes.begin();
                     it != self->activeNotes.end() && nm < BRIDGE_MAX_EVENTS;) {
                    bool chMatch = note->channel < 0 || note->channel == it->channel;
                    bool keyMatch = note->key < 0 || note->key == it->key;
                    bool idMatch = note->note_id < 0 || it->noteId < 0 || note->note_id == it->noteId;
                    if (chMatch && keyMatch && idMatch) {
                        midi[nm].deltaFrames = (int32_t)h->time;
                        midi[nm].data[0] = (uint8_t)(0x80 | (it->channel & 0x0F));
                        midi[nm].data[1] = (uint8_t)it->key;
                        midi[nm].data[2] = 64;
                        midi[nm].data[3] = 0;
                        nm++;
                        it = self->activeNotes.erase(it);
                    } else {
                        ++it;
                    }
                }
            }
        } else if (h->type == CLAP_EVENT_MIDI) {
            if (nm < BRIDGE_MAX_EVENTS) {
                const clap_event_midi* m = reinterpret_cast<const clap_event_midi*>(h);
                midi[nm].deltaFrames = (int32_t)h->time;
                memcpy(midi[nm].data, m->data, 3);
                midi[nm].data[3] = 0;
                nm++;
            }
        } else if (h->type == CLAP_EVENT_PARAM_VALUE) {
            /* Applied at the top of the block, not sample-accurately. */
            const clap_event_param_value* pv = reinterpret_cast<const clap_event_param_value*>(h);
            if (pv->param_id < self->params.size())
                self->bridge->setParam((int32_t)pv->param_id, (float)pv->value);
        }
    }

    self->bridge->process(inPtrs, outPtrs, (int32_t)frames, midi, nm, playing, ppq, beatsValid,
                          tempo, seconds);
    /* Check after the call: the process command itself may have killed the
     * bridge (timeout); process() zeroes the outputs in that case. */
    return self->bridge->isOpen() ? CLAP_PROCESS_CONTINUE : CLAP_PROCESS_ERROR;
}

/* ---- clap.params ---- */

uint32_t CLAP_ABI paramsCount(const clap_plugin* plugin)
{
    return (uint32_t)Plugin::self(plugin)->params.size();
}

bool CLAP_ABI paramsGetInfo(const clap_plugin* plugin, uint32_t index, clap_param_info* info)
{
    Plugin* self = Plugin::self(plugin);
    if (index >= self->params.size())
        return false;
    memset(info, 0, sizeof(*info));
    if (self->clapMode) {
        const ParamCache& p = self->params[index];
        info->id = p.id;
        /* Advertise only what the bridge delivers: per-note/key/
         * channel/port automation travels in the event carrier, but
         * modulation (note expressions) is not bridged. */
        info->flags = p.flags & (CLAP_PARAM_IS_STEPPED | CLAP_PARAM_IS_PERIODIC |
                                 CLAP_PARAM_IS_HIDDEN | CLAP_PARAM_IS_READONLY |
                                 CLAP_PARAM_IS_BYPASS | CLAP_PARAM_IS_AUTOMATABLE |
                                 CLAP_PARAM_IS_AUTOMATABLE_PER_NOTE_ID |
                                 CLAP_PARAM_IS_AUTOMATABLE_PER_KEY |
                                 CLAP_PARAM_IS_AUTOMATABLE_PER_CHANNEL |
                                 CLAP_PARAM_IS_AUTOMATABLE_PER_PORT |
                                 CLAP_PARAM_IS_ENUM);
        snprintf(info->name, CLAP_NAME_SIZE, "%s", p.name.c_str());
        info->module[0] = '\0'; /* module strings are not bridged */
        info->min_value = p.minValue;
        info->max_value = p.maxValue;
        info->default_value = p.defaultValueClap;
        info->cookie = (void*)(uintptr_t)p.cookie;
        return true;
    }
    info->id = index;
    info->flags = CLAP_PARAM_IS_AUTOMATABLE;
    snprintf(info->name, CLAP_NAME_SIZE, "%s", self->params[index].name.c_str());
    info->min_value = 0.0;
    info->max_value = 1.0;
    info->default_value = self->params[index].defaultValue;
    return true;
}

bool CLAP_ABI paramsGetValue(const clap_plugin* plugin, clap_id id, double* outValue)
{
    Plugin* self = Plugin::self(plugin);
    if (!self->bridge)
        return false;
    if (self->clapMode) {
        double v;
        if (!self->bridge->clapParamGet(id, v))
            return false;
        *outValue = v;
        return true;
    }
    if (id >= self->params.size())
        return false;
    *outValue = self->bridge->getParam((int32_t)id);
    return true;
}

bool CLAP_ABI paramsValueToText(const clap_plugin* plugin, clap_id id, double value,
                                char* outBuffer, uint32_t outCapacity)
{
    Plugin* self = Plugin::self(plugin);
    if (!self->bridge)
        return false;
    if (self->clapMode) {
        /* Direct pass-through: CLAP value_to_text does not mutate the
         * plug-in, so no atomic probe is needed. */
        std::string text = self->bridge->clapParamValueToText(id, value);
        if (text.empty())
            return false;
        snprintf(outBuffer, outCapacity, "%s", text.c_str());
        return true;
    }
    if (id >= self->params.size())
        return false;
    /* Atomic probe: the bridge sets the value, reads the display text and
     * the read-back value, and restores the old value inside one command,
     * so automation and processing cannot interleave. */
    float actual = 0.0f;
    std::string text = self->bridge->probeParamText((int32_t)id, (float)value, &actual);
    snprintf(outBuffer, outCapacity, "%s", text.c_str());
    return true;
}

/* Samples a parameter's value range and caches display-text -> value pairs.
 * Used when the plug-in cannot parse its own display texts (effString2Parameter
 * returns 0, or parses in different units). The grid must be fine enough to
 * hit every distinct display text (note-number params with 128 values need
 * more than 101 samples); a miss triggers one finer rescan. */
static void buildTextMap(Plugin* self, clap_id id, std::map<std::string, double>& map, int points)
{
    for (int k = 0; k <= points; k++) {
        float v = (float)k / (float)points;
        /* Atomic per-point probe; stepped plug-ins snap the value
         * (set 0.25 -> actual 0.0), so store the value actually read
         * back so value_to_text(actual) reproduces the display text. */
        float actual = 0.0f;
        std::string text = self->bridge->probeParamText((int32_t)id, v, &actual);
        if (!text.empty() && map.find(text) == map.end())
            map[text] = actual;
    }
}

bool CLAP_ABI paramsTextToValue(const clap_plugin* plugin, clap_id id,
                                const char* text, double* outValue)
{
    Plugin* self = Plugin::self(plugin);
    if (!self->bridge || !text)
        return false;
    if (self->clapMode) {
        double v;
        if (!self->bridge->clapParamTextToValue(id, text, v))
            return false;
        *outValue = v;
        return true;
    }
    if (id >= self->params.size())
        return false;

    /* 1. Plug-in-native parse (effString2Parameter), accepted when it
     *    round trips back to the same display text. Atomic in the
     *    bridge: the old value is restored inside the same command, so
     *    intervening automation is never clobbered. Plug-in conventions
     *    vary (display units vs normalized), so verify rather than
     *    trust. */
    float parsed = 0.0f;
    std::string display;
    if (self->bridge->probeParamParse((int32_t)id, text, &parsed, &display) != 0 &&
        display == text) {
        *outValue = parsed;
        return true;
    }

    /* 2. Display-text map (cached scan of the value range); consistent by
     *    construction, handles enum texts like "Off" the plug-in cannot
     *    parse itself. A miss triggers one finer rescan before giving up. */
    std::map<std::string, double>& map = self->textMaps[id];
    if (map.empty())
        buildTextMap(self, id, map, 256);
    auto it = map.find(text);
    if (it == map.end() && !self->textMapsRefined[id]) {
        self->textMapsRefined[id] = true;
        buildTextMap(self, id, map, 2048);
        it = map.find(text);
    }
    if (it != map.end()) {
        /* Verify the round trip before trusting the map (some plug-ins
         * have state-dependent displays). */
        char verify[64];
        paramsValueToText(plugin, id, it->second, verify, sizeof verify);
        if (strcmp(verify, text) == 0) {
            *outValue = it->second;
            return true;
        }
        /* Stale entry (the display moved, e.g. after a program change):
         * drop it, rescan finer, and verify the replacement. */
        map.erase(it);
        self->textMapsRefined[id] = true;
        buildTextMap(self, id, map, 2048);
        it = map.find(text);
        if (it != map.end()) {
            paramsValueToText(plugin, id, it->second, verify, sizeof verify);
            if (strcmp(verify, text) == 0) {
                *outValue = it->second;
                return true;
            }
            map.erase(it);
        }
    }

    /* 3. Plain normalized number: complete, finite input only ("nan" and
     * "0.5junk" must not parse as success). Trailing whitespace is ok. */
    char* end = nullptr;
    double v = strtod(text, &end);
    if (end == text)
        return false;
    while (*end == ' ' || *end == '\t')
        end++;
    if (*end != '\0' || !std::isfinite(v))
        return false;
    if (v < 0.0) v = 0.0;
    if (v > 1.0) v = 1.0;
    *outValue = v;
    return true;
}

void CLAP_ABI paramsFlush(const clap_plugin* plugin, const clap_input_events* in,
                          const clap_output_events* out)
{
    Plugin* self = Plugin::self(plugin);
    (void)out;
    if (!in || !self->bridge)
        return;
    uint32_t n = in->size(in);
    for (uint32_t i = 0; i < n; i++) {
        const clap_event_header* h = in->get(in, i);
        if (h && h->space_id == CLAP_CORE_EVENT_SPACE_ID && h->type == CLAP_EVENT_PARAM_VALUE &&
            h->size >= sizeof(clap_event_param_value)) {
            const clap_event_param_value* pv = reinterpret_cast<const clap_event_param_value*>(h);
            if (self->clapMode)
                self->bridge->clapParamSet(pv->param_id, pv->value);
            else if (pv->param_id < self->params.size())
                self->bridge->setParam((int32_t)pv->param_id, (float)pv->value);
        }
    }
    if (self->clapMode)
        drainAudioThreadRequests(self);
}

const clap_plugin_params paramsExt = {
    paramsCount, paramsGetInfo, paramsGetValue, paramsValueToText, paramsTextToValue, paramsFlush
};

/* ---- clap.state ---- */

/* Fallback state for plug-ins without a VST2 chunk: 8-byte magic, version,
 * program index, param count, then (param id, float value) pairs.
 * Host-internal format (little-endian, same front-end reads it back).
 * Raw VST2 chunks stay UNWRAPPED -- byte-identity with the MPC is the
 * point of the passthrough -- so the fallback is recognized by its magic
 * plus strict size validation instead of an outer envelope. */
static const uint8_t STATE_FALLBACK_MAGIC[8] = { 'C', 'A', 'B', 'P', 0, 1, 13, 10 };
static const size_t STATE_FALLBACK_HEADER = 8 + 4 + 4 + 4; /* magic, version, program, count */

bool CLAP_ABI stateSave(const clap_plugin* plugin, const clap_ostream* stream)
{
    Plugin* self = Plugin::self(plugin);
    if (!self->bridge)
        return false;
    std::vector<uint8_t> state;
    int gs = self->bridge->getState(state);
    if (gs != 0) {
        /* CLAP guests always return a blob (the guest synthesizes a
         * parameter dump when the plug-in has no clap.state), so a
         * failure here is a real failure, not a fallback case. */
        if (self->clapMode || gs < 0 || !self->bridge->isOpen())
            return false;
        uint32_t version = 1, count = (uint32_t)self->params.size();
        int32_t program = self->bridge->currentProgram();
        state.resize(STATE_FALLBACK_HEADER);
        memcpy(state.data() + 0, STATE_FALLBACK_MAGIC, 8);
        memcpy(state.data() + 8, &version, 4);
        memcpy(state.data() + 12, &program, 4);
        memcpy(state.data() + 16, &count, 4);
        for (uint32_t i = 0; i < count; i++) {
            float v = self->bridge->getParam((int32_t)i);
            uint32_t id = i;
            size_t off = state.size();
            state.resize(off + 8);
            memcpy(state.data() + off, &id, 4);
            memcpy(state.data() + off + 4, &v, 4);
        }
        if (!self->bridge->isOpen())
            return false; /* died mid-read: do not save partial zeros */
    }
    /* The stream may accept only part of a write; loop until it is all out. */
    size_t off = 0;
    while (off < state.size()) {
        int64_t n = stream->write(stream, state.data() + off, state.size() - off);
        if (n <= 0)
            return false;
        off += (size_t)n;
    }
    return true;
}

bool CLAP_ABI stateLoad(const clap_plugin* plugin, const clap_istream* stream)
{
    Plugin* self = Plugin::self(plugin);
    if (!self->bridge)
        return false;
    /* Read until EOF: the stream may return only a few bytes per call. */
    std::vector<uint8_t> state;
    uint8_t buf[8192];
    for (;;) {
        int64_t n = stream->read(stream, buf, sizeof buf);
        if (n < 0)
            return false; /* read error, not EOF: refuse the partial state */
        if (n == 0)
            break;
        state.insert(state.end(), buf, buf + n);
        if (state.size() > BRIDGE_MAX_DATA)
            return false;
    }
    if (!self->clapMode && state.size() >= STATE_FALLBACK_HEADER &&
        memcmp(state.data(), STATE_FALLBACK_MAGIC, 8) == 0) {
        uint32_t version, count;
        int32_t program;
        memcpy(&version, state.data() + 8, 4);
        memcpy(&program, state.data() + 12, 4);
        memcpy(&count, state.data() + 16, 4);
        if (version == 1 && count <= self->params.size() &&
            state.size() == STATE_FALLBACK_HEADER + (size_t)count * 8) {
            /* Check every restore step: a dead bridge must not report a
             * completed restore after partial progress. */
            bool ok = true;
            if (program >= 0 && program < self->info.numPrograms)
                ok = self->bridge->setProgram(program) && ok;
            for (uint32_t i = 0; i < count; i++) {
                uint32_t id;
                float v;
                memcpy(&id, state.data() + STATE_FALLBACK_HEADER + i * 8, 4);
                memcpy(&v, state.data() + STATE_FALLBACK_HEADER + i * 8 + 4, 4);
                if (id < self->params.size())
                    ok = self->bridge->setParam((int32_t)id, v) && ok;
            }
            if (!ok)
                return false;
            /* Values changed behind the host's back: rescan. */
            self->rescanPending = true;
            if (self->host)
                self->host->request_callback(self->host);
            return true;
        }
    }
    if (state.empty())
        return false;
    if (!self->bridge->setState(state.data(), state.size()))
        return false;
    /* Loading state can change parameter values behind the host's back:
     * ask for a main-thread callback, then request a values rescan. */
    self->rescanPending = true;
    if (self->host)
        self->host->request_callback(self->host);
    /* The guest may have requested rescans/restarts while loading. */
    drainMainThreadRequests(self);
    return true;
}

const clap_plugin_state stateExt = { stateSave, stateLoad };

/* ---- clap.audio-ports ---- */

uint32_t CLAP_ABI audioPortsCount(const clap_plugin* plugin, bool isInput)
{
    Plugin* self = Plugin::self(plugin);
    if (!self->bridge) return 0;
    int32_t n = isInput ? self->info.numInputs : self->info.numOutputs;
    return n > 0 ? 1 : 0;
}

bool CLAP_ABI audioPortsGet(const clap_plugin* plugin, uint32_t index, bool isInput,
                            clap_audio_port_info* info)
{
    Plugin* self = Plugin::self(plugin);
    if (!self->bridge || index != 0) return false;
    int32_t n = isInput ? self->info.numInputs : self->info.numOutputs;
    if (n <= 0) return false;
    memset(info, 0, sizeof(*info));
    info->id = 0;
    snprintf(info->name, CLAP_NAME_SIZE, "%s", isInput ? "Audio Input" : "Audio Output");
    info->flags = CLAP_AUDIO_PORT_IS_MAIN;
    info->channel_count = (uint32_t)(n < BRIDGE_MAX_CHANNELS ? n : BRIDGE_MAX_CHANNELS);
    info->port_type = info->channel_count == 2 ? CLAP_PORT_STEREO
                    : info->channel_count == 1 ? CLAP_PORT_MONO : nullptr;
    info->in_place_pair = CLAP_INVALID_ID;
    return true;
}

const clap_plugin_audio_ports audioPortsExt = { audioPortsCount, audioPortsGet };

/* ---- clap.note-ports ---- */

uint32_t CLAP_ABI notePortsCount(const clap_plugin* plugin, bool isInput)
{
    Plugin* self = Plugin::self(plugin);
    if (self->clapMode)
        /* Note outputs are not bridged (no guest -> host event channel). */
        return isInput ? (uint32_t)self->notePorts.size() : 0;
    /* One note input (instruments and sidechaining effects); VST2 MIDI
     * out is not bridged, so no note output. */
    return isInput ? 1 : 0;
}

bool CLAP_ABI notePortsGet(const clap_plugin* plugin, uint32_t index, bool isInput,
                           clap_note_port_info* info)
{
    Plugin* self = Plugin::self(plugin);
    if (self->clapMode) {
        if (!isInput || index >= self->notePorts.size())
            return false;
        const cab::NotePortInfo& np = self->notePorts[index];
        memset(info, 0, sizeof(*info));
        info->id = np.id;
        info->supported_dialects = np.supportedDialects;
        info->preferred_dialect = np.preferredDialect;
        snprintf(info->name, CLAP_NAME_SIZE, "%s", np.name.c_str());
        return true;
    }
    if (!isInput || index != 0) return false;
    memset(info, 0, sizeof(*info));
    info->id = 0;
    info->supported_dialects = CLAP_NOTE_DIALECT_CLAP | CLAP_NOTE_DIALECT_MIDI;
    info->preferred_dialect = CLAP_NOTE_DIALECT_CLAP;
    snprintf(info->name, CLAP_NAME_SIZE, "Note Input");
    return true;
}

const clap_plugin_note_ports notePortsExt = { notePortsCount, notePortsGet };

/* ---- clap.latency / clap.tail ---- */

uint32_t CLAP_ABI latencyGet(const clap_plugin* plugin)
{
    Plugin* self = Plugin::self(plugin);
    if (!self->bridge || self->info.initialDelay <= 0) return 0;
    return (uint32_t)self->info.initialDelay;
}

const clap_plugin_latency latencyExt = { latencyGet };

uint32_t CLAP_ABI tailGet(const clap_plugin* plugin)
{
    Plugin* self = Plugin::self(plugin);
    if (!self->bridge) return 0;
    int32_t t = self->bridge->tailSize();
    return t > 0 ? (uint32_t)t : 0;
}

const clap_plugin_tail tailExt = { tailGet };

/* ---- clap.preset-load: load a VST2 program by index ---- */

bool CLAP_ABI presetLoadFromLocation(const clap_plugin* plugin, uint32_t locationKind,
                                     const char* location, const char* loadKey)
{
    Plugin* self = Plugin::self(plugin);
    if (!self->bridge || locationKind != CLAP_PRESET_DISCOVERY_LOCATION_PLUGIN)
        return false;
    /* PLUGIN kind: location is null per spec; also accept our URI form. */
    if (location && g_presetLocation != location)
        return false;
    if (!loadKey)
        return false;
    char* end = nullptr;
    long index = strtol(loadKey, &end, 10);
    if (end == loadKey || *end != '\0' || index < 0 || index >= self->info.numPrograms)
        return false;
    if (!self->bridge->setProgram((int32_t)index))
        return false;
    /* A program change alters parameter values behind the host's back. */
    self->rescanPending = true;
    if (self->host)
        self->host->request_callback(self->host);
    drainMainThreadRequests(self);
    return true;
}

const clap_plugin_preset_load presetLoadExt = { presetLoadFromLocation };

/* ---- clap.preset-discovery-factory/2: enumerate the VST2 programs ---- */

struct PresetProvider {
    const clap_preset_discovery_indexer* indexer = nullptr;
    cab::BridgeInstance* bridge = nullptr;
    std::string vmTempDir; /* macOS: per-instance VM temp dir to remove */
    cab::BridgeInfo info;
    bool opened = false;

    bool ensureOpen()
    {
        if (opened) return true;
        if (g_settings.pluginPath.empty()) return false;
        std::string guestPath;
        for (int attempt = 0;; attempt++) {
            try {
                bridge = makeBridge(guestPath, vmTempDir);
            } catch (const std::exception&) {
                bridge = nullptr;
                return false;
            }
            if (bridge->open(guestPath, info)) {
                if (info.numPrograms < 0 || info.numPrograms > MAX_GUEST_COUNT)
                    info.numPrograms = 0; /* guest-reported; clamp */
                opened = true;
                return true;
            }
            /* Same wake-port race retry as pluginInit (VM transports);
             * deaths after the guest's ready marker are not retried. */
            bool retry = !g_settings.runtime.empty() && bridge->guestDied()
                         && !bridge->guestReady() && attempt < 2;
            delete bridge;
            bridge = nullptr;
            removeVmTemp(vmTempDir);
            vmTempDir.clear();
            if (!retry)
                return false;
        }
    }
};

bool CLAP_ABI providerInit(const clap_preset_discovery_provider* provider)
{
    PresetProvider* self = (PresetProvider*)provider->provider_data;
    /* CLAP guests have no programs (presets travel as DAW state):
     * declaring a preset location would show an empty, broken entry in
     * the DAW. The config file's clap_id identifies a CLAP payload without
     * booting the guest (which providerGetMetadata would otherwise do
     * anyway on the first crawl). */
    if (!g_settings.clapId.empty())
        return true;
    clap_preset_discovery_location loc {};
    loc.flags = CLAP_PRESET_DISCOVERY_IS_FACTORY_CONTENT;
    loc.name = g_presetLocationName.c_str();
    loc.kind = CLAP_PRESET_DISCOVERY_LOCATION_PLUGIN;
    /* PLUGIN-kind locations carry no location string: the identity is the
     * provider itself, so location stays null. */
    loc.location = nullptr;
    return self->indexer->declare_location(self->indexer, &loc);
}

void CLAP_ABI providerDestroy(const clap_preset_discovery_provider* provider)
{
    PresetProvider* self = (PresetProvider*)provider->provider_data;
    traceEvent("provider-destroy");
    if (self->bridge) {
        self->bridge->close();
        delete self->bridge;
    }
    removeVmTemp(self->vmTempDir);
    delete self;
    delete provider;
}

bool CLAP_ABI providerGetMetadata(const clap_preset_discovery_provider* provider,
                                  uint32_t locationKind, const char* location,
                                  const clap_preset_discovery_metadata_receiver* receiver)
{
    PresetProvider* self = (PresetProvider*)provider->provider_data;
    if (locationKind != CLAP_PRESET_DISCOVERY_LOCATION_PLUGIN)
        return false;
    /* PLUGIN kind: location is null per spec; also accept our URI form. */
    if (location && g_presetLocation != location)
        return false;
    /* VST2 guests boot a VM here (preset indexing); CLAP guests skip
     * (providerInit). The scan-storm cost lands on this call. */
    traceEvent("provider-metadata-start");
    if (!self->ensureOpen()) {
        traceEvent("provider-metadata-fail");
        return false;
    }
    traceEvent("provider-metadata-ok", std::to_string(self->info.numPrograms) + " programs");
    clap_universal_plugin_id upid { "clap", g_descriptorId.c_str() };
    for (int32_t i = 0; i < self->info.numPrograms; i++) {
        std::string name = self->bridge->programName(i);
        std::string key = std::to_string(i);
        if (!receiver->begin_preset(receiver, name.c_str(), key.c_str()))
            break;
        receiver->add_plugin_id(receiver, &upid);
        receiver->set_flags(receiver, CLAP_PRESET_DISCOVERY_IS_FACTORY_CONTENT);
    }
    return true;
}

const void* CLAP_ABI providerGetExtension(const clap_preset_discovery_provider*, const char*)
{
    return nullptr;
}

uint32_t CLAP_ABI discoveryFactoryCount(const clap_preset_discovery_factory*)
{
    return 1;
}

const clap_preset_discovery_provider_descriptor* CLAP_ABI
discoveryFactoryGetDescriptor(const clap_preset_discovery_factory*, uint32_t index)
{
    return index == 0 ? &g_providerDescriptor : nullptr;
}

const clap_preset_discovery_provider* CLAP_ABI
discoveryFactoryCreate(const clap_preset_discovery_factory*,
                       const clap_preset_discovery_indexer* indexer, const char* providerId)
{
    if (providerId && g_providerId != providerId)
        return nullptr;
    traceEvent("provider-create", providerId ? providerId : "");
    PresetProvider* self = new PresetProvider();
    self->indexer = indexer;
    clap_preset_discovery_provider* p = new clap_preset_discovery_provider();
    p->desc = &g_providerDescriptor;
    p->provider_data = self;
    p->init = providerInit;
    p->destroy = providerDestroy;
    p->get_metadata = providerGetMetadata;
    p->get_extension = providerGetExtension;
    return p;
}

const clap_preset_discovery_factory discoveryFactory = {
    discoveryFactoryCount, discoveryFactoryGetDescriptor, discoveryFactoryCreate
};

const void* CLAP_ABI pluginGetExtension(const clap_plugin* plugin, const char* id)
{
    Plugin* self = Plugin::self(plugin);
    if (!strcmp(id, CLAP_EXT_PARAMS)) return &paramsExt;
    if (!strcmp(id, CLAP_EXT_STATE)) return &stateExt;
    if (!strcmp(id, CLAP_EXT_AUDIO_PORTS)) return &audioPortsExt;
    if (!strcmp(id, CLAP_EXT_NOTE_PORTS)) return &notePortsExt;
    if (!strcmp(id, CLAP_EXT_LATENCY)) return &latencyExt;
    if (!strcmp(id, CLAP_EXT_TAIL)) return &tailExt;
    if (!strcmp(id, CLAP_EXT_PRESET_LOAD) || !strcmp(id, CLAP_EXT_PRESET_LOAD_COMPAT)) {
        /* No programs (all CLAP guests): advertising preset-load that
         * can never succeed would mislead the host. */
        if (self->info.numPrograms <= 0)
            return nullptr;
        return &presetLoadExt;
    }
    return nullptr;
}

void CLAP_ABI pluginOnMainThread(const clap_plugin* plugin)
{
    Plugin* self = Plugin::self(plugin);
    /* Deferred guest requests (rescans, restarts, latency changes). */
    drainMainThreadRequests(self);
    if (!self->rescanPending || !self->host)
        return;
    self->rescanPending = false;
    const clap_host_params* hp =
        (const clap_host_params*)self->host->get_extension(self->host, CLAP_EXT_PARAMS);
    if (hp && hp->rescan)
        hp->rescan(self->host, CLAP_PARAM_RESCAN_VALUES);
}

/* ---- factory and entry ---- */


uint32_t CLAP_ABI factoryGetCount(const clap_plugin_factory*)
{
    return 1;
}

const clap_plugin_descriptor* CLAP_ABI factoryGetDescriptor(const clap_plugin_factory*, uint32_t index)
{
    return index == 0 ? &g_descriptor : nullptr;
}

const clap_plugin* CLAP_ABI factoryCreatePlugin(const clap_plugin_factory*, const clap_host* host,
                                                const char* pluginId)
{
    if (strcmp(pluginId, g_descriptor.id) != 0)
        return nullptr;
    traceEvent("instance-create", pluginId);
    Plugin* self = new Plugin();
    self->host = host;
    self->clapPlugin.desc = &g_descriptor;
    self->clapPlugin.plugin_data = self;
    self->clapPlugin.init = pluginInit;
    self->clapPlugin.destroy = pluginDestroy;
    self->clapPlugin.activate = pluginActivate;
    self->clapPlugin.deactivate = pluginDeactivate;
    self->clapPlugin.start_processing = pluginStartProcessing;
    self->clapPlugin.stop_processing = pluginStopProcessing;
    self->clapPlugin.reset = pluginReset;
    self->clapPlugin.process = pluginProcess;
    self->clapPlugin.get_extension = pluginGetExtension;
    self->clapPlugin.on_main_thread = pluginOnMainThread;
    return &self->clapPlugin;
}

const clap_plugin_factory pluginFactory = {
    factoryGetCount, factoryGetDescriptor, factoryCreatePlugin
};

bool CLAP_ABI entryInit(const char* pluginPath)
{
    /* CLAP allows matched multiple init/deinit calls; stay defensive:
     * the first init wins, later ones are no-ops until fully
     * deinitialized, so the descriptor identity stays stable. */
    if (g_initCount++ > 0)
        return true;
    Settings s;
    /* Config file next to this .clap: <name>.clap.conf (written by cab-manager).
     * On macOS the host passes the Mach-O inside the bundle
     * (.../Name.clap/Contents/MacOS/Name); cab-manager writes the config file
     * next to the bundle, so also try <bundle>.clap.conf there. */
    if (pluginPath && *pluginPath) {
        std::string path = pluginPath;
        if (!loadConfig(path + ".conf", s)) {
            size_t marker = path.find(".clap/Contents/MacOS/");
            if (marker != std::string::npos)
                loadConfig(path.substr(0, marker + 5) + ".conf", s);
        }
    }
    /* Environment overrides the config file (keeps the test setup file-free). */
    applyEnv("CAB_PLUGIN", s.pluginPath);
    applyEnv("CAB_QEMU", s.qemu);
    applyEnv("CAB_SYSROOT", s.sysroot);
    applyEnv("CAB_BRIDGE", s.bridgeBin);
    applyEnv("CAB_UID", s.uid);
    applyEnv("CAB_CLAP_ID", s.clapId);
    applyEnv("CAB_ID", s.id);
    applyEnv("CAB_NAME", s.name);
    applyEnv("CAB_TYPE", s.type);
    applyEnv("CAB_DESCRIPTION", s.description);
    applyEnv("CAB_RUNTIME", s.runtime);
    applyEnv("CAB_TRACE", s.trace);
    applyEnv("CAB_ARCH", s.arch);
    /* A relative plugin path would make the write-confinement directory
     * (and the VM share) relative to the DAW's cwd (often $HOME).
     * Resolve it against the cwd once, here. */
    if (!s.pluginPath.empty() && s.pluginPath[0] != '/'
#ifdef _WIN32
        && !(s.pluginPath.size() > 2 && s.pluginPath[1] == ':')
#endif
        ) {
#ifdef _WIN32
        char cwd[MAX_PATH];
        DWORD n = GetCurrentDirectoryA(MAX_PATH, cwd);
        if (n > 0 && n < MAX_PATH)
            s.pluginPath = std::string(cwd) + "\\" + s.pluginPath;
#else
        char cwd[4096];
        if (getcwd(cwd, sizeof cwd))
            s.pluginPath = std::string(cwd) + "/" + s.pluginPath;
#endif
    }
    if (!s.arch.empty() && s.arch != "aarch64" && s.arch != "armv7") {
        fprintf(stderr, "clap-arm64-bridge: unknown arch '%s' (config key or "
                "CAB_ARCH); detecting from the plug-in's ELF header\n",
                s.arch.c_str());
        s.arch.clear();
    }
    if (s.arch.empty())
        s.arch = detectPluginArch(s.pluginPath);
    const bool armv7 = s.arch == "armv7";
    if (s.qemu.empty()) s.qemu = armv7 ? "qemu-arm" : "qemu-aarch64";
    if (s.sysroot.empty()) s.sysroot = armv7 ? "/usr/arm-linux-gnueabihf"
                                             : "/usr/aarch64-linux-gnu";
    if (s.bridgeBin.empty()) s.bridgeBin = ownDir() + (armv7 ? "/bridge_armv7"
                                                             : "/bridge_aarch64");
    g_settings = s;
    traceInit(s);
#ifdef __linux__
    checkRuntimeFreshness(s);
#endif
    traceEvent("module-init", std::string("plugin=") + s.pluginPath +
               (s.runtime.empty() ? " transport=qemu-user" : " transport=vm"));
    initDescriptor();
    return true;
}

void CLAP_ABI entryDeinit()
{
    if (g_initCount > 0)
        g_initCount--;
}

const void* CLAP_ABI entryGetFactory(const char* factoryId)
{
    if (strcmp(factoryId, CLAP_PLUGIN_FACTORY_ID) == 0)
        return &pluginFactory;
    if (strcmp(factoryId, CLAP_PRESET_DISCOVERY_FACTORY_ID) == 0 ||
        strcmp(factoryId, CLAP_PRESET_DISCOVERY_FACTORY_ID_COMPAT) == 0)
        return &discoveryFactory;
    return nullptr;
}

} // namespace

extern "C" {
/* The visibility attribute comes from the declaration in clap/entry.h. */
const clap_plugin_entry clap_entry = {
    CLAP_VERSION,
    entryInit,
    entryDeinit,
    entryGetFactory
};
}
