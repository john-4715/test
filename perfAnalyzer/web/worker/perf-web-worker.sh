#!/bin/bash
# perf-web-worker.sh - process perf data archives uploaded from the web page: check, extract, generate flame graphs and reports
#
# Started by systemd's perf-web-worker.path when <data dir>/incoming/ has a new job
# (perf-web-worker.service: User=hejr, extra www-data group, UMask=0002); exits after processing all queued jobs.
# Runs as hejr so it can access perfAnalyzer and FlameGraph under /home/hejr.
#
# Supported archives:
#   <process>_<time>.tar.gz made by perf_capture.sh -z          directory contains perf.data, kallsyms, info.txt
#   .tar.gz of a PerfMonitor / perf_bottleneck.sh result dir  directory contains raw/params, cpu/perf.data, bottleneck_report.md
#                                                            (if missing, generated on the host with pm_report);
#                                                            PerfMonitor also has raw/ExceptLog.txt (the controller's exception log)
#   .tar.gz with only ExceptLog.txt                           only the exception report is generated
#
# Results of each job: <data dir>/jobs/<id>/
#   meta.json     upload info (written by upload.cgi)
#   status.json   processing state: queued / running / done / failed, polled and shown by the web page
#   out/          files shown in the web page: flame.svg, flame_mem.svg (memory page faults), flame_offcpu.svg (off-CPU time), offcpu_report.md (wait report),
#                 perf_report.md, bottleneck_report.md, except_report.md (exception report), info.txt,
#                 gen_flame.log, gen_flame_mem.log, gen_flame_offcpu.log, worker.log
#
# Symbol table ("Add/Replace/Delete" in the web page for the <rootfs>.syms.tar.gz built by G4; symfs.cgi puts it in incoming/symfs-<id>-add|del):
#   extracted to SYMFS_DIR (default <data dir>/symfs/rootfs_syms), state written to <data dir>/symfs/status.json.
#   Used to resolve user-space function names when generating flame graphs (gen_flame.sh -s); without an upload only kernel function names are shown.
#   Only symbol table packages are accepted (made by export_syms.sh, .perf-syms in the root); unstripped rootfs directories are no longer accepted.
#
# Manual run: PERF_WEB_CONF=/etc/perf-web/perf-web.conf ./perf-web-worker.sh

set -u
umask 002

CONF=${PERF_WEB_CONF:-/etc/perf-web/perf-web.conf}
# shellcheck disable=SC1090
[ -f "$CONF" ] && . "$CONF"

DATA_DIR=${PERF_WEB_DATA:-${DATA_DIR:-/var/lib/perf-web}}
ANALYZER_DIR=${ANALYZER_DIR:-/home/hejr/test/perfAnalyzer}
GEN_FLAME=${GEN_FLAME:-$ANALYZER_DIR/script/gen_flame.sh}
BOTTLENECK=${BOTTLENECK:-$ANALYZER_DIR/script/perf_bottleneck.sh}
ANALYZER_BIN=${ANALYZER_BIN:-$ANALYZER_DIR/build/perf_analyzer}  # used to resolve the addresses in the bottleneck report
# Host build of the PerfMonitor report generator (make pm_report, source is PerfMonitorProcess in the G4 project):
# used to generate the report when the package has no bottleneck_report.md (e.g. report generation on the device was cut off by a timeout)
PM_SRC=${PM_SRC:-/home/hejr/workspace/facsplat_sw/G4_small/source/PerfMonitorProcess}
PM_REPORT_BIN=${PM_REPORT_BIN:-$ANALYZER_DIR/build/pm_report}
FLAMEGRAPH=${FLAMEGRAPH:-/home/hejr/FlameGraph}
MAX_JOBS=${MAX_JOBS:-50}               # maximum number of jobs kept; the oldest are deleted when exceeded
MAX_EXTRACT_MB=${MAX_EXTRACT_MB:-4096} # maximum total size after extraction
JOB_TIMEOUT=${JOB_TIMEOUT:-1800}       # maximum time to generate the flame graphs (s)
KEEP_INTERMEDIATE=${KEEP_INTERMEDIATE:-0}  # 1 = keep the extracted data and the perf script intermediate files
SYMFS_DIR=${SYMFS_DIR:-$DATA_DIR/symfs/rootfs_syms}  # symbol table uploaded from the web page
MAX_SYMFS_EXTRACT_MB=${MAX_SYMFS_EXTRACT_MB:-1024}   # maximum total size of the extracted symbol table package (usually about 20 MB)

INCOMING="$DATA_DIR/incoming"
JOBS="$DATA_DIR/jobs"
SYMFS_STATE="$DATA_DIR/symfs"          # status.json: symbol table state, shown in the web page
NO_SYMS="$SYMFS_STATE/.none"           # empty directory passed to gen_flame.sh when no symbol table is uploaded (only kernel function names are resolved)

