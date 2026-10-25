/*
 * topo.c - CPU topology from /sys/devices/system/cpu, and the choice of CPU pairs.
 *
 * Nothing here assumes a CPU numbering scheme.  Two logical CPUs are on the same
 * physical core if and only if each appears in the other's core_cpus_list (formerly
 * thread_siblings_list).  The package comes from physical_package_id.  "Shares the
 * last-level cache" comes from shared_cpu_list of the highest-level cache index.
 *
 * Eligible CPUs are online CPUs in this process's affinity mask or, if the kernel
 * was booted with isolcpus=, the isolated CPUs.  isolcpus removes them from every
 * task's default affinity, so the affinity mask would exclude exactly the CPUs we
 * want.  On Intel hybrid parts eligibility is further limited to P-cores, and
 * where cpu_capacity exists (ARM big.LITTLE) to the biggest cores, so a "cross"
 * pair never mixes core types.
 */
#include "ipcbench.h"

#include <errno.h>
#include <sched.h>
#include <stdlib.h>
#include <string.h>

#define SYSCPU "/sys/devices/system/cpu"

struct cpu {
    bool online, eligible, llc_known;
    int package;
    long capacity;                      /* -1 if not reported */
    cpu_set_t siblings;                 /* logical CPUs on the same physical core, incl. self */
    cpu_set_t llc;                      /* logical CPUs sharing the last-level cache, incl. self */
};

static struct cpu cpus[CPU_SETSIZE];
static int ncpus;                       /* highest online CPU + 1 */
static cpu_set_t online;
static cpu_set_t isolated;              /* isolcpus= */
static cpu_set_t nohz;                  /* nohz_full= */
static char note[256];                  /* how eligibility was decided */

static int read_str(const char *path, char *buf, size_t len)
{
    FILE *f = fopen(path, "r");
    int ok;

    if (!f)
        return -1;
    ok = fgets(buf, (int)len, f) != NULL;
    fclose(f);
    if (!ok)
        return -1;
    buf[strcspn(buf, "\n")] = '\0';
    return 0;
}

static int read_long(const char *path, long *v)
{
    char buf[64], *end;

    if (read_str(path, buf, sizeof buf))
        return -1;
    *v = strtol(buf, &end, 10);
    return end == buf ? -1 : 0;
}

/* Kernel cpulist format: "0-3,8,10-11". */
static int parse_cpulist(const char *s, cpu_set_t *set)
{
    CPU_ZERO(set);
    while (*s) {
        char *end;
        long a = strtol(s, &end, 10), b = a;

        if (end == s)
            return -1;
        if (*end == '-') {
            s = end + 1;
            b = strtol(s, &end, 10);
            if (end == s)
                return -1;
        }
        if (a < 0 || b < a || b >= CPU_SETSIZE)
            return -1;
        for (long c = a; c <= b; c++)
            CPU_SET((int)c, set);
        s = end;
        if (*s == ',')
            s++;
        else if (*s)
            return -1;
    }
    return 0;
}

static void format_cpulist(const cpu_set_t *set, char *buf, size_t len)
{
    size_t off = 0;

    buf[0] = '\0';
    for (int c = 0; c < CPU_SETSIZE; c++) {
        int e = c, w;

        if (!CPU_ISSET(c, set))
            continue;
        while (e + 1 < CPU_SETSIZE && CPU_ISSET(e + 1, set))
            e++;
        w = e == c ? snprintf(buf + off, len - off, "%s%d", off ? "," : "", c)
                   : snprintf(buf + off, len - off, "%s%d-%d", off ? "," : "", c, e);
        if (w < 0 || (size_t)w >= len - off)
            break;
        off += (size_t)w;
        c = e;
    }
    if (!off)
        snprintf(buf, len, "-");
}

static void load_llc(int c, struct cpu *p)
{
    char path[256], buf[4096];
    long level, best = -1;
    cpu_set_t set;

    for (int i = 0;; i++) {
        snprintf(path, sizeof path, SYSCPU "/cpu%d/cache/index%d/level", c, i);
        if (read_long(path, &level))
            break;
        snprintf(path, sizeof path, SYSCPU "/cpu%d/cache/index%d/shared_cpu_list", c, i);
        if (level > best && read_str(path, buf, sizeof buf) == 0 && parse_cpulist(buf, &set) == 0) {
            p->llc = set;
            best = level;
        }
    }
    p->llc_known = best >= 0;
}

