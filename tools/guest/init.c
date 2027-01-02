/* SPDX-License-Identifier: LGPL-3.0-or-later
 * Minimal init for the clap-arm64-bridge aarch64 guest image.
 *
 * Mounts proc/sysfs, then runs /bridge_aarch64 --map <block> with the
 * console forwarded and powers the machine off when the bridge exits.
 *
 * The shared block comes from one of two transports, chosen by the
 * kernel command line:
 *   - default: the ivshmem-plain PCI device (vendor 0x1af4, device
 *     0x1110); its BAR2 (resource2) is mapped from sysfs.
 *   - cab_shm: RAM-backed shared memory for hosts whose qemu has no
 *     ivshmem (macOS). The whole guest RAM is a host-visible backing
 *     file; cab_shm.ko carves the block out of that RAM and maps it as
 *     /dev/cab_shm. init reads the block's physical address from the
 *     device, hands it to the host through the rw "cabctl" 9p share
 *     (/cabctl/addr), waits for the host to publish the bridge magic
 *     in the block, then execs the bridge. See tools/guest/cab_shm.c.
 *
 * Build (static, aarch64):
 *   aarch64-linux-gnu-gcc -static -O2 -Wall -Iinclude -o init init.c
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/reboot.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/mman.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "bridge_protocol.h" /* BRIDGE_MAGIC */

#define IVSHMEM_VENDOR 0x1af4ul
#define IVSHMEM_DEVICE 0x1110ul

/* Load one module from the initramfs (no modprobe in the guest). */
static void load_module(const char *path)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        printf("init: open %s: %s\n", path, strerror(errno));
        return;
    }
    if (syscall(SYS_finit_module, fd, "", 0) < 0)
        printf("init: finit_module %s: %s\n", path, strerror(errno));
    close(fd);
}

/* Host plug-in share: the front-end passes -virtfs ...,mount_tag=plugins,
 * so the guest mounts it at /plugins and the bridge opens plug-ins from
 * there. Optional: without the share the guest still runs the plug-in
 * baked into the initramfs (the test fixture); installed plug-ins need
 * it. Module order follows the depends of the Debian kernel build. */
static void setup_9p(void)
{
    static const char *mods[] = {
        "/lib/modules/netfs.ko",
        "/lib/modules/fscache.ko",
        "/lib/modules/9pnet.ko",
        "/lib/modules/9p.ko",
        "/lib/modules/virtio_pci_legacy_dev.ko",
        "/lib/modules/virtio_pci_modern_dev.ko",
        "/lib/modules/virtio_pci.ko",
        "/lib/modules/9pnet_virtio.ko",
        /* Serial wake channel (host->guest command wake): the host
         * writes wake bytes to the virtconsole chardev; the bridge
         * blocks on read(/dev/hvc0) instead of spinning. */
        "/lib/modules/virtio_console.ko",
    };
    for (size_t i = 0; i < sizeof(mods) / sizeof(mods[0]); i++)
        load_module(mods[i]);
    mkdir("/plugins", 0755);
    /* Read-write: the share is the plug-in's own payload directory, so
     * plug-in writes stay inside that tree on the host. */
    if (mount("plugins", "/plugins", "9p", 0,
              "trans=virtio,version=9p2000.L,msize=262144") < 0)
        printf("init: WARNING: 9p mount failed: %s (installed plug-ins unavailable)\n",
               strerror(errno));
    else
        printf("init: host plug-in share mounted at /plugins\n");
    /* Control share (RAM-backed transport only): the guest hands the
     * shared block's physical address to the host through it. */
    mkdir("/cabctl", 0755);
    if (mount("cabctl", "/cabctl", "9p", 0,
              "trans=virtio,version=9p2000.L,msize=262144") < 0)
        printf("init: WARNING: cabctl 9p mount failed: %s\n", strerror(errno));
    else
        printf("init: control share mounted at /cabctl\n");
}

static int read_hex(const char *path, unsigned long *out)
{
    char buf[64];
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return -1;
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0)
        return -1;
    buf[n] = '\0';
    *out = strtoul(buf, NULL, 16);
    return 0;
}

/* True when the kernel command line carries the cab_shm token
 * (RAM-backed transport). */
static int cmdline_has_shm(void)
{
    char buf[4096];
    int fd = open("/proc/cmdline", O_RDONLY);
    if (fd < 0)
        return 0;
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0)
        return 0;
    buf[n] = '\0';
    /* /proc/cmdline ends with a newline; accept any whitespace (or
     * '=') as the token boundary. */
    char *p = buf;
    while ((p = strstr(p, "cab_shm")) != NULL) {
        char end = p[strlen("cab_shm")];
        if ((p == buf || isspace((unsigned char)p[-1])) &&
            (end == '\0' || end == '=' || isspace((unsigned char)end)))
            return 1;
        p += strlen("cab_shm");
    }
    return 0;
}