now() { date '+%Y-%m-%d %H:%M:%S'; }

log() { echo "[$(date '+%Y-%m-%d %H:%M:%S')] $*"; }

# Update a JSON file: json_update <file> merge|reset key=value ... (atomic replace, the web page can read it at any time)
#   merge modifies the existing content, reset discards it
json_update() {
    python3 - "$@" << 'PY'
import json, os, sys, time
p, mode = sys.argv[1], sys.argv[2]
st = {}
if mode == "merge":
    try:
        with open(p) as f:
            st = json.load(f)
    except Exception:
        st = {}
for kv in sys.argv[3:]:
    k, v = kv.split("=", 1)
    st[k] = v
st["updated"] = time.strftime("%Y-%m-%d %H:%M:%S")
tmp = p + ".tmp"
with open(tmp, "w") as f:
    json.dump(st, f, ensure_ascii=False)
os.replace(tmp, p)
PY
}

# Update the job's status.json: write_status <job dir> key=value ...
write_status() {
    local d=$1
    shift
    json_update "$d/status.json" merge "$@"
}

# Read a field from a JSON file
json_get() {
    python3 -c 'import json,sys
try: print(json.load(open(sys.argv[1])).get(sys.argv[2], ""))
except Exception: print("")' "$1" "$2"
}

