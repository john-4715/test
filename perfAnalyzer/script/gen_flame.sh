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
#   ./gen_flame.sh <PerfMonitor 结果目录>/offcpu                      # off-CPU 火焰图：线程在哪里等、等了多久（自动识别）
#   ./gen_flame.sh -s rootfs_newarm.syms.tar.gz <数据目录>             # 用 G4 编译生成的符号表包（export_syms.sh）代替符号目录
#
# 符号目录 -s：未 strip 的 rootfs（rootfs_partition_unstripped），或 export_syms.sh 导出的符号表
# （目录或 .syms.tar.gz，每个 ELF 对应一个 <文件>.sym，只有符号没有代码，小得多）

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
E3_VARIANT_SET=0     # 1 = 用 -v 指定，不再按 info.txt 的 Platform 行选择
DURATION=""          # 采集秒数，留空则从 info.txt 读取
SYMFS=""             # 手动指定符号目录时覆盖自动选择
OUT_DIR=""           # 输出目录，默认 <数据目录>/report
TITLE=""             # 火焰图标题
OPEN_AFTER=0

usage() {
    cat << EOF
用法: $0 [选项] <数据目录 | perf_capture 打包的 .tar.gz>

选项：
  -p ss|e3      平台（默认自动识别：优先用 info.txt 的 Platform 行，没有时 armv7l 为 SS，aarch64 为 E3）
  -v short|full E3 的固件版本（默认按 info.txt 的 Platform 行，没有时为 short，对应 rootfs_arm64-short）
  -t 秒数       采集时长，用于计算平均 CPU 占用（默认从 info.txt 读取）
  -s 目录       手动指定符号目录（覆盖按平台的自动选择）
  -o 目录       输出目录（默认 <数据目录>/report）
  -T 标题       火焰图标题（默认 "<平台> <程序名>"；没有以平台名开头时自动加上）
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
# PerfMonitor 的 offcpu/ 目录不单独保存 kallsyms，用同一次采集 cpu/ 或 mem/ 中的
for k in "$KALLSYMS" "$DATA_DIR/../cpu/kallsyms" "$DATA_DIR/../mem/kallsyms"; do
    [ -f "$k" ] && { KALLSYMS=$(readlink -f "$k"); break; }
done
[ -f "$KALLSYMS" ] || { warn "找不到 kallsyms，内核函数将显示为地址"; KALLSYMS=""; }

# ---------------------------------------------------------------------------
# 2. 识别平台和采集时长
# ---------------------------------------------------------------------------
# PerfMonitor 的 info.txt 有 "Platform:   E3 (short rootfs), aarch64" 一行（编译时的平台）
PLATFORM_LINE=""
[ -f "$INFO" ] && PLATFORM_LINE=$(grep -m1 -E "^(Platform|平台):" "$INFO" | sed -E 's/^[^:]*:[[:space:]]*//')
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
        die "无法自动识别平台（没有 info.txt 或其中没有内核架构信息），请用 -p ss 或 -p e3 指定"
    fi
    log "自动识别平台: $PLATFORM"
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
            *) die "-v 只能是 short 或 full" ;;
        esac ;;
    *) die "平台只能是 ss 或 e3: $PLATFORM" ;;
esac
[ -n "$SYMFS" ] || SYMFS="$G4_DIR/$ROOTFS_NAME/rootfs_partition_unstripped"
# 符号表包（export_syms.sh 生成的 .tar.gz）：解压到临时目录，包内根目录为 rootfs_syms/
SYMS_TMP=""
if [ -f "$SYMFS" ]; then
    SYMS_TMP=$(mktemp -d)
    trap 'rm -rf "$SYMS_TMP"' EXIT
    tar -xzf "$SYMFS" -C "$SYMS_TMP" 2> /dev/null || die "无法解压符号表包: $SYMFS"
    d=$(find "$SYMS_TMP" -maxdepth 3 -name .perf-syms -printf '%h\n' | head -n 1)
    [ -n "$d" ] || die "$SYMFS 不是符号表包（找不到 .perf-syms）"
    log "符号表包 $(basename "$SYMFS")（$(grep -m1 '^created' "$d/.perf-syms" | cut -d' ' -f2-) 导出）"
    SYMFS=$d
fi
[ -d "$SYMFS" ] || die "符号目录不存在: $SYMFS"

# perf_bottleneck.sh / PerfMonitor 的 mem/ 目录：每个样本是一次缺页（一页新内存），不是 CPU 时间
# info.txt 关键字：旧版为中文（事件=、时长=、进程:、程序:），PerfMonitor 新版为英文（event=、duration=、Process:、Program:）
MEM_MODE=0
if [ -f "$INFO" ] && grep -qE "(事件|event)=page-faults" "$INFO"; then
    MEM_MODE=1
    log "内存缺页数据：火焰图宽度表示新占用内存的页数，报告中的百分比是缺页次数占比（不是 CPU）"
    [ -n "$DURATION" ] || DURATION=0
