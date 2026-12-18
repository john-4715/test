#!/bin/sh
# perf_bottleneck.sh - 手动采集一次软件瓶颈数据并打包（兼容 BusyBox sh）
#
# 采集和报告与 PerfMonitor 守护进程完全相同（都调用 "PerfMonitor --collect"），但互不影响：
#   - 不读写守护进程的配置和输出目录（默认输出到 /data/perfwork/manual）
#   - 每次生成带时间戳的压缩包，不会覆盖守护进程的 <target>_<平台>.tar.gz
#   - 只采集一个周期，结束后打包退出
#
# 默认参数：
#   进程 ApplicationServices，-c -s 0 -C 10，采样频率 199 Hz，nice 10（与 PerfMonitor.json 相同）
#   采集时长默认 600 秒（10 分钟，PerfMonitor 默认 30 秒），-t 可改
#
# 结果（<输出目录>/）：
#   <进程名>_bn_<日期时间>_<平台>.tar.gz       结果目录的压缩包（拷到主机用 gen_flame.sh / perf-web 分析）
#   <进程名>_bn_<日期时间>_<平台>.report.md    瓶颈报告（Markdown）
#   <进程名>_bn_<日期时间>_<平台>.report.txt   瓶颈报告（纯文本）
#   <平台> 取自结果目录 info.txt 的 Platform 行：SS、E3-short、E3-full 等，取不到时省略
#
# 用法示例：
#   ./perf_bottleneck.sh                       # 默认参数采集 ApplicationServices
#   ./perf_bottleneck.sh -p BACnetRouter       # 指定进程名
#   ./perf_bottleneck.sh -A                    # 全系统采集
#   ./perf_bottleneck.sh -t 60 -F 999          # 采集 60 秒，999 Hz
#   ./perf_bottleneck.sh -- -s 10 -x mem       # "--" 之后的参数原样传给 PerfMonitor --collect
#   ./perf_bottleneck.sh -R <结果目录>          # 不采集，重新生成报告（PerfMonitor --report）

set -u

# ---------------------------------------------------------------------------
# 默认参数
# ---------------------------------------------------------------------------
PROC="ApplicationServices"     # 进程名
PID=""                         # 进程号（优先于进程名）
SYSTEM=0                       # 1 = 全系统采集
DURATION=600                   # 采集秒数（10 分钟）
FREQ=199                       # CPU 热点采样频率 Hz
OUTDIR="/data/perfwork/manual" # 输出目录（不要用守护进程的 /data/perfwork/PerfMonitor）
NICE=10                        # 采集进程的 nice 值
KEEP=0                         # 1 = 不打包，保留结果目录
FORCE=0                        # 1 = 有其它采集正在运行也继续
MIN_FREE_MB=200                # 输出目录最少剩余空间
BASE_ARGS="-c -s 0 -C 10"      # 固定传给 PerfMonitor --collect 的参数
REGEN=""                       # 只用已有结果目录重新生成报告

usage() {
    cat << EOF
用法: $0 [选项] [-- PerfMonitor --collect 的其它参数]

只采集一个周期，结束后打包。选项：
  -p 进程名   被测进程（默认 $PROC）
  -P PID      直接指定进程号（优先于 -p）
  -A          全系统采集（所有进程和 CPU，忽略 -p/-P）
  -t 秒数     采集时长（默认 $DURATION）
  -F 频率     CPU 热点采样频率 Hz（默认 $FREQ）
  -o 目录     输出目录（默认 $OUTDIR）
  -n nice     采集进程的 nice 值（默认 $NICE）
  -k          不打包，保留结果目录
  -f          PerfMonitor 守护进程正在采集时也强制采集（两次采集会互相干扰，不建议）
  -R 结果目录 不采集，用已有结果目录的原始数据重新生成 bottleneck_report.md/.txt
  -h          显示帮助
"--" 之后的参数原样追加给 PerfMonitor --collect（查看全部参数: PerfMonitor --collect -h）。
环境变量: PERFMONITOR = PerfMonitor 程序路径；PERF / STRACE = perf / strace 路径
EOF
}

log()  { echo "[$(date '+%H:%M:%S')] $*"; }
die()  { echo "[$(date '+%H:%M:%S')] 错误: $*" >&2; exit 1; }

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
# 剩余参数（"--" 之后）原样传给 PerfMonitor --collect

is_uint "$DURATION" && [ "$DURATION" -gt 0 ] || die "采集时长必须是正整数: $DURATION"
is_uint "$FREQ" && [ "$FREQ" -gt 0 ] && [ "$FREQ" -le 10000 ] || die "采样频率必须是 1-10000: $FREQ"
[ -z "$PID" ] || is_uint "$PID" || die "PID 必须是数字: $PID"
case "$NICE" in -[0-9]*|[0-9]*) ;; *) die "nice 值必须是整数: $NICE" ;; esac
OUTDIR="${OUTDIR%/}"
[ -n "$OUTDIR" ] || die "输出目录不能为空"

# ---------------------------------------------------------------------------
# PerfMonitor 程序和 perf 路径
# ---------------------------------------------------------------------------
SCRIPT_DIR=$(cd "$(dirname "$0")" && pwd)
PM="${PERFMONITOR:-}"
if [ -z "$PM" ]; then
    for c in /opt/PerfMonitor/PerfMonitor "$SCRIPT_DIR/PerfMonitor"; do
        [ -x "$c" ] && { PM="$c"; break; }
    done
