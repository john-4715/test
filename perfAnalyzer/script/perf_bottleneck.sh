#!/bin/sh
# perf_bottleneck.sh - manually capture one set of software bottleneck data and pack it (BusyBox sh compatible)
#
# Capture and reports are exactly the same as the PerfMonitor daemon (both call "PerfMonitor --collect"), but they do not affect each other:
#   - does not read or write the daemon's configuration and output directory (output goes to /data/perfwork/manual by default)
#   - each run creates a package with a timestamp and never overwrites the daemon's <target>_<platform>.tar.gz
#   - captures only one period, then packs and exits
#
# Default parameters:
#   process ApplicationServices, -c -s 0 -C 10, sampling frequency 199 Hz, nice 10 (same as PerfMonitor.json)
#   capture duration 600 seconds by default (10 minutes; PerfMonitor default 30 seconds), change with -t
#
# Results (<output dir>/):
#   <process>_bn_<date time>_<platform>.tar.gz       package of the result directory (copy to the host and analyze with gen_flame.sh / perf-web)
#   <process>_bn_<date time>_<platform>.report.md    bottleneck report (Markdown)
#   <process>_bn_<date time>_<platform>.report.txt   bottleneck report (plain text)
#   <platform> comes from the Platform line of info.txt in the result directory: SS, E3-short, E3-full, etc.; left out when not available
#
# Examples:
#   ./perf_bottleneck.sh                       # capture ApplicationServices with the default parameters
#   ./perf_bottleneck.sh -p BACnetRouter       # give the process name
#   ./perf_bottleneck.sh -A                    # system-wide capture
#   ./perf_bottleneck.sh -t 60 -F 999          # capture 60 seconds, 999 Hz
#   ./perf_bottleneck.sh -- -s 10 -x mem       # arguments after "--" are passed to PerfMonitor --collect as they are
#   ./perf_bottleneck.sh -R <result dir>       # no capture, regenerate the report (PerfMonitor --report)

set -u

# ---------------------------------------------------------------------------
# Default parameters
# ---------------------------------------------------------------------------
PROC="ApplicationServices"     # process name
PID=""                         # process ID (takes precedence over the process name)
SYSTEM=0                       # 1 = system-wide capture
DURATION=600                   # capture seconds (10 minutes)
FREQ=199                       # CPU hotspot sampling frequency in Hz
OUTDIR="/data/perfwork/manual" # output directory (do not use the daemon's /data/perfwork/PerfMonitor)
NICE=10                        # nice value of the capture process
KEEP=0                         # 1 = do not pack, keep the result directory
FORCE=0                        # 1 = continue even if another capture is running
MIN_FREE_MB=200                # minimum free space of the output directory
BASE_ARGS="-c -s 0 -C 10"      # fixed arguments passed to PerfMonitor --collect
REGEN=""                       # only regenerate the report from an existing result directory

usage() {
    cat << EOF
Usage: $0 [options] [-- other arguments of PerfMonitor --collect]

Captures only one period, then packs. Options:
  -p process  process to measure (default $PROC)
  -P PID      give the process ID directly (takes precedence over -p)
  -A          system-wide capture (all processes and CPUs, ignores -p/-P)
  -t seconds  capture duration (default $DURATION)
  -F freq     CPU hotspot sampling frequency in Hz (default $FREQ)
  -o dir      output directory (default $OUTDIR)
  -n nice     nice value of the capture process (default $NICE)
  -k          do not pack, keep the result directory
  -f          capture even while the PerfMonitor daemon is capturing (the two captures disturb each other, not recommended)
  -R dir      no capture, regenerate bottleneck_report.md/.txt from the raw data of an existing result directory
  -h          show help
Arguments after "--" are appended to PerfMonitor --collect as they are (all arguments: PerfMonitor --collect -h).
Environment variables: PERFMONITOR = path of the PerfMonitor program; PERF / STRACE = path of perf / strace
EOF
}

log()  { echo "[$(date '+%H:%M:%S')] $*"; }
die()  { echo "[$(date '+%H:%M:%S')] ERROR: $*" >&2; exit 1; }

is_uint() { case "$1" in ''|*[!0-9]*) return 1;; *) return 0;; esac; }

