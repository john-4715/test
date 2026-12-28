#!/bin/bash
# gen_flame.sh - generate analysis reports and flame graphs on the host for perf data captured on SS / E3 boards
#
# Essentially a wrapper around the command below that picks the symbol directory of the platform automatically:
#   make -C <perfAnalyzer dir> report DATA=<perf.data> KALLSYMS=<kallsyms> \
#        SYMFS=<symbol dir> FLAMEGRAPH=<FlameGraph dir> DURATION=<seconds> OUT_DIR=<output dir>
#
# The data directory is usually the result directory copied back by perf_capture.sh (with perf.data, kallsyms, info.txt);
# the .tar.gz it packs can also be given directly.
#
# Examples:
#   ./gen_flame.sh /home/hejr/perfwork/ss_0412                     # detect platform and capture duration automatically
#   ./gen_flame.sh -p ss -t 120 /home/hejr/perfwork/ss_0412          # give platform and duration
#   ./gen_flame.sh -p e3 /home/hejr/perfwork/e3_0415                 # E3 (default rootfs_arm64-short)
#   ./gen_flame.sh -p e3 -v full /home/hejr/perfwork/e3_0415         # E3 full version (rootfs_arm64-full)
#   ./gen_flame.sh ApplicationServices_20261014_102001.tar.gz        # process a package directly
#   ./gen_flame.sh <perf_bottleneck result dir>/mem                   # memory page-fault flame graph (detected automatically)
#   ./gen_flame.sh <PerfMonitor result dir>/offcpu                    # off-CPU flame graph: where threads wait and for how long (detected automatically)
#   ./gen_flame.sh -s rootfs_newarm.syms.tar.gz <data dir>            # use the symbol table package built by G4 (export_syms.sh) instead of a symbol directory
#
# Symbol directory -s: an unstripped rootfs (rootfs_partition_unstripped), or the symbol tables exported by export_syms.sh
# (a directory or .syms.tar.gz, one <file>.sym per ELF, symbols only and no code, much smaller)

set -u

# ---------------------------------------------------------------------------
# Default paths (adjust to the actual environment)
# ---------------------------------------------------------------------------
G4_DIR="/home/hejr/workspace/facsplat_sw/G4_small"     # project root directory
ANALYZER_DIR="/home/hejr/test/perfAnalyzer"            # directory with the perf_analyzer source and Makefile
FLAMEGRAPH="/home/hejr/FlameGraph"                     # FlameGraph script directory
STRIP_TOOL="/opt/arm-buildroot-linux-gnueabihf_sdk-buildroot/bin/arm-buildroot-linux-gnueabihf-strip"
APP_PATH="/opt/ApplicationServices/ApplicationServices"  # program used for the version check (path on the board)

PLATFORM=""          # ss | e3, empty = detect automatically
E3_VARIANT="short"   # E3 uses rootfs_arm64-short or rootfs_arm64-full
E3_VARIANT_SET=0     # 1 = given with -v, do not choose by the Platform line of info.txt
DURATION=""          # capture seconds, empty = read from info.txt
SYMFS=""             # a manually given symbol directory overrides the automatic choice
OUT_DIR=""           # output directory, default <data dir>/report
TITLE=""             # flame graph title
OPEN_AFTER=0

usage() {
    cat << EOF
Usage: $0 [options] <data dir | .tar.gz packed by perf_capture>

Options:
  -p ss|e3      platform (default: detect automatically: use the Platform line of info.txt first, otherwise armv7l is SS, aarch64 is E3)
  -v short|full E3 firmware version (default: by the Platform line of info.txt, otherwise short, i.e. rootfs_arm64-short)
  -t seconds    capture duration, used to compute the average CPU usage (default: read from info.txt)
  -s dir        symbol directory given manually (overrides the automatic choice by platform)
  -o dir        output directory (default <data dir>/report)
  -T title      flame graph title (default "<platform> <program name>"; the platform name is added when it does not start with it)
  -g dir        project root directory (default $G4_DIR)
  -a dir        perfAnalyzer directory (default $ANALYZER_DIR)
  -f dir        FlameGraph directory (default $FLAMEGRAPH)
  -O            open the flame graph in a browser when done
  -h            show help
EOF
}

