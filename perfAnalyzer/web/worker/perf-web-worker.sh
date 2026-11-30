#!/bin/bash
# perf-web-worker.sh - 处理网页上传的 perf 数据压缩包：校验、解压、生成火焰图和报告
#
# 由 systemd 的 perf-web-worker.path 在 <数据目录>/incoming/ 有新任务时启动
# （perf-web-worker.service：User=hejr，附加 www-data 组，UMask=0002），处理完所有排队任务后退出。
# 以 hejr 身份运行，才能访问 /home/hejr 下的 perfAnalyzer、FlameGraph 和符号目录。
#
# 支持的压缩包：
#   perf_capture.sh -z 生成的 <进程名>_<时间>.tar.gz          目录内有 perf.data、kallsyms、info.txt
#   PerfMonitor / perf_bottleneck.sh 结果目录打包的 .tar.gz   目录内有 raw/params、cpu/perf.data、bottleneck_report.md
#
# 每个任务的结果：<数据目录>/jobs/<id>/
#   meta.json     上传信息（upload.cgi 写入）
#   status.json   处理状态：queued / running / done / failed，网页轮询显示
#   out/          网页展示的文件：flame.svg、flame_mem.svg（内存缺页）、perf_report.md、bottleneck_report.md、info.txt、
#                 gen_flame.log、gen_flame_mem.log、worker.log
#
# 上传的符号目录（网页上“添加/删除 rootfs_partition_unstripped”，symfs.cgi 放入 incoming/symfs-<id>-add|del）：
#   解压到 SYMFS_DIR（默认 <数据目录>/symfs/rootfs_partition_unstripped），状态写在 <数据目录>/symfs/status.json。
#   SYMFS_DIR 存在时生成火焰图用它（gen_flame.sh -s），否则用 G4_DIR 下按平台选择的符号目录。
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
FLAMEGRAPH=${FLAMEGRAPH:-/home/hejr/FlameGraph}
G4_DIR=${G4_DIR:-/home/hejr/workspace/facsplat_sw/G4_small}
MAX_JOBS=${MAX_JOBS:-50}               # 最多保留的任务数，超过时删除最旧的
MAX_EXTRACT_MB=${MAX_EXTRACT_MB:-4096} # 解压后的总大小上限
JOB_TIMEOUT=${JOB_TIMEOUT:-1800}       # 生成火焰图的最长时间（秒）
KEEP_INTERMEDIATE=${KEEP_INTERMEDIATE:-0}  # 1 = 保留解压出的数据和 perf script 中间文件
SYMFS_DIR=${SYMFS_DIR:-$DATA_DIR/symfs/rootfs_partition_unstripped}  # 网页上传的符号目录
MAX_SYMFS_EXTRACT_MB=${MAX_SYMFS_EXTRACT_MB:-16384}                  # 符号目录解压后的总大小上限

INCOMING="$DATA_DIR/incoming"
JOBS="$DATA_DIR/jobs"
SYMFS_STATE="$DATA_DIR/symfs"          # status.json：符号目录状态，网页显示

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
    if [ -z "$type" ]; then
        write_status "$job" state=failed step="识别数据" \
            error="压缩包中没有 perf.data，也不是 perf_bottleneck.sh 的结果目录" finished="$(date '+%Y-%m-%d %H:%M:%S')"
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

    # 瓶颈报告：优先用压缩包里的；只有旧版 report.txt 时用本地脚本重新生成 Markdown 版
    if [ "$type" = bottleneck ]; then
        if [ ! -f "$root/bottleneck_report.md" ] && [ -x "$BOTTLENECK" ]; then
            write_status "$job" step="生成瓶颈报告"
            "$BOTTLENECK" -R "$root" >> "$wlog" 2>&1 || true
        fi
        if [ -f "$root/bottleneck_report.md" ]; then
            cp "$root/bottleneck_report.md" "$job/out/bottleneck_report.md"
            outputs="$outputs bottleneck_report.md"
        else
            warnings="没有瓶颈报告（压缩包中没有 bottleneck_report.md，重新生成也失败）"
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
        opts+=(-g "$G4_DIR" -a "$ANALYZER_DIR" -f "$FLAMEGRAPH" -o "$job/gen" -T "$(basename "$root")")
        # 网页上传了符号目录时用它，否则 gen_flame.sh 按平台在 G4_DIR 下选择
        local symfs_name
        if [ -d "$SYMFS_DIR" ]; then
            opts+=(-s "$SYMFS_DIR")
            symfs_name=$(json_get "$SYMFS_STATE/status.json" name)
            write_status "$job" symfs="上传的 ${symfs_name:-rootfs_partition_unstripped}"
            log "符号目录：上传的 ${symfs_name:-rootfs_partition_unstripped}（$SYMFS_DIR）" >> "$wlog"
        else
            write_status "$job" symfs="工程目录"
            log "符号目录：$G4_DIR 下按平台选择" >> "$wlog"
        fi

        local rc=0
        timeout "$JOB_TIMEOUT" "$GEN_FLAME" "${opts[@]}" "$perfdir" > "$job/out/gen_flame.log" 2>&1 || rc=$?
        # 去掉颜色控制符等不可见字符（网页直接显示日志）
        sed -i 's/\x1b\[[0-9;]*m//g' "$job/out/gen_flame.log"

        [ -f "$job/gen/flame.svg" ] && [ -s "$job/gen/flame.svg" ] && cp "$job/gen/flame.svg" "$job/out/flame.svg" && outputs="$outputs flame.svg"
        [ -f "$job/gen/report.md" ] && [ -s "$job/gen/report.md" ] && cp "$job/gen/report.md" "$job/out/perf_report.md" && outputs="$outputs perf_report.md"

        local w
        w=$(grep -E '警告|错误' "$job/out/gen_flame.log" | sed -E 's/^\[[0-9:]+\] //' | head -n 5)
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
        [ -d "$SYMFS_DIR" ] && mopts+=(-s "$SYMFS_DIR")
        mopts+=(-g "$G4_DIR" -a "$ANALYZER_DIR" -f "$FLAMEGRAPH" -o "$job/gen_mem" -t 0)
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

    if [ "$KEEP_INTERMEDIATE" != 1 ]; then
        rm -rf "$job/data" "$job/gen" "$job/gen_mem"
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

