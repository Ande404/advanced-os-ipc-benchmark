#!/usr/bin/env bash
#
# run_all.sh - the full ipcbench sweep.
#
#   make && sudo ./run_all.sh [OUTDIR]
#
# Default OUTDIR is results/<timestamp>_<boot profile>, for example
# results/20261022-153000_mitigations-off_isolated, so sweeps made under different
# kernel command lines stay apart (README, "Boot configuration").
#
# Steps: capture the environment, check preconditions (warning loudly about any
# that fail), run a byte-for-byte correctness pass over every configuration, then
# run every configuration REPS times as separate processes.  Each repetition round
# visits the configurations in a fresh random order, so slow drift (thermal,
# background activity) cannot line up with any one configuration.  Finally, check
# whether idle states and interrupts stayed off the benchmark CPUs during the sweep.
#
# Environment variables:
#   REPS=5          repetitions of every configuration
#   STRICT=1        abort instead of continuing when a precondition fails
#   KEEP_CSTATES=1  do not hold /dev/cpu_dma_latency at 0 (see README, "C-states")
#
set -euo pipefail
cd "$(dirname "$0")"

REPS=${REPS:-5}
STRICT=${STRICT:-0}
KEEP_CSTATES=${KEEP_CSTATES:-0}
SIZES=(64 256 1024 4096 16384 65536)
TRANSPORTS=("tcp na" "uds na" "shm futex" "shm busypoll")
SYS=/sys/devices/system/cpu

if [ "$(uname -s)" != Linux ]; then
    echo "run_all.sh: Linux only" >&2
    exit 1
fi
make -s ipcbench

# ---- boot profile ---------------------------------------------------------------------
# Kernel parameters that change what is being measured.

CMDLINE=$(cat /proc/cmdline)
bootparam() {  # value of NAME=VALUE on the kernel command line, or empty
    tr ' ' '\n' <<< "$CMDLINE" | sed -n "s/^$1=//p" | tail -1
}
MITIGATIONS=$(bootparam mitigations)
MITIGATIONS=${MITIGATIONS:-auto}
PROFILE="mitigations-$MITIGATIONS"
if [ -n "$(bootparam isolcpus)" ]; then PROFILE="${PROFILE}_isolated"; fi
if [ -n "$(bootparam nohz_full)" ]; then PROFILE="${PROFILE}_nohzfull"; fi

OUT=${1:-results/$(date +%Y%m%d-%H%M%S)_$PROFILE}
mkdir -p "$OUT"
: > "$OUT/warnings.txt"
NWARN=0
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT

# ---- helpers ------------------------------------------------------------------------------

warn() {
    NWARN=$((NWARN + 1))
    echo "$*" >> "$OUT/warnings.txt"
    printf '\n\033[1;41;97m WARNING \033[0m \033[1;31m%s\033[0m\n' "$*" >&2
}
note() { printf '\n== %s\n' "$*" >&2; }
show() {
    local f
    for f in "$@"; do
        if [ -r "$f" ]; then printf '%s: %s\n' "$f" "$(cat "$f")"; fi
    done
}
kernel_config() {
    if [ -r /proc/config.gz ]; then zcat /proc/config.gz
    elif [ -r "/boot/config-$(uname -r)" ]; then cat "/boot/config-$(uname -r)"
    fi
}
expand_cpulist() {  # "0-2,5" -> 0 1 2 5, one per line; "" or "(null)" -> nothing
    local part IFS=,
    for part in $1; do
        if [[ $part =~ ^([0-9]+)-([0-9]+)$ ]]; then seq "${BASH_REMATCH[1]}" "${BASH_REMATCH[2]}"
        elif [[ $part =~ ^[0-9]+$ ]]; then echo "$part"
        fi
    done
}

# "<cpu> <state> <name> <exit latency us> <entries>" for every idle state of every
# benchmark CPU.
cstate_snapshot() {
    local c f
    for c in $BENCH_CPUS; do
        for f in "$SYS/cpu$c"/cpuidle/state*; do
            if [ -d "$f" ]; then
                echo "$c $(basename "$f") $(cat "$f/name") $(cat "$f/latency") $(cat "$f/usage")"
            fi
        done
    done
}
# Entries into idle states with a non-zero exit latency between two snapshots.
# While the PM QoS request holds latency at 0 there should be none: only POLL has
# zero exit latency.
deep_entries() {
    awk 'NR == FNR { u[$1 " " $2] = $5; next }
         $4 > 0 && $5 > u[$1 " " $2] {
             printf "cpu%s %s (%s, exit latency %s us) entered %d times\n", $1, $2, $3, $4, $5 - u[$1 " " $2] }' "$1" "$2"
}