log()  { echo "[$(date '+%H:%M:%S')] $*"; }
warn() { echo "[$(date '+%H:%M:%S')] WARNING: $*" >&2; }
die()  { echo "[$(date '+%H:%M:%S')] ERROR: $*" >&2; exit 1; }

while getopts "p:v:t:s:o:T:g:a:f:Oh" opt; do
    case "$opt" in
        p) PLATFORM=$(echo "$OPTARG" | tr 'A-Z' 'a-z') ;;
        v) E3_VARIANT="$OPTARG"; E3_VARIANT_SET=1 ;;
        t) DURATION="$OPTARG" ;;
        s) SYMFS="$OPTARG" ;;
        o) OUT_DIR="$OPTARG" ;;
        T) TITLE="$OPTARG" ;;
        g) G4_DIR="$OPTARG" ;;
        a) ANALYZER_DIR="$OPTARG" ;;
        f) FLAMEGRAPH="$OPTARG" ;;
        O) OPEN_AFTER=1 ;;
        h) usage; exit 0 ;;
        *) usage; exit 1 ;;
    esac
done
shift $((OPTIND - 1))
[ $# -eq 1 ] || { usage; exit 1; }
INPUT="$1"

# ---------------------------------------------------------------------------
# 1. Prepare the data directory (.tar.gz supported)
# ---------------------------------------------------------------------------
if [ -f "$INPUT" ] && [[ "$INPUT" == *.tar.gz || "$INPUT" == *.tgz ]]; then
    extract_to="$(dirname "$(readlink -f "$INPUT")")"
    log "Extracting $INPUT"
    top=$(tar -tzf "$INPUT" | head -n 1 | cut -d/ -f1)
    tar -xzf "$INPUT" -C "$extract_to" || die "extraction failed"
    DATA_DIR="$extract_to/$top"
else
    DATA_DIR="$INPUT"
fi
DATA_DIR=$(readlink -f "$DATA_DIR")
[ -d "$DATA_DIR" ] || die "data directory does not exist: $DATA_DIR"

DATA="$DATA_DIR/perf.data"
KALLSYMS="$DATA_DIR/kallsyms"
INFO="$DATA_DIR/info.txt"
[ -f "$DATA" ] || die "cannot find $DATA"
# The offcpu/ directory of PerfMonitor has no kallsyms of its own; use the one in cpu/ or mem/ of the same capture
for k in "$KALLSYMS" "$DATA_DIR/../cpu/kallsyms" "$DATA_DIR/../mem/kallsyms"; do
    [ -f "$k" ] && { KALLSYMS=$(readlink -f "$k"); break; }
done
[ -f "$KALLSYMS" ] || { warn "cannot find kallsyms, kernel functions will be shown as addresses"; KALLSYMS=""; }

# ---------------------------------------------------------------------------
# 2. Detect the platform and the capture duration
# ---------------------------------------------------------------------------
# The info.txt of PerfMonitor has a line "Platform:   E3 (short rootfs), aarch64" (the platform at build time)
# (accept the Chinese keys of older capture packages)
PLATFORM_LINE=""
# info.txt keys written by older capture scripts in Chinese, kept as UTF-8 bytes so that
# old capture packages still work: Platform, event, duration, Process, Program, Kernel.
OLD_PLATFORM=$(printf '\345\271\263\345\217\260')
OLD_EVENT=$(printf '\344\272\213\344\273\266')
OLD_DURATION=$(printf '\346\227\266\351\225\277')
OLD_PROCESS=$(printf '\350\277\233\347\250\213')
OLD_PROGRAM=$(printf '\347\250\213\345\272\217')
OLD_KERNEL=$(printf '\345\206\205\346\240\270')
[ -f "$INFO" ] && PLATFORM_LINE=$(grep -m1 -E "^(Platform|$OLD_PLATFORM):" "$INFO" | sed -E 's/^[^:]*:[[:space:]]*//')
if [ -z "$PLATFORM" ]; then
    if [[ "$PLATFORM_LINE" == E3* ]]; then
        PLATFORM="e3"
    elif [[ "$PLATFORM_LINE" == SS* ]]; then
        PLATFORM="ss"
    elif [ -f "$INFO" ] && grep -q "aarch64" "$INFO"; then
        PLATFORM="e3"
    elif [ -f "$INFO" ] && grep -qE "armv7|armv6" "$INFO"; then
        PLATFORM="ss"
    else
        die "cannot detect the platform automatically (no info.txt, or no kernel architecture in it), use -p ss or -p e3"
    fi
    log "Detected platform: $PLATFORM"
fi

if [ "$PLATFORM" = "e3" ] && [ "$E3_VARIANT_SET" -eq 0 ]; then
    case "$PLATFORM_LINE" in
        *"full rootfs"*)  E3_VARIANT="full" ;;
        *"short rootfs"*) E3_VARIANT="short" ;;
    esac
