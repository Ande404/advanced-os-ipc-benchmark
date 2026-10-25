/*
 * shm.c - shared-memory transport: one single-producer/single-consumer byte ring
 * per direction, in a MAP_SHARED anonymous mapping created before fork().
 *
 * Memory ordering
 * ---------------
 * head and tail are free-running 32-bit byte counters.  Unsigned wrap-around is
 * intended: tail - head is always the number of unread bytes (at most RING_CAP).
 *
 *   producer: copy payload into data[] -> store tail (release)
 *   consumer: load tail (acquire) -> copy payload out of data[] -> store head (release)
 *   producer: load head (acquire) before reusing space
 *
 * The release store of tail is ordered after the payload writes; a consumer whose
 * acquire load observes that tail value is guaranteed to see the whole payload
 * (synchronizes-with, C11 5.1.2.4).  Symmetrically, the consumer's release store
 * of head is ordered after its reads of data[], so the producer cannot see space as
 * free and overwrite bytes that are still being copied out.  Nothing stronger than
 * acquire/release is needed on the data path.  On x86 (TSO) both compile to plain
 * MOVs; on AArch64 to LDAR/STLR.
 *
 * The futex path needs one more thing.  The consumer announces it is about to sleep
 * by setting `sleeping` and then re-checks tail; the producer stores tail and then
 * checks `sleeping`.  That is a store followed by a load to a different location on
 * each side (Dekker's pattern), which acquire/release does NOT order: a store may
 * become visible after a later load, even on x86.  A seq_cst fence on both sides
 * guarantees at least one side sees the other's store.  Either the consumer sees
 * the new data and does not sleep, or the producer sees `sleeping` and issues
 * FUTEX_WAKE.  FUTEX_WAIT itself re-checks tail atomically in the kernel, which
 * closes the window between the consumer's re-check and actually sleeping.
 *
 * Cross-process atomics: C11 describes atomics between threads.  Two processes
 * mapping the same page works because lock-free atomics are address-free (C11
 * 7.17.5).  The static assertion below checks they are lock-free.
 */
#include "ipcbench.h"

#include <errno.h>
#include <linux/futex.h>
#include <stdatomic.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

#ifndef MADV_POPULATE_WRITE
#define MADV_POPULATE_WRITE 23          /* Linux 5.14+; older glibc lacks the name */
#endif

_Static_assert(ATOMIC_INT_LOCK_FREE == 2, "cross-process atomics need lock-free 32-bit atomics");

/*
 * Separation between the producer-written and consumer-written variables.  A cache
 * line is 64 bytes, but Intel's L2 spatial prefetcher fetches 64-byte lines in
 * aligned pairs, so hot variables in adjacent lines can still interfere.  128 bytes
 * also matches the line size of some AArch64 parts.
 */
#define SEP      128
#define RING_CAP (2 * MAX_PAYLOAD)      /* bytes; a power of two */

struct ring {
    _Alignas(SEP) _Atomic uint32_t tail;     /* written only by the producer */
    _Alignas(SEP) _Atomic uint32_t head;     /* written only by the consumer... */
    _Atomic uint32_t sleeping;               /* ...as is this: consumer is in, or entering, FUTEX_WAIT on tail */
    _Alignas(SEP) unsigned char data[RING_CAP];
};

struct shm_region {
    struct ring c2s;                    /* client -> server */
    struct ring s2c;                    /* server -> client */
};

_Static_assert(offsetof(struct ring, head) - offsetof(struct ring, tail) >= SEP, "head and tail too close");
_Static_assert(offsetof(struct ring, data) - offsetof(struct ring, head) >= SEP, "head and data too close");
_Static_assert(sizeof(struct ring) % SEP == 0, "adjacent rings would share a line");
_Static_assert((RING_CAP & (RING_CAP - 1)) == 0, "RING_CAP must be a power of two");

/*
 * Spin-wait hint.  x86: PAUSE, which tells the core this is a spin loop, so it
 * avoids the memory-order machine clear when the watched line finally changes.
 * AArch64: ISB, not YIELD.  YIELD is only a hint for hardware multithreading and
 * runs as a NOP on cores without SMT (Apple's and Graviton's among them), so a
 * YIELD loop hammers the line at full speed.  ISB briefly stalls the pipeline,
 * which is the PAUSE-like behaviour wanted, and is what Rust's spin_loop() emits.
 */
static inline void cpu_relax(void)
{
#if defined(__x86_64__)
    __asm__ volatile("pause");
#elif defined(__aarch64__)
    __asm__ volatile("isb");
#else
#error "cpu_relax: unsupported architecture"
#endif
}

/*
 * Shared (not FUTEX_PRIVATE_FLAG) futexes: the word lives in a mapping shared by two
 * processes, and private futexes are keyed on (mm, address), so a private wake would
 * never find the other process's waiter.
 */
