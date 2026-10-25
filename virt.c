/*
 * virt.c - is there a hypervisor underneath us?
 *
 * Under virtualization the "CPUs" are vCPUs that the host can preempt or migrate
 * at any moment, and topology, frequency, idle states and even the clock are
 * whatever the guest is shown.  Results from a VM are fine for development and not
 * for the paper, so every run records what was detected.
 *
 * Three independent signals:
 *   x86 CPUID leaf 1, ECX bit 31  set by mainstream hypervisors; leaf 0x40000000 names it
 *   /sys/hypervisor/type          Xen (and s390) guests
 *   systemd-detect-virt --vm      DMI / device-tree / CPUID heuristics, if installed
 *
 * Any positive signal counts, with one exception.  EC2 bare-metal (.metal)
 * instances carry "Amazon EC2" in their DMI tables, which some systemd versions
 * report as "amazon" although no hypervisor is present.  When CPUID says there is
 * no hypervisor, that report is overruled.
 */
#include "ipcbench.h"

#include <ctype.h>
#include <string.h>
#if defined(__x86_64__)
#include <cpuid.h>
#endif

static char cpuid_sig[32], sysfs_type[32], systemd[32], verdict[48];

/* Keep a detector's output usable as one CSV field: [A-Za-z0-9._-] only. */
static void token(char *dst, size_t len, const char *src)
{
    size_t j = 0;

    for (; *src && j + 1 < len; src++)
        if (isalnum((unsigned char)*src) || *src == '.' || *src == '_' || *src == '-')
            dst[j++] = *src;
    dst[j] = '\0';
}

static void probe_cpuid(void)
{
#if defined(__x86_64__)
    unsigned a, b, c, d;
    char sig[13];

    if (!__get_cpuid(1, &a, &b, &c, &d) || !(c & (1u << 31))) {
        snprintf(cpuid_sig, sizeof cpuid_sig, "none");
        return;
    }
    __cpuid(0x40000000, a, b, c, d);
    memcpy(sig, &b, 4);
    memcpy(sig + 4, &c, 4);
    memcpy(sig + 8, &d, 4);
    sig[12] = '\0';
    token(cpuid_sig, sizeof cpuid_sig, sig);
    if (!cpuid_sig[0])
        snprintf(cpuid_sig, sizeof cpuid_sig, "present");
#else
    snprintf(cpuid_sig, sizeof cpuid_sig, "na");    /* no CPUID on this architecture */
#endif
}

static void read_first_line(FILE *f, char *dst, size_t len)
{
    char buf[64] = "";

    if (f && !fgets(buf, sizeof buf, f))
        buf[0] = '\0';
    token(dst, len, buf);
}

static bool found(const char *s)
{
    return strcmp(s, "none") != 0 && strcmp(s, "na") != 0 && strcmp(s, "unavailable") != 0;
}

const char *virt_detect(void)
{
    FILE *f;

    if (verdict[0])
        return verdict;

    probe_cpuid();

    f = fopen("/sys/hypervisor/type", "r");
    read_first_line(f, sysfs_type, sizeof sysfs_type);
    if (f)
        fclose(f);
    if (!sysfs_type[0])
        snprintf(sysfs_type, sizeof sysfs_type, "none");

    f = popen("systemd-detect-virt --vm 2>/dev/null", "r");
    read_first_line(f, systemd, sizeof systemd);
    if (f)
        pclose(f);
    if (!systemd[0])
        snprintf(systemd, sizeof systemd, "unavailable");

    if (found(systemd) && !(strcmp(systemd, "amazon") == 0 && strcmp(cpuid_sig, "none") == 0))
        snprintf(verdict, sizeof verdict, "%s", systemd);
    else if (found(cpuid_sig))
        snprintf(verdict, sizeof verdict, "cpuid-%s", cpuid_sig);
    else if (found(sysfs_type))
        snprintf(verdict, sizeof verdict, "%s", sysfs_type);
    else if (strcmp(cpuid_sig, "none") == 0 || strcmp(systemd, "none") == 0)
        snprintf(verdict, sizeof verdict, "none");
    else
        snprintf(verdict, sizeof verdict, "unknown");
    return verdict;
}

void virt_warn(void)
{
    const char *v = virt_detect();

    if (strcmp(v, "none") == 0)
        return;
    if (strcmp(v, "unknown") == 0) {
        fprintf(stderr, "ipcbench: WARNING: cannot tell whether this is a virtual machine (no CPUID on this\n"
                "ipcbench: architecture, no systemd-detect-virt, no /sys/hypervisor).  Do not report\n"
                "ipcbench: these results until bare metal is confirmed.\n");
        return;
    }
    fprintf(stderr,
            "ipcbench: ######################################################################\n"
            "ipcbench: ##  VIRTUALIZED (%s): RESULTS ARE NOT SUITABLE FOR REPORTING.\n"
            "ipcbench: ##  CPUs are vCPUs the host can preempt or migrate at any time; topology,\n"
            "ipcbench: ##  frequency, idle states and the clock are what the guest is shown.\n"
            "ipcbench: ######################################################################\n", v);
}

void virt_print(FILE *f)
{
    virt_detect();
    fprintf(f, "virtualization %s\ncpuid_hypervisor %s\nsys_hypervisor_type %s\nsystemd_detect_virt %s\n",
            verdict, cpuid_sig, sysfs_type, systemd);
}
