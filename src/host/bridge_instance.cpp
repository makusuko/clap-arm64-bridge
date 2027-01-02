/* SPDX-License-Identifier: LGPL-3.0-or-later
 * clap-arm64-bridge -- run aarch64 VST2 plug-ins on a foreign-arch host.
 *
 * The native (x86_64) side of the bridge: creates the shared memfd,
 * forks the qemu-user bridge process and runs command round trips
 * over the protocol in bridge_protocol.h. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "bridge_instance.h"

#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <cmath>
#include <mutex>
#include <stdexcept>
#include <string>

#ifdef _WIN32
#include <winsock2.h>
#include <windows.h>
#else
#include <fcntl.h>
#include <sched.h>
#include <sys/mman.h>
#ifndef __APPLE__
#include <sys/prctl.h> /* Linux-only: PR_SET_PDEATHSIG */
#endif
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#endif

#include "bridge_protocol.h"
#if !defined(_WIN32) && !defined(__APPLE__)
#include "bridge_sync.h" /* Linux futexes; macOS always polls (VM transport) */
#endif

namespace cab {

#ifndef _WIN32
/* Resolves the qemu-user binary: an explicit path is used as-is; a bare
 * name is searched in PATH, falling back to the -static variant
 * (qemu-user-static ships qemu-aarch64-static, not qemu-aarch64). */
static std::string resolveQemu(const std::string& qemu)
{
    if (qemu.find('/') != std::string::npos)
        return qemu;
    const char* path = getenv("PATH");
    std::string dirs = path ? path : "/usr/local/bin:/usr/bin:/bin";
    const std::string names[2] = { qemu, qemu + "-static" };
    size_t start = 0;
    for (;;) {
        size_t colon = dirs.find(':', start);
        std::string dir = dirs.substr(start, colon == std::string::npos ? colon : colon - start);
        for (const std::string& name : names) {
            std::string cand = dir + "/" + name;
            if (access(cand.c_str(), X_OK) == 0)
                return cand;
        }
        if (colon == std::string::npos)
            break;
        start = colon + 1;
    }
    return qemu; /* not found: let execlp fail and the child exit */
}

#ifdef __linux__
/* Landlock UAPI (linux/landlock.h), defined locally: the packaging
 * builds compile on EL8, whose kernel headers predate Landlock. The
 * syscall numbers are the asm-generic ones (x86_64 and aarch64 agree).
 * Bit values verified against the kernel UAPI header and empirically
 * (bit 3 restricts readdir, bit 14 restricts truncate). */
#ifndef __NR_landlock_create_ruleset
#define __NR_landlock_create_ruleset 444
#define __NR_landlock_add_rule 445
#define __NR_landlock_restrict_self 446
#endif
#ifndef __NR_close_range
#define __NR_close_range 436
#endif
#define CAB_LL_RULE_PATH_BENEATH 1
#define CAB_LL_RULESET_VERSION 1u
struct cab_ll_ruleset_attr {
    uint64_t handled_access_fs;
};
struct cab_ll_path_beneath_attr {
    uint64_t allowed_access;
    int32_t parent_fd;
};
/* Access-right bits (linux/landlock.h). Read rights (READ_FILE bit 2,
 * READ_DIR bit 3) and EXECUTE (bit 0) are deliberately NOT handled, so
 * reads, directory listings and exec stay unrestricted. REFER exists
 * from ABI 2 (Linux 5.19), TRUNCATE from ABI 3 (Linux 6.2); gating them
 * on the queried ABI keeps ruleset creation from failing with EINVAL on
 * older kernels. */
enum {
    CAB_LL_WRITE_FILE  = 1u << 1,
    CAB_LL_REMOVE_DIR  = 1u << 4,
    CAB_LL_REMOVE_FILE = 1u << 5,
    CAB_LL_MAKE_CHAR   = 1u << 6,
    CAB_LL_MAKE_DIR    = 1u << 7,
    CAB_LL_MAKE_REG    = 1u << 8,
    CAB_LL_MAKE_SOCK   = 1u << 9,
    CAB_LL_MAKE_FIFO   = 1u << 10,
    CAB_LL_MAKE_BLOCK  = 1u << 11,
    CAB_LL_MAKE_SYM    = 1u << 12,
    CAB_LL_REFER       = 1u << 13, /* ABI 2 */
    CAB_LL_TRUNCATE    = 1u << 14, /* ABI 3 */
};

/* Builds the write-confinement ruleset for the qemu-user child in the
 * PARENT (before fork): the fork child of a possibly multithreaded DAW
 * then only needs two raw syscalls (prctl + restrict_self, both
 * async-signal-safe) between fork and exec: no malloc, stdio or getenv
 * in the child. The ruleset fd alone confers nothing; only
 * restrict_self in the child activates it. Returns the ruleset fd
 * (CLOEXEC: used pre-exec only, never leaks into qemu), or -1 when the
 * sandbox is off (disabled, unsupported kernel, or setup failure; each
 * with a warning; the bridge must keep working unconfined rather than
 * fail to launch). dir is the plug-in's payload directory; extraFile
 * (the polling transport's shared file, which the guest opens itself)
 * gets its own rule with file-only rights: a rule on a regular file is
 * accepted when it grants only file rights (verified: directory rights
 * in the mask make add_rule fail with EINVAL). /dev/null gets a
 * best-effort WRITE_FILE rule so plug-ins using popen/system with
 * redirects keep working. */
static int setupWriteSandbox(const std::string& dir, const std::string& extraFile)
{
    if (dir.empty())
        return -1;
    const char* env = getenv("CAB_SANDBOX");
    if (env && (!strcmp(env, "0") || !strcmp(env, "no")
                || !strcmp(env, "false") || !strcmp(env, "off")))
        return -1;
    long abi = syscall(__NR_landlock_create_ruleset, nullptr, 0, CAB_LL_RULESET_VERSION);
    if (abi < 0) {
        fprintf(stderr, "clap-arm64-bridge: Landlock unavailable (%s); "
                "plug-in writes are not confined\n", strerror(errno));
        return -1;
    }
    uint64_t mask = CAB_LL_WRITE_FILE | CAB_LL_REMOVE_DIR | CAB_LL_REMOVE_FILE
                  | CAB_LL_MAKE_CHAR | CAB_LL_MAKE_DIR | CAB_LL_MAKE_REG
                  | CAB_LL_MAKE_SOCK | CAB_LL_MAKE_FIFO | CAB_LL_MAKE_BLOCK
                  | CAB_LL_MAKE_SYM;
    if (abi >= 2)
        mask |= CAB_LL_REFER;
    if (abi >= 3)
        mask |= CAB_LL_TRUNCATE;
    uint64_t fileMask = CAB_LL_WRITE_FILE;
    if (abi >= 3)
        fileMask |= CAB_LL_TRUNCATE;
    cab_ll_ruleset_attr attr{ mask };
    int ruleset = (int)syscall(__NR_landlock_create_ruleset, &attr, sizeof attr, 0);
    if (ruleset < 0) {
        fprintf(stderr, "clap-arm64-bridge: Landlock ruleset failed (%s); "
                "plug-in writes are not confined\n", strerror(errno));
        return -1;
    }
    fcntl(ruleset, F_SETFD, FD_CLOEXEC);
    /* Any rule failure on the payload dir or the shared file aborts the
     * sandbox (never restrict with a partial ruleset): the bridge must
     * keep working, the warning says the confinement is off. */
    int err = 0;
    struct { const char* path; uint64_t rights; int fatal; } rules[3] = {
        { dir.c_str(), mask, 1 },
        { nullptr, fileMask, 1 }, /* extraFile, filled below */
        { "/dev/null", CAB_LL_WRITE_FILE, 0 }, /* best effort */
    };
    std::string extraCopy = extraFile;
    if (!extraCopy.empty())
        rules[1].path = extraCopy.c_str();
    for (auto& r : rules) {
        if (!r.path || !*r.path)
            continue;
        int fd = open(r.path, O_PATH | O_CLOEXEC);
        if (fd < 0) {
            if (r.fatal) { err = errno; break; }
            continue;
        }
        cab_ll_path_beneath_attr beneath{ r.rights, fd };
        if (syscall(__NR_landlock_add_rule, ruleset, CAB_LL_RULE_PATH_BENEATH,
                    &beneath, 0) != 0 && r.fatal)
            err = errno;
        close(fd);
        if (err)
            break;
    }
    if (err) {
        fprintf(stderr, "clap-arm64-bridge: Landlock setup failed (%s); "
                "plug-in writes are not confined\n", strerror(err));
        close(ruleset);
        return -1;
    }
    return ruleset;
}

#endif /* __linux__ */

struct BridgeInstance::Impl {
    std::string qemu, sysroot, bridgeBin, shmPath;
    std::vector<std::string> launchCmd;
    int fd = -1;
    BridgeShared* sh = nullptr;
    pid_t pid = -1;
    bool opened = false;
    bool poll = false; /* polling transport: named file + spin, no futexes */
    bool vmMode = false; /* launchCmd set: system VM, slow first command */
    bool ramMode = false; /* RAM-backed transport: block carved out of guest RAM */
    uint64_t ramBase = 0; /* guest RAM physical base (virt: 0x40000000) */
    std::string shmAddrFile; /* ctl-share file the guest writes the block phys to */
    BridgeInfo info;
    uint32_t nextRequest = 0;
    std::mutex lock;
    /* Serial wake (polling transports): datagrams to the VM's
     * virtconsole chardev so the guest blocks on a tty read instead of
     * spinning. wakeFd < 0 disables it. */
    int wakeFd = -1;
    uint16_t wakePort = 0;
    uint16_t readyPort = 0;
    bool guestDiedFlag = false;
    std::chrono::steady_clock::time_point lastWake{};
    /* Deferred guest -> host request bits, harvested after every
     * command reply (see command()). */
    uint32_t pendingRequests = 0;
    /* Ring entries harvested with the reply (see command()).
     * Fixed array: the harvest runs inside command(), which PROCESS
     * calls from the audio thread -- no allocation there. */
    BridgeRingEntry pendingRing[BRIDGE_RING_MAX];
    uint32_t pendingRingCount = 0;