# Check an archive: check_archive <archive> <max MB after extraction> <allowed types>
#   No absolute paths or .., only entries of the given types (first letter of tar -tv: - file, d directory, l symlink, h hard link;
#   D allows device files and other special files, which are skipped on extraction); the total extracted size is limited. Data packages allow only "-d"
check_archive() {
    local archive=$1 max_mb=$2 types=$3 listing errf rc=0
    errf=$(mktemp)
    # LC_ALL=C: English messages, so tar warnings can be recognized
    listing=$(LC_ALL=C tar -tvzf "$archive" 2> "$errf") || rc=$?
    if [ "$rc" -ne 0 ]; then
        echo "Not a valid tar.gz archive: $(tail -n 1 "$errf")"
        rm -f "$errf"
        return 1
    fi
    # When listing, GNU tar strips a leading / and ../ and prints a warning; the file names alone do not show it
    if grep -q 'Removing leading' "$errf"; then
        echo "The archive contains unsafe paths (absolute paths or ../)"
        rm -f "$errf"
        return 1
    fi
    rm -f "$errf"
    echo "$listing" | awk -v max="$max_mb" -v types="$types" '
        {
            type = substr($1, 1, 1)
            special = (type == "c" || type == "b" || type == "p" || type == "s") && index(types, "D")
            # GNU tar -tv: permissions owner/group size date time name...
            name = $0
            for (i = 1; i <= 5; i++) sub(/^[^ ]+ +/, "", name)
            # The link target is not part of the name (relative links such as ../../bin/busybox are normal in a rootfs)
            if (type == "l") sub(/ -> .*$/, "", name)
            if (type == "h") sub(/ link to .*$/, "", name)
            if (!index(types, type) && !special) { print "The archive contains an unsupported file type (link or device file): " name; bad = 1; exit }
            if (name ~ /^\// || name ~ /(^|\/)\.\.(\/|$)/) { print "The archive contains an unsafe path: " name; bad = 1; exit }
            total += $3
        }
        END {
            if (bad) exit 1
            if (NR == 0) { print "The archive is empty"; exit 1 }
            if (total > max * 1024 * 1024) { printf "About %d MB after extraction, exceeds the limit of %d MB\n", total / 1048576, max; exit 1 }
        }'
}

process_job() {
    local id=$1
    local job="$JOBS/$id"

    # Move from incoming to jobs (directory rename, same file system)
    mv "$INCOMING/$id" "$job" 2>/dev/null || { log "Cannot take over job $id (it may have been deleted)"; return; }
    mkdir -p "$job/out"
    local wlog="$job/out/worker.log"
    log "Start processing $id ($(json_get "$job/meta.json" name))" | tee -a "$wlog"

    write_status "$job" state=running step="Checking the archive" error= type= warnings= notes= finished= started="$(now)"

    local err
    if ! err=$(check_archive "$job/upload.tar.gz" "$MAX_EXTRACT_MB" "-d"); then
        log "Failed: $err" >> "$wlog"
        write_status "$job" state=failed step="Checking the archive" error="$err" finished="$(date '+%Y-%m-%d %H:%M:%S')"
        return
    fi

    write_status "$job" step="Extracting"
    mkdir -p "$job/data"
    if ! tar -xzf "$job/upload.tar.gz" -C "$job/data" --no-same-owner >> "$wlog" 2>&1; then
        write_status "$job" state=failed error="Extraction failed, see the Processing Log" finished="$(date '+%Y-%m-%d %H:%M:%S')"
        return
    fi
    chmod -R u+rwX,g+rwX,o+rX "$job/data"

    # Detect the archive type
    local root="" type="" perfdir=""
    local params
    params=$(find "$job/data" -maxdepth 4 -type f -path '*/raw/params' | sort | head -n 1)
    if [ -n "$params" ]; then
        type=bottleneck
        root=$(dirname "$(dirname "$params")")
        [ -f "$root/cpu/perf.data" ] && perfdir="$root/cpu"
    else
        local pd
        pd=$(find "$job/data" -maxdepth 3 -type f -name perf.data | sort | head -n 1)
        if [ -n "$pd" ]; then
            type=capture
            root=$(dirname "$pd")
            perfdir=$root
        fi
    fi
    # The controller's exception log: raw/ExceptLog.txt of a PerfMonitor result directory, or an archive with only ExceptLog.txt
    local exceptlog=""
    if [ -n "$root" ] && [ -f "$root/raw/ExceptLog.txt" ]; then
        exceptlog="$root/raw/ExceptLog.txt"
    elif [ -z "$type" ]; then
        exceptlog=$(find "$job/data" -maxdepth 4 -type f -name 'ExceptLog*.txt' | sort | head -n 1)
        if [ -n "$exceptlog" ]; then
            type=except
            root=$(dirname "$exceptlog")
        fi
    fi
    if [ -z "$type" ]; then
        write_status "$job" state=failed step="Detecting the data" \
            error="The archive has no perf.data, and is neither a perf_bottleneck.sh result directory nor an exception log ExceptLog.txt" finished="$(date '+%Y-%m-%d %H:%M:%S')"
        return
    fi
    log "Type $type, data directory ${root#"$job/data/"}" >> "$wlog"
    write_status "$job" type="$type"

    # Capture info
    local outputs="" warnings="" notes=""
    if [ -f "$root/info.txt" ]; then
        cp "$root/info.txt" "$job/out/info.txt" && outputs="info.txt"
    elif [ -n "$perfdir" ] && [ -f "$perfdir/info.txt" ]; then
        cp "$perfdir/info.txt" "$job/out/info.txt" && outputs="info.txt"
    fi

    # Bottleneck report: prefer the one in the archive. If missing (report generation on the device was cut off by a timeout, the capture was interrupted and packed afterwards,
    # or an old version with only report.txt), generate it on the host: first with the host build of the PerfMonitor report code (pm_report,
    # same report as in the firmware, under 1 s on the host); if not available, with perf_bottleneck.sh -R
    if [ "$type" = bottleneck ] && [ ! -f "$root/bottleneck_report.md" ]; then
        write_status "$job" step="Generating the bottleneck report (not in the package, generating it on the host)"
        local made=""
        if make -s -C "$ANALYZER_DIR" pm_report PM_SRC="$PM_SRC" >> "$wlog" 2>&1 && [ -x "$PM_REPORT_BIN" ]; then
            if timeout 600 "$PM_REPORT_BIN" "$root" >> "$wlog" 2>&1 && [ -s "$root/bottleneck_report.md" ]; then
                made=pm_report
            else
                log "pm_report failed to generate the bottleneck report" >> "$wlog"
            fi
        else
            log "Cannot build pm_report (PM_SRC=$PM_SRC), using perf_bottleneck.sh instead" >> "$wlog"
        fi
        if [ -z "$made" ] && [ -x "$BOTTLENECK" ]; then
            "$BOTTLENECK" -R "$root" >> "$wlog" 2>&1 && [ -s "$root/bottleneck_report.md" ] && made=perf_bottleneck.sh
        fi
        if [ -n "$made" ]; then
            log "Bottleneck report generated on the host by $made" >> "$wlog"
            notes=$(printf '%s%s%s' "$notes" "${notes:+$'\n'}" "The archive had no bottleneck report (report generation on the device was interrupted); it was generated on the host from the captured data")
        fi
    fi

    # Flame graph and hotspot report: gen_flame.sh (perf script → perf_analyzer → flamegraph.pl)
    if [ -n "$perfdir" ]; then
        write_status "$job" step="Generating the flame graph and hotspot report (perf script resolves symbols, may take a few minutes)"
        local opts=() platform variant
        platform=$(json_get "$job/meta.json" platform)
        variant=$(json_get "$job/meta.json" variant)
        case "$platform" in
            ss|e3) opts+=(-p "$platform") ;;
        esac
        [ "$platform" = e3 ] && opts+=(-v "${variant:-short}")
        opts+=(-s "$(job_symfs)" -a "$ANALYZER_DIR" -f "$FLAMEGRAPH" -o "$job/gen" -T "$(basename "$root")")
        local symfs_name
        if has_syms; then
            symfs_name=$(json_get "$SYMFS_STATE/status.json" name)
            write_status "$job" symfs="${symfs_name:-symbol table}"
            log "Symbol table: ${symfs_name:-symbol table} ($SYMFS_DIR)" >> "$wlog"
        else
            write_status "$job" symfs="not uploaded"
            log "Symbol table: not uploaded, only kernel function names are resolved" >> "$wlog"
            warnings=$(printf '%s%s%s' "$warnings" "${warnings:+$'\n'}" "No symbol table uploaded: the flame graph has only kernel function names, user-space function names cannot be resolved (upload the .syms.tar.gz built by G4 under \"Symbol Table\" and process again)")
        fi

        local rc=0
        timeout "$JOB_TIMEOUT" "$GEN_FLAME" "${opts[@]}" "$perfdir" > "$job/out/gen_flame.log" 2>&1 || rc=$?
        # Remove color codes and other invisible characters (the web page shows the log as is)
        sed -i 's/\x1b\[[0-9;]*m//g' "$job/out/gen_flame.log"

        [ -f "$job/gen/flame.svg" ] && [ -s "$job/gen/flame.svg" ] && cp "$job/gen/flame.svg" "$job/out/flame.svg" && outputs="$outputs flame.svg"
        [ -f "$job/gen/report.md" ] && [ -s "$job/gen/report.md" ] && cp "$job/gen/report.md" "$job/out/perf_report.md" && outputs="$outputs perf_report.md"

        local w
        # Without an uploaded symbol table, gen_flame.sh warnings about the symbol directory are replaced by the message above
        w=$(grep -E 'WARNING|ERROR' "$job/out/gen_flame.log" | sed -E 's/^\[[0-9:]+\] //' |
            { if has_syms; then cat; else grep -v -e "$NO_SYMS" -e 'is not in the symbol directory'; fi; } | head -n 5)
        [ -n "$w" ] && warnings=$(printf '%s%s%s' "$warnings" "${warnings:+$'\n'}" "$w")
        if [ "$rc" -ne 0 ]; then
            [ "$rc" -eq 124 ] && w="Flame graph generation timed out (${JOB_TIMEOUT} s)" || w="gen_flame.sh failed (returned $rc), see gen_flame.log"
            warnings=$(printf '%s%s%s' "$warnings" "${warnings:+$'\n'}" "$w")
        fi
        if [ "$rc" -eq 0 ] && grep -q 'No samples in perf.data' "$job/out/gen_flame.log"; then
            notes=$(printf '%s%s%s' "$notes" "${notes:+$'\n'}" "No CPU Flame Graph: no samples in perf.data (the process did not use the CPU during the capture)")
        fi
    elif [ "$type" = bottleneck ]; then
        warnings=$(printf '%s%s%s' "$warnings" "${warnings:+$'\n'}" "The archive has no cpu/perf.data (CPU hotspots were skipped during the capture), no flame graph generated")
    fi

    # Memory flame graph: mem/perf.data of perf_bottleneck.sh (page-faults event, each sample is one newly used memory page)
    if [ "$type" = bottleneck ] && [ -f "$root/mem/perf.data" ]; then
        write_status "$job" step="Generating the memory flame graph (page fault call stacks)"
        local mopts=() platform variant
        platform=$(json_get "$job/meta.json" platform)
        variant=$(json_get "$job/meta.json" variant)
        case "$platform" in
            ss|e3) mopts+=(-p "$platform") ;;
        esac
        [ "$platform" = e3 ] && mopts+=(-v "${variant:-short}")
        mopts+=(-s "$(job_symfs)" -a "$ANALYZER_DIR" -f "$FLAMEGRAPH" -o "$job/gen_mem" -t 0)
        local mrc=0
        timeout "$JOB_TIMEOUT" "$GEN_FLAME" "${mopts[@]}" "$root/mem" > "$job/out/gen_flame_mem.log" 2>&1 || mrc=$?
        sed -i 's/\x1b\[[0-9;]*m//g' "$job/out/gen_flame_mem.log"
        [ -s "$job/gen_mem/flame.svg" ] && cp "$job/gen_mem/flame.svg" "$job/out/flame_mem.svg" && outputs="$outputs flame_mem.svg"
        # Warnings such as the version check are the same as for the CPU flame graph, so only failures are reported; no page faults is normal and shown as a note
        if [ "$mrc" -eq 0 ] && grep -q 'No page faults during the capture' "$job/out/gen_flame_mem.log"; then
            notes=$(printf '%s%s%s' "$notes" "${notes:+$'\n'}" "No Memory Flame Graph: the process had no page faults during the capture (used no new memory pages), memory did not grow")
        elif [ "$mrc" -ne 0 ]; then
            [ "$mrc" -eq 124 ] && w="Memory flame graph generation timed out (${JOB_TIMEOUT} s)" || w="Memory flame graph generation failed (returned $mrc), see gen_flame_mem.log"
            warnings=$(printf '%s%s%s' "$warnings" "${warnings:+$'\n'}" "$w")
        fi
    fi

    # Off-CPU flame graph: offcpu/perf.data of PerfMonitor (context-switch call stacks + a record for each switch out/in),
    # each call stack is weighted by how long the thread was off the CPU that time; gen_flame.sh takes kallsyms from cpu/ of the same result directory
    if [ "$type" = bottleneck ] && [ -f "$root/offcpu/perf.data" ]; then
        write_status "$job" step="Generating the off-CPU flame graph (where threads wait and for how long)"
        local oopts=() platform variant
        platform=$(json_get "$job/meta.json" platform)
        variant=$(json_get "$job/meta.json" variant)
        case "$platform" in
            ss|e3) oopts+=(-p "$platform") ;;
        esac
        [ "$platform" = e3 ] && oopts+=(-v "${variant:-short}")
        oopts+=(-s "$(job_symfs)" -a "$ANALYZER_DIR" -f "$FLAMEGRAPH" -o "$job/gen_offcpu" -t 0)
        local orc=0
        timeout "$JOB_TIMEOUT" "$GEN_FLAME" "${oopts[@]}" "$root/offcpu" > "$job/out/gen_flame_offcpu.log" 2>&1 || orc=$?
        sed -i 's/\x1b\[[0-9;]*m//g' "$job/out/gen_flame_offcpu.log"
        [ -s "$job/gen_offcpu/flame.svg" ] && cp "$job/gen_offcpu/flame.svg" "$job/out/flame_offcpu.svg" && outputs="$outputs flame_offcpu.svg"
        # Off-CPU analysis report: lock and synchronization waits (mutexes/rwlocks by call site, condition variables, semaphores), symbols from symfs
        [ -s "$job/gen_offcpu/report.md" ] && cp "$job/gen_offcpu/report.md" "$job/out/offcpu_report.md" && outputs="$outputs offcpu_report.md"
        # Warnings such as the version check are the same as for the CPU flame graph, so only failures are reported
        if [ "$orc" -eq 0 ] && grep -q 'No context-switch samples' "$job/out/gen_flame_offcpu.log"; then
            notes=$(printf '%s%s%s' "$notes" "${notes:+$'\n'}" "No Off-CPU Flame Graph: no context-switch call stacks were recorded during the capture")
        elif [ "$orc" -ne 0 ]; then
            [ "$orc" -eq 124 ] && w="Off-CPU flame graph generation timed out (${JOB_TIMEOUT} s)" || w="Off-CPU flame graph generation failed (returned $orc), see gen_flame_offcpu.log"
            warnings=$(printf '%s%s%s' "$warnings" "${warnings:+$'\n'}" "$w")
        fi
    fi

    # Bottleneck report (after the wait report is generated): perf_analyzer --resolve-report
    #   - with an uploaded symbol table, replace lib+0xoffset addresses (CPU hotspots, why threads left the CPU, page fault locations, contended locks) with function/variable names;
    #     without a symbol table pass an empty directory, only the format is tidied (each cause in section 2 becomes a subheading)
    #   - when the wait report exists (--wait-report), the thread/location details of each cause in section 2 duplicate it and are replaced by one line pointing to the wait report
    # On failure the original report is used
    if [ "$type" = bottleneck ]; then
        if [ -f "$root/bottleneck_report.md" ]; then
            local ropts=(--symfs "$(job_symfs)")
            [ -f "$root/maps.txt" ] && ropts+=(--maps "$root/maps.txt")
            [ -s "$job/out/offcpu_report.md" ] && ropts+=(--wait-report)
            # In a system-wide capture the user-space locations in the report are "lib@0xruntime_address": the MMAP records of perf.data (and FORK records, thread -> process)
            # are used to convert them to "lib+0xoffset", which is then resolved to a function name
            if grep -qx "SYSTEM=1" "$root/raw/params" 2> /dev/null; then
                local pd
                for pd in "$root/offcpu/perf.data" "$root/cpu/perf.data" "$root/mem/perf.data"; do
                    [ -f "$pd" ] && perf script --force -i "$pd" --show-mmap-events --show-task-events -F comm,pid 2> /dev/null |
                        grep -E "PERF_RECORD_(MMAP|FORK)"
                done > "$job/mmap_events.txt"
                [ -s "$job/mmap_events.txt" ] && ropts+=(--mmap-events "$job/mmap_events.txt")
            fi
            write_status "$job" step="Tidying the bottleneck report (resolving function names)"
            if [ -x "$ANALYZER_BIN" ] && "$ANALYZER_BIN" --resolve-report "$root/bottleneck_report.md" "${ropts[@]}" \
                    > "$job/out/bottleneck_report.md" 2>>"$wlog"; then
                has_syms && notes=$(printf '%s%s%s' "$notes" "${notes:+$'\n'}" "Function names in the Bottleneck Report were resolved with the symbol table")
            else
                log "Resolving the bottleneck report failed, using the original report" >> "$wlog"
                cp "$root/bottleneck_report.md" "$job/out/bottleneck_report.md"
            fi
            outputs="$outputs bottleneck_report.md"
        else
            warnings=$(printf '%s%s%s' "$warnings" "${warnings:+$'\n'}" "No Bottleneck Report (the archive has no bottleneck_report.md, and generating it again also failed)")
        fi
    fi

    # Exception report: perf_analyzer --except-log, uses the symbol table to resolve addresses that gdb shows as ?? in the call stacks to function names;
    # with capture info (Start time and duration in info.txt), exceptions that happened during the capture are marked
    if [ -n "$exceptlog" ]; then
        write_status "$job" step="Generating the exception report"
        local eopts=(--except-log "$exceptlog" --symfs "$(job_symfs)") start dur
        if [ -f "$job/out/info.txt" ]; then
            start=$(sed -n 's/^Start time: *//p' "$job/out/info.txt" | head -n 1)
            dur=$(grep -o 'duration=[0-9]*' "$job/out/info.txt" | head -n 1 | cut -d= -f2)
            if [ -n "$start" ] && date -d "$start" > /dev/null 2>&1; then
                eopts+=(--except-since "$start")
                [ -n "$dur" ] && eopts+=(--except-until "$(date -d "$start $dur seconds" '+%Y-%m-%d %H:%M:%S')")
            fi
        fi
        if [ -x "$ANALYZER_BIN" ] && "$ANALYZER_BIN" "${eopts[@]}" > "$job/out/except_report.md" 2>> "$wlog" &&
                [ -s "$job/out/except_report.md" ]; then
            outputs="$outputs except_report.md"
            local nrec nwin
            nrec=$(sed -n 's/^| Exception records | \([0-9]*\).*/\1/p' "$job/out/except_report.md" | head -n 1)
            nwin=$(grep -c '^| [0-9]* | ★ ' "$job/out/except_report.md")
            if [ "${nwin:-0}" -gt 0 ]; then
                warnings=$(printf '%s%s%s' "$warnings" "${warnings:+$'\n'}" "$nwin process crash(es) during the capture, see \"Exception Report\"")
            elif [ "${nrec:-0}" -gt 0 ]; then
                notes=$(printf '%s%s%s' "$notes" "${notes:+$'\n'}" "The exception log has $nrec earlier crash record(s), see \"Exception Report\"")
            fi
            grep -q 'Does not match the firmware version' "$job/out/except_report.md" &&
                warnings=$(printf '%s%s%s' "$warnings" "${warnings:+$'\n'}" "Exception Report: the symbol table does not match the firmware version at the time of the crash, some function names cannot be resolved")
        else
            rm -f "$job/out/except_report.md"
            log "Exception report generation failed" >> "$wlog"
            warnings=$(printf '%s%s%s' "$warnings" "${warnings:+$'\n'}" "Exception report generation failed, see the Processing Log")
        fi
    fi

    if [ "$KEEP_INTERMEDIATE" != 1 ]; then
        rm -rf "$job/data" "$job/gen" "$job/gen_mem" "$job/gen_offcpu" "$job/mmap_events.txt"
    fi
    chmod -R g+rwX "$job" 2>/dev/null

    outputs=$(echo "$outputs" | xargs | tr ' ' ',')
    if [ -z "$outputs" ] || [ "$outputs" = info.txt ]; then
        write_status "$job" state=failed step="Done" error="No results were generated, see the Processing Log" \
            warnings="$warnings" notes="$notes" finished="$(date '+%Y-%m-%d %H:%M:%S')"
        log "Failed: no results were generated" >> "$wlog"
    else
        write_status "$job" state=done step="Done" outputs="$outputs" warnings="$warnings" notes="$notes" \
            finished="$(date '+%Y-%m-%d %H:%M:%S')"
        log "Done: $outputs" >> "$wlog"
    fi
}

