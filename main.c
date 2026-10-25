/*
 * main.c - IPC ping-pong latency harness.
 *
 * Two processes (fork, not threads), each pinned to a chosen logical CPU.  The
 * client (parent) reads the clock, sends N bytes, waits for the server (child)
 * to echo the same N bytes, reads the clock again, and stores the round-trip time.
 * Reported latency is RTT/2.  The measurement loop is client_loop() below; the
 * methodology is in README.md.
 */
#include "ipcbench.h"

#include <errno.h>
#include <getopt.h>
#include <gnu/libc-version.h>
#include <inttypes.h>
#include <limits.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef BUILD_CFLAGS
#define BUILD_CFLAGS "unknown"
#endif

#define TIMER_SAMPLES      100000u      /* per-run clock overhead check */
#define TIMER_SAMPLES_FULL 1000000u     /* --timer */

const char *const transport_names[] = { "tcp", "uds", "shm" };
const char *const wake_names[] = { "na", "futex", "busypoll" };
const char *const placement_names[] = { "samecpu", "smt", "cross" };

/* Written by the server in a shared page; read by the client after waitpid(),
 * except `ready`, which tells the client the server's first calibration is done. */
struct server_report {
    double mhz_before, mhz_after;
    uint64_t syscalls;
    int mlock_ok;
    _Atomic int ready;
};

struct opts {
    int transport, wake, placement;     /* -1 until given */
    size_t payload;
    int rep;
    uint64_t iters;
    const char *outdir;
    bool verify, have_cpus;
    struct cpu_pair cpus;
};

/* Everything about a finished run that goes into the output files. */
struct run {
    const struct opts *o;
    struct cpu_pair cpus;
    double mhz_before, mhz_after, sysfs;
    uint64_t timer_min, timer_p50, syscalls, total;
    int mlock_ok;
    const struct server_report *srv;
};

void die(const char *fmt, ...)
{
    va_list ap;

    fflush(stdout);
    fprintf(stderr, "ipcbench[%d]: ", (int)getpid());
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    exit(1);
}

/* ---- memory ------------------------------------------------------------------- */

/*
 * Touch every page so no page fault lands inside the measurement loop.  The fill
 * byte must be non-zero: GCC rewrites malloc() followed by memset(p, 0, n) into
 * calloc(), which skips writing fresh pages and leaves them unfaulted.  The empty
 * asm with a memory clobber stops the compiler from treating the stores as dead.
 */
static void *alloc_prefaulted(size_t n)
{
    size_t sz = (n + 4095) & ~(size_t)4095;
    void *p = aligned_alloc(4096, sz);

    if (!p)
        die("out of memory");
    memset(p, 0xA5, sz);
    __asm__ volatile("" : : "r"(p) : "memory");
    return p;
}

/* Called after all allocations.  Needs CAP_IPC_LOCK or a large RLIMIT_MEMLOCK;
 * without it we rely on the prefaulting above. */
static int lock_memory(void)
{
    return mlockall(MCL_CURRENT) == 0;
}

/* ---- payload ------------------------------------------------------------------ */

/* --verify: a pattern unique to iteration i over every byte (xorshift64). */
static void fill_pattern(unsigned char *buf, size_t n, uint64_t i)
{
    uint64_t x = ((i + 1) * 0x9E3779B97F4A7C15ull) | 1;

    for (size_t j = 0; j < n; j++) {
        if (j % 8 == 0) {
            x ^= x << 13;
            x ^= x >> 7;
            x ^= x << 17;
        }
        buf[j] = (unsigned char)(x >> ((j % 8) * 8));
    }
}

/*
 * Timed runs: the iteration number in the first and last 8 bytes.  The receive
 * buffer still holds the previous iteration's stamps, so a short read or a
 * misframed message shows up as a mismatch.
 */