    Impl(const std::string& q, const std::string& s, const std::string& b,
         const std::string& shm, const std::vector<std::string>& cmd,
         uint64_t ramBase, const std::string& addrFile, uint16_t wakePort,
         uint16_t readyPort, const std::string& sandboxDir)
        : qemu(resolveQemu(q)), sysroot(s), bridgeBin(b), shmPath(shm),
          launchCmd(cmd), poll(!shm.empty() || !cmd.empty()), vmMode(!cmd.empty()),
          ramMode(!addrFile.empty()), ramBase(ramBase), shmAddrFile(addrFile),
          wakePort(wakePort), readyPort(readyPort)
    {
#ifndef __linux__
        (void)sandboxDir; /* write confinement is Linux-only (Landlock) */
#endif
        if (!cmd.empty() && shm.empty())
            throw std::runtime_error("launchCmd requires a shared file path");
        if (ramMode && cmd.empty())
            throw std::runtime_error("the RAM-backed transport requires launchCmd");
        if (ramMode && !ramBase)
            throw std::runtime_error("the RAM-backed transport requires ramBase");
        if (ramMode)
            /* A stale address from an earlier launch would be accepted
             * before the new guest publishes its own; the caller uses a
             * fresh path per instance, this is belt and braces. */
            unlink(shmAddrFile.c_str());
        if (poll)
            /* Polling transport: a named file both sides map. The guest
             * opens it itself via --map PATH, so the fd is only needed
             * here for sizing and the initial mapping. In RAM-backed
             * mode the file is the pre-sized guest-RAM backing file and
             * must already exist. */
            fd = ::open(shmPath.c_str(), O_RDWR | (ramMode ? 0 : O_CREAT) | O_CLOEXEC, 0600);
        else {
#ifdef __APPLE__
            /* macOS has no memfd_create: the qemu-user transport is
             * Linux-only, macOS always uses the system-VM transport. */
            throw std::runtime_error(
                "the qemu-user transport is not available on macOS; "
                "configure a runtime dir for the system-VM transport");
#else
            fd = memfd_create("cab-bridge", MFD_CLOEXEC);
#endif
        }
        if (fd < 0)
            throw std::runtime_error(std::string(poll ? "shm open: " : "memfd_create: ")
                                     + strerror(errno));
        if (!ramMode) {
            try {
                /* Never shrink an existing file: a system-VM backing
                 * file is pre-sized to the power-of-two ivshmem region. */
                struct stat st;
                if (fstat(fd, &st) != 0)
                    throw std::runtime_error(std::string("fstat: ") + strerror(errno));
                if (st.st_size < (off_t)sizeof(BridgeShared)
                    && ftruncate(fd, (off_t)sizeof(BridgeShared)) != 0)
                    throw std::runtime_error(std::string("ftruncate: ") + strerror(errno));
                void* map = mmap(nullptr, sizeof(BridgeShared), PROT_READ | PROT_WRITE,
                                 MAP_SHARED, fd, 0);
                if (map == MAP_FAILED)
                    throw std::runtime_error(std::string("mmap: ") + strerror(errno));
                sh = static_cast<BridgeShared*>(map);
                memset(sh, 0, sizeof(BridgeShared));
                sh->magic = BRIDGE_MAGIC;
            } catch (...) {
                if (sh) munmap(sh, sizeof(BridgeShared));
                ::close(fd);
                fd = -1;
                throw;
            }
        }

        try {
            setupWakeSocket();
        } catch (...) {
            /* No child yet, but the mapping/fd must not leak. */
            if (sh) munmap(sh, sizeof(BridgeShared));
            if (fd >= 0) ::close(fd);
            sh = nullptr;
            fd = -1;
            throw;
        }

        /* Write confinement for the qemu-user child (Linux Landlock):
         * the ruleset is built here in the parent so the fork child
         * only needs raw syscalls (see setupWriteSandbox). VM launches
         * (launchCmd) are confined through the 9p share instead. */
        int sandboxFd = -1;
#ifdef __linux__
        if (launchCmd.empty())
            sandboxFd = setupWriteSandbox(sandboxDir, poll ? shmPath : "");
#endif
        pid = fork();
        if (pid < 0) {
            if (sandboxFd >= 0) ::close(sandboxFd);
            if (sh) munmap(sh, sizeof(BridgeShared));
            if (wakeFd >= 0) { ::close(wakeFd); wakeFd = -1; }
            ::close(fd);
            fd = -1;
            sh = nullptr;
            throw std::runtime_error(std::string("fork: ") + strerror(errno));
        }
        if (pid == 0) {
            /* Child: become the bridge process. The memfd is
             * close-on-exec so no other instance's descriptor leaks into
             * this child; clear the flag only on our own descriptor.
             * The polling transport needs no descriptor: the guest opens
             * the shared file itself via --map PATH. */
#ifndef __APPLE__
            prctl(PR_SET_PDEATHSIG, SIGKILL); /* Linux-only; macOS has no equivalent */
#endif
#ifdef __linux__
            if (sandboxFd >= 0) {
                /* Async-signal-safe only between fork and exec: raw
                 * syscalls, no malloc/stdio/getenv (the DAW may be
                 * multithreaded and hold those locks at fork time). */
                if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0
                    || syscall(__NR_landlock_restrict_self, sandboxFd, 0) != 0) {
                    const char msg[] = "clap-arm64-bridge: Landlock restrict failed; "
                                       "plug-in writes are not confined\n";
                    (void)!write(STDERR_FILENO, msg, sizeof msg - 1);
                }
                ::close(sandboxFd);
                /* fd hygiene: drop every inherited descriptor except the
                 * memfd, so the guest cannot write through a DAW file
                 * descriptor inherited across fork (Landlock mediates
                 * open-time lookups only, not writes through existing
                 * fds). close_range exists on every Landlock kernel
                 * (5.9 < 5.13). */
                long keep = poll ? -1 : (long)fd;
                if (keep > 3)
                    syscall(__NR_close_range, 3u, (unsigned)keep - 1, 0u);
                unsigned lo = keep >= 3 ? (unsigned)keep + 1 : 3u;
                syscall(__NR_close_range, lo, ~0u, 0u);
            }
#endif
            if (!launchCmd.empty()) {
                /* System-VM launch (qemu-system-aarch64 & co): exec the
                 * given command; the guest finds the shared block itself. */
                std::vector<char*> argv;
                for (auto& a : launchCmd)
                    argv.push_back(a.data());
                argv.push_back(nullptr);
                execvp(argv[0], argv.data());
            } else if (poll) {
                execlp(qemu.c_str(), qemu.c_str(), "-L", sysroot.c_str(),
                       bridgeBin.c_str(), "--map", shmPath.c_str(), (char*)nullptr);
            } else {
                fcntl(fd, F_SETFD, 0);
                std::string fdStr = std::to_string(fd);
                execlp(qemu.c_str(), qemu.c_str(), "-L", sysroot.c_str(),
                       bridgeBin.c_str(), fdStr.c_str(), (char*)nullptr);
            }
            _exit(127);
        }
#ifdef __linux__
        if (sandboxFd >= 0)
            ::close(sandboxFd); /* parent copy; the child used its own */
#endif
        if (ramMode) {
            /* The guest carves the block out of its RAM only after
             * boot, so the mapping happens here, post-launch. */
            try {
                mapRamBlock();
            } catch (...) {
                if (pid > 0) { /* childDead() may have reaped it already */
                    kill(pid, SIGKILL);
                    waitpid(pid, nullptr, 0);
                    pid = -1;
                }
                if (wakeFd >= 0) { ::close(wakeFd); wakeFd = -1; }
                ::close(fd);
                fd = -1;
                throw;
            }
        }
        if (poll) {
            /* The parent keeps only the mapping, not the descriptor. */
            ::close(fd);
            fd = -1;
        }
    }