static void load(void)
{
    static bool loaded;
    char path[256], buf[4096];
    cpu_set_t allowed, pcores;
    bool hybrid = false, have_isolated;
    long maxcap = -1;

    if (loaded)
        return;
    loaded = true;

    if (read_str(SYSCPU "/online", buf, sizeof buf) || parse_cpulist(buf, &online))
        die("cannot parse " SYSCPU "/online");
    if (sched_getaffinity(0, sizeof allowed, &allowed))
        die("sched_getaffinity: %s", strerror(errno));
    /* Both files list nothing (or "(null)") when the feature is not in use. */
    if (read_str(SYSCPU "/isolated", buf, sizeof buf) || parse_cpulist(buf, &isolated))
        CPU_ZERO(&isolated);
    if (read_str(SYSCPU "/nohz_full", buf, sizeof buf) || parse_cpulist(buf, &nohz))
        CPU_ZERO(&nohz);
    have_isolated = CPU_COUNT(&isolated) > 0;
    /* Intel hybrid parts (Alder Lake and later) list their P-cores here. */
    if (read_str("/sys/devices/cpu_core/cpus", buf, sizeof buf) == 0 && parse_cpulist(buf, &pcores) == 0)
        hybrid = true;

    for (int c = 0; c < CPU_SETSIZE; c++) {
        struct cpu *p = &cpus[c];
        long v;

        if (!CPU_ISSET(c, &online))
            continue;
        p->online = true;
        ncpus = c + 1;

        snprintf(path, sizeof path, SYSCPU "/cpu%d/topology/physical_package_id", c);
        p->package = read_long(path, &v) == 0 ? (int)v : -1;

        snprintf(path, sizeof path, SYSCPU "/cpu%d/topology/core_cpus_list", c);
        if (read_str(path, buf, sizeof buf)) {
            snprintf(path, sizeof path, SYSCPU "/cpu%d/topology/thread_siblings_list", c);
            if (read_str(path, buf, sizeof buf))
                buf[0] = '\0';
        }
        if (!buf[0] || parse_cpulist(buf, &p->siblings) || !CPU_ISSET(c, &p->siblings)) {
            CPU_ZERO(&p->siblings);
            CPU_SET(c, &p->siblings);
        }

        load_llc(c, p);

        snprintf(path, sizeof path, SYSCPU "/cpu%d/cpu_capacity", c);
        p->capacity = read_long(path, &v) == 0 ? v : -1;
        if (p->capacity > maxcap)
            maxcap = p->capacity;
    }

    for (int c = 0; c < ncpus; c++) {
        struct cpu *p = &cpus[c];

        p->eligible = p->online && CPU_ISSET(c, have_isolated ? &isolated : &allowed) &&
                      (!hybrid || CPU_ISSET(c, &pcores)) &&
                      p->capacity == maxcap;
    }
    snprintf(note, sizeof note, "%s%s%s",
             have_isolated ? "isolated CPUs (isolcpus=)" : "online CPUs in the affinity mask",
             hybrid ? ", P-cores only (hybrid CPU)" : "",
             maxcap >= 0 ? ", largest cpu_capacity only" : "");
}

static bool same_core(int a, int b)
{
    return CPU_ISSET(b, &cpus[a].siblings);
}

static int llc_shared(int a, int b)
{
    return cpus[a].llc_known ? CPU_ISSET(b, &cpus[a].llc) != 0 : -1;
}

/* The lowest-numbered eligible logical CPU of its physical core. */
static bool core_representative(int c)
{
    if (!cpus[c].eligible)
        return false;
    for (int d = 0; d < c; d++)
        if (cpus[d].eligible && same_core(c, d))
            return false;
    return true;
}

/*
 * The client's CPU for every placement: the first eligible core that is not the
 * one hosting CPU 0, which usually carries extra housekeeping interrupts and timers.
 */
static int base_cpu(void)
{
    int fallback = -1;

    for (int c = 0; c < ncpus; c++) {
        if (!core_representative(c))
            continue;
        if (!same_core(c, 0))
            return c;
        if (fallback < 0)
            fallback = c;
    }
    return fallback;
}