while getopts "p:P:At:F:o:n:kfR:h" opt; do
    case "$opt" in
        p) PROC="$OPTARG" ;;
        P) PID="$OPTARG" ;;
        A) SYSTEM=1 ;;
        t) DURATION="$OPTARG" ;;
        F) FREQ="$OPTARG" ;;
        o) OUTDIR="$OPTARG" ;;
        n) NICE="$OPTARG" ;;
        k) KEEP=1 ;;
        f) FORCE=1 ;;
        R) REGEN="$OPTARG" ;;
        h) usage; exit 0 ;;
        *) usage; exit 1 ;;
    esac
done
shift $((OPTIND - 1))
[ "${1:-}" = "--" ] && shift
# The remaining arguments (after "--") are passed to PerfMonitor --collect as they are

is_uint "$DURATION" && [ "$DURATION" -gt 0 ] || die "capture duration must be a positive integer: $DURATION"
is_uint "$FREQ" && [ "$FREQ" -gt 0 ] && [ "$FREQ" -le 10000 ] || die "sampling frequency must be 1-10000: $FREQ"
[ -z "$PID" ] || is_uint "$PID" || die "PID must be a number: $PID"
case "$NICE" in -[0-9]*|[0-9]*) ;; *) die "nice value must be an integer: $NICE" ;; esac
OUTDIR="${OUTDIR%/}"
[ -n "$OUTDIR" ] || die "output directory must not be empty"

# ---------------------------------------------------------------------------
# Paths of the PerfMonitor program and perf
# ---------------------------------------------------------------------------
SCRIPT_DIR=$(cd "$(dirname "$0")" && pwd)
PM="${PERFMONITOR:-}"
if [ -z "$PM" ]; then
    for c in /opt/PerfMonitor/PerfMonitor "$SCRIPT_DIR/PerfMonitor"; do
        [ -x "$c" ] && { PM="$c"; break; }
    done
fi
[ -n "$PM" ] && [ -x "$PM" ] || die "cannot find the PerfMonitor program (give it with the environment variable PERFMONITOR)"

# -R: only regenerate the report, no root needed
if [ -n "$REGEN" ]; then
    [ -d "$REGEN" ] || die "result directory does not exist: $REGEN"
    exec "$PM" --report "${REGEN%/}"
fi

[ "$(id -u)" = "0" ] || die "root privileges required (needed by perf and /proc/PID/mem)"

export PATH="/usr/sbin:/usr/bin:/sbin:/bin:/usr/local/bin:/data/tools:${PATH:-}"

# Without PERF, use the "perf" path from the PerfMonitor configuration (read only, the configuration is not changed)
if [ -z "${PERF:-}" ]; then
    for cfg in /data/perfwork/PerfMonitor.json /etc/PerfMonitor/PerfMonitor.json; do
        [ -f "$cfg" ] || continue
        p=$(sed -n 's/^[[:space:]]*"perf"[[:space:]]*:[[:space:]]*"\([^"]*\)".*/\1/p' "$cfg" | head -n 1)
        [ -n "$p" ] && export PERF="$p"
        break
    done
fi

# ---------------------------------------------------------------------------
# Checks: process to measure, other captures, free space
# ---------------------------------------------------------------------------
if [ "$SYSTEM" = "1" ]; then
    TARGET_ARGS="-A"
    log "System-wide capture"
elif [ -n "$PID" ]; then
    [ -d "/proc/$PID" ] || die "process $PID does not exist"
    TARGET_ARGS="-P $PID"
    log "Target process: PID $PID"
else
    TARGET_ARGS="-p $PROC"
    log "Target process: $PROC"
fi

# When the daemon or another script is capturing ("PerfMonitor --collect"), the two perf captures disturb each other
running_collect() {
    for d in /proc/[0-9]*; do
        [ "${d#/proc/}" = "$$" ] && continue
        cmd=$(tr '\0' ' ' < "$d/cmdline" 2>/dev/null) || continue
        case "$cmd" in
            *PerfMonitor\ --collect*) echo "${d#/proc/}"; return 0 ;;
        esac
    done
    return 1
}
if other=$(running_collect); then
    if [ "$FORCE" = "1" ]; then
        log "WARNING: capture process $other is running, continuing anyway (-f)"
    else
        die "capture process $other is running (a scheduled capture of the PerfMonitor daemon?), run again after it ends;
      or create /data/perfwork/PerfMonitor.disable to pause the daemon's captures, and delete it when done"
    fi