# "<source> <cpu> <count>" for each benchmark CPU's column of /proc/interrupts.
irq_snapshot() {
    awk -v want=" $BENCH_CPUS " '
        NR == 1 { for (i = 1; i <= NF; i++) { c = $i; sub(/^CPU/, "", c); col[i + 1] = c }; next }
        { src = $1; sub(/:$/, "", src)
          for (i = 2; i in col; i++)
              if (index(want, " " col[i] " ") && $i ~ /^[0-9]+$/) print src, col[i], $i }' /proc/interrupts
}
irq_delta() {
    awk 'NR == FNR { b[$1 " " $2] = $3; next }
         { d = $3 - b[$1 " " $2]; if (d > 0) { tot[$2] += d; line[$2] = line[$2] " " $1 "=" d } }
         END { for (c in tot) printf "cpu%s total %d:%s\n", c, tot[c], line[c] }' "$1" "$2"
}

# ---- topology: which placements exist, and on which CPUs ------------------------

note "topology"
./ipcbench --topo > "$OUT/topology.txt"
cat "$OUT/topology.txt" >&2
PLACEMENTS=$(awk '$1 == "placement" && $3 != "unavailable" { print $2 }' "$OUT/topology.txt")
BENCH_CPUS=$(awk '$1 == "placement" && $3 != "unavailable" { print $3; print $4 }' "$OUT/topology.txt" | sort -un | xargs)
SUGG_ISO=$(awk '$1 == "suggested_isolation" { print $2 }' "$OUT/topology.txt")
SUGG_HK=$(awk '$1 == "suggested_housekeeping" { print $2 }' "$OUT/topology.txt")
while read -r _ pl _ reason; do
    warn "placement '$pl' unavailable and will be skipped: $reason"
done < <(awk '$1 == "placement" && $3 == "unavailable"' "$OUT/topology.txt")
if [ -z "$PLACEMENTS" ]; then
    echo "run_all.sh: no usable placement" >&2
    exit 1
fi

# ---- virtualization -------------------------------------------------------------------

VIRT=$(./ipcbench --virt | awk '$1 == "virtualization" { print $2 }')
if [ "$VIRT" = unknown ]; then
    warn "cannot tell whether this machine is virtualized (see ipcbench --virt); do not report these results until bare metal is confirmed"
elif [ "$VIRT" != none ]; then
    printf '\033[1;41;97m%s\033[0m\n' \
        "##############################################################################" \
        "##                                                                          ##" \
        "##   VIRTUALIZED ($VIRT): RESULTS FROM THIS MACHINE ARE NOT FOR REPORTING" \
        "##                                                                          ##" \
        "##############################################################################" >&2
    warn "virtualization detected ($VIRT): every run is marked in summary.csv; use bare metal (an EC2 .metal instance) for reported numbers"
fi

# ---- C-states ---------------------------------------------------------------------
# A blocked receiver's core goes idle.  In a deep C-state, waking it takes tens of
# microseconds, which would be charged to the IPC mechanism.  Holding a PM QoS
# latency request of 0 keeps idle CPUs polling for as long as fd 9 is open, which
# is the rest of this script (the ipcbench children inherit it).  Whether it
# worked is checked twice below, from the idle-state entry counters.

CSTATE_HELD=0
if [ "$KEEP_CSTATES" = 1 ]; then
    CSTATE_NOTE="deliberately left enabled (KEEP_CSTATES=1)"
elif [ -w /dev/cpu_dma_latency ]; then
    exec 9> /dev/cpu_dma_latency
    printf '0' >&9
    CSTATE_HELD=1
    CSTATE_NOTE="limited: /dev/cpu_dma_latency held at 0 us for the whole sweep (idle CPUs poll)"
else
    CSTATE_NOTE="NOT limited: no permission to write /dev/cpu_dma_latency"
    warn "cannot write /dev/cpu_dma_latency (run as root): deep C-states stay enabled, so cross-core futex and socket wakeups include C-state exit latency"
fi
CSTATE_FALLBACK="boot with intel_idle.max_cstate=1 processor.max_cstate=1 (or idle=poll) - README, 'Boot configuration'"

# ---- environment capture ------------------------------------------------------------

