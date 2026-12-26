#!/bin/bash
# perf-web-worker.sh - 处理网页上传的 perf 数据压缩包：校验、解压、生成火焰图和报告
#
# 由 systemd 的 perf-web-worker.path 在 <数据目录>/incoming/ 有新任务时启动
# （perf-web-worker.service：User=hejr，附加 www-data 组，UMask=0002），处理完所有排队任务后退出。
# 以 hejr 身份运行，才能访问 /home/hejr 下的 perfAnalyzer 和 FlameGraph。
#
# 支持的压缩包：
#   perf_capture.sh -z 生成的 <进程名>_<时间>.tar.gz          目录内有 perf.data、kallsyms、info.txt
#   PerfMonitor / perf_bottleneck.sh 结果目录打包的 .tar.gz   目录内有 raw/params、cpu/perf.data、bottleneck_report.md
#                                                            （没有时用 pm_report 在主机上补生成），
#                                                            PerfMonitor 还有 raw/ExceptLog.txt（控制器的异常日志）
#   只有 ExceptLog.txt 的 .tar.gz                            只生成异常报告
#
# 每个任务的结果：<数据目录>/jobs/<id>/
#   meta.json     上传信息（upload.cgi 写入）
#   status.json   处理状态：queued / running / done / failed，网页轮询显示
#   out/          网页展示的文件：flame.svg、flame_mem.svg（内存缺页）、flame_offcpu.svg（off-CPU 时间）、offcpu_report.md（等待报告）、
#                 perf_report.md、bottleneck_report.md、except_report.md（异常报告）、info.txt、
#                 gen_flame.log、gen_flame_mem.log、gen_flame_offcpu.log、worker.log
#
# 符号表（网页上“添加/替换/删除”G4 编译生成的 <rootfs>.syms.tar.gz，symfs.cgi 放入 incoming/symfs-<id>-add|del）：
#   解压到 SYMFS_DIR（默认 <数据目录>/symfs/rootfs_syms），状态写在 <数据目录>/symfs/status.json。
#   生成火焰图时用它解析用户态函数名（gen_flame.sh -s）；没有上传时只有内核函数名。
#   只接受符号表包（export_syms.sh 生成，根目录有 .perf-syms），不再接受未 strip 的 rootfs 目录。
#
# 手动运行：PERF_WEB_CONF=/etc/perf-web/perf-web.conf ./perf-web-worker.sh

set -u
umask 002

CONF=${PERF_WEB_CONF:-/etc/perf-web/perf-web.conf}
# shellcheck disable=SC1090
[ -f "$CONF" ] && . "$CONF"

DATA_DIR=${PERF_WEB_DATA:-${DATA_DIR:-/var/lib/perf-web}}
ANALYZER_DIR=${ANALYZER_DIR:-/home/hejr/test/perfAnalyzer}
GEN_FLAME=${GEN_FLAME:-$ANALYZER_DIR/script/gen_flame.sh}
BOTTLENECK=${BOTTLENECK:-$ANALYZER_DIR/script/perf_bottleneck.sh}
ANALYZER_BIN=${ANALYZER_BIN:-$ANALYZER_DIR/build/perf_analyzer}  # 用于解析瓶颈报告中的地址
# PerfMonitor 报告生成器的主机版本（make pm_report，源码是 G4 工程的 PerfMonitorProcess）：
# 包内没有 bottleneck_report.md 时（设备上生成报告被超时中断等）用它补生成
PM_SRC=${PM_SRC:-/home/hejr/workspace/facsplat_sw/G4_small/source/PerfMonitorProcess}
PM_REPORT_BIN=${PM_REPORT_BIN:-$ANALYZER_DIR/build/pm_report}
FLAMEGRAPH=${FLAMEGRAPH:-/home/hejr/FlameGraph}
MAX_JOBS=${MAX_JOBS:-50}               # 最多保留的任务数，超过时删除最旧的
MAX_EXTRACT_MB=${MAX_EXTRACT_MB:-4096} # 解压后的总大小上限
JOB_TIMEOUT=${JOB_TIMEOUT:-1800}       # 生成火焰图的最长时间（秒）
KEEP_INTERMEDIATE=${KEEP_INTERMEDIATE:-0}  # 1 = 保留解压出的数据和 perf script 中间文件
SYMFS_DIR=${SYMFS_DIR:-$DATA_DIR/symfs/rootfs_syms}  # 网页上传的符号表
MAX_SYMFS_EXTRACT_MB=${MAX_SYMFS_EXTRACT_MB:-1024}   # 符号表包解压后的总大小上限（通常 20 MB 左右）