fi
# PerfMonitor 的 offcpu/ 目录：上下文切换的调用栈 + 每次切出/切回的记录，火焰图宽度是离开 CPU 的时间
OFFCPU_MODE=0
if [ "$MEM_MODE" -eq 0 ] && [ -f "$INFO" ] && grep -q "event=context-switches" "$INFO"; then
    OFFCPU_MODE=1
    log "off-CPU 数据：火焰图宽度表示线程离开 CPU 的时间（等锁、IO、事件、定时器，以及被抢占后等 CPU），不是 CPU 时间"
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
PLAT_NAME=$(echo "$PLATFORM" | tr 'a-z' 'A-Z')
[ -n "$TITLE" ] || TITLE="${prog:-perf}"
# 标题以平台名开头（-T 指定的标题没有平台名时自动加上）
case "$TITLE" in "$PLAT_NAME "*|"$PLAT_NAME") ;; *) TITLE="$PLAT_NAME $TITLE" ;; esac
# flamegraph.pl 不支持中文标题（会乱码），用英文
[ "$MEM_MODE" -eq 1 ] && case "$TITLE" in *"page faults"*) ;; *) TITLE="$TITLE - page faults (where new memory is touched)" ;; esac
[ "$OFFCPU_MODE" -eq 1 ] && case "$TITLE" in *"off-CPU"*) ;; *) TITLE="$TITLE - off-CPU time (where threads wait and for how long)" ;; esac

# ---------------------------------------------------------------------------
# 3. 核对程序版本（info.txt 记录了板子上程序的 md5）
# ---------------------------------------------------------------------------
if [ -f "$INFO" ]; then
    board_md5=$(grep "^md5:" "$INFO" | awk '{print $2}')
    board_exe=$(grep -E "^(程序|Program):" "$INFO" | awk '{print $2}')
    [ -n "$board_exe" ] && APP_PATH="$board_exe"
    app_ok=1
    # 符号表（export_syms.sh）：没有 ELF 文件，只有 <文件>.sym，其中记录了板子上（strip 后）文件的 md5
    if [ ! -f "$SYMFS$APP_PATH" ] && [ -f "$SYMFS$APP_PATH.sym" ]; then
        sym="$SYMFS$APP_PATH.sym"
        sym_md5=$(awk '$1 == "md5" {print $2; exit}' "$sym")
        sym_md5u=$(awk '$1 == "md5_unstripped" {print $2; exit}' "$sym")
        sym_machine=$(awk '$1 == "machine" {print $2; exit}' "$sym")
        if [ "$sym_machine" != 40 ] && [ "$sym_machine" != 183 ]; then
            warn "符号表中的 $APP_PATH 不是 ARM 程序（e_machine=$sym_machine），可能用了其他平台的符号表，请确认符号目录（$SYMFS）"
        elif [ -z "$board_md5" ]; then
            :
        elif [ "$sym_md5" = "$board_md5" ]; then
            log "版本核对通过：$APP_PATH 与符号表是同一次编译"
        elif [ -n "$sym_md5u" ] && [ "$sym_md5u" = "$board_md5" ]; then
            log "版本核对通过：$APP_PATH 与符号表是同一次编译（板子上的程序未 strip）"
        elif [ -z "$sym_md5" ] || [ "$sym_md5" = "-" ]; then
            log "符号表中没有记录 $APP_PATH 的 md5，跳过版本核对"
        else
            warn "版本不一致！板子上 $APP_PATH 的 md5 为 $board_md5，符号表对应的是 $sym_md5"
            warn "函数名可能错位，请确认符号表（$SYMFS）是否为该固件的编译结果"
        fi
        app_ok=0   # 后面针对 ELF 文件的检查不再执行
    elif [ -n "$board_exe" ] && [ ! -f "$SYMFS$APP_PATH" ]; then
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
# 报告中的平台说明：Platform 行（PerfMonitor），没有时用识别出的平台和 CPU 架构；再加内核版本
PLATFORM_DESC="$PLATFORM_LINE"
if [ -z "$PLATFORM_DESC" ]; then
    PLATFORM_DESC=$(echo "$PLATFORM" | tr 'a-z' 'A-Z')
    [ "$PLATFORM" = "e3" ] && PLATFORM_DESC="$PLATFORM_DESC ($E3_VARIANT rootfs)"
    arch=""
    [ -f "$INFO" ] && arch=$(grep -m1 -oE "aarch64|armv7l|armv6l|x86_64" "$INFO")
    [ -n "$arch" ] && PLATFORM_DESC="$PLATFORM_DESC, $arch"
fi
kernel_rel=""
[ -f "$INFO" ] && kernel_rel=$(grep -m1 -E "^(Kernel|内核):" "$INFO" | awk '{print $4}')
[ -n "$kernel_rel" ] && PLATFORM_DESC="$PLATFORM_DESC, kernel $kernel_rel"

log "平台 $PLATFORM（$PLATFORM_DESC），符号目录 $SYMFS"
log "数据 $DATA，时长 ${DURATION} 秒"

