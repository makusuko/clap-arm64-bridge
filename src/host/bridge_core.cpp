/* SPDX-License-Identifier: LGPL-3.0-or-later
 * clap-arm64-bridge -- run aarch64 and armv7 VST2/CLAP plug-ins on a
 * foreign-arch host.
 *
 * Core host-side bridge machinery shared by the format front-ends.
 * Moved from clap_entry.cpp (no behavior change;
 * signatures take the Settings explicitly instead of reading a
 * file-global). See bridge_core.h. */
#include "bridge_core.h"

#include <chrono>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <mutex>
#include <stdexcept>
#include <vector>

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

namespace cab {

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

std::string trim(const std::string& s)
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
std::string detectPluginArch(const std::string& path)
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

bool loadConfig(const std::string& path, Settings& out)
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

void applyEnv(const char* name, std::string& field)
{
    const char* v = getenv(name);
    if (v && *v)
        field = v;
}

void finalizeSettings(Settings& s)
{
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

void traceInit(const Settings& s)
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

void traceEvent(const char* event, const std::string& detail)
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

std::string pathDir(const std::string& p)
{
    size_t slash = p.find_last_of("\\/");
    if (slash == std::string::npos)
        return ".";
    return slash == 0 ? p.substr(0, 1) : p.substr(0, slash);
}

#ifdef __linux__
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
 * cab-manager commands only).
 * runtimeCoreHash hardcodes the CLAP front-end file name; the
 * older-standard wrapper must parametrise the front-end component in
 * both this file and cab_manager.runtime_core_hash. */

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

void checkRuntimeFreshness(const Settings& s)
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
#endif /* __linux__ */

#if defined(_WIN32) || defined(__APPLE__)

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
    vm.readyPort = BridgeInstance::pickUdpPort();
    vm.wakePort = BridgeInstance::pickUdpPort();
    while (vm.wakePort && vm.wakePort == vm.readyPort)
        vm.wakePort = BridgeInstance::pickUdpPort();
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

static VmLaunch vmSetup(const Settings& s)
{
    VmLaunch vm;
    char temp[MAX_PATH];
    std::string dir = GetTempPathA(MAX_PATH, temp) ? temp : ".";
    size_t region = nextPow2(sizeof(BridgeShared));
    /* Allocate the backing file exclusively (CREATE_NEW + retry): each
     * installed front-end is its own DLL with its own counter, so two
     * wrappers in one DAW process would otherwise pick the same name,
     * and the second create would truncate the first plug-in's mapped
     * file. CREATE_NEW also skips stale files from crashed runs. */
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
    const std::string& rt = s.runtime;
    /* The guest sees the plug-in's own payload directory read-write at
     * /plugins (writes stay inside that tree). */
    resolveGuestPlugin(vm, s.pluginPath);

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
void removeVmTemp(const std::string& dir)
{
    if (dir.empty()) return;
    unlink((dir + "/guestram.bin").c_str());
    unlink((dir + "/ctl/addr").c_str());
    unlink((dir + "/ctl/addr.tmp").c_str());
    rmdir((dir + "/ctl").c_str());
    unlink((dir + "/serial.log").c_str());
    rmdir(dir.c_str());
}

static VmLaunch vmSetup(const Settings& s)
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

        const std::string& rt = s.runtime;
        /* The guest sees the plug-in's own payload directory read-write
         * at /plugins (writes stay inside that tree). */
        resolveGuestPlugin(vm, s.pluginPath);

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
void removeVmTemp(const std::string&) {} /* VM temp dirs are macOS-only */
#endif

/* Builds the bridge for the configured transport: the system VM when a
 * runtime dir is set (Windows, macOS), else qemu-user. guestPath
 * receives the path to pass to bridge->open() (the in-guest path in VM
 * mode); vmTempDir receives the per-instance temp dir to remove when
 * the bridge is destroyed (macOS). No shared state: concurrent plug-in
 * inits each get their own VM launch. Core-internal; front-ends use
 * openBridge. */
static BridgeInstance* makeBridge(const Settings& s, std::string& guestPath,
                                   std::string& vmTempDir)
{
#ifndef __APPLE__
    (void)vmTempDir; /* VM temp dirs are macOS-only */
#endif
#if defined(_WIN32) || defined(__APPLE__)
    if (!s.runtime.empty()) {
        if (s.arch == "armv7")
            throw std::runtime_error("clap-arm64-bridge: armv7 plug-ins need the "
                                     "qemu-user transport (Linux); the Windows/macOS "
                                     "system VM hosts aarch64 plug-ins only");
        /* The wake ports are embedded in the launch command, so a bind
         * race with a concurrent plug-in launch (two instances picked
         * the same free port) is retried with a fresh pair. */
        for (int attempt = 0;; attempt++) {
            VmLaunch vm = vmSetup(s);
            guestPath = vm.guestPluginPath;
#ifdef __APPLE__
            vmTempDir = vm.tempDir;
#endif
            try {
#ifdef __APPLE__
                return new BridgeInstance("", "", "", vm.shmPath, vm.cmd,
                                           kGuestRamBase, vm.addrFile,
                                           vm.wakePort, vm.readyPort);
#else
                return new BridgeInstance("", "", "", vm.shmPath, vm.cmd, 0, "",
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
    guestPath = s.pluginPath;
    /* qemu-user shares the host filesystem: confine the child's writes
     * to the plug-in's own payload directory (Landlock, pre-exec). */
    return new BridgeInstance(s.qemu, s.sysroot, s.bridgeBin,
                              "", {}, 0, "", 0, 0, pathDir(s.pluginPath));
}

BridgeInstance* openBridge(const Settings& s, BridgeInfo& info,
                           std::string& vmTempDir, bool quiet)
{
    std::string guestPath;
    for (int attempt = 0;; attempt++) {
        BridgeInstance* bridge = nullptr;
        try {
            bridge = makeBridge(s, guestPath, vmTempDir);
        } catch (const std::exception& e) {
            /* memfd/fork/resource failures must not escape into the DAW. */
            if (!quiet) {
                fprintf(stderr, "clap-arm64-bridge: cannot start the bridge process: %s\n", e.what());
                traceEvent("instance-init-fail", std::string("bridge-start: ") + e.what());
            }
            return nullptr;
        }
        if (bridge->open(guestPath, info))
            return bridge;
        /* A protocol-generation mismatch is never a launch race --
         * the guest wrote the mismatch marker (fixed pre-text offsets)
         * and exited. Retrying would boot the VM repeatedly for
         * nothing; the DAW must be restarted after the runtime
         * refresh. Honoured only on a pre-ready death. */
        uint32_t guestMagic = 0;
        if (bridge->protocolMismatch(&guestMagic)) {
            if (!quiet) {
                fprintf(stderr, "clap-arm64-bridge: bridge protocol mismatch (guest %08x, host %08x); "
                        "restart the DAW after refreshing the runtime (cab-manager runtime)\n",
                        guestMagic, (uint32_t)BRIDGE_MAGIC);
                traceEvent("instance-init-fail", "protocol-mismatch");
            }
            delete bridge;
            removeVmTemp(vmTempDir);
            vmTempDir.clear();
            return nullptr;
        }
        /* A qemu chardev bind race with a concurrent launch kills the
         * guest at startup; retry with fresh wake ports (VM transports
         * only). Plug-in errors leave the guest alive and are not
         * retried, and neither are our own command timeouts. A guest
         * that passed its magic check (BRIDGE_GUEST_READY) and died
         * later panicked or crashed mid-command: retrying would mask
         * the real error. */
        bool diedBeforeReady = bridge->guestDied() && !bridge->guestReady();
        bool retry = !s.runtime.empty() && diedBeforeReady && attempt < 2;
        if (!quiet) {
            /* On the exhausted retry path a repeated pre-ready death
             * can also mean the installed guest is a different
             * protocol generation than the front-end (an old guest
             * does not write the marker). */
            const char* hint = !retry && diedBeforeReady
                ? "; possible bridge/runtime version mismatch (run: cab-manager runtime)" : "";
            fprintf(stderr, "clap-arm64-bridge: failed to open %s through the bridge%s%s\n",
                    guestPath.c_str(), retry ? " (retrying)" : "", hint);
            traceEvent(retry ? "instance-init-retry" : "instance-init-fail",
                       std::string("open: guest ") +
                       (bridge->guestDied()
                            ? (bridge->guestReady() ? "died after ready (panic/crash)"
                                                    : "died before ready (launch race)")
                            : "alive (plug-in error or timeout)"));
        }
        delete bridge;
        removeVmTemp(vmTempDir);
        vmTempDir.clear();
        if (!retry)
            return nullptr;
    }
}

void warnUidMismatch(const Settings& s, const BridgeInfo& info)
{
    if (!s.uid.empty()) {
        uint32_t want = (uint32_t)strtoul(s.uid.c_str(), nullptr, 16);
        if ((uint32_t)info.uniqueId != want)
            fprintf(stderr, "clap-arm64-bridge: warning: config uid %s but %s reports uniqueId %08x\n",
                    s.uid.c_str(), s.pluginPath.c_str(),
                    (uint32_t)info.uniqueId);
    }
}

} // namespace cab