fi

case "$PLATFORM" in
    ss) ROOTFS_NAME="rootfs_newarm" ;;
    e3) case "$E3_VARIANT" in
            short) ROOTFS_NAME="rootfs_arm64-short" ;;
            full)  ROOTFS_NAME="rootfs_arm64-full" ;;
            *) die "-v must be short or full" ;;
        esac ;;
    *) die "platform must be ss or e3: $PLATFORM" ;;
esac
[ -n "$SYMFS" ] || SYMFS="$G4_DIR/$ROOTFS_NAME/rootfs_partition_unstripped"
# Symbol table package (.tar.gz made by export_syms.sh): extract to a temporary directory, the root inside the package is rootfs_syms/
SYMS_TMP=""
if [ -f "$SYMFS" ]; then
    SYMS_TMP=$(mktemp -d)
    trap 'rm -rf "$SYMS_TMP"' EXIT
    tar -xzf "$SYMFS" -C "$SYMS_TMP" 2> /dev/null || die "cannot extract the symbol table package: $SYMFS"
    d=$(find "$SYMS_TMP" -maxdepth 3 -name .perf-syms -printf '%h\n' | head -n 1)
    [ -n "$d" ] || die "$SYMFS is not a symbol table package (.perf-syms not found)"
    log "Symbol table package $(basename "$SYMFS") (exported $(grep -m1 '^created' "$d/.perf-syms" | cut -d' ' -f2-))"
    SYMFS=$d
fi
[ -d "$SYMFS" ] || die "symbol directory does not exist: $SYMFS"

# mem/ directory of perf_bottleneck.sh / PerfMonitor: each sample is one page fault (one new memory page), not CPU time
# info.txt keys: older versions in Chinese ($OLD_EVENT=, $OLD_DURATION=, $OLD_PROCESS:, $OLD_PROGRAM:), newer versions in English (event=, duration=, Process:, Program:)
MEM_MODE=0
if [ -f "$INFO" ] && grep -qE "($OLD_EVENT|event)=page-faults" "$INFO"; then
    MEM_MODE=1
    log "Memory page-fault data: the flame graph width is the number of newly used memory pages, the percentages in the report are shares of page faults (not CPU)"
    [ -n "$DURATION" ] || DURATION=0
fi
# offcpu/ directory of PerfMonitor: call stacks of context switches + a record of every switch out/in; the flame graph width is the time off the CPU
OFFCPU_MODE=0
if [ "$MEM_MODE" -eq 0 ] && [ -f "$INFO" ] && grep -q "event=context-switches" "$INFO"; then
    OFFCPU_MODE=1
    log "off-CPU data: the flame graph width is the time threads spend off the CPU (waiting for locks, IO, events, timers, and for the CPU after preemption), not CPU time"
    [ -n "$DURATION" ] || DURATION=0
fi
if [ -z "$DURATION" ] && [ -f "$INFO" ]; then
    DURATION=$(grep -oE "($OLD_DURATION|duration)=[0-9]+" "$INFO" | head -n 1 | cut -d= -f2)
fi
if [ -z "$DURATION" ]; then
    warn "cannot determine the capture duration, the report will not compute the average CPU usage (use -t to give it)"
    DURATION=0
fi

[ -n "$OUT_DIR" ] || OUT_DIR="$DATA_DIR/report"
mkdir -p "$OUT_DIR" || die "cannot create output directory $OUT_DIR"