# perf record 没有正常结束（被 SIGKILL，例如旧版 PerfMonitor 停止 offcpu 记录时等待不够）时，
# perf.data 头部的数据长度是 0，perf script 拒绝读取（"data size field is 0"）。已写入的记录是完整的：
# 复制一份、把数据长度改成文件的剩余部分再用（原文件不动）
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
        { warn "perf.data 没有正常结束（perf record 被强制停止），已按文件大小修复头部后使用，最后一段数据可能不完整"; DATA="$OUT_DIR/perf.data.repaired"; }
fi

# perf.data 中没有样本（例如采集期间进程没有缺页）时没有火焰图可生成，不算失败。
# 只读第一个样本的线程号，有样本时 head 读到一行就结束；为空时再确认 perf script 是正常结束而不是出错
if [ -z "$(perf script --force -i "$DATA" -F tid 2> /dev/null | head -n 1)" ] &&
   perf script --force -i "$DATA" -F tid > /dev/null 2>&1; then
    if [ "$MEM_MODE" -eq 1 ]; then
        log "采集期间没有缺页（进程没有使用新的内存页），不生成内存火焰图"
    elif [ "$OFFCPU_MODE" -eq 1 ]; then
        log "采集期间没有上下文切换样本，不生成 off-CPU 火焰图"
    else
        log "perf.data 中没有样本，不生成火焰图"
    fi
    exit 0
fi

# 全量采集（raw/params 中 SYSTEM=1）且有 PerfMonitor 的 raw/watch.txt：只统计 Target Process 列表中的进程、
# 它们启动的子进程和内核线程。样本需要进程号（-F +pid），采集中启动的进程靠 FORK/COMM 记录（--show-task-events）
WATCH_EXTRA=""
WATCH_FLAGS=""
RAW_DIR="$DATA_DIR/../raw"
if grep -qx "SYSTEM=1" "$RAW_DIR/params" 2> /dev/null && [ -s "$RAW_DIR/watch.txt" ]; then
    WATCH_EXTRA="-F +pid --show-task-events"
    WATCH_FLAGS="--watch $(cd "$RAW_DIR" && pwd)/watch.txt"
    log "全量采集：只统计 Target Process 列表中的进程（raw/watch.txt）"
fi
# PerfMonitor 进程采集：perf record 开始时读取目标进程 maps 超时（record.log 中 "maps time out"）时，
# 共享库没有映射记录，库里的地址在 perf script 中是 [unknown]。用采集开始时保存的 maps.txt 补上，
# 只用于目标进程自己的线程（raw/snap_*/threads 第一列），不用到它启动的子进程上
if [ -s "$DATA_DIR/maps.txt" ] && ! grep -qx "SYSTEM=1" "$RAW_DIR/params" 2> /dev/null; then
    maps_flags="--maps $(cd "$DATA_DIR" && pwd)/maps.txt"
    tids=""
    for f in "$RAW_DIR/snap_start/threads" "$RAW_DIR/snap_end/threads"; do
        [ -s "$f" ] && tids="$tids${tids:+,}$(cd "$(dirname "$f")" && pwd)/threads"
    done
    [ -n "$tids" ] && maps_flags="$maps_flags --maps-threads $tids"
    WATCH_FLAGS="$WATCH_FLAGS $maps_flags"
    grep -q 'maps time out' "$DATA_DIR/record.log" 2> /dev/null &&
        warn "采集时 perf record 读取目标进程的 maps 超时，库函数用 maps.txt 补充解析"
fi

OFFCPU_ARGS=()
if [ "$OFFCPU_MODE" -eq 1 ]; then
    # info.txt "one call stack per N switch(es)"：等待原因表按 N 还原成全部切换的估算；
    # 同一结果目录的 raw/offcpu.txt：线程表加上全部切换的精确睡眠/被抢占时间
    AFLAGS="--offcpu"
    PERIOD=$(grep -oE "one call stack per [0-9]+ switch" "$INFO" 2> /dev/null | grep -oE "[0-9]+" | head -n 1)
    [ -n "$PERIOD" ] && AFLAGS="$AFLAGS --switch-period $PERIOD"
    TOTALS="$DATA_DIR/../raw/offcpu.txt"
    [ -f "$TOTALS" ] && AFLAGS="$AFLAGS --offcpu-totals $(cd "$(dirname "$TOTALS")" && pwd)/offcpu.txt"
    # 并发模式（info.txt 的 mode=concurrent）下 perf.data 是在统计窗口内写的：算出它占磁盘写入的比例，
    # 主要是它时 jbd2、kworker 的 IO 等待由采集工具造成，规则检测不计入（与瓶颈报告第 2、3 节一致）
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
# 内存缺页：进程 system/popen 启动的子进程（sh、cp 等）的缺页多在动态链接器加载程序时，
# 合并为“启动它的线程;child process: sh -> cp;exec cp”，报告中统计各命令的启动次数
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
    || die "生成失败，详见 $OUT_DIR/perf_script.log"

echo
log "完成："
for f in report.md flame.svg out.folded; do
    [ -f "$OUT_DIR/$f" ] && echo "    $OUT_DIR/$f"
done

if [ "$OPEN_AFTER" -eq 1 ] && [ -f "$OUT_DIR/flame.svg" ]; then
    xdg-open "$OUT_DIR/flame.svg" > /dev/null 2>&1 &
fi