# ---------------- Uploaded symbol table ----------------

# Delete a directory: a rootfs may contain read-only directories, so add write permission first (chmod -R does not follow symlinks)
remove_dir() {
    [ -e "$1" ] || [ -L "$1" ] || return 0
    chmod -R u+rwX "$1" 2>/dev/null
    rm -rf "$1"
}

# A symbol table is uploaded (the directory exists and has .perf-syms in its root)
has_syms() { [ -f "$SYMFS_DIR/.perf-syms" ]; }

# Symbol directory for the flame graphs: the uploaded symbol table, or an empty directory if none (gen_flame.sh then resolves only kernel function names)
job_symfs() {
    if has_syms; then
        echo "$SYMFS_DIR"
    else
        mkdir -p "$NO_SYMS"
        echo "$NO_SYMS"
    fi
}

# Find the symbol table root in the extracted directory (package made by export_syms.sh, .perf-syms in the root, usually rootfs_syms/)
find_syms_root() {
    find "$1" -maxdepth 4 -type f -name .perf-syms -printf '%d %h\n' 2>/dev/null |
        sort -n | head -n 1 | cut -d' ' -f2- | grep .
}

# Symbol directory uploaded by an old version (<data dir>/symfs/rootfs_partition_unstripped): renamed and reused if it is a symbol table, otherwise deleted
migrate_symfs() {
    local old="$SYMFS_STATE/rootfs_partition_unstripped"
    [ "$old" != "$SYMFS_DIR" ] || return 0
    [ -e "$old" ] || [ -L "$old" ] || return 0
    if [ -f "$old/.perf-syms" ] && [ ! -e "$SYMFS_DIR" ]; then
        mv "$old" "$SYMFS_DIR" && json_update "$SYMFS_STATE/status.json" merge dir="$SYMFS_DIR" &&
            log "Symbol table: renamed $old to $SYMFS_DIR"
        return 0
    fi
    log "Symbol table: deleting the symbol directory uploaded by an old version $old (the web page only accepts symbol table packages)"
    remove_dir "$old"
    has_syms || json_update "$SYMFS_STATE/status.json" reset state=none dir="$SYMFS_DIR" removed="$(now)" \
        error="The symbol directory uploaded by an old version (rootfs_partition_unstripped) was deleted, please upload the symbol table package <rootfs>.syms.tar.gz built by G4"
}

