#!/bin/bash
# gen_flame.sh - 在主机上为 SS / E3 开发板采集的 perf 数据生成分析报告和火焰图
#
# 本质上是对下面这条命令的封装，自动选择平台对应的符号目录：
#   make -C <perfAnalyzer目录> report DATA=<perf.data> KALLSYMS=<kallsyms> \
#        SYMFS=<符号目录> FLAMEGRAPH=<FlameGraph目录> DURATION=<秒数> OUT_DIR=<输出目录>
#
# 数据目录一般是 perf_capture.sh 拷回来的结果目录（含 perf.data、kallsyms、info.txt），
# 也可以直接给它打包的 .tar.gz。
#
# 用法示例：
#   ./gen_flame.sh /home/hejr/perfwork/ss_0412                     # 自动识别平台和采集时长
#   ./gen_flame.sh -p ss -t 120 /home/hejr/perfwork/ss_0412          # 指定平台和时长
#   ./gen_flame.sh -p e3 /home/hejr/perfwork/e3_0415                 # E3（默认 rootfs_arm64-short）
#   ./gen_flame.sh -p e3 -v full /home/hejr/perfwork/e3_0415         # E3 完整版（rootfs_arm64-full）
#   ./gen_flame.sh ApplicationServices_20261014_102001.tar.gz        # 直接处理打包文件
#   ./gen_flame.sh <perf_bottleneck 结果目录>/mem                     # 内存缺页火焰图（自动识别）

set -u

# ---------------------------------------------------------------------------
# 默认路径（按实际环境修改）
# ---------------------------------------------------------------------------
G4_DIR="/home/hejr/workspace/facsplat_sw/G4_small"     # 工程根目录
ANALYZER_DIR="/home/hejr/test/perfAnalyzer"            # perf_analyzer 源码和 Makefile 所在目录
FLAMEGRAPH="/home/hejr/FlameGraph"                     # FlameGraph 脚本目录
STRIP_TOOL="/opt/arm-buildroot-linux-gnueabihf_sdk-buildroot/bin/arm-buildroot-linux-gnueabihf-strip"
APP_PATH="/opt/ApplicationServices/ApplicationServices"  # 用于核对版本的程序（板子上的路径）

PLATFORM=""          # ss | e3，留空则自动识别
E3_VARIANT="short"   # E3 使用 rootfs_arm64-short 还是 rootfs_arm64-full
DURATION=""          # 采集秒数，留空则从 info.txt 读取
SYMFS=""             # 手动指定符号目录时覆盖自动选择
OUT_DIR=""           # 输出目录，默认 <数据目录>/report
TITLE=""             # 火焰图标题
OPEN_AFTER=0

usage() {
    cat << EOF
用法: $0 [选项] <数据目录 | perf_capture 打包的 .tar.gz>

选项：
  -p ss|e3      平台（默认自动识别：info.txt 中 armv7l 为 SS，aarch64 为 E3）
  -v short|full E3 的固件版本（默认 short，对应 rootfs_arm64-short）
  -t 秒数       采集时长，用于计算平均 CPU 占用（默认从 info.txt 读取）
  -s 目录       手动指定符号目录（覆盖按平台的自动选择）
  -o 目录       输出目录（默认 <数据目录>/report）
  -T 标题       火焰图标题（默认 "<平台> <程序名>"）
  -g 目录       工程根目录（默认 $G4_DIR）
  -a 目录       perfAnalyzer 目录（默认 $ANALYZER_DIR）
  -f 目录       FlameGraph 目录（默认 $FLAMEGRAPH）
  -O            完成后用浏览器打开火焰图
  -h            显示帮助
EOF
}

log()  { echo "[$(date '+%H:%M:%S')] $*"; }
warn() { echo "[$(date '+%H:%M:%S')] 警告: $*" >&2; }
die()  { echo "[$(date '+%H:%M:%S')] 错误: $*" >&2; exit 1; }

while getopts "p:v:t:s:o:T:g:a:f:Oh" opt; do
    case "$opt" in
        p) PLATFORM=$(echo "$OPTARG" | tr 'A-Z' 'a-z') ;;
        v) E3_VARIANT="$OPTARG" ;;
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
# 1. 准备数据目录（支持 .tar.gz）
# ---------------------------------------------------------------------------
if [ -f "$INPUT" ] && [[ "$INPUT" == *.tar.gz || "$INPUT" == *.tgz ]]; then
    extract_to="$(dirname "$(readlink -f "$INPUT")")"
    log "解压 $INPUT"
    top=$(tar -tzf "$INPUT" | head -n 1 | cut -d/ -f1)
    tar -xzf "$INPUT" -C "$extract_to" || die "解压失败"
    DATA_DIR="$extract_to/$top"
