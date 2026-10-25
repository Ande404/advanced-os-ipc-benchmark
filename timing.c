/*
 * timing.c - what the clock costs, and how fast the CPU is actually running.
 */
#include "ipcbench.h"

#include <string.h>

#define STR_(x) #x
#define STR(x)  STR_(x)
#define CHAIN   100                     /* dependent adds per loop iteration */

/*
 * x += one, CHAIN times in sequence.  Each add depends on the one before it, so the
 * chain runs at one add per core clock (integer add latency is one cycle on every
 * x86-64 and AArch64 core in common use).  The operand is a register, not an
 * immediate, to rule out rename-time folding of add-immediate chains on some
 * recent cores.  The loop counter is independent of the chain and runs in parallel
 * on another ALU.  asm volatile stops -O2 from shortening or deleting the chain.
 */
static void add_chain(uint64_t loops)
{
    uint64_t x = 0, one = 1;

    for (uint64_t i = 0; i < loops; i++) {
#if defined(__x86_64__)
        __asm__ volatile(".rept " STR(CHAIN) "\n\tadd %1, %0\n\t.endr" : "+r"(x) : "r"(one));
#elif defined(__aarch64__)
        __asm__ volatile(".rept " STR(CHAIN) "\n\tadd %0, %0, %1\n\t.endr" : "+r"(x) : "r"(one));
#else
#error "add_chain: unsupported architecture"
#endif
    }
}

/*
 * Core clock of the CPU the caller is running on, in MHz: cycles of a known-length
 * dependency chain divided by CLOCK_MONOTONIC time.  This is the frequency the core
 * actually ran at, unlike the TSC rate, which is fixed regardless of the core clock.
 * Interrupts and preemption can only lengthen a trial, so the fastest of several
 * trials is the best estimate.
 */
double measure_mhz(void)
{
    const uint64_t loops = 20000;       /* 2e6 adds per trial: ~0.7 ms at 3 GHz */
    uint64_t best = UINT64_MAX;

    add_chain(loops * 20);              /* ~15 ms of work first so the core is fully awake */
    for (int t = 0; t < 15; t++) {
        uint64_t t0 = now_ns();
        add_chain(loops);
        uint64_t dt = now_ns() - t0;

        if (dt < best)
            best = dt;
    }
    return (double)(loops * CHAIN) * 1000.0 / (double)best;
}

/* What the cpufreq driver reports for this CPU (MHz), or -1 if it has none. */
double sysfs_mhz(int cpu)
{
    char path[128];
    long khz;
    int ok;
    FILE *f;

    snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/cpufreq/scaling_cur_freq", cpu);
    if (!(f = fopen(path, "r")))
        return -1;
    ok = fscanf(f, "%ld", &khz) == 1;
    fclose(f);
    return ok ? (double)khz / 1000.0 : -1;
}

/*
 * Back-to-back clock reads.  Each delta is the cost of one clock_gettime() call as
 * it appears inside every timed round trip.  Reported, never subtracted.
 */
void timer_deltas(uint64_t *out, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        uint64_t a = now_ns();
        uint64_t b = now_ns();

        out[i] = b - a;
    }
}

/*
 * AArch64: frequency of the generic timer that CLOCK_MONOTONIC counts, which is
 * its real resolution (24 MHz, about 42 ns per tick, on Apple Silicon).  The
 * nanosecond value clock_getres() reports hides this.  0 on x86, where the TSC
 * ticks far faster than the 1 ns unit.
 */
uint64_t counter_hz(void)
{
#if defined(__aarch64__)
    uint64_t hz;

    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(hz));
    return hz;
#else
    return 0;
#endif
}

const char *clocksource(void)
{
    static char cs[64];
    FILE *f;

    if (cs[0])
        return cs;
    f = fopen("/sys/devices/system/clocksource/clocksource0/current_clocksource", "r");
    if (!f || !fgets(cs, sizeof cs, f))
        snprintf(cs, sizeof cs, "unknown");
    if (f)
        fclose(f);
    cs[strcspn(cs, "\n")] = '\0';
    return cs;
}

/*
 * Clocksources that clock_gettime() can read from the vDSO without a system call.
 * The paravirtual ones qualify only when the hypervisor marks them stable.  hpet
 * and acpi_pm never do: with those, every clock read is a real system call.
 */
bool clocksource_is_vdso(const char *cs)
{
    static const char *const ok[] = {
        "tsc", "arch_sys_counter", "kvm-clock", "hyperv_clocksource_tsc_page",
    };

    for (size_t i = 0; i < sizeof ok / sizeof ok[0]; i++)
        if (strcmp(cs, ok[i]) == 0)
            return true;
    return false;
}