INCOMING="$DATA_DIR/incoming"
JOBS="$DATA_DIR/jobs"
SYMFS_STATE="$DATA_DIR/symfs"          # status.json：符号表状态，网页显示
NO_SYMS="$SYMFS_STATE/.none"           # 没有上传符号表时传给 gen_flame.sh 的空目录（只解析内核函数名）

now() { date '+%Y-%m-%d %H:%M:%S'; }

log() { echo "[$(date '+%Y-%m-%d %H:%M:%S')] $*"; }

# 更新 JSON 文件：json_update <文件> merge|reset key=value ...（原子替换，网页随时可读）
#   merge 在原有内容上修改，reset 丢弃原有内容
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

# 更新任务的 status.json：write_status <任务目录> key=value ...
write_status() {
    local d=$1
    shift
    json_update "$d/status.json" merge "$@"
}

# 读取 JSON 文件中的字段
json_get() {
    python3 -c 'import json,sys
try: print(json.load(open(sys.argv[1])).get(sys.argv[2], ""))
except Exception: print("")' "$1" "$2"
}

# 检查压缩包：check_archive <压缩包> <解压后上限 MB> <允许的类型>
#   不允许绝对路径和 ..，只允许指定类型的条目（tar -tv 首字母：- 文件 d 目录 l 符号链接 h 硬链接；
#   D 表示允许设备文件等特殊文件，解压时跳过），解压后总大小有上限。数据包只允许 "-d"
check_archive() {
    local archive=$1 max_mb=$2 types=$3 listing errf rc=0
    errf=$(mktemp)
    # LC_ALL=C：用英文提示，便于识别 tar 的警告
    listing=$(LC_ALL=C tar -tvzf "$archive" 2> "$errf") || rc=$?
    if [ "$rc" -ne 0 ]; then
        echo "不是有效的 tar.gz 压缩包：$(tail -n 1 "$errf")"
        rm -f "$errf"
        return 1
    fi
    # GNU tar 列表时会去掉开头的 / 和 ../ 并给出警告，只看文件名发现不了
    if grep -q 'Removing leading' "$errf"; then
        echo "压缩包中有不安全的路径（绝对路径或 ../）"
        rm -f "$errf"
        return 1
    fi
    rm -f "$errf"
    echo "$listing" | awk -v max="$max_mb" -v types="$types" '
        {
            type = substr($1, 1, 1)
            special = (type == "c" || type == "b" || type == "p" || type == "s") && index(types, "D")
            # GNU tar -tv：权限 属主/组 大小 日期 时间 名称…
            name = $0
            for (i = 1; i <= 5; i++) sub(/^[^ ]+ +/, "", name)
            # 链接的目标不算在名称里（rootfs 中 ../../bin/busybox 这类相对链接是正常的）
            if (type == "l") sub(/ -> .*$/, "", name)
            if (type == "h") sub(/ link to .*$/, "", name)
            if (!index(types, type) && !special) { print "压缩包中有不支持的文件类型（链接或设备文件）：" name; bad = 1; exit }
            if (name ~ /^\// || name ~ /(^|\/)\.\.(\/|$)/) { print "压缩包中有不安全的路径：" name; bad = 1; exit }
            total += $3
        }
        END {
            if (bad) exit 1
            if (NR == 0) { print "压缩包是空的"; exit 1 }
            if (total > max * 1024 * 1024) { printf "解压后约 %d MB，超过上限 %d MB\n", total / 1048576, max; exit 1 }
        }'
}

process_job() {
    local id=$1
    local job="$JOBS/$id"

    # 从 incoming 移到 jobs（目录改名，同一文件系统）
    mv "$INCOMING/$id" "$job" 2>/dev/null || { log "无法接手任务 $id（可能已被删除）"; return; }
    mkdir -p "$job/out"
    local wlog="$job/out/worker.log"
    log "开始处理 $id（$(json_get "$job/meta.json" name)）" | tee -a "$wlog"

    write_status "$job" state=running step="校验压缩包" error= type= warnings= notes= finished= started="$(now)"

    local err
    if ! err=$(check_archive "$job/upload.tar.gz" "$MAX_EXTRACT_MB" "-d"); then
        log "失败：$err" >> "$wlog"
        write_status "$job" state=failed step="校验压缩包" error="$err" finished="$(date '+%Y-%m-%d %H:%M:%S')"
        return
    fi

    write_status "$job" step="解压"
    mkdir -p "$job/data"
    if ! tar -xzf "$job/upload.tar.gz" -C "$job/data" --no-same-owner >> "$wlog" 2>&1; then
        write_status "$job" state=failed error="解压失败，详见处理日志" finished="$(date '+%Y-%m-%d %H:%M:%S')"
        return
    fi
    chmod -R u+rwX,g+rwX,o+rX "$job/data"

    # 识别压缩包类型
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
    # 控制器的异常日志：PerfMonitor 结果目录的 raw/ExceptLog.txt，或只打包了 ExceptLog.txt 的压缩包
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
        write_status "$job" state=failed step="识别数据" \
            error="压缩包中没有 perf.data，也不是 perf_bottleneck.sh 的结果目录或异常日志 ExceptLog.txt" finished="$(date '+%Y-%m-%d %H:%M:%S')"
        return
    fi
    log "类型 $type，数据目录 ${root#"$job/data/"}" >> "$wlog"
    write_status "$job" type="$type"

    # 采集信息
    local outputs="" warnings="" notes=""
    if [ -f "$root/info.txt" ]; then
        cp "$root/info.txt" "$job/out/info.txt" && outputs="info.txt"
    elif [ -n "$perfdir" ] && [ -f "$perfdir/info.txt" ]; then
        cp "$perfdir/info.txt" "$job/out/info.txt" && outputs="info.txt"
    fi

    # 瓶颈报告：优先用压缩包里的。没有时（设备上生成报告被超时中断、采集被打断后补打包，
    # 或旧版只有 report.txt）在主机上补生成：先用 PerfMonitor 报告代码的主机版本（pm_report，
    # 与固件中的报告一致，主机上不到 1 秒），不可用时用 perf_bottleneck.sh -R
    if [ "$type" = bottleneck ] && [ ! -f "$root/bottleneck_report.md" ]; then
        write_status "$job" step="生成瓶颈报告（包内没有，在主机上补生成）"
        local made=""
        if make -s -C "$ANALYZER_DIR" pm_report PM_SRC="$PM_SRC" >> "$wlog" 2>&1 && [ -x "$PM_REPORT_BIN" ]; then
            if timeout 600 "$PM_REPORT_BIN" "$root" >> "$wlog" 2>&1 && [ -s "$root/bottleneck_report.md" ]; then
                made=pm_report
            else
                log "pm_report 生成瓶颈报告失败" >> "$wlog"
            fi
        else
            log "无法编译 pm_report（PM_SRC=$PM_SRC），改用 perf_bottleneck.sh" >> "$wlog"
        fi
        if [ -z "$made" ] && [ -x "$BOTTLENECK" ]; then
            "$BOTTLENECK" -R "$root" >> "$wlog" 2>&1 && [ -s "$root/bottleneck_report.md" ] && made=perf_bottleneck.sh
        fi
        if [ -n "$made" ]; then
            log "瓶颈报告由 $made 在主机上补生成" >> "$wlog"
            notes=$(printf '%s%s%s' "$notes" "${notes:+$'\n'}" "压缩包中没有瓶颈报告（设备上生成报告时被中断），已在主机上用采集数据补生成")
        fi
    fi

    # 火焰图和热点报告：gen_flame.sh（perf script → perf_analyzer → flamegraph.pl）
    if [ -n "$perfdir" ]; then
        write_status "$job" step="生成火焰图和热点报告（perf script 解析符号，可能需要几分钟）"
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
            write_status "$job" symfs="${symfs_name:-符号表}"
            log "符号表：${symfs_name:-符号表}（$SYMFS_DIR）" >> "$wlog"
        else
            write_status "$job" symfs="未上传"
            log "符号表：未上传，只解析内核函数名" >> "$wlog"
            warnings=$(printf '%s%s%s' "$warnings" "${warnings:+$'\n'}" "没有上传符号表：火焰图中只有内核函数名，用户态函数名无法解析（在“符号表”中上传 G4 编译生成的 .syms.tar.gz 后重新处理）")
        fi

        local rc=0
        timeout "$JOB_TIMEOUT" "$GEN_FLAME" "${opts[@]}" "$perfdir" > "$job/out/gen_flame.log" 2>&1 || rc=$?
        # 去掉颜色控制符等不可见字符（网页直接显示日志）
        sed -i 's/\x1b\[[0-9;]*m//g' "$job/out/gen_flame.log"

        [ -f "$job/gen/flame.svg" ] && [ -s "$job/gen/flame.svg" ] && cp "$job/gen/flame.svg" "$job/out/flame.svg" && outputs="$outputs flame.svg"
        [ -f "$job/gen/report.md" ] && [ -s "$job/gen/report.md" ] && cp "$job/gen/report.md" "$job/out/perf_report.md" && outputs="$outputs perf_report.md"

        local w
        # 没有上传符号表时，gen_flame.sh 关于符号目录的警告已由上面的提示代替
        w=$(grep -E '警告|错误' "$job/out/gen_flame.log" | sed -E 's/^\[[0-9:]+\] //' |
            { if has_syms; then cat; else grep -v -e "$NO_SYMS" -e '符号目录中没有'; fi; } | head -n 5)
        [ -n "$w" ] && warnings=$(printf '%s%s%s' "$warnings" "${warnings:+$'\n'}" "$w")
        if [ "$rc" -ne 0 ]; then
            [ "$rc" -eq 124 ] && w="生成火焰图超时（${JOB_TIMEOUT} 秒）" || w="gen_flame.sh 失败（返回 $rc），详见 gen_flame.log"
            warnings=$(printf '%s%s%s' "$warnings" "${warnings:+$'\n'}" "$w")
        fi
        if [ "$rc" -eq 0 ] && grep -q 'perf.data 中没有样本' "$job/out/gen_flame.log"; then
            notes=$(printf '%s%s%s' "$notes" "${notes:+$'\n'}" "没有 CPU 火焰图：perf.data 中没有样本（采集期间进程没有占用 CPU）")
        fi
    elif [ "$type" = bottleneck ]; then
        warnings=$(printf '%s%s%s' "$warnings" "${warnings:+$'\n'}" "压缩包中没有 cpu/perf.data（采集时跳过了 CPU 热点），不生成火焰图")
    fi

    # 内存火焰图：perf_bottleneck.sh 的 mem/perf.data（page-faults 事件，每个样本是一页新占用的内存）
    if [ "$type" = bottleneck ] && [ -f "$root/mem/perf.data" ]; then
        write_status "$job" step="生成内存火焰图（缺页调用栈）"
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
        # 版本核对等警告和 CPU 火焰图相同，只报告失败；没有缺页是正常情况，作为说明显示
        if [ "$mrc" -eq 0 ] && grep -q '采集期间没有缺页' "$job/out/gen_flame_mem.log"; then
            notes=$(printf '%s%s%s' "$notes" "${notes:+$'\n'}" "没有内存火焰图：采集期间进程没有缺页（没有使用新的内存页），内存没有增长")
        elif [ "$mrc" -ne 0 ]; then
            [ "$mrc" -eq 124 ] && w="生成内存火焰图超时（${JOB_TIMEOUT} 秒）" || w="生成内存火焰图失败（返回 $mrc），详见 gen_flame_mem.log"
            warnings=$(printf '%s%s%s' "$warnings" "${warnings:+$'\n'}" "$w")
        fi
    fi

    # off-CPU 火焰图：PerfMonitor 的 offcpu/perf.data（上下文切换的调用栈 + 每次切出/切回的记录），
    # 每个调用栈按线程这次离开 CPU 的时长计权重；kallsyms 由 gen_flame.sh 取同一结果目录 cpu/ 中的
    if [ "$type" = bottleneck ] && [ -f "$root/offcpu/perf.data" ]; then
        write_status "$job" step="生成 off-CPU 火焰图（线程在哪里等、等了多久）"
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
        # off-CPU 分析报告：锁和同步等待（互斥锁/读写锁按调用点、条件变量、信号量），符号来自 symfs
        [ -s "$job/gen_offcpu/report.md" ] && cp "$job/gen_offcpu/report.md" "$job/out/offcpu_report.md" && outputs="$outputs offcpu_report.md"
        # 版本核对等警告和 CPU 火焰图相同，只报告失败
        if [ "$orc" -eq 0 ] && grep -q '没有上下文切换样本' "$job/out/gen_flame_offcpu.log"; then
            notes=$(printf '%s%s%s' "$notes" "${notes:+$'\n'}" "没有 off-CPU 火焰图：采集期间没有记录到上下文切换的调用栈")
        elif [ "$orc" -ne 0 ]; then
            [ "$orc" -eq 124 ] && w="生成 off-CPU 火焰图超时（${JOB_TIMEOUT} 秒）" || w="生成 off-CPU 火焰图失败（返回 $orc），详见 gen_flame_offcpu.log"
            warnings=$(printf '%s%s%s' "$warnings" "${warnings:+$'\n'}" "$w")
        fi
    fi

    # 瓶颈报告（等待报告生成之后）：perf_analyzer --resolve-report
    #   - 上传了符号表时把 lib+0xoffset 地址（CPU 热点、线程为何离开 CPU、缺页位置、争用的锁）换成函数名/变量名；
    #     没有符号表时传空目录，只整理格式（第 2 节每个原因改成小标题）
    #   - 已生成等待报告时（--wait-report），第 2 节每个原因的线程/位置明细与之重复，换成一行指向等待报告
    # 失败时用原始报告
    if [ "$type" = bottleneck ]; then
        if [ -f "$root/bottleneck_report.md" ]; then
            local ropts=(--symfs "$(job_symfs)")
            [ -f "$root/maps.txt" ] && ropts+=(--maps "$root/maps.txt")
            [ -s "$job/out/offcpu_report.md" ] && ropts+=(--wait-report)
            # 全量采集时报告里的用户态位置是 "库@0x运行地址"：perf.data 的 MMAP 记录（和 FORK 记录，线程 -> 进程）
            # 用来换算成 "库+0x偏移"，再解析成函数名
            if grep -qx "SYSTEM=1" "$root/raw/params" 2> /dev/null; then
                local pd
                for pd in "$root/offcpu/perf.data" "$root/cpu/perf.data" "$root/mem/perf.data"; do
                    [ -f "$pd" ] && perf script --force -i "$pd" --show-mmap-events --show-task-events -F comm,pid 2> /dev/null |
                        grep -E "PERF_RECORD_(MMAP|FORK)"
                done > "$job/mmap_events.txt"
                [ -s "$job/mmap_events.txt" ] && ropts+=(--mmap-events "$job/mmap_events.txt")
            fi
            write_status "$job" step="整理瓶颈报告（解析函数名）"
            if [ -x "$ANALYZER_BIN" ] && "$ANALYZER_BIN" --resolve-report "$root/bottleneck_report.md" "${ropts[@]}" \
                    > "$job/out/bottleneck_report.md" 2>>"$wlog"; then
                has_syms && notes=$(printf '%s%s%s' "$notes" "${notes:+$'\n'}" "瓶颈报告已用符号表解析出函数名")
            else
                log "瓶颈报告解析失败，使用原始报告" >> "$wlog"
                cp "$root/bottleneck_report.md" "$job/out/bottleneck_report.md"
            fi
            outputs="$outputs bottleneck_report.md"
        else
            warnings=$(printf '%s%s%s' "$warnings" "${warnings:+$'\n'}" "没有瓶颈报告（压缩包中没有 bottleneck_report.md，重新生成也失败）")
        fi
    fi

    # 异常报告：perf_analyzer --except-log，用符号表把调用栈中 gdb 显示为 ?? 的地址解析成函数名；
    # 有采集信息时（info.txt 的 Start time 和 duration）标出采集期间发生的异常
    if [ -n "$exceptlog" ]; then
        write_status "$job" step="生成异常报告"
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
            nrec=$(sed -n 's/^| 异常记录 | \([0-9]*\) 条.*/\1/p' "$job/out/except_report.md" | head -n 1)
            nwin=$(grep -c '^| [0-9]* | ★ ' "$job/out/except_report.md")
            if [ "${nwin:-0}" -gt 0 ]; then
                warnings=$(printf '%s%s%s' "$warnings" "${warnings:+$'\n'}" "采集期间有 $nwin 次进程崩溃，见“异常报告”")
            elif [ "${nrec:-0}" -gt 0 ]; then
                notes=$(printf '%s%s%s' "$notes" "${notes:+$'\n'}" "异常日志中有 $nrec 条较早的崩溃记录，见“异常报告”")
            fi
            grep -q '与固件版本不符' "$job/out/except_report.md" &&
                warnings=$(printf '%s%s%s' "$warnings" "${warnings:+$'\n'}" "异常报告：符号表与崩溃时的固件版本不符，部分函数名无法解析")
        else
            rm -f "$job/out/except_report.md"
            log "异常报告生成失败" >> "$wlog"
            warnings=$(printf '%s%s%s' "$warnings" "${warnings:+$'\n'}" "异常报告生成失败，详见处理日志")
        fi
    fi

    if [ "$KEEP_INTERMEDIATE" != 1 ]; then
        rm -rf "$job/data" "$job/gen" "$job/gen_mem" "$job/gen_offcpu" "$job/mmap_events.txt"
    fi
    chmod -R g+rwX "$job" 2>/dev/null

    outputs=$(echo "$outputs" | xargs | tr ' ' ',')
    if [ -z "$outputs" ] || [ "$outputs" = info.txt ]; then
        write_status "$job" state=failed step="完成" error="没有生成任何结果，详见处理日志" \
            warnings="$warnings" notes="$notes" finished="$(date '+%Y-%m-%d %H:%M:%S')"
        log "失败：没有生成任何结果" >> "$wlog"
    else
        write_status "$job" state=done step="完成" outputs="$outputs" warnings="$warnings" notes="$notes" \
            finished="$(date '+%Y-%m-%d %H:%M:%S')"
        log "完成：$outputs" >> "$wlog"
    fi
}

# ---------------- 上传的符号表 ----------------

# 删除目录：rootfs 中可能有只读目录，先加上写权限（chmod -R 不跟随符号链接）
remove_dir() {
    [ -e "$1" ] || [ -L "$1" ] || return 0
    chmod -R u+rwX "$1" 2>/dev/null
    rm -rf "$1"
}

# 已上传符号表（目录存在且根目录有 .perf-syms）
has_syms() { [ -f "$SYMFS_DIR/.perf-syms" ]; }

# 生成火焰图用的符号目录：上传的符号表，没有时用空目录（gen_flame.sh 只解析内核函数名）
job_symfs() {
    if has_syms; then
        echo "$SYMFS_DIR"
    else
        mkdir -p "$NO_SYMS"
        echo "$NO_SYMS"
    fi
}

# 在解压目录中找符号表根目录（export_syms.sh 生成的包，根目录有 .perf-syms，一般是 rootfs_syms/）
find_syms_root() {
    find "$1" -maxdepth 4 -type f -name .perf-syms -printf '%d %h\n' 2>/dev/null |
        sort -n | head -n 1 | cut -d' ' -f2- | grep .
}

# 旧版上传的符号目录（<数据目录>/symfs/rootfs_partition_unstripped）：是符号表时改名沿用，否则删除
migrate_symfs() {
    local old="$SYMFS_STATE/rootfs_partition_unstripped"
    [ "$old" != "$SYMFS_DIR" ] || return 0
    [ -e "$old" ] || [ -L "$old" ] || return 0
    if [ -f "$old/.perf-syms" ] && [ ! -e "$SYMFS_DIR" ]; then
        mv "$old" "$SYMFS_DIR" && json_update "$SYMFS_STATE/status.json" merge dir="$SYMFS_DIR" &&
            log "符号表：$old 改名为 $SYMFS_DIR"
        return 0
    fi
    log "符号表：删除旧版上传的符号目录 $old（网页只接受符号表包）"
    remove_dir "$old"
    has_syms || json_update "$SYMFS_STATE/status.json" reset state=none dir="$SYMFS_DIR" removed="$(now)" \
        error="旧版上传的符号目录（rootfs_partition_unstripped）已删除，请上传 G4 编译生成的符号表包 <rootfs>.syms.tar.gz"
}

symfs_fail() {
    log "符号表：$1"
    json_update "$SYMFS_STATE/status.json" merge busy= error="$1"
}

# 添加：解压到临时目录，确认是 rootfs 后替换 SYMFS_DIR（新目录就绪前原目录保持不变）
symfs_add() {
    local req=$1 name size uploaded
    name=$(json_get "$req/meta.json" name)
    size=$(json_get "$req/meta.json" size)
    uploaded=$(json_get "$req/meta.json" uploaded)
    log "符号表：添加 $name"
    json_update "$SYMFS_STATE/status.json" merge busy="正在解压 $name" error=

    local err
    # 符号表包里只有目录、.sym 文件和指向 .sym 的符号链接
    if ! err=$(check_archive "$req/upload.tar.gz" "$MAX_SYMFS_EXTRACT_MB" "-dl"); then
        symfs_fail "添加 $name 失败：$err"
        return
    fi

    local parent stage
    parent=$(dirname "$SYMFS_DIR")
    mkdir -p "$parent" || { symfs_fail "添加 $name 失败：无法创建 $parent"; return; }
    stage=$(mktemp -d "$parent/.symfs-new.XXXXXX") || { symfs_fail "添加 $name 失败：无法在 $parent 创建临时目录"; return; }

    # GNU tar（非 root）不恢复属主；指向绝对路径或含 .. 的符号链接先建占位文件、最后才创建，
    # 不会经由链接把文件写到解压目录之外
    local errf rc=0
    errf=$(mktemp)
    LC_ALL=C tar -xzf "$req/upload.tar.gz" -C "$stage" --no-same-owner 2> "$errf" || rc=$?
    err=$(tail -n 3 "$errf" | tr '\n' ' ')
    rm -f "$errf"
    if [ "$rc" -ne 0 ]; then
        remove_dir "$stage"
        symfs_fail "添加 $name 失败：解压出错 $err"
        return
    fi
    chmod -R u+rwX,go+rX "$stage" 2>/dev/null

    local root
    if ! root=$(find_syms_root "$stage"); then
        remove_dir "$stage"
        symfs_fail "添加 $name 失败：不是符号表包（找不到 .perf-syms）。请上传 G4 编译生成的 G4_Builder/symbols/<rootfs>.syms.tar.gz"
        return
    fi

    # 替换：新目录先移到旁边，再把旧目录换下来删除
    local fresh="$parent/.symfs-ready.$$" old=""
    remove_dir "$fresh"
    if ! mv "$root" "$fresh"; then
        remove_dir "$stage"
        symfs_fail "添加 $name 失败：无法移动解压结果"
        return
    fi
    if [ -e "$SYMFS_DIR" ] || [ -L "$SYMFS_DIR" ]; then
        old="$parent/.symfs-old.$$"
        remove_dir "$old"
        if ! mv "$SYMFS_DIR" "$old"; then
            remove_dir "$stage"
            remove_dir "$fresh"
            symfs_fail "添加 $name 失败：无法替换 $SYMFS_DIR"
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
    log "符号表：已就绪 $SYMFS_DIR（$files 个文件，$mb MB）"
}

symfs_delete() {
    log "符号表：删除 $SYMFS_DIR"
    json_update "$SYMFS_STATE/status.json" merge busy="正在删除" error=
    remove_dir "$SYMFS_DIR"
    if [ -e "$SYMFS_DIR" ]; then
        symfs_fail "删除失败：请检查 $SYMFS_DIR 的权限"
        return
    fi
    json_update "$SYMFS_STATE/status.json" reset state=none dir="$SYMFS_DIR" removed="$(now)"
}

# 按提交顺序处理所有排队的添加/删除请求（在下一个任务开始前完成）
process_symfs_requests() {
    local req work="$SYMFS_STATE/.request"
    while :; do
        req=$(find "$INCOMING" -mindepth 1 -maxdepth 1 -type d -name 'symfs-*' -printf '%f\n' 2>/dev/null | sort | head -n 1)
        [ -n "$req" ] || return 0
        mkdir -p "$SYMFS_STATE"
        # 先移出 incoming，表示已接手
        remove_dir "$work"
        if ! mv "$INCOMING/$req" "$work"; then
            log "无法接手请求 $req"
            rm -rf "${INCOMING:?}/$req"
            continue
        fi
        case "$req" in
            symfs-*-add) symfs_add "$work" ;;
            symfs-*-del) symfs_delete ;;
            *) log "忽略无效的请求 $req" ;;
        esac
        remove_dir "$work"
    done
}

