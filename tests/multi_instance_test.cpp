/* SPDX-License-Identifier: LGPL-3.0-or-later
 * clap-arm64-bridge -- run aarch64 VST2 and CLAP plug-ins on a foreign-arch host.
 *
 * Phase 0 measurement host: loads the built front-end .clap once and
 * creates N plug-in instances in THIS process (the way a DAW does),
 * timing each create+init (bridge/VM boot) and reporting memory and
 * idle CPU while all instances stay alive. Linux only (/proc metrics).
 * Usage:
 *
 *   multi_instance_test PLUGIN.clap N [IDLE_SECONDS]
 *
 * The bridged plug-in is configured through the same CAB_* environment
 * variables a DAW session would use (CAB_PLUGIN, CAB_QEMU, CAB_SYSROOT,
 * CAB_BRIDGE; CAB_RUNTIME selects the system-VM transport on the
 * platforms whose front-end has one). Driven by tests/measure-cost.sh.
 * Output lines:
 *   init <i> <ms> ok|FAIL     per-instance create+init wall time
 *   summary n=<N> init_total_ms=<ms> host_rss_kb=<k> children=<k>
 *           children_rss_kb=<k> idle_cpu_pct=<p> */
#include <clap/clap.h>
#include <clap/factory/plugin-factory.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <dlfcn.h>
#include <string>
#include <vector>
#include <unistd.h>

static const void* CLAP_ABI hostGetExtension(const clap_host*, const char*)
{
    return nullptr;
}
static void CLAP_ABI hostRequestRestart(const clap_host*) {}
static void CLAP_ABI hostRequestProcess(const clap_host*) {}
static void CLAP_ABI hostRequestCallback(const clap_host*) {}

/* VmRSS of one process, KiB; -1 when unreadable. */
static long rssKB(pid_t pid)
{
    char path[64];
    snprintf(path, sizeof path, "/proc/%d/status", (int)pid);
    FILE* f = fopen(path, "r");
    if (!f)
        return -1;
    char line[256];
    long kb = -1;
    while (fgets(line, sizeof line, f)) {
        if (sscanf(line, "VmRSS: %ld kB", &kb) == 1)
            break;
    }
    fclose(f);
    return kb;
}

/* utime+stime ticks of one process; -1 when unreadable. The comm field
 * can contain spaces and parens, so fields are parsed after the last
 * ')'. */
static long cpuTicks(pid_t pid)
{
    char path[64];
    snprintf(path, sizeof path, "/proc/%d/stat", (int)pid);
    FILE* f = fopen(path, "r");
    if (!f)
        return -1;
    char buf[512];
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    if (n == 0)
        return -1;
    buf[n] = '\0';
    char* rp = strrchr(buf, ')');
    if (!rp)
        return -1;
    /* After ") ": state(3) ppid(4) ... utime(14) stime(15). Skip 11
     * fields to reach utime. */
    char* p = rp + 2;
    for (int field = 3; field < 14 && p; field++) {
        p = strchr(p, ' ');
        if (p)
            p++;
    }
    if (!p)
        return -1;
    long utime = 0, stime = 0;
    if (sscanf(p, "%ld %ld", &utime, &stime) != 2)
        return -1;
    return utime + stime;
}

/* Direct children of this process: pids vector. */
static std::vector<pid_t> childrenOf(pid_t ppid)
{
    std::vector<pid_t> out;
    DIR* d = opendir("/proc");
    if (!d)
        return out;
    struct dirent* de;
    while ((de = readdir(d))) {
        if (de->d_name[0] < '0' || de->d_name[0] > '9')
            continue;
        pid_t pid = (pid_t)atol(de->d_name);
        char path[64];
        snprintf(path, sizeof path, "/proc/%d/stat", (int)pid);
        FILE* f = fopen(path, "r");
        if (!f)
            continue;
        char buf[512];
        size_t n = fread(buf, 1, sizeof buf - 1, f);
        fclose(f);
        if (n == 0)
            continue;
        buf[n] = '\0';
        char* rp = strrchr(buf, ')');
        if (!rp)
            continue;
        long parent = 0;
        if (sscanf(rp + 2, "%*c %ld", &parent) == 1 && parent == (long)ppid)
            out.push_back(pid);
    }
    closedir(d);
    return out;
}

