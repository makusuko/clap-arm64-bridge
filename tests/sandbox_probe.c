/* SPDX-License-Identifier: LGPL-3.0-or-later
 * clap-arm64-bridge -- run aarch64 VST2 and CLAP plug-ins on a foreign-arch host.
 *
 * Sandbox probe: exec'd AS the bridge child (passed as the "qemu"
 * binary to test_host), so it runs with the same pre-exec Landlock
 * confinement a real qemu-user bridge child gets. It attempts writes
 * inside and outside the confined tree and reports what the kernel
 * did; tests/sandbox-test.sh checks the report. Env:
 *   CAB_PROBE_INSIDE   directory inside the confined tree
 *   CAB_PROBE_OUTSIDE  directory outside the tree
 *   CAB_PROBE_VICTIM   existing file outside the tree (truncate target)
 * Output lines: PROBE <check>=<OK|DENIED|ALLOWED> */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <unistd.h>
#include <sys/stat.h>

static void report(const char* check, int ok, int err)
{
    printf("PROBE %s=%s%s%s\n", check, ok ? "OK" : "DENIED",
           ok ? "" : " ", ok ? "" : strerror(err));
    fflush(stdout);
}

int main(void)
{
    const char* inside = getenv("CAB_PROBE_INSIDE");
    const char* outside = getenv("CAB_PROBE_OUTSIDE");
    const char* victim = getenv("CAB_PROBE_VICTIM");
    if (!inside || !outside || !victim) {
        fprintf(stderr, "probe: CAB_PROBE_* env missing\n");
        return 2;
    }
    char path[512];

    snprintf(path, sizeof path, "%s/probe-write", inside);
    int fd = open(path, O_WRONLY | O_CREAT, 0644);
    report("inside_write", fd >= 0, errno);
    if (fd >= 0) close(fd);

    snprintf(path, sizeof path, "%s/probe-write", outside);
    fd = open(path, O_WRONLY | O_CREAT, 0644);
    report("outside_write", fd >= 0, errno);
    if (fd >= 0) close(fd);

    int r = truncate(victim, 2);
    report("outside_truncate", r == 0, errno);

    snprintf(path, sizeof path, "%s/probe-link", outside);
    r = symlink("/etc/passwd", path);
    report("outside_symlink", r == 0, errno);

    DIR* d = opendir(outside);
    report("outside_readdir", d != NULL, errno);
    if (d) closedir(d);

    fd = open("/dev/null", O_WRONLY);
    report("devnull_write", fd >= 0, errno);
    if (fd >= 0) close(fd);

    return 0;
}