static void stamp(unsigned char *buf, size_t n, uint64_t i)
{
    memcpy(buf, &i, sizeof i);
    memcpy(buf + n - sizeof i, &i, sizeof i);
}

static bool stamp_ok(const unsigned char *buf, size_t n, uint64_t i)
{
    uint64_t a, b;

    memcpy(&a, buf, sizeof a);
    memcpy(&b, buf + n - sizeof b, sizeof b);
    return a == i && b == i;
}

/* ---- the measurement loop -------------------------------------------------------- */

/*
 * Between the two clock reads there is exactly one send and one receive of n bytes.
 * No allocation, no I/O, and no system calls other than the transport's own.  The
 * payload is stamped before t0 and checked after t1, so checking is outside the
 * timed region.  A failed check aborts the run: a transport that delivered the
 * wrong bytes must not produce numbers.
 */
static void client_loop(struct endpoint *ep, unsigned char *out, unsigned char *in,
                        size_t n, uint64_t *rtt, uint64_t total, bool verify)
{
    for (uint64_t i = 0; i < total; i++) {
        if (verify)
            fill_pattern(out, n, i);
        else
            stamp(out, n, i);

        uint64_t t0 = now_ns();
        ep->send(ep, out, n);
        ep->recv(ep, in, n);
        uint64_t t1 = now_ns();

        rtt[i] = t1 - t0;
        if (verify ? memcmp(out, in, n) != 0 : !stamp_ok(in, n, i))
            die("round trip %" PRIu64 ": echoed payload differs from what was sent", i);
    }
}

static void server_loop(struct endpoint *ep, unsigned char *buf, size_t n, uint64_t total)
{
    for (uint64_t i = 0; i < total; i++) {
        ep->recv(ep, buf, n);
        ep->send(ep, buf, n);
    }
}

/* ---- statistics and output ------------------------------------------------------ */

static int cmp_u64(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;

    return (x > y) - (x < y);
}

/*
 * Nearest-rank percentile: the smallest sample with at least ppm/1e6 of all
 * samples at or below it.  Integer arithmetic, so p99.9 of 100,000 samples is
 * exactly rank 99,900 with no floating-point off-by-one.
 */
static uint64_t percentile(const uint64_t *sorted, size_t n, uint64_t ppm)
{
    uint64_t rank = (ppm * n + 999999) / 1000000;

    return sorted[rank ? rank - 1 : 0];
}

/* Latencies are RTT/2.  RTT is a whole number of ns, so one decimal is exact. */
static void put_half(FILE *f, uint64_t rtt)
{
    fprintf(f, "%" PRIu64 ".%d", rtt / 2, (int)(rtt % 2) * 5);
}

static void mkdir_p(const char *path)
{
    char tmp[PATH_MAX];

    if (snprintf(tmp, sizeof tmp, "%s", path) >= (int)sizeof tmp)
        die("path too long: %s", path);
    for (char *p = tmp + 1; *p; p++) {
        if (*p != '/')
            continue;
        *p = '\0';
        if (mkdir(tmp, 0755) && errno != EEXIST)
            die("mkdir %s: %s", tmp, strerror(errno));
        *p = '/';
    }
    if (mkdir(tmp, 0755) && errno != EEXIST)
        die("mkdir %s: %s", tmp, strerror(errno));
}

static FILE *open_append(const char *dir, const char *name, const char *header)
{
    char path[PATH_MAX];
    struct stat st;
    FILE *f;

    snprintf(path, sizeof path, "%s/%s", dir, name);
    if (!(f = fopen(path, "a")))
        die("%s: %s", path, strerror(errno));
    if (fstat(fileno(f), &st) == 0 && st.st_size == 0)
        fprintf(f, "%s\n", header);
    return f;
}

static void warn_drift(const char *who, double before, double after)
{
    double d = before > after ? before - after : after - before;

    if (d > 0.01 * before)
        fprintf(stderr, "ipcbench: WARNING: %s CPU clock moved from %.0f to %.0f MHz during the "
                "run; the cycle columns for this run are unreliable\n", who, before, after);
}