    /* Serial wake socket, set up before the launch so a failure here
     * cannot leak a running child. Bound to readyPort: qemu's chardev
     * socket is connected to 127.0.0.1:readyPort and only accepts
     * datagrams from that peer, so the wake datagrams must come from
     * this port. */
    void setupWakeSocket()
    {
        if (!wakePort && !readyPort)
            return;
        if (!wakePort || !readyPort)
            throw std::runtime_error("serial wake needs both wakePort and readyPort");
        wakeFd = socket(AF_INET, SOCK_DGRAM, 0);
        if (wakeFd < 0)
            throw std::runtime_error(std::string("wake socket: ") + strerror(errno));
        fcntl(wakeFd, F_SETFD, FD_CLOEXEC); /* don't leak the port into the child */
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(readyPort);
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (bind(wakeFd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0) {
            std::string err = strerror(errno);
            ::close(wakeFd);
            wakeFd = -1;
            throw std::runtime_error("wake socket bind :" + std::to_string(readyPort)
                                     + ": " + err);
        }
    }

    /* Serial wake: one datagram to the VM's virtconsole chardev; the
     * guest receives it as a tty interrupt and wakes from its read.
     * Errors are ignored -- the resend during the reply spin covers a
     * qemu that is not listening yet. */
    void sendWake()
    {
        if (wakeFd < 0)
            return;
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(wakePort);
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        char byte = 'W';
        sendto(wakeFd, &byte, 1, 0, reinterpret_cast<sockaddr*>(&addr), sizeof addr);
        lastWake = std::chrono::steady_clock::now();
    }

    /* RAM-backed transport: wait for the guest to report its block's
     * physical address (it writes it to the ctl share once cab_shm.ko
     * has carved the block out of the guest RAM), then map the block
     * inside the guest-RAM backing file and publish the magic. */
    void mapRamBlock()
    {
        uint64_t off = 0;
        bool got = false;
        for (int i = 0; i < 1200 && !got; i++) { /* 60 s at 50 ms */
            int afd = ::open(shmAddrFile.c_str(), O_RDONLY | O_CLOEXEC);
            if (afd >= 0) {
                char buf[64];
                ssize_t n = read(afd, buf, sizeof(buf) - 1);
                ::close(afd);
                if (n > 0) {
                    buf[n] = '\0';
                    uint64_t phys = strtoull(buf, nullptr, 0);
                    if (phys < ramBase || (phys - ramBase) % 4096)
                        throw std::runtime_error("bad block address from the guest");
                    off = phys - ramBase;
                    got = true;
                }
            }
            if (!got) {
                if (childDead())
                    throw std::runtime_error("guest exited before sharing its RAM block");
                usleep(50000);
            }
        }
        if (!got)
            throw std::runtime_error("timed out waiting for the guest RAM block address");
        struct stat st;
        if (fstat(fd, &st) != 0)
            throw std::runtime_error(std::string("fstat: ") + strerror(errno));
        if ((uint64_t)st.st_size < off + sizeof(BridgeShared))
            throw std::runtime_error("guest RAM backing file smaller than the shared block");
        void* map = mmap(nullptr, sizeof(BridgeShared), PROT_READ | PROT_WRITE,
                         MAP_SHARED, fd, (off_t)off);
        if (map == MAP_FAILED)
            throw std::runtime_error(std::string("mmap: ") + strerror(errno));
        sh = static_cast<BridgeShared*>(map);
        memset(sh, 0, sizeof(BridgeShared));
        /* Release store: the guest polls the magic with an acquire load
         * and must see the memset block, never a half-written one. */
        __atomic_store_n(&sh->magic, BRIDGE_MAGIC, __ATOMIC_RELEASE);
    }

    ~Impl()
    {
        closeLocked();
        if (wakeFd >= 0) ::close(wakeFd);
        if (sh) munmap(sh, sizeof(BridgeShared));
        if (fd >= 0) ::close(fd);
        if (poll && !shmPath.empty())
            unlink(shmPath.c_str());
    }

    bool childDead()
    {
        if (pid <= 0) return true;
        int status;
        if (waitpid(pid, &status, WNOHANG) == pid) {
            pid = -1;
            guestDiedFlag = true;
            return true;
        }
        return false;
    }

    /* One command round trip; the caller holds the lock and has
     * already written the command's arguments into the shared block.
     * Returns false when the bridge process died. */
    bool commandRaw(uint32_t cmd, int timeoutMs = 5000)
    {
        sh->command = cmd;
        uint32_t req = ++nextRequest;
        __atomic_store_n(&sh->request, req, __ATOMIC_RELEASE);
#ifndef __APPLE__
        if (!poll)
            bridge_futex_wake(&sh->request);
#endif
        sendWake();
        if (poll) {
            /* Polling transport (qemu-system/ivshmem): no futexes cross
             * the boundary, so spin on the reply word, yielding the
             * core periodically; the deadline bounds the spin. */
            const auto deadline = std::chrono::steady_clock::now()
                                + std::chrono::milliseconds(timeoutMs);
            for (uint64_t spins = 0;; spins++) {
                if (__atomic_load_n(&sh->reply, __ATOMIC_ACQUIRE) == req)
                    return true;
                if (childDead()) {
                    opened = false;
                    return false;
                }
                if ((spins & 0xFFF) == 0) {
                    if (std::chrono::steady_clock::now() >= deadline)
                        break;
                    /* Re-send the wake: covers a datagram lost while
                     * qemu or the guest driver were not listening yet. */
                    if (wakeFd >= 0 && std::chrono::steady_clock::now() - lastWake
                        >= std::chrono::milliseconds(10))
                        sendWake();
                    sched_yield();
                }
            }
        } else {
            for (int waited = 0; waited < timeoutMs; waited += 10) {
                uint32_t reply = __atomic_load_n(&sh->reply, __ATOMIC_ACQUIRE);
                if (reply == req)
                    return true;
                if (childDead()) {
                    opened = false;
                    return false;
                }
                /* FUTEX_WAIT blocks while the word equals the expected
                 * value, so wait on the value we just read, not on the
                 * one we are waiting for. (Non-poll mode is unreachable
                 * on macOS -- the constructor rejects it.) */
#ifndef __APPLE__
                bridge_futex_wait(&sh->reply, reply, 10);
#endif
            }
            if (__atomic_load_n(&sh->reply, __ATOMIC_ACQUIRE) == req)
                return true;
        }
        /* Timed out: the child may still be executing the command and
         * would corrupt the shared block when the next command reuses
         * it. Kill the child; the instance is dead from here on. */
        if (pid > 0) {
            kill(pid, SIGKILL);
            int status;
            waitpid(pid, &status, 0);
            pid = -1;
        }
        opened = false;
        return false;
    }

    /* One command round trip plus the harvest of deferred guest -> host
     * request bits (published by the guest with the reply). */
    bool command(uint32_t cmd, int timeoutMs = 5000)
    {
        if (!commandRaw(cmd, timeoutMs))
            return false;
        uint32_t bits = __atomic_exchange_n(&sh->hostRequests, 0, __ATOMIC_ACQ_REL);
        if (bits)
            pendingRequests |= bits;
        /* Harvest the guest -> host ring published with the
         * reply. The guest rewrites ringCount on every command; the
         * exchange to 0 keeps a stale count from replaying. */
        uint32_t n = __atomic_exchange_n(&sh->ringCount, 0, __ATOMIC_ACQ_REL);
        if (n > BRIDGE_RING_MAX)
            n = BRIDGE_RING_MAX;
        for (uint32_t k = 0; k < n; k++) {
            if (pendingRingCount >= BRIDGE_RING_MAX) {
                /* Overflow: drop and force a values rescan so the host
                 * re-reads live state (and closes open gestures). */
                pendingRequests |= BRIDGE_REQ_PARAMS_RESCAN_VALUES;
                break;
            }
            pendingRing[pendingRingCount++] = sh->ring[k];
        }
        return true;
    }

    void closeLocked()
    {
        if (opened) {
            command(BRIDGE_CMD_CLOSE, 1000);
            opened = false;
        }
        if (pid > 0) {
            int status;
            for (int i = 0; i < 100 && pid > 0; i++) {
                if (waitpid(pid, &status, WNOHANG) == pid) { pid = -1; break; }
                usleep(10000);
            }
            if (pid > 0) {
                kill(pid, SIGKILL);
                waitpid(pid, &status, 0);
                pid = -1;
            }
        }
    }
};
#else /* _WIN32: file mapping + CreateProcess + spin, no futexes/memfd */

struct BridgeInstance::Impl {
    BridgeShared* sh = nullptr;
    bool opened = false;
    bool poll = false;
    bool vmMode = false; /* launchCmd set: system VM, slow first command */
    BridgeInfo info;
    uint32_t nextRequest = 0;
    std::mutex lock;
    HANDLE mapping = nullptr;
    HANDLE process = nullptr;
    std::string shmPath;
    /* Serial wake: datagrams to the VM's virtconsole chardev (Winsock). */
    SOCKET wakeSock = INVALID_SOCKET;
    uint16_t wakePort = 0;
    uint16_t readyPort = 0;
    bool guestDiedFlag = false;
    std::chrono::steady_clock::time_point lastWake{};
    /* Deferred guest -> host request bits, harvested after every
     * command reply (see command()). */
    uint32_t pendingRequests = 0;
    /* Ring entries harvested with the reply (see command()).
     * Fixed array: the harvest runs inside command(), which PROCESS
     * calls from the audio thread -- no allocation there. */
    BridgeRingEntry pendingRing[BRIDGE_RING_MAX];
    uint32_t pendingRingCount = 0;