# ---------------- 上传的符号目录 ----------------

# 删除目录：rootfs 中可能有只读目录，先加上写权限（chmod -R 不跟随符号链接）
remove_dir() {
    [ -e "$1" ] || [ -L "$1" ] || return 0
    chmod -R u+rwX "$1" 2>/dev/null
    rm -rf "$1"
}

# 在解压目录中找 rootfs 根目录：优先找名为 rootfs_partition_unstripped 的目录，
# 否则找含 usr/ 或 lib/ 的目录（解压目录本身，或逐层进入唯一的子目录）
find_rootfs() {
    local top=$1 d i
    d=$(find "$top" -maxdepth 4 -type d -name rootfs_partition_unstripped -printf '%d %p\n' 2>/dev/null |
        sort -n | head -n 1 | cut -d' ' -f2-)
    [ -n "$d" ] && { echo "$d"; return 0; }
    d=$top
    for i in 1 2 3 4; do
        { [ -d "$d/usr" ] || [ -d "$d/lib" ]; } && { echo "$d"; return 0; }
        [ "$(find "$d" -mindepth 1 -maxdepth 1 | wc -l)" -eq 1 ] || return 1
        d=$(find "$d" -mindepth 1 -maxdepth 1 -type d)
        [ -n "$d" ] || return 1
    done
    return 1
}

symfs_fail() {
    log "符号目录：$1"
    json_update "$SYMFS_STATE/status.json" merge busy= error="$1"
}

# 添加：解压到临时目录，确认是 rootfs 后替换 SYMFS_DIR（新目录就绪前原目录保持不变）
symfs_add() {
    local req=$1 name size uploaded
    name=$(json_get "$req/meta.json" name)
    size=$(json_get "$req/meta.json" size)
    uploaded=$(json_get "$req/meta.json" uploaded)
    log "符号目录：添加 $name"
    json_update "$SYMFS_STATE/status.json" merge busy="正在解压 $name" error=

    local err
    # rootfs 里有符号链接、硬链接，/dev 下可能有设备文件（普通用户不能创建，解压时跳过）
    if ! err=$(check_archive "$req/upload.tar.gz" "$MAX_SYMFS_EXTRACT_MB" "-dlhD"); then
        symfs_fail "添加 $name 失败：$err"
        return
    fi

    local parent stage
    parent=$(dirname "$SYMFS_DIR")
    mkdir -p "$parent" || { symfs_fail "添加 $name 失败：无法创建 $parent"; return; }
    stage=$(mktemp -d "$parent/.symfs-new.XXXXXX") || { symfs_fail "添加 $name 失败：无法在 $parent 创建临时目录"; return; }

    # GNU tar（非 root）不恢复属主；指向绝对路径或含 .. 的符号链接先建占位文件、最后才创建，
    # 不会经由链接把文件写到解压目录之外。设备文件创建失败（Cannot mknod）不算失败
    local errf rc=0
    errf=$(mktemp)
    LC_ALL=C tar -xzf "$req/upload.tar.gz" -C "$stage" --no-same-owner 2> "$errf" || rc=$?
    err=$(grep -v -e 'Cannot mknod' -e 'Exiting with failure status' "$errf" | tail -n 3 | tr '\n' ' ')
    rm -f "$errf"
    if [ "$rc" -ne 0 ] && [ -n "$err" ]; then
        remove_dir "$stage"
        symfs_fail "添加 $name 失败：解压出错 $err"
        return
    fi
    chmod -R u+rwX,go+rX "$stage" 2>/dev/null

    local root
    if ! root=$(find_rootfs "$stage"); then
        remove_dir "$stage"
        symfs_fail "添加 $name 失败：压缩包中找不到 rootfs 目录（应为 rootfs_partition_unstripped 目录，内有 usr/、lib/ 等）"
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
    log "符号目录：已就绪 $SYMFS_DIR（$files 个文件，$mb MB）"
}

symfs_delete() {
    log "符号目录：删除 $SYMFS_DIR"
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

    # 上次被中断的符号目录操作
    if grep -qs '"busy": "[^"]' "$SYMFS_STATE/status.json"; then
        symfs_fail "上次操作被中断（worker 退出），请重新操作"
    fi

    # 处理排队任务（按 ID 即上传时间顺序），处理期间新上传的也会被处理；
    # 每个任务开始前先处理符号目录的添加/删除请求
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