fi

mkdir -p "$OUTDIR" || die "cannot create output directory $OUTDIR"
free_mb=$(df -k "$OUTDIR" 2>/dev/null | awk 'NR > 1 && NF >= 4 { v = $(NF - 2) } END { if (v != "") print int(v / 1024) }')
if [ -n "$free_mb" ] && [ "$free_mb" -lt "$MIN_FREE_MB" ]; then
    die "$OUTDIR has only ${free_mb} MB left (< ${MIN_FREE_MB} MB)"
fi

# ---------------------------------------------------------------------------
# Capture (one period)
# ---------------------------------------------------------------------------
list_runs() {
    for r in "$OUTDIR"/*_bn_*; do
        [ -d "$r" ] && echo "${r##*/}"
    done
}
BEFORE=$(list_runs)

# Ctrl-C is also sent to PerfMonitor --collect, which stops the capture and generates the report from the data captured so far;
# the script itself does not exit, it waits for it to end and then packs as usual
trap ':' INT TERM

log "Starting capture: $PM --collect $BASE_ARGS -t $DURATION -F $FREQ $TARGET_ARGS -o $OUTDIR $*"
# shellcheck disable=SC2086
nice -n "$NICE" "$PM" --collect $BASE_ARGS -t "$DURATION" -F "$FREQ" $TARGET_ARGS -o "$OUTDIR" "$@"
RC=$?
trap - INT TERM

# New result directory = a directory that did not exist before the capture
RUN=""
for r in $(list_runs); do
    echo "$BEFORE" | grep -qx "$r" && continue
    [ -d "$OUTDIR/$r" ] && RUN="$r"
done
[ -n "$RUN" ] || die "capture failed (rc=$RC), no result directory was created"
RUNDIR="$OUTDIR/$RUN"
[ "$RC" = "0" ] || log "WARNING: capture returned rc=$RC, packing the existing data anyway"

# ---------------------------------------------------------------------------
# Packing
# ---------------------------------------------------------------------------
if [ "$KEEP" = "1" ]; then
    log "Done, result directory: $RUNDIR"
    exit "$RC"
fi

# Platform (HW_PLATFORM_NAME / E3BUILD at PerfMonitor build time): "E3 (short rootfs), aarch64" -> E3-short
PLAT=$(sed -n 's/^Platform: *//p' "$RUNDIR/info.txt" 2>/dev/null | head -n 1)
case "$PLAT" in
    "E3 (short rootfs)"*) PLAT=E3-short ;;
    "E3 (full rootfs)"*)  PLAT=E3-full ;;
    *)                    PLAT=$(echo "${PLAT%%,*}" | tr -cd 'A-Za-z0-9_-') ;;
esac
[ "$PLAT" = "unknown" ] && PLAT=""
NAME=$RUN
[ -n "$PLAT" ] && NAME="${RUN}_$PLAT"

for ext in md txt; do
    [ -f "$RUNDIR/bottleneck_report.$ext" ] && cp -f "$RUNDIR/bottleneck_report.$ext" "$OUTDIR/$NAME.report.$ext"
done
ARC="$OUTDIR/$NAME.tar.gz"
log "Packing $ARC"
if nice -n "$NICE" tar -czf "$ARC.tmp" -C "$OUTDIR" "$RUN"; then
    mv -f "$ARC.tmp" "$ARC"
    rm -rf "$RUNDIR"
else
    rm -f "$ARC.tmp"
    die "packing failed, the result directory is kept in $RUNDIR"
fi

log "Done:"
log "  package $ARC ($(du -k "$ARC" | awk '{print $1}') KB)"
[ -f "$OUTDIR/$NAME.report.md" ]  && log "  report  $OUTDIR/$NAME.report.md"
[ -f "$OUTDIR/$NAME.report.txt" ] && log "  report  $OUTDIR/$NAME.report.txt"
exit "$RC"