static void write_results(const struct run *r, FILE *raw, const uint64_t *rtt)
{
    static const uint64_t ppm[] = { 500000, 900000, 990000, 999000, 999900 };
    const struct opts *o = r->o;
    size_t n = o->iters;
    double mhz = (r->mhz_before + r->mhz_after) / 2;
    char key[128];
    uint64_t *s = malloc(n * sizeof *s);
    FILE *f;

    if (!s)
        die("out of memory");
    memcpy(s, rtt, n * sizeof *s);
    qsort(s, n, sizeof *s, cmp_u64);
    snprintf(key, sizeof key, "%s,%s,%zu,%s,%d", transport_names[o->transport],
             wake_names[o->wake], o->payload, placement_names[o->placement], o->rep);

    /* Raw samples, in iteration order (warm-up excluded). */
    fprintf(raw, "iteration,latency_ns\n");
    for (size_t i = 0; i < n; i++) {
        fprintf(raw, "%zu,", i);
        put_half(raw, rtt[i]);
        fputc('\n', raw);
    }
    if (fclose(raw))
        die("writing raw samples: %s", strerror(errno));

    f = open_append(o->outdir, "summary.csv",
                    "transport,wake_mode,payload_bytes,placement,rep,samples,"
                    "min_ns,p50_ns,p90_ns,p99_ns,p999_ns,p9999_ns,max_ns,p50_cycles,p99_cycles,"
                    "virtualization");
    fprintf(f, "%s,%zu,", key, n);
    put_half(f, s[0]);
    for (size_t i = 0; i < sizeof ppm / sizeof ppm[0]; i++) {
        fputc(',', f);
        put_half(f, percentile(s, n, ppm[i]));
    }
    fputc(',', f);
    put_half(f, s[n - 1]);
    /* cycles = (RTT/2 ns) * (MHz / 1000) */
    fprintf(f, ",%.0f,%.0f,%s\n", (double)percentile(s, n, 500000) * mhz / 2000.0,
            (double)percentile(s, n, 990000) * mhz / 2000.0, virt_detect());
    if (fclose(f))
        die("writing summary.csv: %s", strerror(errno));

    f = open_append(o->outdir, "run_meta.csv",
                    "transport,wake_mode,payload_bytes,placement,rep,client_cpu,server_cpu,"
                    "llc_shared,client_mhz_before,client_mhz_after,server_mhz_before,"
                    "server_mhz_after,sysfs_client_mhz,timer_min_ns,timer_p50_ns,clocksource,"
                    "client_mlock,server_mlock,client_syscalls_per_rtt,server_syscalls_per_rtt");
    fprintf(f, "%s,%d,%d,%d,%.1f,%.1f,%.1f,%.1f,%.1f,%" PRIu64 ",%" PRIu64 ",%s,%d,%d,%.3f,%.3f\n",
            key, r->cpus.client, r->cpus.server, r->cpus.llc_shared, r->mhz_before,
            r->mhz_after, r->srv->mhz_before, r->srv->mhz_after, r->sysfs, r->timer_min,
            r->timer_p50, clocksource(), r->mlock_ok, r->srv->mlock_ok,
            (double)r->syscalls / (double)r->total, (double)r->srv->syscalls / (double)r->total);
    if (fclose(f))
        die("writing run_meta.csv: %s", strerror(errno));

    fprintf(stderr, "%s/%s %zu B %s rep %d cpus %d,%d: one-way p50 %.2f us  p99 %.2f us  "
            "p99.99 %.2f us  max %.2f us  (%.0f MHz, %.2f syscalls/RTT)\n",
            transport_names[o->transport], wake_names[o->wake], o->payload,
            placement_names[o->placement], o->rep, r->cpus.client, r->cpus.server,
            (double)percentile(s, n, 500000) / 2000.0, (double)percentile(s, n, 990000) / 2000.0,
            (double)percentile(s, n, 999900) / 2000.0, (double)s[n - 1] / 2000.0, mhz,
            (double)r->syscalls / (double)r->total);
    warn_drift("client", r->mhz_before, r->mhz_after);
    warn_drift("server", r->srv->mhz_before, r->srv->mhz_after);
    free(s);
}