prog=""
[ -f "$INFO" ] && prog=$(grep -E "^($OLD_PROCESS|Process):" "$INFO" | awk '{print $2}')
PLAT_NAME=$(echo "$PLATFORM" | tr 'a-z' 'A-Z')
[ -n "$TITLE" ] || TITLE="${prog:-perf}"
# The title starts with the platform name (added when a title given with -T has none)
case "$TITLE" in "$PLAT_NAME "*|"$PLAT_NAME") ;; *) TITLE="$PLAT_NAME $TITLE" ;; esac
# flamegraph.pl does not support Chinese titles (garbled), use English
[ "$MEM_MODE" -eq 1 ] && case "$TITLE" in *"page faults"*) ;; *) TITLE="$TITLE - page faults (where new memory is touched)" ;; esac
[ "$OFFCPU_MODE" -eq 1 ] && case "$TITLE" in *"off-CPU"*) ;; *) TITLE="$TITLE - off-CPU time (where threads wait and for how long)" ;; esac

# ---------------------------------------------------------------------------
# 3. Check the program version (info.txt records the md5 of the program on the board)
# ---------------------------------------------------------------------------
if [ -f "$INFO" ]; then
    board_md5=$(grep "^md5:" "$INFO" | awk '{print $2}')
    board_exe=$(grep -E "^($OLD_PROGRAM|Program):" "$INFO" | awk '{print $2}')
    [ -n "$board_exe" ] && APP_PATH="$board_exe"
    app_ok=1
    # Symbol tables (export_syms.sh): no ELF files, only <file>.sym, which records the md5 of the (stripped) file on the board
    if [ ! -f "$SYMFS$APP_PATH" ] && [ -f "$SYMFS$APP_PATH.sym" ]; then
        sym="$SYMFS$APP_PATH.sym"
        sym_md5=$(awk '$1 == "md5" {print $2; exit}' "$sym")
        sym_md5u=$(awk '$1 == "md5_unstripped" {print $2; exit}' "$sym")
        sym_machine=$(awk '$1 == "machine" {print $2; exit}' "$sym")
        if [ "$sym_machine" != 40 ] && [ "$sym_machine" != 183 ]; then
            warn "$APP_PATH in the symbol tables is not an ARM program (e_machine=$sym_machine), the symbol tables of another platform may have been used; check the symbol directory ($SYMFS)"
        elif [ -z "$board_md5" ]; then
            :
        elif [ "$sym_md5" = "$board_md5" ]; then
            log "Version check passed: $APP_PATH and the symbol tables come from the same build"
        elif [ -n "$sym_md5u" ] && [ "$sym_md5u" = "$board_md5" ]; then
            log "Version check passed: $APP_PATH and the symbol tables come from the same build (the program on the board is not stripped)"
        elif [ -z "$sym_md5" ] || [ "$sym_md5" = "-" ]; then
            log "The symbol tables have no md5 for $APP_PATH, skipping the version check"
        else
            warn "Version mismatch! The md5 of $APP_PATH on the board is $board_md5, the symbol tables are for $sym_md5"
            warn "function names may be wrong; check that the symbol tables ($SYMFS) are the build of this firmware"
        fi
        app_ok=0   # the checks of ELF files below are skipped
    elif [ -n "$board_exe" ] && [ ! -f "$SYMFS$APP_PATH" ]; then
        # e.g. an incomplete rootfs was uploaded, or the given directory is not the rootfs root
        warn "$APP_PATH is not in the symbol directory, its function names cannot be resolved; check that the symbol directory ($SYMFS) is correct"
        app_ok=0
    elif [ -f "$SYMFS$APP_PATH" ]; then
        # The applications of SS and E3 are both 32-bit ARM (armhf); not ARM means the wrong rootfs was used (e.g. rootfs_newx86)
        app_type=$(file -L "$SYMFS$APP_PATH" 2>/dev/null | sed 's/^[^:]*: //')
        if [ -n "$app_type" ] && ! echo "$app_type" | grep -qE 'ARM|aarch64'; then
            warn "$APP_PATH in the symbol directory is not an ARM program ($(echo "$app_type" | cut -d, -f1-2)), the rootfs of another platform may have been used; check the symbol directory ($SYMFS)"
            app_ok=0
        fi
    fi
    # The program on the board may not be stripped (identical to the file in the symbol directory): compare the original file first
    if [ -n "$board_md5" ] && [ "$app_ok" -eq 1 ] && [ -f "$SYMFS$APP_PATH" ] &&
       [ "$(md5sum "$SYMFS$APP_PATH" | awk '{print $1}')" = "$board_md5" ]; then
        log "Version check passed: $APP_PATH is identical to the file in the symbol directory (the program on the board is not stripped)"
    elif [ -n "$board_md5" ] && [ "$app_ok" -eq 1 ] && [ -x "$STRIP_TOOL" ] && [ -f "$SYMFS$APP_PATH" ]; then
        # The board usually has the stripped program: strip the file in the symbol directory, then compare
        tmp=$(mktemp)
        if "$STRIP_TOOL" --strip-all -o "$tmp" "$SYMFS$APP_PATH" 2>/dev/null; then
            host_md5=$(md5sum "$tmp" | awk '{print $1}')
            if [ "$host_md5" = "$board_md5" ]; then
                log "Version check passed: $APP_PATH and the symbol directory come from the same build"
            else
                warn "Version mismatch! The md5 of $APP_PATH on the board is $board_md5, the symbol directory is for $host_md5"
                warn "function names may be wrong; check that the symbol directory ($SYMFS) is the build of this firmware"
            fi
        else
            log "Cannot process $SYMFS$APP_PATH with $(basename "$STRIP_TOOL"), skipping the version check"
        fi
        rm -f "$tmp"
    fi
