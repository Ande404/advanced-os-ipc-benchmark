/*
 * ipcbench.h - declarations shared by the IPC latency harness.
 *
 *   main.c    command line, process setup, the measurement loop, statistics, output
 *   sock.c    TCP-over-loopback and Unix-domain stream sockets
 *   shm.c     shared-memory SPSC ring with futex or busy-poll wakeup
 *   topo.c    CPU topology from sysfs and the choice of CPU pairs
 *   timing.c  clock overhead and actual CPU frequency
 *   virt.c    hypervisor detection
 */
#ifndef IPCBENCH_H
#define IPCBENCH_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>
#include <sys/socket.h>

#define WARMUP_ITERS  10000u    /* round trips discarded before recording */
#define DEFAULT_ITERS 100000u   /* round trips recorded per run */
#define MIN_PAYLOAD   16u       /* room for the two 8-byte iteration stamps */
#define MAX_PAYLOAD   65536u

enum transport { T_TCP, T_UDS, T_SHM };
enum wake { W_NA, W_FUTEX, W_BUSYPOLL };
enum placement { PL_SAMECPU, PL_SMT, PL_CROSS };

extern const char *const transport_names[];
extern const char *const wake_names[];
extern const char *const placement_names[];

struct ring;
struct shm_region;

/* Everything created before fork() that both processes need. */
struct setup {
    enum transport transport;
    enum wake wake;
    int listen_fd;                      /* sockets */
    struct sockaddr_storage addr;
    socklen_t addrlen;
    struct shm_region *shm;             /* shm */
};

/*
 * One side of a connected channel.  send() and recv() move exactly n bytes or
 * terminate the process; there is no partial-success return to forget to check.
 */
struct endpoint {
    void (*send)(struct endpoint *ep, const void *buf, size_t n);
    void (*recv)(struct endpoint *ep, void *buf, size_t n);
    int fd;                             /* sockets */
    struct ring *tx, *rx;               /* shm */
    uint64_t syscalls;                  /* system calls issued by send/recv */
};

/* Logical CPUs for the client and server processes. */
struct cpu_pair {
    int client, server;
    int llc_shared;                     /* 1, 0, or -1 if sysfs has no cache info */
};

/* main.c */
_Noreturn void die(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/* sock.c */
void sock_setup(struct setup *s);
void sock_connect(struct setup *s, bool server, struct endpoint *ep);

/* shm.c */
void shm_setup(struct setup *s);
void shm_connect(struct setup *s, bool server, struct endpoint *ep);

/* topo.c */
int  topo_pick(enum placement pl, struct cpu_pair *out, char *why, size_t whylen);
int  topo_check(enum placement pl, struct cpu_pair *p, char *why, size_t whylen);
void topo_print(FILE *f);
void pin_to_cpu(int cpu);

/* timing.c */
double measure_mhz(void);
double sysfs_mhz(int cpu);
void timer_deltas(uint64_t *out, size_t n);
uint64_t counter_hz(void);
const char *clocksource(void);
bool clocksource_is_vdso(const char *cs);

/* virt.c */
const char *virt_detect(void);
void virt_warn(void);
void virt_print(FILE *f);

/*
 * CLOCK_MONOTONIC in nanoseconds.  With a vDSO-capable clocksource (tsc on x86,
 * arch_sys_counter on arm64) this does not enter the kernel.  The vDSO reads the
 * TSC with an ordering barrier (lfence/rdtscp), so the read cannot execute before
 * earlier instructions have completed.
 */
static inline uint64_t now_ns(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

#endif