else
    DATA_DIR="$INPUT"
fi
DATA_DIR=$(readlink -f "$DATA_DIR")
[ -d "$DATA_DIR" ] || die "数据目录不存在: $DATA_DIR"

DATA="$DATA_DIR/perf.data"
KALLSYMS="$DATA_DIR/kallsyms"
INFO="$DATA_DIR/info.txt"
[ -f "$DATA" ] || die "找不到 $DATA"
[ -f "$KALLSYMS" ] || { warn "找不到 kallsyms，内核函数将显示为地址"; KALLSYMS=""; }

# ---------------------------------------------------------------------------
# 2. 识别平台和采集时长
# ---------------------------------------------------------------------------
if [ -z "$PLATFORM" ]; then
    if [ -f "$INFO" ] && grep -q "aarch64" "$INFO"; then
        PLATFORM="e3"
    elif [ -f "$INFO" ] && grep -qE "armv7|armv6" "$INFO"; then
        PLATFORM="ss"
    else
        die "无法自动识别平台（没有 info.txt 或其中没有内核架构信息），请用 -p ss 或 -p e3 指定"
    fi
    log "自动识别平台: $PLATFORM"
fi

case "$PLATFORM" in
    ss) ROOTFS_NAME="rootfs_newarm" ;;
    e3) case "$E3_VARIANT" in
            short) ROOTFS_NAME="rootfs_arm64-short" ;;
            full)  ROOTFS_NAME="rootfs_arm64-full" ;;
            *) die "-v 只能是 short 或 full" ;;
        esac ;;
    *) die "平台只能是 ss 或 e3: $PLATFORM" ;;
esac
[ -n "$SYMFS" ] || SYMFS="$G4_DIR/$ROOTFS_NAME/rootfs_partition_unstripped"
[ -d "$SYMFS" ] || die "符号目录不存在: $SYMFS"

# perf_bottleneck.sh / PerfMonitor 的 mem/ 目录：每个样本是一次缺页（一页新内存），不是 CPU 时间
# info.txt 关键字：旧版为中文（事件=、时长=、进程:、程序:），PerfMonitor 新版为英文（event=、duration=、Process:、Program:）
MEM_MODE=0
if [ -f "$INFO" ] && grep -qE "(事件|event)=page-faults" "$INFO"; then
    MEM_MODE=1
    log "内存缺页数据：火焰图宽度表示新占用内存的页数，报告中的百分比是缺页次数占比（不是 CPU）"
    [ -n "$DURATION" ] || DURATION=0
fi
if [ -z "$DURATION" ] && [ -f "$INFO" ]; then
    DURATION=$(grep -oE "(时长|duration)=[0-9]+" "$INFO" | head -n 1 | cut -d= -f2)
fi
if [ -z "$DURATION" ]; then
    warn "无法确定采集时长，报告中将不计算平均 CPU 占用（可用 -t 指定）"
    DURATION=0
fi

[ -n "$OUT_DIR" ] || OUT_DIR="$DATA_DIR/report"
mkdir -p "$OUT_DIR" || die "无法创建输出目录 $OUT_DIR"

prog=""
[ -f "$INFO" ] && prog=$(grep -E "^(进程|Process):" "$INFO" | awk '{print $2}')
[ -n "$TITLE" ] || TITLE="$(echo "$PLATFORM" | tr 'a-z' 'A-Z') ${prog:-perf}"
# flamegraph.pl 不支持中文标题（会乱码），用英文
[ "$MEM_MODE" -eq 1 ] && case "$TITLE" in *"page faults"*) ;; *) TITLE="$TITLE - page faults (where new memory is touched)" ;; esac