fi

# ---------------------------------------------------------------------------
# 4. Make sure perf_analyzer is the host version
# ---------------------------------------------------------------------------
[ -f "$ANALYZER_DIR/Makefile" ] || die "cannot find $ANALYZER_DIR/Makefile"
[ -x "$FLAMEGRAPH/flamegraph.pl" ] || die "cannot find $FLAMEGRAPH/flamegraph.pl"
command -v perf > /dev/null 2>&1 || die "perf not found on the host"

bin="$ANALYZER_DIR/build/perf_analyzer"
if [ -f "$bin" ] && ! file "$bin" | grep -qE "x86-64|x86_64|Intel 80386"; then
    warn "$bin is not the host version (maybe a cross-compiled ARM version), rebuilding the host version"
    make -C "$ANALYZER_DIR" clean > /dev/null
fi

# ---------------------------------------------------------------------------
# 5. Generate the reports and flame graphs
# ---------------------------------------------------------------------------
# Platform description in the report: the Platform line (PerfMonitor), otherwise the detected platform and CPU architecture; plus the kernel version
PLATFORM_DESC="$PLATFORM_LINE"
if [ -z "$PLATFORM_DESC" ]; then
    PLATFORM_DESC=$(echo "$PLATFORM" | tr 'a-z' 'A-Z')
    [ "$PLATFORM" = "e3" ] && PLATFORM_DESC="$PLATFORM_DESC ($E3_VARIANT rootfs)"
    arch=""
    [ -f "$INFO" ] && arch=$(grep -m1 -oE "aarch64|armv7l|armv6l|x86_64" "$INFO")
    [ -n "$arch" ] && PLATFORM_DESC="$PLATFORM_DESC, $arch"
fi
kernel_rel=""
[ -f "$INFO" ] && kernel_rel=$(grep -m1 -E "^(Kernel|$OLD_KERNEL):" "$INFO" | awk '{print $4}')
[ -n "$kernel_rel" ] && PLATFORM_DESC="$PLATFORM_DESC, kernel $kernel_rel"

log "Platform $PLATFORM ($PLATFORM_DESC), symbol directory $SYMFS"
log "Data $DATA, duration ${DURATION} s"

