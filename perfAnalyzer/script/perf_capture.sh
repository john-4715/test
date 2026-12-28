#!/bin/sh
# perf_capture.sh - capture perf data on the board (BusyBox sh compatible)
#
# Each capture creates a directory <output dir>/<process name>_<date time>/ containing:
#   perf.data      raw perf data
#   out.perf.gz    perf script text (with memory mappings; copy to the host for a full analysis with perf_analyzer --symfs)
#   kallsyms       kernel symbol table
#   maps.txt       snapshot of the process memory mappings (spare, for perf_analyzer --maps)
#   info.txt       capture info: time, kernel, perf version, program md5, capture command, sample statistics
#   report.txt     perf_analyzer analysis report (when the board has perf_analyzer)
#   addrs.txt      address list (copy to the host and convert to function names with --resolve-addrs)
#   out.folded     folded stacks (copy to the host and draw a flame graph with flamegraph.pl)
#
# Examples:
#   ./perf_capture.sh                                  # capture ApplicationServices for 120 seconds
#   ./perf_capture.sh ApplicationServices 60 199       # positional arguments: process name, seconds, sampling frequency
#   ./perf_capture.sh -p DataServer -t 60              # give process name and duration
#   ./perf_capture.sh -n 24 -i 3600 -t 120 -k 12       # 2 minutes every hour, 24 times, keep only the latest 12
#   ./perf_capture.sh -a -t 30                         # system-wide capture for 30 seconds
#   ./perf_capture.sh -S -t 600                        # count only with perf stat for 10 minutes (almost no overhead)
#   ./perf_capture.sh -z                               # pack into tar.gz after the capture, for easy copying

set -u

# ---------------------------------------------------------------------------
# Default parameters
# ---------------------------------------------------------------------------
PROC="ApplicationServices"   # process name
DURATION=120                 # seconds per capture
FREQ=199                     # sampling frequency
MMAP_PAGES=64                # ring buffer pages
OUTDIR="/data/perfwork"      # output directory (on a persistent partition, do not use /tmp)
ROUNDS=1                     # number of captures
INTERVAL=0                   # with several captures, seconds between the starts of two captures
KEEP=0                       # keep only the latest N results, 0 = no cleanup
MIN_FREE_MB=200              # do not capture when free space is below this value
SYSTEM_WIDE=0                # 1 = system-wide capture (-a)
STAT_ONLY=0                  # 1 = count only with perf stat
EVENT="cpu-clock"            # sampling event
NO_SCRIPT=0                  # 1 = do not create out.perf.gz
PACK=0                       # 1 = pack into tar.gz after each capture
PERF="${PERF:-perf}"
ANALYZER="${ANALYZER:-perf_analyzer}"

usage() {
    cat << EOF
Usage: $0 [options] [process [seconds [frequency]]]

Positional arguments (optional, after the options):
  process       process to capture (default $PROC)
  seconds       duration of each capture (default $DURATION)
  frequency     sampling frequency in Hz (default $FREQ)
  e.g.: $0 ApplicationServices 60 199

Options:
  -p process    process to capture (default $PROC)
  -t seconds    duration of each capture (default $DURATION)
  -F freq       sampling frequency in Hz (default $FREQ)
  -m pages      ring buffer pages, a power of 2 (default $MMAP_PAGES)
  -e event      sampling event (default $EVENT)
  -o dir        output directory (default $OUTDIR)
  -n count      number of captures (default $ROUNDS)
  -i seconds    interval between captures, counted from the start times (default $INTERVAL)
  -k count      keep only the latest N results (default 0, no cleanup)
  -f MB         stop when free space is below this value (default $MIN_FREE_MB)
  -a            system-wide capture (no process)
  -S            count only with perf stat, no sampling
  -N            do not create out.perf.gz (saves time and space)
  -z            pack into tar.gz after each capture
  -h            show help
Environment variables: PERF=path of the perf command, ANALYZER=path of the perf_analyzer command
EOF
}

log()  { echo "[$(date '+%H:%M:%S')] $*"; }
warn() { echo "[$(date '+%H:%M:%S')] WARNING: $*" >&2; }
die()  { echo "[$(date '+%H:%M:%S')] ERROR: $*" >&2; exit 1; }