symfs_fail() {
    log "Symbol table: $1"
    json_update "$SYMFS_STATE/status.json" merge busy= error="$1"
}

# Add: extract to a temporary directory and, once confirmed to be a rootfs, replace SYMFS_DIR (the old directory stays unchanged until the new one is ready)
symfs_add() {
    local req=$1 name size uploaded
    name=$(json_get "$req/meta.json" name)
    size=$(json_get "$req/meta.json" size)
    uploaded=$(json_get "$req/meta.json" uploaded)
    log "Symbol table: adding $name"
    json_update "$SYMFS_STATE/status.json" merge busy="Extracting $name" error=

    local err
    # A symbol table package contains only directories, .sym files and symlinks to .sym files
    if ! err=$(check_archive "$req/upload.tar.gz" "$MAX_SYMFS_EXTRACT_MB" "-dl"); then
        symfs_fail "Adding $name failed: $err"
        return
    fi

    local parent stage
    parent=$(dirname "$SYMFS_DIR")
    mkdir -p "$parent" || { symfs_fail "Adding $name failed: cannot create $parent"; return; }
    stage=$(mktemp -d "$parent/.symfs-new.XXXXXX") || { symfs_fail "Adding $name failed: cannot create a temporary directory in $parent"; return; }

    # GNU tar (not root) does not restore owners; symlinks to absolute paths or containing .. are created as placeholder files first and made last,
    # so no file is written outside the extraction directory through a link
    local errf rc=0
    errf=$(mktemp)
    LC_ALL=C tar -xzf "$req/upload.tar.gz" -C "$stage" --no-same-owner 2> "$errf" || rc=$?
    err=$(tail -n 3 "$errf" | tr '\n' ' ')
    rm -f "$errf"
    if [ "$rc" -ne 0 ]; then
        remove_dir "$stage"
        symfs_fail "Adding $name failed: extraction error $err"
        return
    fi
    chmod -R u+rwX,go+rX "$stage" 2>/dev/null

    local root
    if ! root=$(find_syms_root "$stage"); then
        remove_dir "$stage"
        symfs_fail "Adding $name failed: not a symbol table package (no .perf-syms found). Please upload G4_Builder/symbols/<rootfs>.syms.tar.gz built by G4"
        return
    fi

    # Replace: move the new directory next to it first, then swap out the old directory and delete it
    local fresh="$parent/.symfs-ready.$$" old=""
    remove_dir "$fresh"
    if ! mv "$root" "$fresh"; then
        remove_dir "$stage"
        symfs_fail "Adding $name failed: cannot move the extracted result"
        return
    fi
    if [ -e "$SYMFS_DIR" ] || [ -L "$SYMFS_DIR" ]; then
        old="$parent/.symfs-old.$$"
        remove_dir "$old"
        if ! mv "$SYMFS_DIR" "$old"; then
            remove_dir "$stage"
            remove_dir "$fresh"
            symfs_fail "Adding $name failed: cannot replace $SYMFS_DIR"
            return
        fi
    fi
    mv "$fresh" "$SYMFS_DIR"
    remove_dir "$stage"
    [ -n "$old" ] && remove_dir "$old"

    local files mb
    files=$(find "$SYMFS_DIR" -type f | wc -l)
    mb=$(du -sm "$SYMFS_DIR" | cut -f1)
    json_update "$SYMFS_STATE/status.json" reset state=ready name="$name" size="$size" uploaded="$uploaded" \
        installed="$(now)" files="$files" mb="$mb" dir="$SYMFS_DIR"
    log "Symbol table: ready $SYMFS_DIR ($files files, $mb MB)"
}

