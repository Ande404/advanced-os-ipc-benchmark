# Start here

This repo is the Linux IPC part of our paper, "Microkernels vs. Monolithic Kernels:
Has the IPC Performance Tradeoff Changed?". It holds three things:

- a benchmark harness (`ipcbench`) that times messages passed between two Linux
  processes;
- the data from two bare-metal runs;
- the plots made from that data.

## The result in four lines

- **Without the kernel vs through it.** On a bare-metal Xeon (AWS m5zn.metal, Linux
  6.18), a 64-byte message between two processes costs 32–162 ns (119–612 cycles)
  with shared memory and polling, and 1.3–5.7 µs (4,800–21,700 cycles) through
  the kernel.
- **The cheapest kernel path** is a futex handoff on one CPU: 1,278 ns one-way.
- **Security mitigations** account for 10–14% of same-CPU kernel IPC. Turning them
  off made no difference to the kernel-free path.
- **Multiple cores don't help kernel IPC.** Across cores it is slower than on one CPU
  (futex: 2.8 µs vs 1.3 µs).

All the numbers are in
`results/20261023-172727_mitigations-auto_isolated/summary.csv`.

## What's where

| Path | What it is |
| --- | --- |
| `README.md` | Full methodology: how everything was measured, every assumption, every CSV column, and what would invalidate the results. Read it before quoting numbers. |
| `main.c`, `sock.c`, `shm.c`, `topo.c`, `timing.c`, `virt.c`, `ipcbench.h`, `Makefile` | The harness (C11, Linux only). |
| `run_all.sh` | Runs the full sweep, with environment checks. |
| `plot.py` | Makes the figures. |
| `results/20261023-172727_mitigations-auto_isolated/` | **Main dataset** (default security mitigations). |
| `results/20261023-174843_mitigations-off_isolated/` | Same machine, booted with `mitigations=off`. |
| `results/test-vm-not-for-reporting/` | Debugging runs on a cloud VM. **Do not report these.** |
| `docs/` | Reference papers. They are third-party; remove them before making this repo public. |

Each results folder contains:

- `summary.csv`: percentiles for each run;
- `run_meta.csv`: CPUs, clock speeds and system calls for each run;
- `env.txt`: everything about the machine;
- `plots/`: PDF and PNG figures;
- logs.

## Raw samples (not in git)

The per-sample CSVs (100,000 rows per run, about 890 MB) are attached to the
release `data-2026-10-23` instead. You only need them for CDF plots or new
analysis of individual samples. To get them, run this from the repo root:

```sh
gh release download data-2026-10-23 --repo Ande404/advanced-os-ipc-benchmark
shasum -a 256 -c SHA256SUMS
for f in raw-*.tar.xz; do tar xJf "$f"; done    # restores results/*/raw/
```

## Common tasks

- **Make the plots:**
  ```sh
  pip install matplotlib numpy
  python3 plot.py results/20261023-172727_mitigations-auto_isolated
  ```
  The CDF plot needs the raw samples.
- **Build and try the harness (Linux):**
  ```sh
  make
  ./ipcbench --topo
  ./ipcbench -t uds -s 64 -p samecpu -o /tmp/try
  ```
- **Re-run the real measurements:**
  - You need a bare-metal (`.metal`) Linux machine. Any VM is detected and
    flagged as not reportable.
  - See the README sections "Running on AWS" and "Boot configuration".
  - On m5zn.metal the whole thing, including two slow reboots, took about 45
    minutes and cost about $3.

## Rules for quoting numbers

- **Latency is one-way, computed as round-trip time ÷ 2.** Each figure is the median
  across 5 separate runs of 100,000 round trips.
- **p99 and above are percentiles of RTT/2.** Don't call them "one-way p99".
- **Only the two bare-metal folders are reportable.**
- **Take L4 and Mach figures from Liedtke's papers**, not from this repo; nothing
  here measured them.

## Longer writeups

The repo owner (@Ande404) has two docs; ask for access:

- [Conclusion brief](https://claude.ai/artifact/AQVUqxh8rxzzS8KG27vzrW): short,
  quotable findings and caveats.
- [Full analysis](https://claude.ai/artifact/TdJxym9Pqg8ANEyCbrFFDT): every table,
  the methodology findings, threats to validity and open questions.