/* Read a small text file (sysfs attribute) into buf; -1 on failure. */
static int read_text(const char *path, char *buf, size_t size)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return -1;
    ssize_t n = read(fd, buf, size - 1);
    close(fd);
    if (n <= 0)
        return -1;
    buf[n] = '\0';
    return 0;
}

static int run_bridge(const char *maparg);

/* RAM-backed transport: load cab_shm.ko, hand the block's physical
 * address to the host through the cabctl share, wait for the host to
 * publish the bridge magic, then run the bridge on /dev/cab_shm.
 * Returns the bridge's exit code, or 127 on failure. */
static int run_ram_backed(void)
{
    char buf[64];

    load_module("/lib/modules/cab_shm.ko");
    if (read_text("/sys/module/cab_shm/parameters/size", buf, sizeof(buf)) < 0) {
        printf("init: FATAL: cab_shm module not loaded (no size attribute)\n");
        return 127;
    }
    unsigned long region = strtoul(buf, NULL, 0);

    int fd = open("/dev/cab_shm", O_RDWR);
    if (fd < 0) {
        printf("init: FATAL: open /dev/cab_shm: %s\n", strerror(errno));
        return 127;
    }
    ssize_t n = read(fd, buf, sizeof(buf) - 1); /* the phys address */
    if (n <= 0) {
        printf("init: FATAL: read /dev/cab_shm: %s\n", strerror(errno));
        close(fd);
        return 127;
    }
    buf[n] = '\0';
    printf("init: cab_shm block: %lu bytes at phys %s", region, buf);

    /* Hand the address to the host; rename so the host never reads a
     * partial write. */
    int cfd = open("/cabctl/addr.tmp", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (cfd < 0 || write(cfd, buf, n) != n || close(cfd) < 0 ||
        rename("/cabctl/addr.tmp", "/cabctl/addr") < 0) {
        printf("init: FATAL: handing the block address to the host: %s\n",
               strerror(errno));
        close(fd);
        return 127;
    }

    void *map = mmap(NULL, region, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (map == MAP_FAILED) {
        printf("init: FATAL: mmap /dev/cab_shm: %s\n", strerror(errno));
        close(fd);
        return 127;
    }
    close(fd);

    /* The host maps the same bytes inside its guest-RAM backing file
     * and publishes the magic; wait for it (acquire: the whole block
     * is memset before the magic store becomes visible). Wait for
     * ANY non-zero magic, then run the bridge anyway -- on a version
     * mismatch bridge_main.c writes the i4/i5 mismatch marker and
     * exits, and init must not return 127 without running it or the
     * host never sees the marker (a foreign non-zero magic is final:
     * the host memsets, then release-stores its own). 0 means "not
     * yet published, keep waiting". */
    int ready = 0;
    for (int i = 0; i < 1200 && !ready; i++) { /* 120 s at 100 ms */
        ready = __atomic_load_n((uint32_t *)map, __ATOMIC_ACQUIRE) != 0;
        if (!ready)
            usleep(100000);
    }
    if (!ready) {
        printf("init: FATAL: host never published the bridge magic\n");
        return 127;
    }
    printf("init: host published magic %08x\n", __atomic_load_n((uint32_t *)map, __ATOMIC_ACQUIRE));
    return run_bridge("/dev/cab_shm");
}

/* Run the bridge against the given --map argument; returns its exit
 * code (or 127 on exec failure). stdin/stdout/stderr are the console.
 * When the virtconsole exists (/dev/hvc0, loaded above), it is passed
 * as the wake tty so the bridge blocks on read instead of polling. */
static int run_bridge(const char *maparg)
{
    const char *wake = access("/dev/hvc0", F_OK) == 0 ? "/dev/hvc0" : NULL;
    printf("init: exec /bridge_aarch64 --map %s%s%s\n", maparg,
           wake ? " wake=" : "", wake ? wake : "");
    fflush(NULL);
    pid_t pid = fork();
    if (pid == 0) {
        setenv("LD_LIBRARY_PATH", "/lib/aarch64-linux-gnu:/lib", 1);
        if (wake)
            execl("/bridge_aarch64", "bridge_aarch64", "--map", maparg,
                  wake, (char *)NULL);
        else
            execl("/bridge_aarch64", "bridge_aarch64", "--map", maparg,
                  (char *)NULL);
        printf("init: FATAL: exec /bridge_aarch64: %s\n", strerror(errno));
        _exit(127);
    }
    if (pid < 0) {
        printf("init: FATAL: fork: %s\n", strerror(errno));
        return 127;
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
        ;
    if (WIFEXITED(status)) {
        printf("init: bridge exited with code %d\n", WEXITSTATUS(status));
        return WEXITSTATUS(status);
    }
    printf("init: bridge exited, wait status 0x%x\n", status);
    return 127;
}

int main(void)
{
    /* No static device nodes in the initramfs: mount devtmpfs and open
     * the console ourselves (the kernel could not open /dev/console
     * before init ran, so fds 0-2 are not set up yet). */
    mkdir("/dev", 0755);
    if (mount("devtmpfs", "/dev", "devtmpfs", MS_NOSUID, "mode=0755") < 0)
        printf("init: mount devtmpfs failed: %s\n", strerror(errno));
    int cfd = open("/dev/console", O_RDWR);
    if (cfd >= 0) {
        dup2(cfd, 0);
        dup2(cfd, 1);
        dup2(cfd, 2);
        if (cfd > 2)
            close(cfd);
    }

    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);

    printf("init: clap-arm64-bridge guest init starting (pid %d)\n", getpid());

    mkdir("/proc", 0755);
    mkdir("/sys", 0755);
    if (mount("proc", "/proc", "proc", 0, NULL) < 0)
        printf("init: mount proc failed: %s\n", strerror(errno));
    if (mount("sysfs", "/sys", "sysfs", 0, NULL) < 0)
        printf("init: mount sysfs failed: %s\n", strerror(errno));

    setup_9p();

    if (cmdline_has_shm()) {
        run_ram_backed();
        goto poweroff;
    }

    /* ivshmem transport: scan PCI devices for the ivshmem-plain device. */
    char resource2[512] = "";
    char addr[256] = "";
    DIR *d = opendir("/sys/bus/pci/devices");
    if (!d) {
        printf("init: FATAL: opendir /sys/bus/pci/devices: %s\n", strerror(errno));
        goto poweroff;
    }
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.')
            continue;
        char p[512];
        unsigned long vendor = 0, device = 0;
        snprintf(p, sizeof(p), "/sys/bus/pci/devices/%s/vendor", de->d_name);
        if (read_hex(p, &vendor) < 0)
            continue;
        snprintf(p, sizeof(p), "/sys/bus/pci/devices/%s/device", de->d_name);
        if (read_hex(p, &device) < 0)
            continue;
        printf("init: pci device %s vendor=0x%04lx device=0x%04lx\n",
               de->d_name, vendor, device);
        if (vendor == IVSHMEM_VENDOR && device == IVSHMEM_DEVICE) {
            snprintf(addr, sizeof(addr), "%s", de->d_name);
            snprintf(resource2, sizeof(resource2),
                     "/sys/bus/pci/devices/%s/resource2", de->d_name);
            break;
        }
    }
    closedir(d);

    if (!resource2[0]) {
        printf("init: FATAL: no ivshmem device (1af4:1110) found\n");
        goto poweroff;
    }
    printf("init: ivshmem device address: %s\n", addr);

    struct stat st;
    if (stat(resource2, &st) < 0) {
        printf("init: FATAL: stat %s: %s\n", resource2, strerror(errno));
        goto poweroff;
    }
    printf("init: resource2 (%s) size: %lld bytes (0x%llx)\n",
           resource2, (long long)st.st_size, (long long)st.st_size);

    /* Dump the PCI resource table (start/end/flags per BAR) so the BAR
     * assignment can be verified from the console log. */
    {
        char p[512];
        snprintf(p, sizeof(p), "/sys/bus/pci/devices/%s/resource", addr);
        int fd = open(p, O_RDONLY);
        if (fd >= 0) {
            char buf[1024];
            ssize_t n = read(fd, buf, sizeof(buf) - 1);
            if (n > 0) {
                buf[n] = '\0';
                printf("init: %s (start end flags per BAR):\n%s", p, buf);
            }
            close(fd);
        }
    }

    /* No kernel driver binds the ivshmem device, so the kernel leaves
     * PCI_COMMAND_MEMORY clear and BAR reads would return 0xff / writes
     * go nowhere. Enable memory decode + bus master through config
     * space before the bridge touches the BAR. */
    {
        char p[512];
        snprintf(p, sizeof(p), "/sys/bus/pci/devices/%s/config", addr);
        int fd = open(p, O_RDWR);
        if (fd < 0) {
            printf("init: FATAL: open %s: %s\n", p, strerror(errno));
            goto poweroff;
        }
        uint16_t cmd = 0, cmd2 = 0;
        if (pread(fd, &cmd, 2, 0x04) == 2)
            printf("init: PCI command register before: 0x%04x\n", cmd);
        cmd |= 0x0006; /* PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER */
        if (pwrite(fd, &cmd, 2, 0x04) != 2)
            printf("init: WARNING: pwrite command register: %s\n",
                   strerror(errno));
        if (pread(fd, &cmd2, 2, 0x04) == 2)
            printf("init: PCI command register after:  0x%04x\n", cmd2);
        close(fd);
    }

    run_bridge(resource2);

poweroff:
    printf("init: powering off\n");
    sync();
    reboot(LINUX_REBOOT_CMD_POWER_OFF);
    printf("init: reboot() returned: %s\n", strerror(errno));
    return 0;
}