capture_env() {
    local c f p
    echo "== ipcbench environment, captured $(date -Is)"
    echo; echo "== uname -a"; uname -a
    echo; echo "== kernel command line"; cat /proc/cmdline
    echo; echo "== boot configuration (profile: $PROFILE)"
    for p in mitigations isolcpus nohz_full rcu_nocbs irqaffinity intel_idle.max_cstate processor.max_cstate idle; do
        echo "$p=$(bootparam "$p")"
    done
    show "$SYS/isolated" "$SYS/nohz_full"
    echo; echo "== virtualization (ipcbench --virt)"; ./ipcbench --virt
    echo; echo "== CPU model"; grep -m1 -E '^(model name|Model|Hardware)' /proc/cpuinfo || true
    echo; echo "== lscpu"; lscpu 2>/dev/null || echo "(lscpu not installed)"
    echo; echo "== topology as seen by ipcbench (cores, SMT siblings, LLC, chosen pairs)"; cat "$OUT/topology.txt"
    echo; echo "== SMT"; show "$SYS/smt/control" "$SYS/smt/active"
    echo; echo "== NUMA nodes"; (ls -d /sys/devices/system/node/node* 2>/dev/null || true) | xargs -r -n1 basename
    echo; echo "== cpufreq on the benchmark CPUs (kHz)"
    for c in $BENCH_CPUS; do
        show "$SYS/cpu$c/cpufreq/scaling_driver" "$SYS/cpu$c/cpufreq/scaling_governor" \
             "$SYS/cpu$c/cpufreq/energy_performance_preference" "$SYS/cpu$c/cpufreq/scaling_min_freq" \
             "$SYS/cpu$c/cpufreq/scaling_max_freq" "$SYS/cpu$c/cpufreq/scaling_cur_freq" \
             "$SYS/cpu$c/cpufreq/cpuinfo_max_freq" "$SYS/cpu$c/cpufreq/base_frequency"
    done
    echo; echo "== governors, all CPUs (count governor)"
    cat "$SYS"/cpu[0-9]*/cpufreq/scaling_governor 2>/dev/null | sort | uniq -c || echo "(no cpufreq)"
    echo; echo "== turbo / boost"
    show "$SYS/intel_pstate/status" "$SYS/intel_pstate/no_turbo" "$SYS/cpufreq/boost" "$SYS"/cpufreq/policy*/boost
    echo; echo "== C-states"
    echo "PM QoS: $CSTATE_NOTE"
    show "$SYS/cpuidle/current_driver" "$SYS/cpuidle/current_governor" /sys/module/intel_idle/parameters/max_cstate
    for c in $BENCH_CPUS; do
        for f in "$SYS/cpu$c"/cpuidle/state*; do
            if [ -d "$f" ]; then
                echo "cpu$c $(basename "$f"): $(cat "$f/name") exit_latency=$(cat "$f/latency")us disable=$(cat "$f/disable")"
            fi
        done
    done
    echo; echo "== clocksource"
    show /sys/devices/system/clocksource/clocksource0/current_clocksource \
         /sys/devices/system/clocksource/clocksource0/available_clocksource
    echo; echo "== CPU vulnerabilities / mitigations"
    grep -H . "$SYS"/vulnerabilities/* 2>/dev/null || echo "(not available)"
    echo; echo "== kernel config: tick rate, preemption, nohz"
    kernel_config | grep -E '^CONFIG_(HZ=|HZ_[0-9]|PREEMPT|NO_HZ)' || echo "(kernel config not available)"
    echo; echo "== glibc"; getconf GNU_LIBC_VERSION 2>/dev/null || true; ldd --version 2>/dev/null | head -1 || true
    echo; echo "== compiler and flags"; gcc --version | head -1 || true; ./ipcbench --buildinfo
    echo; echo "== socket buffers and loopback"
    sysctl net.ipv4.tcp_rmem net.ipv4.tcp_wmem net.core.rmem_default net.core.wmem_default \
           net.ipv4.tcp_autocorking 2>/dev/null || true
    (ip link show lo 2>/dev/null || true) | head -1 || true
    echo; echo "== memory"
    show /sys/kernel/mm/transparent_hugepage/enabled
    echo "RLIMIT_MEMLOCK (KiB): $(ulimit -l)"; echo "euid: $(id -u)"
    echo; echo "== irqbalance"; systemctl is-active irqbalance 2>/dev/null || true
    echo; echo "== load at start"; cat /proc/loadavg
    ps -eo pid,pcpu,rss,comm --sort=-pcpu | head -12 || true   # || true: head may SIGPIPE ps
}

note "capturing environment -> $OUT/env.txt"
capture_env > "$OUT/env.txt" 2>&1

# ---- preconditions ----------------------------------------------------------------

note "checking preconditions"

if [ "$(id -u)" != 0 ]; then
    warn "not running as root: mlockall() will probably fail and C-states cannot be limited"
fi

for c in $BENCH_CPUS; do
    gov=$(cat "$SYS/cpu$c/cpufreq/scaling_governor" 2>/dev/null || echo "none (no cpufreq driver)")
    if [ "$gov" != performance ]; then
        warn "cpu$c: governor is '$gov', not 'performance'.  Fix: sudo cpupower frequency-set -g performance"
    fi
done

if [ -r "$SYS/intel_pstate/no_turbo" ]; then
    if [ "$(cat "$SYS/intel_pstate/no_turbo")" != 1 ]; then
        warn "turbo is ON.  Fix: echo 1 | sudo tee $SYS/intel_pstate/no_turbo"
    fi
elif [ -r "$SYS/cpufreq/boost" ]; then
    if [ "$(cat "$SYS/cpufreq/boost")" != 0 ]; then
        warn "boost is ON.  Fix: echo 0 | sudo tee $SYS/cpufreq/boost"
    fi
else
    warn "cannot determine the turbo/boost state (no intel_pstate/no_turbo or cpufreq/boost)"
fi
for f in "$SYS"/cpufreq/policy*/boost; do
    if [ -r "$f" ] && [ "$(cat "$f")" != 0 ]; then
        warn "boost is ON in $f.  Fix: echo 0 | sudo tee $f"
    fi
done

# The governor and turbo settings are only proxies.  What the cycle columns need is a
# clock that does not move, so measure it: 5 samples per benchmark CPU.
note "measuring core clocks"
ALL_MHZ=""
for c in $BENCH_CPUS; do
    samples=$(for _ in 1 2 3 4 5; do ./ipcbench --freq "$c" | awk '{ print $4 }'; done | sort -n | xargs)
    sysfs=$(./ipcbench --freq "$c" | awk '{ print $6 }')
    read -r lo hi < <(echo "$samples" | awk '{ print $1, $NF }')
    spread=$(awk -v a="$lo" -v b="$hi" 'BEGIN { printf "%.2f", 100 * (b - a) / b }')
    echo "cpu$c measured MHz: $samples (spread ${spread}%), cpufreq reports $sysfs MHz" | tee -a "$OUT/env.txt" >&2
    if awk -v s="$spread" 'BEGIN { exit !(s > 1.0) }'; then
        warn "cpu$c: measured clock varies by ${spread}% ($lo-$hi MHz): the frequency is not fixed and the cycle columns cannot be trusted"
    fi
    ALL_MHZ="$ALL_MHZ $hi"
done
xspread=$(echo "$ALL_MHZ" | xargs -n1 | sort -n | xargs | awk '{ printf "%.2f", 100 * ($NF - $1) / $NF }')
if awk -v s="$xspread" 'BEGIN { exit !(s > 1.0) }'; then
    warn "benchmark CPUs run at different clocks ($ALL_MHZ MHz): cross-core results mix two frequencies"
fi

cs=$(cat /sys/devices/system/clocksource/clocksource0/current_clocksource 2>/dev/null || echo unknown)
case $cs in
    tsc|arch_sys_counter) ;;
    kvm-clock|hyperv_clocksource_tsc_page)
        warn "clocksource is '$cs' (virtualized): clock_gettime() stays in the vDSO only if the host marks it stable" ;;
    *)
        warn "clocksource is '$cs': clock_gettime() is a real system call, which adds roughly a microsecond to every sample" ;;
