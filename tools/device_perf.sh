#!/bin/bash
# Attach-only on-device performance harness for Voyager SP (GLES3 work).
#
# The operator boots the game and plays; this script NEVER starts it. It
# attaches to the running process and answers "where is the frame time going"
# from independent directions:
#
#   cpu [secs]     simpleperf sample of the app's threads, call graphs on,
#                  symbolised against this worktree's unstripped arm64 objects
#                  -> per-function CPU share. This is the row that shows
#                  per-draw CPU work (vertex streaming, state, uniforms).
#   gpu [secs]     GPU busy%/clock/thermal poll. Adreno via KGSL sysfs; Mali via
#                  devfreq + gpu_utilisation. Separates GPU-bound from CPU-bound.
#   frames [secs]  gfxinfo/SurfaceFlinger frame timestamps -> per-frame ms,
#                  percentiles, jank count.
#   faults [secs]  /proc deltas once a second: minor/major faults, RSS, thread
#                  count. A per-frame buffer storm (glBufferData/mmap churn)
#                  shows up here without any in-engine instrumentation.
#   gpuq [secs]    Adreno cmdbatch/fault tracepoints (how many GPU batches the
#                  frame submitted, how many faulted).
#   all [secs]     cpu + frames + faults + gpu together over one live window.
#
# Usage: tools/device_perf.sh <cpu|gpu|frames|faults|gpuq|all> [seconds]
# Requires: adb, the game already running. Read-only on the device except for
# the temporary /data/local/tmp staging used by simpleperf.
set -u

PKG="${EFSP_PKG:-com.voyager.efsp}"
SECS="${2:-30}"
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
OUT="$ROOT/perf-$(date +%Y%m%d-%H%M%S)"
SYM_OBJ="/data/local/tmp/efspsym"

ADB="adb"
if [ -n "${EFSP_SERIAL:-}" ]; then
    ADB="adb -s $EFSP_SERIAL"
fi

need_device() {
    $ADB get-state >/dev/null 2>&1 || { echo "no device (set EFSP_SERIAL)" >&2; exit 2; }
    PID=$($ADB shell pidof "$PKG" 2>/dev/null | tr -d '\r\n ')
    [ -n "$PID" ] || { echo "$PKG is not running - boot it first, then attach" >&2; exit 2; }
    mkdir -p "$OUT"
    echo "pid $PID, output $OUT"
}

push_symbols() {
    $ADB shell "mkdir -p $SYM_OBJ" >/dev/null 2>&1
    # the unstripped objects land under app/build/intermediates/cxx; the APK's
    # own libs are stripped, so symbolising against these is what makes the
    # simpleperf report name functions instead of offsets
    local n=0
    while IFS= read -r so; do
        $ADB push "$so" "$SYM_OBJ/" >/dev/null 2>&1 && n=$((n + 1))
    done < <(find "$ROOT/app/build/intermediates/cxx" -path "*obj/arm64-v8a*" -name "*.so" 2>/dev/null)
    echo "pushed $n unstripped objects to $SYM_OBJ"
}

report_simpleperf() {
    local out=$1; shift
    $ADB pull /data/local/tmp/efspperf.data "$OUT/perf.data" >/dev/null 2>&1
    $ADB shell "simpleperf report -i /data/local/tmp/efspperf.data $*" > "$out" 2> "$out.err"
    if [ ! -s "$out" ]; then
        $ADB shell "simpleperf report -i /data/local/tmp/efspperf.data --sort symbol $*" \
            >> "$out" 2>> "$out.err"
    fi
    [ -s "$out" ] || echo "note: $(basename "$out") empty; see $(basename "$out").err" >&2
}

cmd_cpu() {
    push_symbols
    echo "sampling $SECS s of cpu (call graphs)..." >&2
    $ADB shell "simpleperf record -g -p $PID --duration $SECS -o /data/local/tmp/efspperf.data" || return 1
    report_simpleperf "$OUT/cpu_symbols.txt" "--symfs $SYM_OBJ --sort symbol --percent-limit 0.3"
    report_simpleperf "$OUT/cpu_children.txt" "--symfs $SYM_OBJ --sort symbol --children --percent-limit 0.3"
    $ADB shell "simpleperf stat -p $PID --duration $SECS" > "$OUT/cpu_stat.txt" 2>&1
    echo "cpu: $OUT/cpu_symbols.txt (+cpu_children.txt, cpu_stat.txt, perf.data)"
}

gpu_paths() {
    # Adreno (KGSL) then Mali (devfreq), whichever exists
    KGSL_BUSY=/sys/class/kgsl/kgsl-3d0/gpubusy
    KGSL_FREQ=/sys/class/kgsl/kgsl-3d0/gpuclk
    KGSL_MAX=/sys/class/kgsl/kgsl-3d0/max_gpuclk
    KGSL_TEMP=/sys/class/kgsl/kgsl-3d0/temp
    DEVFREQ=/sys/class/devfreq
}