static void futex_wait(_Atomic uint32_t *addr, uint32_t expected)
{
    if (syscall(SYS_futex, (void *)addr, FUTEX_WAIT, expected, NULL, NULL, 0) == -1 &&
        errno != EAGAIN && errno != EINTR)
        die("futex(FUTEX_WAIT): %s", strerror(errno));
}

static void futex_wake(_Atomic uint32_t *addr)
{
    if (syscall(SYS_futex, (void *)addr, FUTEX_WAKE, 1, NULL, NULL, 0) == -1)
        die("futex(FUTEX_WAKE): %s", strerror(errno));
}

static void ring_put(struct ring *r, const void *buf, size_t n)
{
    uint32_t tail = atomic_load_explicit(&r->tail, memory_order_relaxed);  /* our own variable */
    uint32_t head = atomic_load_explicit(&r->head, memory_order_acquire);
    uint32_t off = tail & (RING_CAP - 1);
    size_t first = n < RING_CAP - off ? n : RING_CAP - off;

    /* The ping-pong never has more than one message in flight per ring, and
     * RING_CAP >= 2 * MAX_PAYLOAD, so a full ring means the protocol is broken. */
    if (RING_CAP - (tail - head) < n)
        die("shm ring full: more than one message in flight");
    memcpy(r->data + off, buf, first);
    memcpy(r->data, (const unsigned char *)buf + first, n - first);
    atomic_store_explicit(&r->tail, tail + (uint32_t)n, memory_order_release);
}

static void ring_take(struct ring *r, uint32_t head, void *buf, size_t n)
{
    uint32_t off = head & (RING_CAP - 1);
    size_t first = n < RING_CAP - off ? n : RING_CAP - off;

    memcpy(buf, r->data + off, first);
    memcpy((unsigned char *)buf + first, r->data, n - first);
    atomic_store_explicit(&r->head, head + (uint32_t)n, memory_order_release);
}

static void send_busypoll(struct endpoint *ep, const void *buf, size_t n)
{
    ring_put(ep->tx, buf, n);
}

/* Spin on tail; never enters the kernel. */
static void recv_busypoll(struct endpoint *ep, void *buf, size_t n)
{
    struct ring *r = ep->rx;
    uint32_t head = atomic_load_explicit(&r->head, memory_order_relaxed);

    while (atomic_load_explicit(&r->tail, memory_order_acquire) - head < n)
        cpu_relax();
    ring_take(r, head, buf, n);
}

static void send_futex(struct endpoint *ep, const void *buf, size_t n)
{
    struct ring *r = ep->tx;

    ring_put(r, buf, n);
    atomic_thread_fence(memory_order_seq_cst);          /* Dekker: see top of file */
    if (atomic_load_explicit(&r->sleeping, memory_order_relaxed)) {
        futex_wake(&r->tail);
        ep->syscalls++;
    }
}

/* Never spins: if the data is not there yet, sleep in the kernel until woken. */
static void recv_futex(struct endpoint *ep, void *buf, size_t n)
{
    struct ring *r = ep->rx;
    uint32_t head = atomic_load_explicit(&r->head, memory_order_relaxed);
    uint32_t tail = atomic_load_explicit(&r->tail, memory_order_acquire);

    if (tail - head < n) {
        atomic_store_explicit(&r->sleeping, 1, memory_order_relaxed);
        for (;;) {
            atomic_thread_fence(memory_order_seq_cst);  /* Dekker: see top of file */
            tail = atomic_load_explicit(&r->tail, memory_order_acquire);
            if (tail - head >= n)
                break;
            futex_wait(&r->tail, tail);                 /* returns at once if tail moved */
            ep->syscalls++;
        }
        atomic_store_explicit(&r->sleeping, 0, memory_order_relaxed);
    }
    ring_take(r, head, buf, n);
}

void shm_setup(struct setup *s)
{
    void *p = mmap(NULL, sizeof(struct shm_region), PROT_READ | PROT_WRITE,
                   MAP_SHARED | MAP_ANONYMOUS | MAP_POPULATE, -1, 0);

    if (p == MAP_FAILED)
        die("mmap: %s", strerror(errno));
    s->shm = p;                         /* zero-filled: head == tail == 0, nobody sleeping */
}

void shm_connect(struct setup *s, bool server, struct endpoint *ep)
{
    struct shm_region *r = s->shm;

    /* fork() does not copy page-table entries for shared mappings, so each process
     * would take a minor fault on its first touch of every ring page.  Map them all
     * now, without writing (the peer may already be using the ring).  If the kernel
     * is older than 5.14 this fails harmlessly: the 10,000 warm-up round trips move
     * at least 640 KB through each 128 KB ring and touch every page anyway. */
    (void)madvise(r, sizeof *r, MADV_POPULATE_WRITE);

    ep->tx = server ? &r->s2c : &r->c2s;
    ep->rx = server ? &r->c2s : &r->s2c;
    ep->send = s->wake == W_FUTEX ? send_futex : send_busypoll;
    ep->recv = s->wake == W_FUTEX ? recv_futex : recv_busypoll;
}