esac

# Isolation: without isolcpus=, pinned CPUs still take device interrupts and stray
# tasks, which inflate p99 and above.  nohz_full= is deliberately not suggested:
# its context tracking adds work to every kernel entry and exit, and a test run
# with it (plus the other isolation parameters) was 6-15% slower (README).
ISO_NOW=" $(expand_cpulist "$(cat "$SYS/isolated" 2>/dev/null || true)" | xargs) "
not_iso=""
for c in $BENCH_CPUS; do
    if [[ $ISO_NOW != *" $c "* ]]; then not_iso="$not_iso $c"; fi
done
if [ -n "$not_iso" ]; then
    # Keep CPU 0 for housekeeping: it takes the interrupts moved off the others.
    if [ "$SUGG_HK" = - ] || [[ " $(expand_cpulist "$SUGG_ISO" | xargs) " == *" 0 "* ]]; then
        hint="This machine has too few cores to isolate them and still leave CPU 0 for housekeeping."
    else
        hint="For the reported sweep boot with: isolcpus=domain,managed_irq,$SUGG_ISO rcu_nocbs=$SUGG_ISO irqaffinity=$SUGG_HK"
    fi
    warn "benchmark CPUs$not_iso are not isolated: device interrupts and other tasks can run there and inflate p99 and above.  $hint"