# 只保留最新的 MAX_JOBS 个已结束的任务
prune_jobs() {
    local n
    n=$(find "$JOBS" -mindepth 1 -maxdepth 1 -type d | wc -l)
    [ "$n" -gt "$MAX_JOBS" ] || return 0
    find "$JOBS" -mindepth 1 -maxdepth 1 -type d -printf '%f\n' | sort | head -n $((n - MAX_JOBS)) |
        while read -r old; do
            grep -q '"running"' "$JOBS/$old/status.json" 2>/dev/null && continue
            rm -rf "${JOBS:?}/$old" && log "删除旧任务 $old"
        done
}

main() {
    [ -d "$INCOMING" ] && [ -d "$JOBS" ] || { log "数据目录不完整：$DATA_DIR（请运行 install.sh）"; exit 1; }
    for tool in "$GEN_FLAME" "$FLAMEGRAPH/flamegraph.pl"; do
        [ -e "$tool" ] || log "警告：找不到 $tool，火焰图将无法生成（修改 $CONF）"
    done

    # 同一时间只运行一个 worker
    exec 9> "$DATA_DIR/.worker.lock"
    flock -n 9 || { log "另一个 worker 正在运行"; exit 0; }

    # 上次 worker 被中断时留下的 running 任务
    local st
    for st in "$JOBS"/*/status.json; do
        [ -f "$st" ] || continue
        grep -q '"running"' "$st" && write_status "$(dirname "$st")" state=failed error="处理被中断（worker 退出），请删除后重新上传" \
            finished="$(date '+%Y-%m-%d %H:%M:%S')"
    done

    # 上次被中断的符号表操作
    if grep -qs '"busy": "[^"]' "$SYMFS_STATE/status.json"; then
        symfs_fail "上次操作被中断（worker 退出），请重新操作"
    fi
    migrate_symfs

    # 处理排队任务（按 ID 即上传时间顺序），处理期间新上传的也会被处理；
    # 每个任务开始前先处理符号表的添加/删除请求
    local id
    while :; do
        process_symfs_requests
        id=$(find "$INCOMING" -mindepth 1 -maxdepth 1 -type d ! -name 'symfs-*' -printf '%f\n' 2>/dev/null | sort | head -n 1)
        [ -n "$id" ] || break
        case "$id" in
            [0-9]*-[0-9]*-[0-9a-f]*) process_job "$id" ;;
            *) log "忽略无效的任务目录 $id"; rm -rf "${INCOMING:?}/$id" ;;
        esac
    done
    prune_jobs
}

main "$@"
