/* SPDX-License-Identifier: LGPL-3.0-or-later
 * Minimal init for the clap-arm64-bridge aarch64 guest image.
 *
 * Mounts proc/sysfs, finds the ivshmem-plain PCI device (vendor 0x1af4,
 * device 0x1110), prints its address and the size of BAR2 (resource2),
 * then execs /bridge_aarch64 --map <resource2> with the console
 * forwarded. When the bridge exits, powers the machine off so
 * qemu-system-aarch64 terminates.
 *
 * Build (static, aarch64):
 *   aarch64-linux-gnu-gcc -static -O2 -Wall -o init init.c
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/reboot.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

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
    };
    for (size_t i = 0; i < sizeof(mods) / sizeof(mods[0]); i++)
        load_module(mods[i]);
    mkdir("/plugins", 0755);
    if (mount("plugins", "/plugins", "9p", MS_RDONLY,
              "trans=virtio,version=9p2000.L,msize=262144") < 0)
        printf("init: WARNING: 9p mount failed: %s (installed plug-ins unavailable)\n",
               strerror(errno));
    else
        printf("init: host plug-in share mounted at /plugins\n");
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

    /* Scan PCI devices for the ivshmem-plain device. */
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

    printf("init: exec /bridge_aarch64 --map %s\n", resource2);
    fflush(NULL);
    pid_t pid = fork();
    if (pid == 0) {
        /* stdin/stdout/stderr are already the console: forwarded. */
        setenv("LD_LIBRARY_PATH", "/lib/aarch64-linux-gnu:/lib", 1);
        execl("/bridge_aarch64", "bridge_aarch64", "--map", resource2,
              (char *)NULL);
        printf("init: FATAL: exec /bridge_aarch64: %s\n", strerror(errno));
        _exit(127);
    }
    if (pid < 0) {
        printf("init: FATAL: fork: %s\n", strerror(errno));
        goto poweroff;
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
        ;
    if (WIFEXITED(status))
        printf("init: bridge exited with code %d\n", WEXITSTATUS(status));
    else
        printf("init: bridge exited, wait status 0x%x\n", status);

poweroff:
    printf("init: powering off\n");
    sync();
    reboot(LINUX_REBOOT_CMD_POWER_OFF);
    printf("init: reboot() returned: %s\n", strerror(errno));
    return 0;
}