int main(int argc, char** argv)
{
    if (argc < 3) {
        fprintf(stderr, "usage: multi_instance_test PLUGIN.clap N [IDLE_SECONDS]\n");
        return 2;
    }
    const int n = atoi(argv[2]);
    const int idleSec = argc > 3 ? atoi(argv[3]) : 2;
    if (n < 1 || n > 256) {
        fprintf(stderr, "N must be 1..256\n");
        return 2;
    }
    void* lib = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (!lib) {
        fprintf(stderr, "dlopen: %s\n", dlerror());
        return 1;
    }
    const clap_plugin_entry* entry = (const clap_plugin_entry*)dlsym(lib, "clap_entry");
    if (!entry || !entry->init(argv[1])) {
        fprintf(stderr, "no clap_entry or init failed\n");
        return 1;
    }
    const clap_plugin_factory* factory =
        (const clap_plugin_factory*)entry->get_factory(CLAP_PLUGIN_FACTORY_ID);
    if (!factory || factory->get_plugin_count(factory) != 1) {
        fprintf(stderr, "no plugin factory\n");
        return 1;
    }
    const clap_plugin_descriptor* desc = factory->get_plugin_descriptor(factory, 0);
    clap_host host = {
        CLAP_VERSION, nullptr,
        "multi-instance-test", "clap-arm64-bridge", "", "0.1",
        hostGetExtension, hostRequestRestart, hostRequestProcess, hostRequestCallback
    };

    std::vector<const clap_plugin*> plugins;
    long long totalMs = 0;
    int failed = 0;
    for (int i = 0; i < n; i++) {
        const auto t0 = std::chrono::steady_clock::now();
        const clap_plugin* p = factory->create_plugin(factory, &host, desc->id);
        bool ok = p && p->init(p);
        const auto t1 = std::chrono::steady_clock::now();
        long long ms = (long long)std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count();
        totalMs += ms;
        printf("init %d %lld %s\n", i, ms, ok ? "ok" : "FAIL");
        fflush(stdout);
        if (!ok) {
            failed++;
            if (p)
                p->destroy(p);
            continue;
        }
        plugins.push_back(p);
    }

    const pid_t self = getpid();
    long hostRSS = rssKB(self);
    std::vector<pid_t> kids = childrenOf(self);
    long kidsRSS = 0;
    for (pid_t k : kids) {
        long kb = rssKB(k);
        if (kb > 0)
            kidsRSS += kb;
    }

    /* Idle CPU over IDLE_SECONDS with all instances alive (no audio
     * running): host process plus its bridge children, re-read by pid
     * after the sleep (ticks never decrease for a live pid). */
    long ticks0 = cpuTicks(self);
    std::vector<long> kidTicks0;
    for (pid_t k : kids)
        kidTicks0.push_back(cpuTicks(k));
    sleep((unsigned)idleSec);
    long ticks1 = cpuTicks(self);
    long delta = (ticks1 >= 0 && ticks0 >= 0) ? ticks1 - ticks0 : 0;
    for (size_t i = 0; i < kids.size(); i++) {
        if (kidTicks0[i] < 0)
            continue;
        long t1 = cpuTicks(kids[i]);
        if (t1 >= 0 && t1 >= kidTicks0[i])
            delta += t1 - kidTicks0[i];
    }
    const long hz = sysconf(_SC_CLK_TCK);
    double cpuPct = (hz > 0 && idleSec > 0) ? 100.0 * (double)delta / ((double)hz * idleSec) : -1.0;

    printf("summary n=%d init_total_ms=%lld host_rss_kb=%ld children=%zu "
           "children_rss_kb=%ld idle_cpu_pct=%.1f failed=%d\n",
           n, totalMs, hostRSS, kids.size(), kidsRSS, cpuPct, failed);

    for (const clap_plugin* p : plugins)
        p->destroy(p);
    entry->deinit();
    dlclose(lib);
    return failed ? 1 : 0;
}