# ---------------------------------------------------------------------------
# 3. 核对程序版本（info.txt 记录了板子上程序的 md5）
# ---------------------------------------------------------------------------
if [ -f "$INFO" ]; then
    board_md5=$(grep "^md5:" "$INFO" | awk '{print $2}')
    board_exe=$(grep -E "^(程序|Program):" "$INFO" | awk '{print $2}')
    [ -n "$board_exe" ] && APP_PATH="$board_exe"
    app_ok=1
    if [ -n "$board_exe" ] && [ ! -f "$SYMFS$APP_PATH" ]; then
        # 例如上传了不完整的 rootfs，或指定的目录不是 rootfs 根目录
        warn "符号目录中没有 $APP_PATH，该程序的函数名将无法解析，请确认符号目录（$SYMFS）是否正确"
        app_ok=0
    elif [ -f "$SYMFS$APP_PATH" ]; then
        # SS 和 E3 的应用程序都是 32 位 ARM（armhf），不是 ARM 说明用错了 rootfs（如 rootfs_newx86）
        app_type=$(file -L "$SYMFS$APP_PATH" 2>/dev/null | sed 's/^[^:]*: //')
        if [ -n "$app_type" ] && ! echo "$app_type" | grep -qE 'ARM|aarch64'; then
            warn "符号目录中的 $APP_PATH 不是 ARM 程序（$(echo "$app_type" | cut -d, -f1-2)），可能用了其他平台的 rootfs，请确认符号目录（$SYMFS）"
            app_ok=0
        fi
    fi
    # 板子上的程序可能没有 strip（与符号目录中的文件完全相同），先直接比较原文件
    if [ -n "$board_md5" ] && [ "$app_ok" -eq 1 ] && [ -f "$SYMFS$APP_PATH" ] &&
       [ "$(md5sum "$SYMFS$APP_PATH" | awk '{print $1}')" = "$board_md5" ]; then
        log "版本核对通过：$APP_PATH 与符号目录中的文件完全相同（板子上的程序未 strip）"
    elif [ -n "$board_md5" ] && [ "$app_ok" -eq 1 ] && [ -x "$STRIP_TOOL" ] && [ -f "$SYMFS$APP_PATH" ]; then
        # 板子上一般是 strip 后的程序：把符号目录中的文件 strip 后再比较
        tmp=$(mktemp)
        if "$STRIP_TOOL" --strip-all -o "$tmp" "$SYMFS$APP_PATH" 2>/dev/null; then
            host_md5=$(md5sum "$tmp" | awk '{print $1}')
            if [ "$host_md5" = "$board_md5" ]; then
                log "版本核对通过：$APP_PATH 与符号目录是同一次编译"
            else
                warn "版本不一致！板子上 $APP_PATH 的 md5 为 $board_md5，符号目录对应的是 $host_md5"
                warn "函数名可能错位，请确认符号目录（$SYMFS）是否为该固件的编译结果"
            fi
        else
            log "无法用 $(basename "$STRIP_TOOL") 处理 $SYMFS$APP_PATH，跳过版本核对"
        fi
        rm -f "$tmp"
    fi
fi

# ---------------------------------------------------------------------------
# 4. 确保 perf_analyzer 是主机版本
# ---------------------------------------------------------------------------
[ -f "$ANALYZER_DIR/Makefile" ] || die "找不到 $ANALYZER_DIR/Makefile"
[ -x "$FLAMEGRAPH/flamegraph.pl" ] || die "找不到 $FLAMEGRAPH/flamegraph.pl"
command -v perf > /dev/null 2>&1 || die "主机上找不到 perf"

bin="$ANALYZER_DIR/build/perf_analyzer"
if [ -f "$bin" ] && ! file "$bin" | grep -qE "x86-64|x86_64|Intel 80386"; then
    warn "$bin 不是主机版本（可能是交叉编译的 ARM 版本），重新编译主机版本"
    make -C "$ANALYZER_DIR" clean > /dev/null
fi

# ---------------------------------------------------------------------------
# 5. 生成报告和火焰图
# ---------------------------------------------------------------------------
log "平台 $PLATFORM，符号目录 $SYMFS"
log "数据 $DATA，时长 ${DURATION} 秒"

# perf.data 中没有样本（例如采集期间进程没有缺页）时没有火焰图可生成，不算失败。
# 只读第一个样本的线程号，有样本时 head 读到一行就结束；为空时再确认 perf script 是正常结束而不是出错
if [ -z "$(perf script --force -i "$DATA" -F tid 2> /dev/null | head -n 1)" ] &&
   perf script --force -i "$DATA" -F tid > /dev/null 2>&1; then
    if [ "$MEM_MODE" -eq 1 ]; then
        log "采集期间没有缺页（进程没有使用新的内存页），不生成内存火焰图"
    else
        log "perf.data 中没有样本，不生成火焰图"
    fi
    exit 0
fi

make -C "$ANALYZER_DIR" report \
    DATA="$DATA" \
    KALLSYMS="$KALLSYMS" \
    SYMFS="$SYMFS" \
    FLAMEGRAPH="$FLAMEGRAPH" \
    DURATION="$DURATION" \
    TITLE="$TITLE" \
    OUT_DIR="$OUT_DIR" \
    || die "生成失败，详见 $OUT_DIR/perf_script.log"

echo
log "完成："
for f in report.md flame.svg out.folded; do
    [ -f "$OUT_DIR/$f" ] && echo "    $OUT_DIR/$f"
done

if [ "$OPEN_AFTER" -eq 1 ] && [ -f "$OUT_DIR/flame.svg" ]; then
    xdg-open "$OUT_DIR/flame.svg" > /dev/null 2>&1 &
fi
