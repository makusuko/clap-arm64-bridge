/* SPDX-License-Identifier: LGPL-3.0-or-later
 * clap-arm64-bridge -- run aarch64 VST2 and CLAP plug-ins on a foreign-arch host.
 *
 * Protocol-mismatch marker test, two phases:
 *
 * Phase 1 (guest side): a shared block carrying a foreign magic must
 * make the guest write its own magic into i4 and
 * BRIDGE_MISMATCH_MARKER into i5 (fixed pre-text offsets) and exit
 * non-zero. The file is truncated to one page: exit status 1 (not
 * SIGBUS) proves the marker was written with only page 0 mapped and
 * nothing past page 0 was touched. A regular file accepts an mmap
 * larger than itself, so the EINVAL ordering this two-step map exists
 * for (a sysfs ivshmem BAR refusing an mmap larger than the BAR) is
 * not reproducible here; that part is verified by inspection.
 *
 * Phase 2 (host side): fake_guest mimics a newer-generation guest
 * (magic 'CAB4'): it finds the host's magic foreign, writes the
 * marker with its own magic and exits 1. BridgeInstance must report
 * the death as a protocol mismatch (dead before ready) with the
 * guest's magic, so openBridge never retries it.
 *
 * Usage: mismatch_test QEMU SYSROOT BRIDGE_BIN FAKE_GUEST_BIN
 *
 * POSIX only (fork/exec + waitpid). */
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "bridge_instance.h"
#include "bridge_protocol.h"

static int failures = 0;

static void check(bool ok, const char* msg)
{
    printf("%s %s\n", ok ? "PASS" : "FAIL", msg);
    if (!ok) failures++;
}

int main(int argc, char** argv)
{
    if (argc < 5) {
        fprintf(stderr, "usage: mismatch_test QEMU SYSROOT BRIDGE_BIN FAKE_GUEST_BIN\n");
        return 2;
    }

    /* ---- phase 1: guest writes the marker on a one-page block ---- */
    char path[] = "/tmp/cab-mismatch-XXXXXX";
    int fd = mkstemp(path);
    if (fd < 0) { perror("mkstemp"); return 1; }
    if (ftruncate(fd, 4096) != 0) { perror("ftruncate"); return 1; }
    /* Foreign magic at offset 0, rest zero (the host's memset state). */
    const uint32_t foreign = 0x58424143u; /* 'CABX' */
    if (pwrite(fd, &foreign, 4, 0) != 4) { perror("pwrite"); return 1; }
    close(fd);

    pid_t pid = fork();
    if (pid == 0) {
        execlp(argv[1], argv[1], "-L", argv[2], argv[3], "--map", path, (char*)nullptr);
        _exit(127);
    }
    int status = 0;
    if (waitpid(pid, &status, 0) < 0) { perror("waitpid"); return 1; }
    check(WIFEXITED(status) && WEXITSTATUS(status) == 1,
          "guest exits 1 on a foreign magic (one-page block, nothing past page 0 touched)");

    int out = open(path, O_RDONLY);
    if (out < 0) { perror("open"); return 1; }
    void* map = mmap(nullptr, 4096, PROT_READ, MAP_SHARED, out, 0);
    if (map == MAP_FAILED) { perror("mmap"); return 1; }
    const BridgeShared* sh = (const BridgeShared*)map;
    check(__atomic_load_n(&sh->i4, __ATOMIC_ACQUIRE) == (int32_t)BRIDGE_MAGIC,
          "marker: i4 holds the guest's own magic");
    check(__atomic_load_n(&sh->i5, __ATOMIC_ACQUIRE) == (int32_t)BRIDGE_MISMATCH_MARKER,
          "marker: i5 holds BRIDGE_MISMATCH_MARKER");
    munmap(map, 4096);
    close(out);
    unlink(path);

    /* ---- phase 2: host detects a foreign-generation guest ---- */
    {
        cab::BridgeInstance bridge(argv[1], argv[2], argv[4], "");
        cab::BridgeInfo info;
        check(!bridge.open("unused", info),
              "host: open fails against a foreign-generation guest");
        uint32_t guestMagic = 0;
        check(bridge.guestDied(), "host: guest death observed");
        check(!bridge.guestReady(), "host: ready word unset (died before ready)");
        check(bridge.protocolMismatch(&guestMagic), "host: protocolMismatch detected");
        check(guestMagic == 0x34414243u, "host: guest magic reported ('CAB4')");
    }

    if (failures) {
        printf("RESULT: %d FAILURES\n", failures);
        return 1;
    }
    printf("RESULT: ALL PASS\n");
    return 0;
}