cmd_gpu() {
    gpu_paths
    local have=0
    for p in "$KGSL_BUSY" "$KGSL_FREQ" "$KGSL_TEMP"; do
        $ADB shell "test -e $p" >/dev/null 2>&1 && have=1
    done
    local mali
    mali=$($ADB shell "ls -d $DEVFREQ/*.mali 2>/dev/null | head -1" | tr -d '\r\n ')
    if [ "$have" = 0 ] && [ -z "$mali" ]; then
        echo "no KGSL and no Mali devfreq node - cannot read GPU load on this device" >&2
        return 1
    fi
    {
        echo -e "t\tbusy_pct\tfreq_hz\tmax_hz\ttemp"
        local end=$(( $(date +%s) + SECS ))
        while [ "$(date +%s)" -lt "$end" ]; do
            local busy freq mx temp
            if [ "$have" = 1 ]; then
                busy=$($ADB shell "cat $KGSL_BUSY 2>/dev/null" | tr -d '\r')
                freq=$($ADB shell "cat $KGSL_FREQ 2>/dev/null" | tr -d '\r')
                mx=$($ADB shell "cat $KGSL_MAX 2>/dev/null" | tr -d '\r')
                temp=$($ADB shell "cat $KGSL_TEMP 2>/dev/null" | tr -d '\r')
                # gpubusy is "busy total" microseconds; the ratio is the load
                local pct=0
                set -- $busy
                if [ $# -eq 2 ] && [ "$2" != "0" ] && [ -n "$2" ]; then
                    pct=$(( $1 * 100 / $2 ))
                fi
                echo -e "$(date +%H:%M:%S)\t$pct\t$freq\t$mx\t$temp"
            else
                busy=$($ADB shell "cat $mali/load 2>/dev/null" | tr -d '\r' | cut -d@ -f1)
                freq=$($ADB shell "cat $mali/cur_freq 2>/dev/null" | tr -d '\r')
                mx=$($ADB shell "cat $mali/max_freq 2>/dev/null" | tr -d '\r')
                echo -e "$(date +%H:%M:%S)\t$busy\t$freq\t$mx\t-"
            fi
            sleep 1
        done
    } | tee "$OUT/gpu.tsv"
    echo "gpu: $OUT/gpu.tsv  (>90% busy = GPU-bound; low busy + high cpu% = CPU-bound)"
}

cmd_frames() {
    local end=$(( $(date +%s) + SECS ))
    : > "$OUT/frames.txt"
    if $ADB shell "gfxinfo --help" >/dev/null 2>&1; then
        $ADB shell "gfxinfo $PKG framestats" > "$OUT/gfxinfo.txt" 2>&1
    fi
    $ADB shell "dumpsys SurfaceFlinger --latency" > "$OUT/sf_latency.txt" 2>&1
    while [ "$(date +%s)" -lt "$end" ]; do
        $ADB shell "cat /proc/$PID/stat" >> "$OUT/frames.txt" 2>/dev/null
        sleep 1
    done
    $ADB shell "dumpsys gfxinfo $PKG" > "$OUT/gfxinfo_summary.txt" 2>&1
    echo "frames: $OUT/gfxinfo.txt (+gfxinfo_summary.txt, sf_latency.txt)"
    grep -i "janky\|50th\|90th\|95th\|99th\|Total frames" "$OUT/gfxinfo.txt" 2>/dev/null | head
}

cmd_faults() {
    local end=$(( $(date +%s) + SECS ))
    : > "$OUT/faults.tsv"
    echo -e "t\tminflt\tmajflt\trss_kb\tthreads" > "$OUT/faults.tsv"
    while [ "$(date +%s)" -lt "$end" ]; do
        local st
        st=$($ADB shell "cat /proc/$PID/stat 2>/dev/null" | tr -d '\r')
        local minflt majflt thr
        minflt=$(echo "$st" | awk '{print $10}')
        majflt=$(echo "$st" | awk '{print $12}')
        thr=$(echo "$st" | awk '{print $20}')
        local rss
        rss=$($ADB shell "grep VmRSS /proc/$PID/status 2>/dev/null" | awk '{print $2}' | tr -d '\r')
        echo -e "$(date +%H:%M:%S)\t$minflt\t$majflt\t${rss:-0}\t${thr:-0}" | tee -a "$OUT/faults.tsv"
        sleep 1
    done
    echo "faults: $OUT/faults.tsv (a per-frame buffer storm shows as a steep minflt slope)"
}

cmd_gpuq() {
    if ! $ADB shell "ls /sys/kernel/debug/tracing/events/kgsl" >/dev/null 2>&1; then
        echo "no kgsl tracepoints (not Adreno, or tracing not mounted) - try 'gpu' instead" >&2
        return 1
    fi
    echo "recording kgsl tracepoints for $SECS s (needs root for tracing)..." >&2
    $ADB shell "su -c 'echo 1 > /sys/kernel/debug/tracing/events/kgsl/enable'" >/dev/null 2>&1
    $ADB shell "su -c 'cat /sys/kernel/debug/tracing/trace_pipe'" > "$OUT/kgsl_trace.txt" 2>&1 &
    local tp=$!
    sleep "$SECS"
    kill "$tp" 2>/dev/null
    $ADB shell "su -c 'echo 0 > /sys/kernel/debug/tracing/events/kgsl/enable'" >/dev/null 2>&1
    echo "gpuq: $OUT/kgsl_trace.txt"
}

need_device
case "${1:-all}" in
    cpu)    cmd_cpu ;;
    gpu)    cmd_gpu ;;
    frames) cmd_frames ;;
    faults) cmd_faults ;;
    gpuq)   cmd_gpuq ;;
    all)
        ( cmd_cpu ) &
        ( cmd_frames ) &
        ( cmd_faults ) &
        ( cmd_gpu ) &
        wait
        ;;
    *)
        echo "usage: $0 <cpu|gpu|frames|faults|gpuq|all> [seconds]" >&2
        exit 2
        ;;
esac