    /* One command-line argument, quoted per the MSVCRT rules when it
     * contains spaces or quotes: backslashes double before a quote and
     * before the closing quote. */
    static std::string quoteArg(const std::string& a)
    {
        if (a.find_first_of(" \t\"") == std::string::npos)
            return a;
        std::string r = "\"";
        size_t backslashes = 0;
        for (char c : a) {
            if (c == '\\') {
                backslashes++;
                continue;
            }
            if (c == '"')
                r.append(backslashes * 2 + 1, '\\');
            else
                r.append(backslashes, '\\');
            backslashes = 0;
            r += c;
        }
        r.append(backslashes * 2, '\\');
        r += '"';
        return r;
    }

    Impl(const std::string& q, const std::string& s, const std::string& b,
         const std::string& shm, const std::vector<std::string>& cmd,
         uint64_t /*ramBase*/, const std::string& addrFile, uint16_t wakePort,
         uint16_t readyPort, const std::string& /*sandboxDir: POSIX qemu-user only*/)
        : poll(!shm.empty() || !cmd.empty()), vmMode(!cmd.empty()), shmPath(shm),
          wakePort(wakePort), readyPort(readyPort)
    {
        if (!addrFile.empty())
            throw std::runtime_error(
                "the RAM-backed transport is not implemented on Windows");
        if (shm.empty())
            throw std::runtime_error(
                poll ? "launchCmd requires a shared file path"
                     : "the memfd transport is POSIX-only; pass shmPath or launchCmd");
        HANDLE file = CreateFileA(shmPath.c_str(), GENERIC_READ | GENERIC_WRITE,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                  nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE)
            throw std::runtime_error("CreateFile: " + std::to_string(GetLastError()));
        LARGE_INTEGER size;
        if (!GetFileSizeEx(file, &size)) {
            DWORD err = GetLastError();
            CloseHandle(file);
            throw std::runtime_error("GetFileSizeEx: " + std::to_string(err));
        }
        const LONGLONG need = (LONGLONG)sizeof(BridgeShared);
        if (size.QuadPart < need) {
            /* Never shrink an existing file: a system-VM backing file is
             * pre-sized to the power-of-two ivshmem region. */
            LARGE_INTEGER off;
            off.QuadPart = need;
            if (!SetFilePointerEx(file, off, nullptr, FILE_BEGIN) || !SetEndOfFile(file)) {
                DWORD err = GetLastError();
                CloseHandle(file);
                throw std::runtime_error("sizing the shared file: " + std::to_string(err));
            }
        }
        mapping = CreateFileMappingA(file, nullptr, PAGE_READWRITE, 0, 0, nullptr);
        CloseHandle(file);
        if (!mapping)
            throw std::runtime_error("CreateFileMapping: " + std::to_string(GetLastError()));
        sh = static_cast<BridgeShared*>(
            MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(BridgeShared)));
        if (!sh) {
            CloseHandle(mapping);
            mapping = nullptr;
            throw std::runtime_error("MapViewOfFile: " + std::to_string(GetLastError()));
        }
        memset(sh, 0, sizeof(BridgeShared));
        sh->magic = BRIDGE_MAGIC;

        try {
            setupWakeSocket();
        } catch (...) {
            /* No child yet, but the mapping must not leak. */
            UnmapViewOfFile(sh);
            sh = nullptr;
            CloseHandle(mapping);
            mapping = nullptr;
            DeleteFileA(shmPath.c_str());
            throw;
        }

        std::vector<std::string> args = cmd;
        if (args.empty())
            args = { q, "-L", s, b, "--map", shmPath };
        std::string line;
        for (size_t i = 0; i < args.size(); i++) {
            if (i)
                line += ' ';
            line += quoteArg(args[i]);
        }
        STARTUPINFOA si = {};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESHOWWINDOW;
        si.wShowWindow = SW_HIDE;
        PROCESS_INFORMATION pi = {};
        if (!CreateProcessA(nullptr, line.data(), nullptr, nullptr, FALSE,
                            CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
            DWORD err = GetLastError();
            UnmapViewOfFile(sh);
            sh = nullptr;
            CloseHandle(mapping);
            mapping = nullptr;
            if (wakeSock != INVALID_SOCKET) {
                closesocket(wakeSock);
                wakeSock = INVALID_SOCKET;
            }
            DeleteFileA(shmPath.c_str());
            throw std::runtime_error("CreateProcess: " + std::to_string(err));
        }
        CloseHandle(pi.hThread);
        process = pi.hProcess;
        /* Kill-on-job-close: a crashed DAW must leave no orphan qemu
         * (macOS uses qemu's exit-with-parent; Windows has no
         * parent-death signal). Best effort: assignment fails when the
         * DAW itself sits in a job that forbids nesting (older
         * Windows); the child still runs unjobbed then, with a
         * one-time warning. */
        if (HANDLE job = killJobHandle()) {
            if (!AssignProcessToJobObject(job, pi.hProcess)) {
                static bool warned = false;
                if (!warned) {
                    warned = true;
                    fprintf(stderr, "clap-arm64-bridge: warning: cannot assign qemu to the "
                            "kill job (%lu); a crashed DAW may leave orphan VMs\n",
                            (unsigned long)GetLastError());
                }
            }
        }
    }