symfs_delete() {
    log "Symbol table: deleting $SYMFS_DIR"
    json_update "$SYMFS_STATE/status.json" merge busy="Deleting" error=
    remove_dir "$SYMFS_DIR"
    if [ -e "$SYMFS_DIR" ]; then
        symfs_fail "Delete failed: please check the permissions of $SYMFS_DIR"
        return
    fi
    json_update "$SYMFS_STATE/status.json" reset state=none dir="$SYMFS_DIR" removed="$(now)"
}

# Process all queued add/delete requests in submission order (done before the next job starts)
process_symfs_requests() {
    local req work="$SYMFS_STATE/.request"
    while :; do
        req=$(find "$INCOMING" -mindepth 1 -maxdepth 1 -type d -name 'symfs-*' -printf '%f\n' 2>/dev/null | sort | head -n 1)
        [ -n "$req" ] || return 0
        mkdir -p "$SYMFS_STATE"
        # Move it out of incoming first, to mark it as taken over
        remove_dir "$work"
        if ! mv "$INCOMING/$req" "$work"; then
            log "Cannot take over request $req"
            rm -rf "${INCOMING:?}/$req"
            continue
        fi
        case "$req" in
            symfs-*-add) symfs_add "$work" ;;
            symfs-*-del) symfs_delete ;;
            *) log "Ignoring invalid request $req" ;;
        esac
        remove_dir "$work"
    done
}