is_uint() { case "$1" in ''|*[!0-9]*) return 1 ;; *) return 0 ;; esac; }

# ---------------------------------------------------------------------------
# Argument parsing
# ---------------------------------------------------------------------------
while getopts "p:t:F:m:e:o:n:i:k:f:aSNzh" opt; do
    case "$opt" in
        p) PROC="$OPTARG" ;;
        t) DURATION="$OPTARG" ;;
        F) FREQ="$OPTARG" ;;
        m) MMAP_PAGES="$OPTARG" ;;
        e) EVENT="$OPTARG" ;;
        o) OUTDIR="$OPTARG" ;;
        n) ROUNDS="$OPTARG" ;;
        i) INTERVAL="$OPTARG" ;;
        k) KEEP="$OPTARG" ;;
        f) MIN_FREE_MB="$OPTARG" ;;
        a) SYSTEM_WIDE=1 ;;
        S) STAT_ONLY=1 ;;
        N) NO_SCRIPT=1 ;;
        z) PACK=1 ;;
        h) usage; exit 0 ;;
        *) usage; exit 1 ;;
    esac
done
shift $((OPTIND - 1))

# Positional arguments: process name, seconds, sampling frequency
[ $# -ge 1 ] && [ -n "$1" ] && PROC="$1"
[ $# -ge 2 ] && [ -n "$2" ] && DURATION="$2"
[ $# -ge 3 ] && [ -n "$3" ] && FREQ="$3"
[ $# -gt 3 ] && { echo "Too many arguments: $*" >&2; usage; exit 1; }

for v in DURATION FREQ MMAP_PAGES ROUNDS INTERVAL KEEP MIN_FREE_MB; do
    eval "val=\$$v"
    is_uint "$val" || die "$v must be a non-negative integer: $val"
done
[ "$DURATION" -gt 0 ] || die "capture duration must be greater than 0"
[ "$ROUNDS" -gt 0 ] || die "number of captures must be greater than 0"

# ---------------------------------------------------------------------------
# Environment check
# ---------------------------------------------------------------------------
[ "$(id -u)" -eq 0 ] || die "run as root (needed to set kernel parameters and read kernel symbols)"
command -v "$PERF" > /dev/null 2>&1 || die "cannot find perf ($PERF), deploy perf first or give it with PERF=path"
HAVE_ANALYZER=0
command -v "$ANALYZER" > /dev/null 2>&1 && HAVE_ANALYZER=1

mkdir -p "$OUTDIR" || die "cannot create output directory $OUTDIR"

free_mb() {
    # BusyBox df compatible: take the available KB from the last line of the output
    df -k "$1" 2>/dev/null | awk 'NR>1 {avail=$(NF-2)} END {print int(avail/1024)}'
}

# ---------------------------------------------------------------------------
# Kernel parameters: relaxed before the capture, restored on exit
# ---------------------------------------------------------------------------
PARANOID_FILE=/proc/sys/kernel/perf_event_paranoid
KPTR_FILE=/proc/sys/kernel/kptr_restrict
OLD_PARANOID=""
OLD_KPTR=""
[ -r "$PARANOID_FILE" ] && OLD_PARANOID=$(cat "$PARANOID_FILE")
[ -r "$KPTR_FILE" ] && OLD_KPTR=$(cat "$KPTR_FILE")

restore_sysctl() {
    [ -n "$OLD_PARANOID" ] && echo "$OLD_PARANOID" > "$PARANOID_FILE" 2>/dev/null
    [ -n "$OLD_KPTR" ] && echo "$OLD_KPTR" > "$KPTR_FILE" 2>/dev/null
}

CUR_PERF_PID=""
on_exit() {
    if [ -n "$CUR_PERF_PID" ] && kill -0 "$CUR_PERF_PID" 2>/dev/null; then
        kill -INT "$CUR_PERF_PID" 2>/dev/null
        wait "$CUR_PERF_PID" 2>/dev/null
    fi
    restore_sysctl
}
trap on_exit EXIT
trap 'warn "interrupted, stopping the capture"; exit 130' INT TERM

# Same as:
#   echo -1 > /proc/sys/kernel/perf_event_paranoid   allow capturing all events and kernel call stacks
#   echo 0  > /proc/sys/kernel/kptr_restrict         make /proc/kallsyms show the real addresses
echo -1 > "$PARANOID_FILE" 2>/dev/null || warn "cannot set $PARANOID_FILE"
echo 0  > "$KPTR_FILE" 2>/dev/null     || warn "cannot set $KPTR_FILE"
log "Set perf_event_paranoid=$(cat "$PARANOID_FILE" 2>/dev/null) kptr_restrict=$(cat "$KPTR_FILE" 2>/dev/null) (old values ${OLD_PARANOID:-?}/${OLD_KPTR:-?}, restored on exit)"

# ---------------------------------------------------------------------------
# Cleanup of old results
# ---------------------------------------------------------------------------
list_runs() {
    # List only result directories (not packages); the directory names carry a timestamp, so sorting by name sorts by time
    for d in "$OUTDIR"/"${TAG}"_*; do
        [ -d "$d" ] && echo "$d"
    done | sort
}

cleanup_old() {
    [ "$KEEP" -gt 0 ] || return 0
    total=$(list_runs | wc -l)
    del=$((total - KEEP))
    [ "$del" -gt 0 ] || return 0
    list_runs | head -n "$del" | while read -r d; do
        rm -rf "$d" "$d.tar.gz" && log "Deleted old result $(basename "$d")"
    done
}

# ---------------------------------------------------------------------------
# One capture
# ---------------------------------------------------------------------------
if [ "$SYSTEM_WIDE" -eq 1 ]; then TAG="system"; else TAG="$PROC"; fi

capture_once() {
    round="$1"
    stamp=$(date '+%Y%m%d_%H%M%S')
    dir="$OUTDIR/${TAG}_${stamp}"

    avail=$(free_mb "$OUTDIR")
    if [ -n "$avail" ] && [ "$avail" -lt "$MIN_FREE_MB" ]; then
        warn "$OUTDIR has ${avail} MB free, below ${MIN_FREE_MB} MB, skipping this capture"
        return 1
    fi

    # Target process (looked up again each time, so captures continue after the process restarts)
    target=""
    pid=""
    if [ "$SYSTEM_WIDE" -eq 1 ]; then
        target="-a"
    else
        pids=$(pidof "$PROC" 2>/dev/null)
        [ -n "$pids" ] || { warn "cannot find process $PROC, skipping this capture"; return 1; }
        pid=$(echo "$pids" | awk '{print $1}')
        [ "$(echo "$pids" | wc -w)" -gt 1 ] && warn "there are several $PROC processes ($pids), capturing only $pid"
        target="-p $pid"
    fi

    mkdir -p "$dir" || { warn "cannot create $dir"; return 1; }
    log "Capture $round/$ROUNDS: $TAG ${pid:+(pid $pid) }for ${DURATION} s -> $dir"

    # Capture info
    {
        echo "Start time: $(date '+%Y-%m-%d %H:%M:%S')"
        echo "Hostname:   $(hostname 2>/dev/null)"
        echo "Kernel:     $(uname -a)"
        echo "perf:       $($PERF --version 2>&1 | head -n 1)"
        echo "Process:    $TAG ${pid:+pid=$pid}"
        if [ -n "$pid" ] && [ -r "/proc/$pid/exe" ]; then
            exe=$(readlink "/proc/$pid/exe" 2>/dev/null)
            echo "Program:    $exe"
            [ -n "$exe" ] && echo "md5:        $(md5sum "$exe" 2>/dev/null | awk '{print $1}')"
        fi
        echo "Params:     duration=${DURATION}s freq=${FREQ}Hz event=$EVENT buffer=${MMAP_PAGES}pages"
    } > "$dir/info.txt"

    # Memory mapping snapshot (saved before the capture, so there is a record even if the process restarts during the capture)
    [ -n "$pid" ] && cp "/proc/$pid/maps" "$dir/maps.txt" 2>/dev/null

    if [ "$STAT_ONLY" -eq 1 ]; then
        echo "Command:    $PERF stat -e task-clock,context-switches,cpu-migrations,page-faults -I 10000 $target -- sleep $DURATION" >> "$dir/info.txt"
        # shellcheck disable=SC2086
        "$PERF" stat -e task-clock,context-switches,cpu-migrations,page-faults -I 10000 \
            $target -o "$dir/stat.txt" -- sleep "$DURATION" &
        CUR_PERF_PID=$!
        wait "$CUR_PERF_PID"
        CUR_PERF_PID=""
        log "Counts: $dir/stat.txt"
    else
        echo "Command:    $PERF record -e $EVENT -F $FREQ -m $MMAP_PAGES --call-graph fp --proc-map-timeout 10000 $target -o perf.data -- sleep $DURATION" >> "$dir/info.txt"
        # shellcheck disable=SC2086
        "$PERF" record -e "$EVENT" -F "$FREQ" -m "$MMAP_PAGES" --call-graph fp \
            --proc-map-timeout 10000 $target -o "$dir/perf.data" -- sleep "$DURATION" \
            > "$dir/record.log" 2>&1 &
        CUR_PERF_PID=$!
        wait "$CUR_PERF_PID"
        rc=$?
        CUR_PERF_PID=""
        if [ "$rc" -ne 0 ] || [ ! -s "$dir/perf.data" ]; then
            warn "perf record failed (returned $rc), see $dir/record.log"
            return 1
        fi

        # Kernel symbols: export right after the capture, while the driver modules are still loaded
        cat /proc/kallsyms > "$dir/kallsyms" 2>/dev/null

        # Sample statistics
        "$PERF" report -i "$dir/perf.data" --header-only 2>/dev/null \
            | grep -iE "nr_samples|sample|lost" | head -n 5 >> "$dir/info.txt"
        grep -iE "lost|wake|samples" "$dir/record.log" | tail -n 3 >> "$dir/info.txt"

        # Export text (with memory mappings) for perf_analyzer
        if [ "$NO_SCRIPT" -eq 0 ] || [ "$HAVE_ANALYZER" -eq 1 ]; then
            "$PERF" script -i "$dir/perf.data" --show-mmap-events 2>/dev/null > "$dir/out.perf"
            if [ "$HAVE_ANALYZER" -eq 1 ] && [ -s "$dir/out.perf" ]; then
                "$ANALYZER" "$dir/out.perf" --duration "$DURATION" \
                    --addr-list "$dir/addrs.txt" --folded-out "$dir/out.folded" \
                    > "$dir/report.txt" 2> "$dir/analyzer.log" \
                    && log "Analysis report: $dir/report.txt" \
                    || warn "perf_analyzer failed, see $dir/analyzer.log"
            fi
            if [ "$NO_SCRIPT" -eq 0 ]; then
                gzip -f "$dir/out.perf"
            else
                rm -f "$dir/out.perf"
            fi
        fi
    fi

    echo "End time:   $(date '+%Y-%m-%d %H:%M:%S')" >> "$dir/info.txt"

    if [ "$PACK" -eq 1 ]; then
        tar -czf "$dir.tar.gz" -C "$OUTDIR" "$(basename "$dir")" 2>/dev/null \
            && log "Packed: $dir.tar.gz" || warn "packing failed"
    fi

    size=$(du -sk "$dir" 2>/dev/null | awk '{print $1}')
    log "Done, uses ${size:-?} KB, free space $(free_mb "$OUTDIR") MB"
    cleanup_old
    return 0
}

# ---------------------------------------------------------------------------
# Main loop
# ---------------------------------------------------------------------------
log "Process $([ "$SYSTEM_WIDE" -eq 1 ] && echo system-wide || echo "$PROC"), ${DURATION} s each, frequency ${FREQ} Hz, ${ROUNDS} times"
log "Output directory $OUTDIR, $(free_mb "$OUTDIR") MB free; perf_analyzer: $([ "$HAVE_ANALYZER" -eq 1 ] && echo available || echo not found, saving raw data only)"

i=1
while [ "$i" -le "$ROUNDS" ]; do
    start=$(date +%s)
    capture_once "$i"
    if [ "$i" -lt "$ROUNDS" ] && [ "$INTERVAL" -gt 0 ]; then
        elapsed=$(( $(date +%s) - start ))
        wait_s=$(( INTERVAL - elapsed ))
        if [ "$wait_s" -gt 0 ]; then
            log "Waiting ${wait_s} s before the next capture"
            sleep "$wait_s"
        fi
    fi
    i=$((i + 1))
done

log "All done, results in $OUTDIR"