    /* Process-wide kill job (per front-end module): created once on
     * first use, never closed; the handle dies with the DAW process,
     * which is what triggers KILL_ON_JOB_CLOSE for every qemu child
     * assigned to it. A module deinit must not close it (other
     * instances' VMs live in the same job). */
    static HANDLE killJobHandle()
    {
        static HANDLE job = [] {
            HANDLE j = CreateJobObjectA(nullptr, nullptr);
            if (!j)
                return (HANDLE)nullptr;
            JOBOBJECT_EXTENDED_LIMIT_INFORMATION info = {};
            info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
            if (!SetInformationJobObject(j, JobObjectExtendedLimitInformation,
                                         &info, sizeof info)) {
                CloseHandle(j);
                return (HANDLE)nullptr;
            }
            return j;
        }();
        return job;
    }

    /* Serial wake socket, set up before the launch so a failure here
     * cannot leak a running child. Bound to readyPort: qemu's chardev
     * socket is connected to 127.0.0.1:readyPort and only accepts
     * datagrams from that peer, so the wake datagrams must come from
     * this port. */
    void setupWakeSocket()
    {
        if (!wakePort && !readyPort)
            return;
        if (!wakePort || !readyPort)
            throw std::runtime_error("serial wake needs both wakePort and readyPort");
        static std::once_flag wsaOnce;
        std::call_once(wsaOnce, [] {
            WSADATA wsa;
            WSAStartup(MAKEWORD(2, 2), &wsa);
        });
        wakeSock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (wakeSock == INVALID_SOCKET)
            throw std::runtime_error("wake socket: " + std::to_string(WSAGetLastError()));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(readyPort);
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (bind(wakeSock, reinterpret_cast<sockaddr*>(&addr), sizeof addr) == SOCKET_ERROR) {
            int err = WSAGetLastError();
            closesocket(wakeSock);
            wakeSock = INVALID_SOCKET;
            throw std::runtime_error("wake socket bind :" + std::to_string(readyPort)
                                     + ": " + std::to_string(err));
        }
    }

    void sendWake()
    {
        if (wakeSock == INVALID_SOCKET)
            return;
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(wakePort);
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        char byte = 'W';
        sendto(wakeSock, &byte, 1, 0, reinterpret_cast<sockaddr*>(&addr), sizeof addr);
        lastWake = std::chrono::steady_clock::now();
    }

    ~Impl()
    {
        closeLocked();
        if (wakeSock != INVALID_SOCKET)
            closesocket(wakeSock);
        if (sh)
            UnmapViewOfFile(sh);
        if (mapping)
            CloseHandle(mapping);
        if (poll && !shmPath.empty())
            DeleteFileA(shmPath.c_str());
    }

    bool childDead()
    {
        if (!process) return true;
        if (WaitForSingleObject(process, 0) == WAIT_OBJECT_0) {
            guestDiedFlag = true;
            return true;
        }
        return false;
    }

    void closeLocked()
    {
        if (opened) {
            command(BRIDGE_CMD_CLOSE, 1000);
            opened = false;
        }
        if (process) {
            if (WaitForSingleObject(process, 1000) == WAIT_TIMEOUT) {
                /* TerminateProcess is asynchronous: wait for the exit
                 * before the destructor deletes the backing file, or the
                 * delete fails while the child still maps it. */
                TerminateProcess(process, 1);
                WaitForSingleObject(process, INFINITE);
            }
            CloseHandle(process);
            process = nullptr;
        }
    }

    /* One command round trip; the caller holds the lock and has
     * already written the command's arguments into the shared block.
     * Returns false when the bridge process died. */
    bool commandRaw(uint32_t cmd, int timeoutMs = 5000)
    {
        sh->command = cmd;
        uint32_t req = ++nextRequest;
        __atomic_store_n(&sh->request, req, __ATOMIC_RELEASE);
        sendWake();
        /* No futexes cross the VM boundary: spin on the reply word,
         * yielding the core periodically; the deadline bounds the spin. */
        const auto deadline = std::chrono::steady_clock::now()
                            + std::chrono::milliseconds(timeoutMs);
        for (uint64_t spins = 0;; spins++) {
            if (__atomic_load_n(&sh->reply, __ATOMIC_ACQUIRE) == req)
                return true;
            if (childDead()) {
                opened = false;
                return false;
            }
            if ((spins & 0xFFF) == 0) {
                if (std::chrono::steady_clock::now() >= deadline)
                    break;
                /* Re-send the wake: covers a datagram lost while qemu
                 * or the guest driver were not listening yet. */
                if (wakeSock != INVALID_SOCKET && std::chrono::steady_clock::now() - lastWake
                    >= std::chrono::milliseconds(10))
                    sendWake();
                SwitchToThread();
            }
        }
        /* Timed out: the child may still be executing the command and
         * would corrupt the shared block when the next command reuses
         * it. Kill the child; the instance is dead from here on. */
        if (process) {
            TerminateProcess(process, 1);
            WaitForSingleObject(process, INFINITE);
        }
        opened = false;
        return false;
    }

    /* One command round trip plus the harvest of deferred guest -> host
     * request bits (published by the guest with the reply). */
    bool command(uint32_t cmd, int timeoutMs = 5000)
    {
        if (!commandRaw(cmd, timeoutMs))
            return false;
        uint32_t bits = __atomic_exchange_n(&sh->hostRequests, 0, __ATOMIC_ACQ_REL);
        if (bits)
            pendingRequests |= bits;
        /* Harvest the guest -> host ring published with the
         * reply. The guest rewrites ringCount on every command; the
         * exchange to 0 keeps a stale count from replaying. */
        uint32_t n = __atomic_exchange_n(&sh->ringCount, 0, __ATOMIC_ACQ_REL);
        if (n > BRIDGE_RING_MAX)
            n = BRIDGE_RING_MAX;
        for (uint32_t k = 0; k < n; k++) {
            if (pendingRingCount >= BRIDGE_RING_MAX) {
                /* Overflow: drop and force a values rescan so the host
                 * re-reads live state (and closes open gestures). */
                pendingRequests |= BRIDGE_REQ_PARAMS_RESCAN_VALUES;
                break;
            }
            pendingRing[pendingRingCount++] = sh->ring[k];
        }
        return true;
    }
};
#endif

BridgeInstance::BridgeInstance(const std::string& qemu, const std::string& sysroot,
                               const std::string& bridgeBin, const std::string& shmPath,
                               const std::vector<std::string>& launchCmd,
                               uint64_t ramBase, const std::string& shmAddrFile,
                               uint16_t wakePort, uint16_t readyPort,
                               const std::string& sandboxDir)
    : impl_(new Impl(qemu, sysroot, bridgeBin, shmPath, launchCmd, ramBase, shmAddrFile,
                     wakePort, readyPort, sandboxDir))
{
}

uint16_t BridgeInstance::pickUdpPort()
{
#ifdef _WIN32
    static std::once_flag wsaOnce;
    std::call_once(wsaOnce, [] {
        WSADATA wsa;
        WSAStartup(MAKEWORD(2, 2), &wsa);
    });
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET)
        return 0;
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0; /* ephemeral */
    uint16_t port = 0;
    if (bind(s, reinterpret_cast<sockaddr*>(&addr), sizeof addr) == 0) {
        int len = sizeof addr; /* Winsock uses int, POSIX socklen_t */
        if (getsockname(s, reinterpret_cast<sockaddr*>(&addr), &len) == 0)
            port = ntohs(addr.sin_port);
    }
    closesocket(s);
    return port;
#else
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0)
        return 0;
    fcntl(s, F_SETFD, FD_CLOEXEC);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0; /* ephemeral */
    uint16_t port = 0;
    if (bind(s, reinterpret_cast<sockaddr*>(&addr), sizeof addr) == 0) {
        socklen_t len = sizeof addr;
        if (getsockname(s, reinterpret_cast<sockaddr*>(&addr), &len) == 0)
            port = ntohs(addr.sin_port);
    }
    ::close(s);
    return port;