# Keep only the newest MAX_JOBS finished jobs
prune_jobs() {
    local n
    n=$(find "$JOBS" -mindepth 1 -maxdepth 1 -type d | wc -l)
    [ "$n" -gt "$MAX_JOBS" ] || return 0
    find "$JOBS" -mindepth 1 -maxdepth 1 -type d -printf '%f\n' | sort | head -n $((n - MAX_JOBS)) |
        while read -r old; do
            grep -q '"running"' "$JOBS/$old/status.json" 2>/dev/null && continue
            rm -rf "${JOBS:?}/$old" && log "Deleted old job $old"
        done
}

main() {
    [ -d "$INCOMING" ] && [ -d "$JOBS" ] || { log "Data directory incomplete: $DATA_DIR (run install.sh)"; exit 1; }
    for tool in "$GEN_FLAME" "$FLAMEGRAPH/flamegraph.pl"; do
        [ -e "$tool" ] || log "WARNING: $tool not found, flame graphs cannot be generated (edit $CONF)"
    done

    # Run only one worker at a time
    exec 9> "$DATA_DIR/.worker.lock"
    flock -n 9 || { log "Another worker is running"; exit 0; }

    # Jobs left running when the last worker was interrupted
    local st
    for st in "$JOBS"/*/status.json; do
        [ -f "$st" ] || continue
        grep -q '"running"' "$st" && write_status "$(dirname "$st")" state=failed error="Processing was interrupted (the worker exited), please delete the job and upload again" \
            finished="$(date '+%Y-%m-%d %H:%M:%S')"
    done

    # Symbol table operation interrupted last time
    if grep -qs '"busy": "[^"]' "$SYMFS_STATE/status.json"; then
        symfs_fail "The last operation was interrupted (the worker exited), please do it again"
    fi
    migrate_symfs

    # Process the queued jobs (in ID order, i.e. upload time); jobs uploaded meanwhile are processed too;
    # before each job, process the symbol table add/delete requests first
    local id
    while :; do
        process_symfs_requests
        id=$(find "$INCOMING" -mindepth 1 -maxdepth 1 -type d ! -name 'symfs-*' -printf '%f\n' 2>/dev/null | sort | head -n 1)
        [ -n "$id" ] || break
        case "$id" in
            [0-9]*-[0-9]*-[0-9a-f]*) process_job "$id" ;;
            *) log "Ignoring invalid job directory $id"; rm -rf "${INCOMING:?}/$id" ;;
        esac
    done
    prune_jobs
}

main "$@"