fi
if [ -n "$(bootparam nohz_full)" ]; then
    echo "nohz_full is set: every kernel entry pays for context tracking (likely part of a 6-15% slowdown seen in testing); disclose it" |
        tee -a "$OUT/env.txt" >&2
fi

nmit=$(grep -ls '^Mitigation' "$SYS"/vulnerabilities/* | wc -l || true)
echo "mitigations=$MITIGATIONS on the kernel command line; $nmit vulnerability entries report an active mitigation" |
    tee -a "$OUT/env.txt" >&2

# Idle check: CPU time actually consumed over 3 s, from /proc/stat, as a
# percentage of one CPU.  busy = user+nice+system+irq+softirq+steal.  The same
# window checks that the PM QoS request keeps idle CPUs out of real idle states.
note "sampling CPU utilisation and idle states for 3 s"
cstate_snapshot > "$TMP/idle_before"
snap1=$(grep '^cpu' /proc/stat)
sleep 3
snap2=$(grep '^cpu' /proc/stat)
cstate_snapshot > "$TMP/idle_after"
util=$(paste -d' ' <(echo "$snap1") <(echo "$snap2") |
    awk -v hz="$(getconf CLK_TCK)" -v secs=3 -v cpus=" $BENCH_CPUS " '{
        n = NF / 2; busy = 0
        for (i = 2; i <= 9; i++) if (i != 5 && i != 6) busy += $(n + i) - $i
        pct = 100 * busy / (hz * secs); name = $1
        if (name == "cpu") printf "total %.1f\n", pct
        else { sub(/^cpu/, "", name); if (index(cpus, " " name " ")) printf "cpu%s %.1f\n", name, pct }
    }')
echo "$util" | sed 's/^/utilisation (% of one CPU): /' | tee -a "$OUT/env.txt" >&2
while read -r who pct; do
    limit=2; [ "$who" = total ] && limit=10
    if awk -v p="$pct" -v l="$limit" 'BEGIN { exit !(p > l) }'; then
        warn "machine is not idle: $who used ${pct}% of a CPU over 3 s (limit ${limit}%).  Busiest: $(ps -eo pcpu,comm --sort=-pcpu | sed -n '2,4p' | xargs)"
    fi
done <<< "$util"
deep=$(deep_entries "$TMP/idle_before" "$TMP/idle_after" | paste -sd';' -)
if [ "$CSTATE_HELD" = 1 ] && [ -n "$deep" ]; then
    warn "the PM QoS request did not keep idle CPUs out of real idle states ($deep).  Runtime C-state control is insufficient here: $CSTATE_FALLBACK"
fi

if [ "$NWARN" -gt 0 ]; then
    printf '\n\033[1;41;97m %d PRECONDITION WARNING(S) \033[0m  recorded in %s\n' "$NWARN" "$OUT/warnings.txt" >&2
    if [ "$STRICT" = 1 ]; then
        echo "STRICT=1: aborting." >&2
        exit 1
    fi
    echo "Continuing in 10 s; Ctrl-C to abort.  Disclose these in the paper if you keep the results." >&2
    sleep 10
else
    note "all preconditions met"
fi

# ---- clock overhead -----------------------------------------------------------------

note "timer overhead -> $OUT/timer_overhead.txt"
./ipcbench --timer > "$OUT/timer_overhead.txt"
cat "$OUT/timer_overhead.txt" >&2

# ---- configurations -------------------------------------------------------------------

CONFIGS=()
for pl in $PLACEMENTS; do
    for tw in "${TRANSPORTS[@]}"; do
        read -r t w <<< "$tw"
        # Busy-polling on one logical CPU measures the scheduler, not IPC (ipcbench refuses it).
        if [ "$pl" = samecpu ] && [ "$w" = busypoll ]; then continue; fi
        for s in "${SIZES[@]}"; do
            CONFIGS+=("$t $w $s $pl")
        done
    done
done

# ---- correctness pass -------------------------------------------------------------------

note "correctness pass: ${#CONFIGS[@]} configurations, every byte of every echo compared"
for cfg in "${CONFIGS[@]}"; do
    read -r t w s pl <<< "$cfg"
    if ! ./ipcbench -t "$t" -w "$w" -s "$s" -p "$pl" --verify -n 10000 < /dev/null >> "$OUT/verify.txt" 2>&1; then
        echo "VERIFY FAILED: $cfg  (see $OUT/verify.txt).  No measurements taken." >&2
        exit 1
    fi
done
echo "all ${#CONFIGS[@]} configurations transferred data correctly" >&2

# ---- the sweep ------------------------------------------------------------------------

N=$(( ${#CONFIGS[@]} * REPS ))
note "sweep: ${#CONFIGS[@]} configurations x $REPS repetitions = $N runs"
cstate_snapshot > "$TMP/cstate_start"
irq_snapshot > "$TMP/irq_start"
k=0
for rep in $(seq 1 "$REPS"); do
    while read -r t w s pl; do
        k=$((k + 1))
        echo "$rep $t $w $s $pl" >> "$OUT/run_order.txt"
        printf '[%d/%d] ' "$k" "$N" >&2
        if ! ./ipcbench -t "$t" -w "$w" -s "$s" -p "$pl" -r "$rep" -o "$OUT" < /dev/null 2>&1 |
                tee -a "$OUT/ipcbench.log" >&2; then
            echo "RUN FAILED: rep $rep $t $w $s $pl  (see $OUT/ipcbench.log)" >&2
            exit 1
        fi
    done < <(printf '%s\n' "${CONFIGS[@]}" | shuf)
done
cstate_snapshot > "$TMP/cstate_end"
irq_snapshot > "$TMP/irq_end"

# ---- end-of-sweep state ------------------------------------------------------------------

IRQS=$(irq_delta "$TMP/irq_start" "$TMP/irq_end" | sort -V)
{
    echo; echo "== end of sweep, $(date -Is)"
    echo "loadavg: $(cat /proc/loadavg)"
    for c in $BENCH_CPUS; do ./ipcbench --freq "$c"; done
    echo; echo "== idle-state entries on benchmark CPUs during the sweep"
    if [ -s "$TMP/cstate_end" ]; then
        awk 'NR == FNR { u[$1 " " $2] = $5; next }
             { printf "cpu%s %s %s (exit latency %s us): %d\n", $1, $2, $3, $4, $5 - u[$1 " " $2] }' \
            "$TMP/cstate_start" "$TMP/cstate_end"
    else
        echo "(no cpuidle states exposed)"
    fi
    echo; echo "== interrupts on benchmark CPUs during the sweep (source=count)"
    echo "# CAL and RES are mostly the benchmark's own cross-CPU wakeups; LOC (scheduler tick)"
    echo "# and numbered device IRQs are interference."
    echo "$IRQS"
} >> "$OUT/env.txt"

note "interrupts on benchmark CPUs during the sweep"
echo "$IRQS" >&2
deep=$(deep_entries "$TMP/cstate_start" "$TMP/cstate_end" | paste -sd';' -)
if [ "$CSTATE_HELD" = 1 ] && [ -n "$deep" ]; then
    warn "idle states with non-zero exit latency were entered during the sweep despite the PM QoS request ($deep).  Blocking-transport results may include C-state exit latency: $CSTATE_FALLBACK"
fi

if [ -n "${SUDO_USER:-}" ]; then
    chown -R "$SUDO_USER": "$OUT"
    if [ "$(dirname "$OUT")" = results ]; then chown "$SUDO_USER": results; fi
fi

note "done: $OUT"
echo "  summary.csv   one row per run      run_meta.csv  CPUs, clocks, syscalls/RTT per run" >&2
echo "  raw/          every sample         env.txt, warnings.txt, timer_overhead.txt" >&2
if grep -q WARNING "$OUT/ipcbench.log"; then
    echo "  NOTE: some runs logged warnings: grep WARNING $OUT/ipcbench.log" >&2
fi
if [ "$VIRT" != none ]; then
    echo "  NOTE: virtualized ($VIRT) - not for reporting" >&2
fi
echo "  plots:        python3 plot.py $OUT" >&2