#endif
}

BridgeInstance::~BridgeInstance() = default;

bool BridgeInstance::guestDied() const
{
    return impl_->guestDiedFlag;
}

bool BridgeInstance::guestReady() const
{
    /* Written once by the guest after its magic check; a launch-time
     * death leaves the word zero (the host memset the block). No lock:
     * the word is written once at guest startup and read here after a
     * death observation, when no guest writer exists anymore. */
    return impl_->sh
        && __atomic_load_n(&impl_->sh->i7, __ATOMIC_ACQUIRE) == BRIDGE_GUEST_READY;
}

bool BridgeInstance::isOpen() const
{
    std::lock_guard<std::mutex> g(impl_->lock);
    return impl_->opened;
}

bool BridgeInstance::open(const std::string& pluginPath, BridgeInfo& out)
{
    std::lock_guard<std::mutex> g(impl_->lock);
    Impl& im = *impl_;
    if (im.opened || pluginPath.size() >= BRIDGE_MAX_TEXT)
        return false;
    memset(im.sh->text, 0, BRIDGE_MAX_TEXT);
    memcpy(im.sh->text, pluginPath.c_str(), pluginPath.size());
    /* A system VM needs seconds to boot before the guest bridge first
     * polls the block; the first command waits accordingly. */
    if (!im.command(BRIDGE_CMD_OPEN, im.vmMode ? 120000 : 5000) || im.sh->result != 0)
        return false;
    im.info.numParams = im.sh->i0;
    im.info.numInputs = im.sh->i1;
    im.info.numOutputs = im.sh->i2;
    im.info.uniqueId = im.sh->i3;
    im.info.numPrograms = im.sh->i4;
    im.info.initialDelay = im.sh->i5;
    im.info.format = im.sh->i6;
    /* OPEN's u0 carries the effect flags in VST2 mode; CLAP mode
     * leaves u0 alone (it is the CLAP_PARAM_INFO cookie there). */
    im.info.flags = im.info.format == BRIDGE_FORMAT_VST2
        ? (uint32_t)im.sh->u0 : 0;
    im.info.name = im.sh->text;
    im.opened = true;
    out = im.info;
    return true;
}

bool BridgeInstance::setRateAndBlock(float sampleRate, int32_t maxBlockSize)
{
    std::lock_guard<std::mutex> g(impl_->lock);
    Impl& im = *impl_;
    if (!im.opened) return false;
    im.sh->f0 = sampleRate;
    im.sh->i0 = maxBlockSize;
    return im.command(BRIDGE_CMD_SET_RATE_BLOCK);
}

bool BridgeInstance::setMains(bool on)
{
    std::lock_guard<std::mutex> g(impl_->lock);
    Impl& im = *impl_;
    if (!im.opened) return false;
    im.sh->i0 = on ? 1 : 0;
    return im.command(BRIDGE_CMD_MAINS);
}

namespace {
/* Shared body of process()/processClap(): copies the audio and events
 * into the block, runs the PROCESS command, copies the outputs back.
 * clapEvents selects the event carrier (BridgeClapEvent slots vs
 * 4-byte MIDI messages). */
template <typename Impl>
void processInto(Impl& im, const float* const* inputs, float* const* outputs, int32_t frames,
                 const void* events, int32_t numEvents, bool clapEvents,
                 bool playing, double ppqPos, bool ppqValid, double tempo,
                 double songSeconds, const TimeInfo* ti)
{
    const int32_t nich = im.info.numInputs < BRIDGE_MAX_CHANNELS ? im.info.numInputs : BRIDGE_MAX_CHANNELS;
    const int32_t noch = im.info.numOutputs < BRIDGE_MAX_CHANNELS ? im.info.numOutputs : BRIDGE_MAX_CHANNELS;
    if (frames <= 0 || frames > BRIDGE_MAX_FRAMES)
        return;
    if (!im.opened) {
        /* Dead bridge: leave silence, not the host's stale buffer content. */
        for (int32_t c = 0; c < noch; c++)
            if (outputs && outputs[c])
                memset(outputs[c], 0, sizeof(float) * (size_t)frames);
        return;
    }
    for (int32_t c = 0; c < nich; c++) {
        if (inputs && inputs[c])
            memcpy(im.sh->inputs[c], inputs[c], sizeof(float) * (size_t)frames);
        else
            memset(im.sh->inputs[c], 0, sizeof(float) * (size_t)frames);
    }
    /* Zero the outputs so a silent plug-in leaves silence, not stale audio. */
    for (int32_t c = 0; c < noch; c++)
        memset(im.sh->outputs[c], 0, sizeof(float) * (size_t)frames);
    int32_t n = numEvents < BRIDGE_MAX_EVENTS ? numEvents : BRIDGE_MAX_EVENTS;
    if (clapEvents) {
        const BridgeClapEvent* ev = static_cast<const BridgeClapEvent*>(events);
        for (int32_t k = 0; k < n; k++)
            memcpy(static_cast<void*>(&im.sh->clapEvents[k]), ev + k, sizeof(BridgeClapEvent));
    } else {
        const MidiEvent* ev = static_cast<const MidiEvent*>(events);
        for (int32_t k = 0; k < n; k++) {
            im.sh->events[k].deltaFrames = ev[k].deltaFrames;
            memcpy(im.sh->events[k].data, ev[k].data, 4);
        }
    }
    im.sh->frames = (uint32_t)frames;
    im.sh->numEvents = (uint32_t)n;
    im.sh->i1 = playing ? 1 : 0;
    im.sh->d0 = ppqPos;
    im.sh->i3 = ppqValid ? 1 : 0;
    im.sh->d1 = tempo;
    /* NaN songSeconds = no seconds timeline; negative values are valid
     * positions and must reach the plug-in. */
    im.sh->i2 = std::isnan(songSeconds) ? 0 : 1;
    im.sh->d2 = std::isnan(songSeconds) ? 0.0 : songSeconds;
    /* Direct time-info fields; absent keeps the v2 behavior exactly
     * (i8 = 0). The guest reads them in audioMasterGetTime. */
    uint32_t tiFlags = 0;
    if (ti) {
        if (ti->samplePosDirect) {
            im.sh->d3 = ti->samplePos;
            tiFlags |= BRIDGE_TI_SAMPLEPOS_DIRECT;
        }
        if (ti->barStartValid) {
            im.sh->d4 = ti->barStartBeats;
            tiFlags |= BRIDGE_TI_BARS_VALID;
        }
        if (ti->tsigNum && ti->tsigDenom) {
            im.sh->i9 = (int32_t)((uint32_t)ti->tsigNum | ((uint32_t)ti->tsigDenom << 16));
            tiFlags |= BRIDGE_TI_TIMESIG_VALID;
        }
    }
    im.sh->i8 = (int32_t)tiFlags;
    if (!im.command(BRIDGE_CMD_PROCESS, 2000)) {
        /* Timeout (command() killed the child) or death: silence this
         * block; the instance is dead. */
        im.opened = false;
        for (int32_t c = 0; c < noch; c++)
            if (outputs && outputs[c])
                memset(outputs[c], 0, sizeof(float) * (size_t)frames);
        return;
    }
    for (int32_t c = 0; c < noch; c++)
        if (outputs && outputs[c])
            memcpy(outputs[c], im.sh->outputs[c], sizeof(float) * (size_t)frames);
}
} // namespace