/* ---- modes ---------------------------------------------------------------------- */

static void run_server(struct setup *s, const struct opts *o, int cpu,
                       struct server_report *rep, uint64_t total)
{
    struct endpoint ep = { .fd = -1 };
    unsigned char *buf;

    pin_to_cpu(cpu);
    buf = alloc_prefaulted(o->payload);
    rep->mlock_ok = lock_memory();
    rep->mhz_before = measure_mhz();    /* the client is asleep, waiting for `ready` */
    atomic_store_explicit(&rep->ready, 1, memory_order_release);
    (s->transport == T_SHM ? shm_connect : sock_connect)(s, true, &ep);

    server_loop(&ep, buf, o->payload, total);
    ep.recv(&ep, buf, o->payload);      /* "done": the client has stopped timing */

    rep->mhz_after = measure_mhz();     /* the client is asleep in waitpid() */
    rep->syscalls = ep.syscalls;
}

static int run_bench(struct opts *o)
{
    uint64_t total = WARMUP_ITERS + o->iters;
    struct setup s = { .transport = (enum transport)o->transport, .listen_fd = -1 };
    struct endpoint ep = { .fd = -1 };
    struct server_report *srv;
    struct run r = { .o = o, .total = total };
    unsigned char *out, *in;
    uint64_t *rtt, *timer;
    char why[512], path[PATH_MAX];
    FILE *raw = NULL;
    pid_t parent = getpid(), pid;
    int status;

    if (o->transport < 0 || o->placement < 0 || o->payload == 0)
        die("-t, -s and -p are required (see --help)");
    if (o->transport == T_SHM) {
        if (o->wake != W_FUTEX && o->wake != W_BUSYPOLL)
            die("-t shm needs -w futex or -w busypoll");
    } else {
        if (o->wake > W_NA)
            die("-w %s applies only to -t shm", wake_names[o->wake]);
        o->wake = W_NA;
    }
    if (o->wake == W_BUSYPOLL && o->placement == PL_SAMECPU) {
        fprintf(stderr, "ipcbench: refusing shm/busypoll on one logical CPU.  The spinning process\n"
                "never blocks, so its peer runs only when the scheduler preempts the spinner,\n"
                "and the result would measure the scheduler time slice, not IPC.\n");
        return 2;
    }
    s.wake = (enum wake)o->wake;
    virt_warn();

    if (o->have_cpus) {
        r.cpus = o->cpus;
        if (topo_check((enum placement)o->placement, &r.cpus, why, sizeof why))
            die("%s", why);
    } else if (topo_pick((enum placement)o->placement, &r.cpus, why, sizeof why)) {
        fprintf(stderr, "ipcbench: placement %s unavailable: %s\n", placement_names[o->placement], why);
        return 3;
    }
    if (!clocksource_is_vdso(clocksource()))
        fprintf(stderr, "ipcbench: WARNING: clocksource '%s' is not served by the vDSO; every "
                "clock_gettime() is a system call inside the timed region\n", clocksource());

    if (!o->verify) {
        snprintf(path, sizeof path, "%s/raw", o->outdir);
        mkdir_p(path);
        snprintf(path, sizeof path, "%s/raw/%s_%s_%zuB_%s_rep%d.csv", o->outdir,
                 transport_names[o->transport], wake_names[o->wake], o->payload,
                 placement_names[o->placement], o->rep);
        if (!(raw = fopen(path, "wx")))
            die("%s: %s (refusing to overwrite an earlier run)", path, strerror(errno));
    }

    /*
     * Pin before creating anything shared.  MAP_POPULATE puts the ring's pages on
     * the NUMA node of the CPU that faults them in, which must be the client's, not
     * wherever the parent happened to start.  That matters on two-socket machines.
     * The child inherits this mask and then re-pins itself to the server CPU.
     */
    pin_to_cpu(r.cpus.client);
    if (s.transport == T_SHM)
        shm_setup(&s);
    else
        sock_setup(&s);
    srv = mmap(NULL, sizeof *srv, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (srv == MAP_FAILED)
        die("mmap: %s", strerror(errno));
    r.srv = srv;

    /*
     * Clock checks never overlap each other or a running peer.  Two calibration
     * loops on SMT siblings slow each other down, and that would read as a
     * frequency change.  Order: client (here, before the server exists), server
     * (client asleep), loop, server (client asleep in waitpid), client (server gone).
     */
    timer = alloc_prefaulted(TIMER_SAMPLES * sizeof *timer);
    timer_deltas(timer, TIMER_SAMPLES);
    qsort(timer, TIMER_SAMPLES, sizeof *timer, cmp_u64);
    r.timer_min = timer[0];
    r.timer_p50 = percentile(timer, TIMER_SAMPLES, 500000);
    free(timer);
    r.mhz_before = measure_mhz();

    fflush(NULL);
    pid = fork();
    if (pid < 0)
        die("fork: %s", strerror(errno));
    if (pid == 0) {
        /* Server.  Die with the client rather than block forever. */
        if (prctl(PR_SET_PDEATHSIG, SIGKILL) || getppid() != parent)
            _exit(1);
        run_server(&s, o, r.cpus.server, srv, total);
        fflush(stderr);
        _exit(0);
    }

    /* Client (already pinned).  Buffers are allocated after fork(): pages shared
     * copy-on-write with the child would fault on their first write in the loop. */
    out = alloc_prefaulted(o->payload);
    in = alloc_prefaulted(o->payload);
    rtt = alloc_prefaulted(total * sizeof *rtt);
    fill_pattern(out, o->payload, 0);
    r.mlock_ok = lock_memory();

    /* Sleep, not spin, while the server calibrates. */
    for (int ms = 0; !atomic_load_explicit(&srv->ready, memory_order_acquire); ms++) {
        if (waitpid(pid, &status, WNOHANG) == pid || ms > 30000)
            die("server process did not start");
        nanosleep(&(struct timespec){ .tv_nsec = 1000000 }, NULL);
    }

    (s.transport == T_SHM ? shm_connect : sock_connect)(&s, false, &ep);
    alarm(300 + (unsigned)(total / 1000));      /* watchdog: SIGALRM kills a hung run */
    client_loop(&ep, out, in, o->payload, rtt, total, o->verify);
    alarm(0);
    r.syscalls = ep.syscalls;
    ep.send(&ep, out, o->payload);              /* "done": the server calibrates, then exits */

    if (waitpid(pid, &status, 0) < 0)
        die("waitpid: %s", strerror(errno));
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
        die("server process failed (wait status 0x%x)", status);
    r.mhz_after = measure_mhz();
    r.sysfs = sysfs_mhz(r.cpus.client);

    if (o->verify) {
        printf("verify ok: %s/%s %zu B %s cpus %d,%d: %" PRIu64 " round trips, every byte matched\n",
               transport_names[o->transport], wake_names[o->wake], o->payload,
               placement_names[o->placement], r.cpus.client, r.cpus.server, total);
        return 0;
    }
    write_results(&r, raw, rtt + WARMUP_ITERS);
    return 0;
}

static int run_timer(const struct opts *o)
{
    struct cpu_pair p;
    struct timespec res;
    char why[256];
    uint64_t *d;
    size_t n = TIMER_SAMPLES_FULL;

    virt_warn();
    if (o->have_cpus)
        p = o->cpus;
    else if (topo_pick(PL_SAMECPU, &p, why, sizeof why))
        die("%s", why);
    pin_to_cpu(p.client);
    d = alloc_prefaulted(n * sizeof *d);
    lock_memory();
    timer_deltas(d, n);
    qsort(d, n, sizeof *d, cmp_u64);
    clock_getres(CLOCK_MONOTONIC, &res);

    printf("clocksource %s (vdso %s)\n", clocksource(), clocksource_is_vdso(clocksource()) ? "yes" : "NO");
    printf("clock_getres_ns %ld\n", res.tv_nsec);
    if (counter_hz())
        printf("counter_hz %" PRIu64 " (%.1f ns per tick: the actual resolution of CLOCK_MONOTONIC here)\n",
               counter_hz(), 1e9 / (double)counter_hz());
    printf("cpu %d\nsamples %zu\n", p.client, n);
    printf("timer_overhead_ns min %" PRIu64 " p50 %" PRIu64 " p90 %" PRIu64 " p99 %" PRIu64
           " p99.9 %" PRIu64 " max %" PRIu64 "\n", d[0], percentile(d, n, 500000),
           percentile(d, n, 900000), percentile(d, n, 990000), percentile(d, n, 999000), d[n - 1]);
    printf("# Each value is the difference between two back-to-back clock_gettime(CLOCK_MONOTONIC)\n"
           "# calls: the cost of one clock read as it appears inside every timed round trip.\n"
           "# It is reported, not subtracted from any latency.\n");
    return 0;
}

static int run_freq(int cpu)
{
    double mhz;

    pin_to_cpu(cpu);
    mhz = measure_mhz();
    printf("cpu %d measured_mhz %.1f sysfs_mhz %.1f\n", cpu, mhz, sysfs_mhz(cpu));
    return 0;
}

/* ---- command line ------------------------------------------------------------- */

static void usage(FILE *f)
{
    fprintf(f,
        "usage: ipcbench -t tcp|uds|shm [-w futex|busypoll] -s BYTES -p samecpu|smt|cross\n"
        "                [-r REP] [-n ITERS] [-o OUTDIR] [--cpus CLIENT,SERVER] [--verify]\n"
        "       ipcbench --topo | --timer [--cpus CPU] | --freq CPU | --virt | --buildinfo\n"
        "\n"
        "  -t  transport: tcp (loopback), uds (Unix stream socket), shm (shared-memory ring)\n"
        "  -w  wake mode, shm only: futex or busypoll\n"
        "  -s  payload bytes, %u..%u\n"
        "  -p  placement: samecpu  both processes on one logical CPU\n"
        "                 smt      SMT siblings of one physical core\n"
        "                 cross    different physical cores, same package (same LLC if possible)\n"
        "  -r  repetition number, used in output file names (default 1)\n"
        "  -n  recorded round trips (default %u); %u warm-up round trips always come first\n"
        "  -o  output directory (default ./results)\n"
        "  --cpus     use these CPUs instead of choosing from the topology (checked against -p)\n"
        "  --verify   fresh pattern in every byte of every payload, every echo compared; no output files\n"
        "  --topo     print the topology and the CPU pair chosen for each placement\n"
        "  --timer    distribution of clock_gettime(CLOCK_MONOTONIC) overhead\n"
        "  --freq     measure the actual core clock of one CPU\n"
        "  --virt     what each virtualization detector reports, and the verdict\n"
        "  --buildinfo  compiler, flags and glibc version\n",
        MIN_PAYLOAD, MAX_PAYLOAD, DEFAULT_ITERS, WARMUP_ITERS);
}

static int lookup(const char *what, const char *s, const char *const *names, int n)
{
    for (int i = 0; i < n; i++)
        if (strcmp(s, names[i]) == 0)
            return i;
    die("unknown %s '%s'", what, s);
}

static long parse_num(const char *what, const char *s, long lo, long hi)
{
    char *end;
    long v;

    errno = 0;
    v = strtol(s, &end, 10);
    if (errno || end == s || *end || v < lo || v > hi)
        die("%s must be an integer in [%ld, %ld], got '%s'", what, lo, hi, s);
    return v;
}

int main(int argc, char **argv)
{
    static const struct option longopts[] = {
        { "transport", required_argument, NULL, 't' },
        { "wake",      required_argument, NULL, 'w' },
        { "size",      required_argument, NULL, 's' },
        { "placement", required_argument, NULL, 'p' },
        { "rep",       required_argument, NULL, 'r' },
        { "iters",     required_argument, NULL, 'n' },
        { "outdir",    required_argument, NULL, 'o' },
        { "cpus",      required_argument, NULL, 'c' },
        { "verify",    no_argument,       NULL, 'V' },
        { "topo",      no_argument,       NULL, 'T' },
        { "timer",     no_argument,       NULL, 'K' },
        { "freq",      required_argument, NULL, 'F' },
        { "virt",      no_argument,       NULL, 'X' },
        { "buildinfo", no_argument,       NULL, 'B' },
        { "help",      no_argument,       NULL, 'h' },
        { NULL, 0, NULL, 0 },
    };
    struct opts o = {
        .transport = -1, .wake = -1, .placement = -1, .rep = 1,
        .iters = DEFAULT_ITERS, .outdir = "results",
    };
    enum { BENCH, TOPO, TIMER, FREQ, VIRT, BUILDINFO } mode = BENCH;
    int c, freq_cpu = -1;

    while ((c = getopt_long(argc, argv, "t:w:s:p:r:n:o:h", longopts, NULL)) != -1) {
        switch (c) {
        case 't': o.transport = lookup("transport", optarg, transport_names, 3); break;
        case 'w': o.wake = lookup("wake mode", optarg, wake_names, 3); break;
        case 's': o.payload = (size_t)parse_num("-s", optarg, MIN_PAYLOAD, MAX_PAYLOAD); break;
        case 'p': o.placement = lookup("placement", optarg, placement_names, 3); break;
        case 'r': o.rep = (int)parse_num("-r", optarg, 0, 1000000); break;
        case 'n': o.iters = (uint64_t)parse_num("-n", optarg, 1, 100000000); break;
        case 'o': o.outdir = optarg; break;
        case 'c': {
            int a, b, k = 0;

            if (sscanf(optarg, "%d,%d%n", &a, &b, &k) == 2 && optarg[k] == '\0') {
                o.cpus.client = a;
                o.cpus.server = b;
            } else {
                o.cpus.client = o.cpus.server = (int)parse_num("--cpus", optarg, 0, CPU_SETSIZE - 1);
            }
            o.have_cpus = true;
            break;
        }
        case 'V': o.verify = true; break;
        case 'T': mode = TOPO; break;
        case 'K': mode = TIMER; break;
        case 'F': mode = FREQ; freq_cpu = (int)parse_num("--freq", optarg, 0, CPU_SETSIZE - 1); break;
        case 'X': mode = VIRT; break;
        case 'B': mode = BUILDINFO; break;
        case 'h': usage(stdout); return 0;
        default: usage(stderr); return 2;
        }
    }
    if (optind != argc) {
        usage(stderr);
        return 2;
    }

    switch (mode) {
    case TOPO:
        topo_print(stdout);
        return 0;
    case TIMER:
        return run_timer(&o);
    case FREQ:
        return run_freq(freq_cpu);
    case VIRT:
        virt_print(stdout);
        return 0;
    case BUILDINFO:
        printf("compiler %s\ncflags %s\nglibc %s\n", __VERSION__, BUILD_CFLAGS, gnu_get_libc_version());
        return 0;
    case BENCH:
        break;
    }
    return run_bench(&o);
}