# When perf record did not end normally (killed by SIGKILL, e.g. older PerfMonitor did not wait long enough when stopping the offcpu record),
# the data size in the perf.data header is 0 and perf script refuses to read it ("data size field is 0"). The records already written are complete:
# make a copy, set the data size to the rest of the file and use that (the original file is not touched)
data_size=$(python3 -c 'import struct,sys
h=open(sys.argv[1],"rb").read(56)
print(struct.unpack("<Q",h[48:56])[0] if h[:8]==b"PERFILE2" and len(h)==56 else -1)' "$DATA" 2> /dev/null)
if [ "$data_size" = 0 ]; then
    mkdir -p "$OUT_DIR"
    cp "$DATA" "$OUT_DIR/perf.data.repaired" &&
        python3 -c 'import os,struct,sys
p=sys.argv[1]
f=open(p,"r+b"); off=struct.unpack("<Q",f.read(48)[40:48])[0]
f.seek(48); f.write(struct.pack("<Q",os.path.getsize(p)-off)); f.close()' "$OUT_DIR/perf.data.repaired" &&
        { warn "perf.data did not end normally (perf record was stopped by force), using it with the header repaired by file size; the last part of the data may be incomplete"; DATA="$OUT_DIR/perf.data.repaired"; }
fi

# With no samples in perf.data (e.g. the process had no page faults during the capture) there is no flame graph to generate; this is not a failure.
# Read only the thread ID of the first sample, head stops after one line when there are samples; when empty, confirm perf script ended normally and not with an error
if [ -z "$(perf script --force -i "$DATA" -F tid 2> /dev/null | head -n 1)" ] &&
   perf script --force -i "$DATA" -F tid > /dev/null 2>&1; then
    if [ "$MEM_MODE" -eq 1 ]; then
        log "No page faults during the capture (the process used no new memory pages), no memory flame graph generated"
    elif [ "$OFFCPU_MODE" -eq 1 ]; then
        log "No context-switch samples during the capture, no off-CPU flame graph generated"
    else
        log "No samples in perf.data, no flame graph generated"
    fi
    exit 0
fi

# System-wide capture (SYSTEM=1 in raw/params) with PerfMonitor's raw/watch.txt: count only the processes in the Target Process list,
# the child processes they start and kernel threads. Samples need the process ID (-F +pid); processes started during the capture come from FORK/COMM records (--show-task-events)
WATCH_EXTRA=""
WATCH_FLAGS=""
RAW_DIR="$DATA_DIR/../raw"
if grep -qx "SYSTEM=1" "$RAW_DIR/params" 2> /dev/null && [ -s "$RAW_DIR/watch.txt" ]; then
    WATCH_EXTRA="-F +pid --show-task-events"
    WATCH_FLAGS="--watch $(cd "$RAW_DIR" && pwd)/watch.txt"
    log "System-wide capture: counting only the processes in the Target Process list (raw/watch.txt)"
fi
# PerfMonitor process capture: when reading the maps of the target process timed out at the start of perf record ("maps time out" in record.log),
# shared libraries have no mapping records and addresses in them are [unknown] in perf script. Fill them in with maps.txt saved at the start of the capture,
# only for the target process's own threads (first column of raw/snap_*/threads), not for the child processes it starts
if [ -s "$DATA_DIR/maps.txt" ] && ! grep -qx "SYSTEM=1" "$RAW_DIR/params" 2> /dev/null; then
    maps_flags="--maps $(cd "$DATA_DIR" && pwd)/maps.txt"
    tids=""
    for f in "$RAW_DIR/snap_start/threads" "$RAW_DIR/snap_end/threads"; do
        [ -s "$f" ] && tids="$tids${tids:+,}$(cd "$(dirname "$f")" && pwd)/threads"
    done
    [ -n "$tids" ] && maps_flags="$maps_flags --maps-threads $tids"
    WATCH_FLAGS="$WATCH_FLAGS $maps_flags"
    grep -q 'maps time out' "$DATA_DIR/record.log" 2> /dev/null &&
        warn "perf record timed out reading the maps of the target process during the capture, library functions are also resolved with maps.txt"
fi

OFFCPU_ARGS=()
if [ "$OFFCPU_MODE" -eq 1 ]; then
    # info.txt "one call stack per N switch(es)": the wait reason table is scaled by N to an estimate for all switches;
    # raw/offcpu.txt of the same result directory: the thread table gets the exact sleep/preempted time of all switches
    AFLAGS="--offcpu"
    PERIOD=$(grep -oE "one call stack per [0-9]+ switch" "$INFO" 2> /dev/null | grep -oE "[0-9]+" | head -n 1)
    [ -n "$PERIOD" ] && AFLAGS="$AFLAGS --switch-period $PERIOD"
    TOTALS="$DATA_DIR/../raw/offcpu.txt"
    [ -f "$TOTALS" ] && AFLAGS="$AFLAGS --offcpu-totals $(cd "$(dirname "$TOTALS")" && pwd)/offcpu.txt"
    # In concurrent mode (mode=concurrent in info.txt) perf.data is written inside the measurement window: compute its share of the disk writes;
    # when it is most of them, the IO waits of jbd2 and kworker are caused by the capture tool and the rule checks do not count them (same as sections 2 and 3 of the bottleneck report)
    RES_DIR="$DATA_DIR/.."
    if grep -q "mode=concurrent" "$RES_DIR/info.txt" 2> /dev/null &&
       [ -f "$RAW_DIR/snap_start/diskstats" ] && [ -f "$RAW_DIR/snap_end/diskstats" ]; then
        COLL_KB=$(for f in "$RES_DIR"/cpu/perf.data "$RES_DIR"/mem/perf.data "$RES_DIR"/offcpu/perf.data; do
                      [ -f "$f" ] && stat -c %s "$f"; done | awk '{s += $1} END {printf "%.0f", s / 1024}')
        DISK_KB=$(awk 'NR == FNR { if (NF >= 14) w[$3] = $10; next }
                       NF >= 14 && ($3 in w) && $3 !~ /^(loop|ram|zram)/ { d = ($10 - w[$3]) / 2; if (d > m) m = d }
                       END { printf "%.0f", m }' "$RAW_DIR/snap_start/diskstats" "$RAW_DIR/snap_end/diskstats")
        [ "${COLL_KB:-0}" -gt 0 ] && [ "${DISK_KB:-0}" -gt 0 ] && AFLAGS="$AFLAGS --collector-writes $COLL_KB:$DISK_KB"
    fi
    OFFCPU_ARGS=("PERF_SCRIPT_EXTRA=--show-switch-events $WATCH_EXTRA" "ANALYZER_FLAGS=$AFLAGS $WATCH_FLAGS"
                 "FLAME_FLAGS=--colors io --countname us")
# Memory page faults: the page faults of child processes (sh, cp, etc.) started by the process with system/popen are mostly in the dynamic linker loading the program;
# they are merged into "the thread that started it;child process: sh -> cp;exec cp", and the report counts how many times each command was started
elif [ "$MEM_MODE" -eq 1 ]; then
    OFFCPU_ARGS=("PERF_SCRIPT_EXTRA=--show-task-events${WATCH_EXTRA:+ -F +pid}" "ANALYZER_FLAGS=--children $WATCH_FLAGS")
elif [ -n "$WATCH_FLAGS" ]; then
    OFFCPU_ARGS=("PERF_SCRIPT_EXTRA=$WATCH_EXTRA" "ANALYZER_FLAGS=$WATCH_FLAGS")
fi

make -C "$ANALYZER_DIR" report \
    ${OFFCPU_ARGS[@]+"${OFFCPU_ARGS[@]}"} \
    DATA="$DATA" \
    KALLSYMS="$KALLSYMS" \
    SYMFS="$SYMFS" \
    FLAMEGRAPH="$FLAMEGRAPH" \
    DURATION="$DURATION" \
    PLATFORM_DESC="$PLATFORM_DESC" \
    TITLE="$TITLE" \
    OUT_DIR="$OUT_DIR" \
    || die "generation failed, see $OUT_DIR/perf_script.log"

echo
log "Done:"
for f in report.md flame.svg out.folded; do
    [ -f "$OUT_DIR/$f" ] && echo "    $OUT_DIR/$f"
done

if [ "$OPEN_AFTER" -eq 1 ] && [ -f "$OUT_DIR/flame.svg" ]; then
    xdg-open "$OUT_DIR/flame.svg" > /dev/null 2>&1 &
fi