void BridgeInstance::process(const float* const* inputs, float* const* outputs, int32_t frames,
                             const MidiEvent* events, int32_t numEvents,
                             bool playing, double ppqPos, bool ppqValid, double tempo,
                             double songSeconds, const TimeInfo* ti)
{
    std::lock_guard<std::mutex> g(impl_->lock);
    processInto(*impl_, inputs, outputs, frames, events, numEvents, false,
                playing, ppqPos, ppqValid, tempo, songSeconds, ti);
}

void BridgeInstance::processClap(const float* const* inputs, float* const* outputs, int32_t frames,
                                 const BridgeClapEvent* events, int32_t numEvents,
                                 bool playing, double ppqPos, bool ppqValid, double tempo,
                                 double songSeconds)
{
    std::lock_guard<std::mutex> g(impl_->lock);
    processInto(*impl_, inputs, outputs, frames, events, numEvents, true,
                playing, ppqPos, ppqValid, tempo, songSeconds, nullptr);
}

float BridgeInstance::getParam(int32_t index)
{
    std::lock_guard<std::mutex> g(impl_->lock);
    Impl& im = *impl_;
    if (!im.opened) return 0.0f;
    im.sh->i0 = index;
    if (!im.command(BRIDGE_CMD_GET_PARAM) || im.sh->result != 0)
        return 0.0f;
    return im.sh->f0;
}

bool BridgeInstance::setParam(int32_t index, float value)
{
    std::lock_guard<std::mutex> g(impl_->lock);
    Impl& im = *impl_;
    if (!im.opened) return false;
    im.sh->i0 = index;
    im.sh->f0 = value;
    return im.command(BRIDGE_CMD_SET_PARAM);
}

std::string BridgeInstance::paramText(int32_t index, int which)
{
    std::lock_guard<std::mutex> g(impl_->lock);
    Impl& im = *impl_;
    if (!im.opened) return {};
    static const uint32_t cmds[3] = { BRIDGE_CMD_PARAM_NAME, BRIDGE_CMD_PARAM_LABEL, BRIDGE_CMD_PARAM_DISPLAY };
    im.sh->i0 = index;
    if (!im.command(cmds[which >= 0 && which <= 2 ? which : 0]) || im.sh->result != 0)
        return {};
    return im.sh->text;
}

int BridgeInstance::getState(std::vector<uint8_t>& out, int32_t chunkIndex)
{
    std::lock_guard<std::mutex> g(impl_->lock);
    Impl& im = *impl_;
    if (!im.opened) return -1;
    /* Write i0 explicitly -- leaving it stale would select
     * whatever a previous command left there (the guest honors it
     * since v3). */
    im.sh->i0 = chunkIndex;
    if (!im.command(BRIDGE_CMD_GET_STATE))
        return -1;
    if (im.sh->result == -1)
        return 1; /* no chunk */
    if (im.sh->result != 0)
        return -1; /* oversized chunk or other failure */
    out.assign(im.sh->data, im.sh->data + im.sh->dataSize);
    return 0;
}

bool BridgeInstance::setState(const uint8_t* data, size_t size, int32_t chunkIndex)
{
    std::lock_guard<std::mutex> g(impl_->lock);
    Impl& im = *impl_;
    if (!im.opened || size > BRIDGE_MAX_DATA)
        return false;
    memcpy(im.sh->data, data, size);
    im.sh->dataSize = (uint32_t)size;
    im.sh->i0 = chunkIndex;
    return im.command(BRIDGE_CMD_SET_STATE) && im.sh->result == 0;
}

std::string BridgeInstance::programName(int32_t index)
{
    std::lock_guard<std::mutex> g(impl_->lock);
    Impl& im = *impl_;
    if (!im.opened) return {};
    im.sh->i0 = index;
    if (!im.command(BRIDGE_CMD_PROGRAM_NAME) || im.sh->result != 0)
        return {};
    return im.sh->text;
}

bool BridgeInstance::setProgram(int32_t index)
{
    std::lock_guard<std::mutex> g(impl_->lock);
    Impl& im = *impl_;
    if (!im.opened) return false;
    im.sh->i0 = index;
    return im.command(BRIDGE_CMD_SET_PROGRAM);
}

int32_t BridgeInstance::currentProgram()
{
    std::lock_guard<std::mutex> g(impl_->lock);
    Impl& im = *impl_;
    if (!im.opened) return -1;
    if (!im.command(BRIDGE_CMD_GET_PROGRAM))
        return -1;
    return im.sh->result;
}

int32_t BridgeInstance::latency()
{
    std::lock_guard<std::mutex> g(impl_->lock);
    Impl& im = *impl_;
    if (!im.opened) return 0;
    if (!im.command(BRIDGE_CMD_GET_LATENCY))
        return 0;
    return im.sh->result;
}

int32_t BridgeInstance::tailSize()
{
    std::lock_guard<std::mutex> g(impl_->lock);
    Impl& im = *impl_;
    if (!im.opened) return 0;
    if (!im.command(BRIDGE_CMD_TAIL_SIZE))
        return 0;
    return im.sh->result;
}

/* ---- CLAP guest mode ---- */

int32_t BridgeInstance::clapParamCount()
{
    std::lock_guard<std::mutex> g(impl_->lock);
    Impl& im = *impl_;
    if (!im.opened) return -1;
    if (!im.command(BRIDGE_CMD_CLAP_PARAM_COUNT))
        return -1;
    return im.sh->result;
}

bool BridgeInstance::clapParamInfo(int32_t index, ClapParamInfo& out)
{
    std::lock_guard<std::mutex> g(impl_->lock);
    Impl& im = *impl_;
    if (!im.opened) return false;
    im.sh->i0 = index;
    if (!im.command(BRIDGE_CMD_CLAP_PARAM_INFO) || im.sh->result != 0)
        return false;
    out.id = (uint32_t)im.sh->i1;
    out.flags = (uint32_t)im.sh->i2;
    out.minValue = im.sh->d0;
    out.maxValue = im.sh->d1;
    out.defaultValue = im.sh->d2;
    out.cookie = im.sh->u0;
    out.name = im.sh->text;
    return true;
}

bool BridgeInstance::clapParamGet(uint32_t id, double& outValue)
{
    std::lock_guard<std::mutex> g(impl_->lock);
    Impl& im = *impl_;
    if (!im.opened) return false;
    im.sh->i0 = (int32_t)id;
    if (!im.command(BRIDGE_CMD_CLAP_PARAM_GET) || im.sh->result != 0)
        return false;
    outValue = im.sh->d0;
    return true;
}

bool BridgeInstance::clapParamSet(uint32_t id, double value)
{
    std::lock_guard<std::mutex> g(impl_->lock);
    Impl& im = *impl_;
    if (!im.opened) return false;
    im.sh->i0 = (int32_t)id;
    im.sh->d0 = value;
    return im.command(BRIDGE_CMD_CLAP_PARAM_SET) && im.sh->result == 0;
}

std::string BridgeInstance::clapParamValueToText(uint32_t id, double value)
{
    std::lock_guard<std::mutex> g(impl_->lock);
    Impl& im = *impl_;
    if (!im.opened) return {};
    im.sh->i0 = (int32_t)id;
    im.sh->d0 = value;
    if (!im.command(BRIDGE_CMD_CLAP_PARAM_VALUE_TO_TEXT) || im.sh->result != 0)
        return {};
    return im.sh->text;
}

bool BridgeInstance::clapParamTextToValue(uint32_t id, const std::string& text, double& outValue)
{
    std::lock_guard<std::mutex> g(impl_->lock);
    Impl& im = *impl_;
    if (!im.opened || text.size() >= BRIDGE_MAX_TEXT) return false;
    memset(im.sh->text, 0, BRIDGE_MAX_TEXT);
    memcpy(im.sh->text, text.c_str(), text.size());
    im.sh->i0 = (int32_t)id;
    if (!im.command(BRIDGE_CMD_CLAP_PARAM_TEXT_TO_VALUE) || im.sh->result != 0)
        return false;
    outValue = im.sh->d0;
    return true;
}

