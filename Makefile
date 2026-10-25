# Makefile for ipcbench (Linux, GCC).
#
# Can -O2 optimize away any part of the measurement loop?
# --------------------------------------------------------
# Not the part that is timed.  The reasons, in main.c's client_loop():
#
#  * The timed region is bounded by two clock_gettime() calls.  They go through the
#    vDSO, so the compiler sees only external calls it knows nothing about.  It cannot
#    drop them, and it cannot move loads or stores of buffers that other code can
#    reach (the payload buffers are passed to other functions) across them.
#  * The transport operations are send()/recv() system calls, or functions in shm.c
#    whose effects are C11 atomic loads/stores on shared memory plus futex system
#    calls.  System calls and atomics are side effects that cannot be elided or merged.
#    The calls go through a function pointer, which also keeps them out of line.
#  * Every RTT is stored to a heap array that is later sorted and written to disk,
#    so the timing arithmetic is live.
#  * The echoed payload is checked after every round trip (iteration stamps, or a
#    full memcmp with --verify), so the received bytes are live too.
#
# Where -O2 DOES bite, and what prevents it:
#  * malloc() + memset(p, 0, n) is rewritten into calloc(), which skips touching
#    fresh pages.  The "prefault" would then do nothing, and page faults would land
#    inside the loop.  main.c prefaults with a non-zero byte, followed by an empty asm
#    with a memory clobber so the stores are not treated as dead.
#  * A plain C loop of additions would be folded into one multiply.  The frequency
#    calibration chain in timing.c is asm volatile, so it is emitted as written.
#
# To check for yourself:  objdump -d --no-show-raw-insn ipcbench | less
# and find the loop with two calls to clock_gettime and two indirect calls between
# them (GCC inlines client_loop into run_bench, so look there).

CC       = gcc
CFLAGS   = -std=c11 -O2 -Wall -Wextra
CPPFLAGS = -D_GNU_SOURCE -DBUILD_CFLAGS='"$(CFLAGS)"'

OBJS = main.o sock.o shm.o topo.o timing.o virt.o

ipcbench: $(OBJS)
	$(CC) $(CFLAGS) -o $@ $(OBJS)

$(OBJS): ipcbench.h Makefile

clean:
	rm -f ipcbench $(OBJS)

.PHONY: clean