fi
[ -n "$PM" ] && [ -x "$PM" ] || die "找不到 PerfMonitor 程序（用环境变量 PERFMONITOR 指定）"

# -R：只重新生成报告，不需要 root
if [ -n "$REGEN" ]; then
    [ -d "$REGEN" ] || die "结果目录不存在: $REGEN"
    exec "$PM" --report "${REGEN%/}"
fi

[ "$(id -u)" = "0" ] || die "需要 root 权限（perf 和 /proc/PID/mem 需要）"

export PATH="/usr/sbin:/usr/bin:/sbin:/bin:/usr/local/bin:/data/tools:${PATH:-}"

# 没有指定 PERF 时沿用 PerfMonitor 配置中的 "perf" 路径（只读，不修改配置）
if [ -z "${PERF:-}" ]; then
    for cfg in /data/perfwork/PerfMonitor.json /etc/PerfMonitor/PerfMonitor.json; do
        [ -f "$cfg" ] || continue
        p=$(sed -n 's/^[[:space:]]*"perf"[[:space:]]*:[[:space:]]*"\([^"]*\)".*/\1/p' "$cfg" | head -n 1)
        [ -n "$p" ] && export PERF="$p"
        break
    done
fi

# ---------------------------------------------------------------------------
# 检查：被测进程、其它采集、剩余空间
# ---------------------------------------------------------------------------
if [ "$SYSTEM" = "1" ]; then
    TARGET_ARGS="-A"
    log "全系统采集"
elif [ -n "$PID" ]; then
    [ -d "/proc/$PID" ] || die "进程 $PID 不存在"
    TARGET_ARGS="-P $PID"
    log "目标进程: PID $PID"
else
    TARGET_ARGS="-p $PROC"
    log "目标进程: $PROC"
fi

# 守护进程或另一个脚本正在采集（"PerfMonitor --collect"）时，两次 perf 采集会互相干扰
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
        log "警告: 采集进程 $other 正在运行，强制继续（-f）"
    else
        die "采集进程 $other 正在运行（PerfMonitor 守护进程的定时采集？），等它结束后再执行；
      或创建 /data/perfwork/PerfMonitor.disable 暂停守护进程的采集，用完后删除"
    fi
fi

mkdir -p "$OUTDIR" || die "无法创建输出目录 $OUTDIR"
free_mb=$(df -k "$OUTDIR" 2>/dev/null | awk 'NR > 1 && NF >= 4 { v = $(NF - 2) } END { if (v != "") print int(v / 1024) }')
if [ -n "$free_mb" ] && [ "$free_mb" -lt "$MIN_FREE_MB" ]; then
    die "$OUTDIR 只剩 ${free_mb} MB（< ${MIN_FREE_MB} MB）"
fi

# ---------------------------------------------------------------------------
# 采集（一个周期）
# ---------------------------------------------------------------------------
list_runs() {
    for r in "$OUTDIR"/*_bn_*; do
        [ -d "$r" ] && echo "${r##*/}"
    done
}
BEFORE=$(list_runs)

# Ctrl-C 也会发给 PerfMonitor --collect，它会停止采集并用已采到的数据生成报告；
# 脚本自己不退出，等它结束后照常打包
trap ':' INT TERM

log "开始采集: $PM --collect $BASE_ARGS -t $DURATION -F $FREQ $TARGET_ARGS -o $OUTDIR $*"
# shellcheck disable=SC2086
nice -n "$NICE" "$PM" --collect $BASE_ARGS -t "$DURATION" -F "$FREQ" $TARGET_ARGS -o "$OUTDIR" "$@"
RC=$?
trap - INT TERM

# 新的结果目录 = 采集前不存在的目录
RUN=""
for r in $(list_runs); do
    echo "$BEFORE" | grep -qx "$r" && continue
    [ -d "$OUTDIR/$r" ] && RUN="$r"
done
[ -n "$RUN" ] || die "采集失败（rc=$RC），没有生成结果目录"
RUNDIR="$OUTDIR/$RUN"
[ "$RC" = "0" ] || log "警告: 采集返回 rc=$RC，仍然打包已有数据"

# ---------------------------------------------------------------------------
# 打包
# ---------------------------------------------------------------------------
if [ "$KEEP" = "1" ]; then
    log "完成，结果目录: $RUNDIR"
    exit "$RC"
fi

# 平台（PerfMonitor 编译时的 HW_PLATFORM_NAME / E3BUILD）："E3 (short rootfs), aarch64" -> E3-short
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
log "打包 $ARC"
if nice -n "$NICE" tar -czf "$ARC.tmp" -C "$OUTDIR" "$RUN"; then
    mv -f "$ARC.tmp" "$ARC"
    rm -rf "$RUNDIR"
else
    rm -f "$ARC.tmp"
    die "打包失败，结果目录保留在 $RUNDIR"
fi

log "完成："
log "  压缩包  $ARC ($(du -k "$ARC" | awk '{print $1}') KB)"
[ -f "$OUTDIR/$NAME.report.md" ]  && log "  报告    $OUTDIR/$NAME.report.md"
[ -f "$OUTDIR/$NAME.report.txt" ] && log "  报告    $OUTDIR/$NAME.report.txt"
exit "$RC"