int topo_pick(enum placement pl, struct cpu_pair *out, char *why, size_t whylen)
{
    int a, best = -1, best_score = -1;

    load();
    a = base_cpu();
    if (a < 0) {
        snprintf(why, whylen, "no eligible CPUs");
        return -1;
    }
    out->client = a;
    out->server = -1;

    switch (pl) {
    case PL_SAMECPU:
        out->server = a;
        break;
    case PL_SMT:
        for (int c = 0; c < ncpus && out->server < 0; c++)
            if (c != a && cpus[c].eligible && same_core(a, c))
                out->server = c;
        if (out->server < 0) {
            snprintf(why, whylen, "cpu%d has no eligible SMT sibling (SMT off, sibling offline, or sibling not isolated)", a);
            return -1;
        }
        break;
    case PL_CROSS:
        /* Another physical core in the same package: prefer one sharing the LLC
         * (on AMD, the same CCX), then one not on CPU 0's core, then the lowest. */
        for (int c = 0; c < ncpus; c++) {
            int score;

            if (!core_representative(c) || same_core(a, c) || cpus[c].package != cpus[a].package)
                continue;
            score = 2 * (llc_shared(a, c) == 1) + !same_core(c, 0);
            if (score > best_score) {
                best = c;
                best_score = score;
            }
        }
        if (best < 0) {
            snprintf(why, whylen, "no eligible CPU on another physical core in package %d", cpus[a].package);
            return -1;
        }
        out->server = best;
        break;
    }
    out->llc_shared = llc_shared(out->client, out->server);
    return 0;
}

/* Check that a user-supplied pair really has the claimed relationship. */
int topo_check(enum placement pl, struct cpu_pair *p, char *why, size_t whylen)
{
    int a = p->client, b = p->server;
    bool ok = false;

    load();
    if (a < 0 || a >= ncpus || !cpus[a].online || b < 0 || b >= ncpus || !cpus[b].online) {
        snprintf(why, whylen, "cpu%d or cpu%d is not online", a, b);
        return -1;
    }
    switch (pl) {
    case PL_SAMECPU:
        ok = a == b;
        break;
    case PL_SMT:
        ok = a != b && same_core(a, b);
        break;
    case PL_CROSS:
        ok = !same_core(a, b) && cpus[a].package == cpus[b].package;
        break;
    }
    if (!ok) {
        snprintf(why, whylen, "cpu%d and cpu%d do not form a '%s' pair (see --topo)",
                 a, b, placement_names[pl]);
        return -1;
    }
    if (!cpus[a].eligible || !cpus[b].eligible)
        fprintf(stderr, "ipcbench: warning: cpu%d/cpu%d outside the eligible set (%s)\n", a, b, note);
    p->llc_shared = llc_shared(a, b);
    return 0;
}

void topo_print(FILE *f)
{
    char sib[512], llc[512], why[256];
    cpu_set_t iso, hk;

    load();
    fprintf(f, "# eligible = %s\n", note);
    format_cpulist(&isolated, sib, sizeof sib);
    fprintf(f, "isolated %s\n", sib);
    format_cpulist(&nohz, sib, sizeof sib);
    fprintf(f, "nohz_full %s\n", sib);
    for (int c = 0; c < ncpus; c++) {
        const struct cpu *p = &cpus[c];

        if (!p->online)
            continue;
        format_cpulist(&p->siblings, sib, sizeof sib);
        if (p->llc_known)
            format_cpulist(&p->llc, llc, sizeof llc);
        else
            snprintf(llc, sizeof llc, "unknown");
        fprintf(f, "cpu %d package %d core_siblings %s llc_shared_with %s capacity %ld eligible %d\n",
                c, p->package, sib, llc, p->capacity, p->eligible);
    }
    /* What to isolate for the final sweep: every logical CPU of every core the
     * placements use, so SMT siblings are kept quiet too.  Everything else is
     * housekeeping (irqaffinity=). */
    CPU_ZERO(&iso);
    for (int pl = PL_SAMECPU; pl <= PL_CROSS; pl++) {
        struct cpu_pair pair;

        if (topo_pick((enum placement)pl, &pair, why, sizeof why) == 0) {
            fprintf(f, "placement %s %d %d llc_shared %d\n",
                    placement_names[pl], pair.client, pair.server, pair.llc_shared);
            CPU_OR(&iso, &iso, &cpus[pair.client].siblings);
            CPU_OR(&iso, &iso, &cpus[pair.server].siblings);
        } else {
            fprintf(f, "placement %s unavailable %s\n", placement_names[pl], why);
        }
    }
    CPU_XOR(&hk, &online, &iso);
    CPU_AND(&hk, &hk, &online);         /* online and not iso */
    format_cpulist(&iso, sib, sizeof sib);
    fprintf(f, "suggested_isolation %s\n", sib);
    format_cpulist(&hk, sib, sizeof sib);
    fprintf(f, "suggested_housekeeping %s\n", sib);
}

void pin_to_cpu(int cpu)
{
    cpu_set_t set;

    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    if (sched_setaffinity(0, sizeof set, &set))
        die("sched_setaffinity(cpu%d): %s", cpu, strerror(errno));
    if (sched_getcpu() != cpu)
        die("pinned to cpu%d but running on cpu%d", cpu, sched_getcpu());
}