bool BridgeInstance::activate(double sampleRate, int32_t minFrames, int32_t maxFrames)
{
    std::lock_guard<std::mutex> g(impl_->lock);
    Impl& im = *impl_;
    if (!im.opened) return false;
    im.sh->f0 = (float)sampleRate;
    im.sh->i0 = minFrames;
    im.sh->i1 = maxFrames;
    return im.command(BRIDGE_CMD_ACTIVATE) && im.sh->result == 0;
}

bool BridgeInstance::deactivate()
{
    std::lock_guard<std::mutex> g(impl_->lock);
    Impl& im = *impl_;
    if (!im.opened) return false;
    return im.command(BRIDGE_CMD_DEACTIVATE) && im.sh->result == 0;
}

bool BridgeInstance::startProcess()
{
    std::lock_guard<std::mutex> g(impl_->lock);
    Impl& im = *impl_;
    if (!im.opened) return false;
    return im.command(BRIDGE_CMD_START_PROCESS) && im.sh->result == 0;
}

bool BridgeInstance::stopProcess()
{
    std::lock_guard<std::mutex> g(impl_->lock);
    Impl& im = *impl_;
    if (!im.opened) return false;
    return im.command(BRIDGE_CMD_STOP_PROCESS) && im.sh->result == 0;
}

bool BridgeInstance::reset()
{
    std::lock_guard<std::mutex> g(impl_->lock);
    Impl& im = *impl_;
    if (!im.opened) return false;
    return im.command(BRIDGE_CMD_RESET) && im.sh->result == 0;
}

int32_t BridgeInstance::notePortCount(bool isInput)
{
    std::lock_guard<std::mutex> g(impl_->lock);
    Impl& im = *impl_;
    if (!im.opened) return -1;
    im.sh->i0 = isInput ? 1 : 0;
    if (!im.command(BRIDGE_CMD_NOTE_PORT_COUNT))
        return -1;
    return im.sh->result;
}

bool BridgeInstance::notePortInfo(int32_t index, bool isInput, NotePortInfo& out)
{
    std::lock_guard<std::mutex> g(impl_->lock);
    Impl& im = *impl_;
    if (!im.opened) return false;
    im.sh->i0 = index;
    im.sh->i1 = isInput ? 1 : 0;
    if (!im.command(BRIDGE_CMD_NOTE_PORT_INFO) || im.sh->result != 0)
        return false;
    out.id = (uint32_t)im.sh->i2;
    out.supportedDialects = (uint32_t)im.sh->i3;
    out.preferredDialect = (uint32_t)im.sh->i4;
    out.name = im.sh->text;
    return true;
}

std::string BridgeInstance::pluginId()
{
    std::lock_guard<std::mutex> g(impl_->lock);
    Impl& im = *impl_;
    if (!im.opened) return {};
    if (!im.command(BRIDGE_CMD_PLUGIN_ID) || im.sh->result != 0)
        return {};
    return im.sh->text;
}

uint32_t BridgeInstance::takeHostRequests()
{
    std::lock_guard<std::mutex> g(impl_->lock);
    uint32_t bits = impl_->pendingRequests;
    impl_->pendingRequests = 0;
    return bits;
}

uint32_t BridgeInstance::takeRingEntries(BridgeRingEntry* out, uint32_t capacity)
{
    std::lock_guard<std::mutex> g(impl_->lock);
    uint32_t n = impl_->pendingRingCount < capacity ? impl_->pendingRingCount : capacity;
    for (uint32_t k = 0; k < n; k++)
        out[k] = impl_->pendingRing[k];
    /* Entries beyond capacity stay pending (callers pass
     * BRIDGE_RING_MAX, so this never triggers in practice). */
    impl_->pendingRingCount -= n;
    if (impl_->pendingRingCount)
        memmove(impl_->pendingRing, impl_->pendingRing + n,
                impl_->pendingRingCount * sizeof(BridgeRingEntry));
    return n;
}

bool BridgeInstance::protocolMismatch(uint32_t* guestMagic) const
{
    /* Honoured only when the guest died before its ready marker: the
     * marker is written on the bad-magic path, before BRIDGE_GUEST_
     * READY, and i4/i5 are 0 from the host's memset otherwise. */
    if (!guestDied() || guestReady() || !impl_->sh)
        return false;
    if (__atomic_load_n(&impl_->sh->i5, __ATOMIC_ACQUIRE) != (int32_t)BRIDGE_MISMATCH_MARKER)
        return false;
    if (guestMagic)
        *guestMagic = (uint32_t)__atomic_load_n(&impl_->sh->i4, __ATOMIC_ACQUIRE);
    return true;
}

bool BridgeInstance::infoString(int32_t selector, std::string& out)
{
    std::lock_guard<std::mutex> g(impl_->lock);
    Impl& im = *impl_;
    if (!im.opened) return false;
    im.sh->i0 = selector;
    if (!im.command(BRIDGE_CMD_INFO_STRING) || im.sh->result != 0)
        return false;
    out = im.sh->text;
    return true;
}

bool BridgeInstance::infoInt(int32_t selector, int32_t& out)
{
    std::lock_guard<std::mutex> g(impl_->lock);
    Impl& im = *impl_;
    if (!im.opened) return false;
    im.sh->i0 = selector;
    if (!im.command(BRIDGE_CMD_INFO_INT))
        return false;
    out = im.sh->result;
    return true;
}

int32_t BridgeInstance::setParamText(int32_t index, const std::string& text,
                                     float* valueOut, bool nullQuery)
{
    std::lock_guard<std::mutex> g(impl_->lock);
    Impl& im = *impl_;
    if (!im.opened || text.size() >= BRIDGE_MAX_TEXT) return -1;
    memset(im.sh->text, 0, BRIDGE_MAX_TEXT);
    memcpy(im.sh->text, text.c_str(), text.size());
    im.sh->i0 = index;
    im.sh->i1 = nullQuery ? 1 : 0;
    if (!im.command(BRIDGE_CMD_SET_PARAM_TEXT))
        return -1;
    if (valueOut)
        *valueOut = im.sh->f0;
    return im.sh->result;
}

int32_t BridgeInstance::setProgramName(const std::string& name)
{
    std::lock_guard<std::mutex> g(impl_->lock);
    Impl& im = *impl_;
    if (!im.opened || name.size() >= BRIDGE_MAX_TEXT) return -1;
    memset(im.sh->text, 0, BRIDGE_MAX_TEXT);
    memcpy(im.sh->text, name.c_str(), name.size());
    if (!im.command(BRIDGE_CMD_SET_PROGRAM_NAME))
        return -1;
    return im.sh->result;
}

std::string BridgeInstance::probeParamText(int32_t index, float value, float* actualOut)
{
    std::lock_guard<std::mutex> g(impl_->lock);
    Impl& im = *impl_;
    if (!im.opened) return {};
    im.sh->i0 = index;
    im.sh->f0 = value;
    if (!im.command(BRIDGE_CMD_PROBE_TEXT) || im.sh->result != 0)
        return {};
    if (actualOut)
        *actualOut = im.sh->f1;
    return im.sh->text;
}

int32_t BridgeInstance::probeParamParse(int32_t index, const std::string& text,
                                        float* parsedOut, std::string* displayOut)
{
    std::lock_guard<std::mutex> g(impl_->lock);
    Impl& im = *impl_;
    if (!im.opened || text.size() >= BRIDGE_MAX_TEXT) return 0;
    memset(im.sh->text, 0, BRIDGE_MAX_TEXT);
    memcpy(im.sh->text, text.c_str(), text.size());
    im.sh->i0 = index;
    if (!im.command(BRIDGE_CMD_PROBE_PARSE))
        return 0;
    if (parsedOut)
        *parsedOut = im.sh->f1;
    if (displayOut)
        *displayOut = im.sh->text;
    return im.sh->result;
}

void BridgeInstance::close()
{
    std::lock_guard<std::mutex> g(impl_->lock);
    impl_->closeLocked();
}

} // namespace cab
