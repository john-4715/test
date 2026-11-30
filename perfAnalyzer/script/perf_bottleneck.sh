#!/bin/sh
# perf_bottleneck.sh - 在开发板上统计进程的软件瓶颈（兼容 BusyBox sh）
#
# 针对的环境：内核 4.19、perf 4.19，没有 FTRACE / SCHEDSTATS / LOCK_STAT，用户态程序 strip 过、
# 没有帧指针（用户态调用栈只有第一层可信）。因此不依赖 tracepoint、perf sched/lock/trace，
# 而是组合以下手段：
#
#   CPU 热点     perf record -e cpu-clock（内核符号板上解析；用户态地址拿到主机用 gen_flame.sh 解析）
#                perf stat 硬件计数器：IPC、cache miss、分支预测失败
#   锁竞争       perf record -e context-switches -g：按内核栈把每次让出 CPU 归类（futex、内核锁、IO…）
#                strace：glibc mutex 争用（futex WAIT 值为 2）的次数、等待时间和热点锁地址
#   IO 竞争      /proc/diskstats（await、util）、/proc/stat iowait、/proc/PID/io、线程 D 状态采样、慢 IO 系统调用
#   调度/响应    /proc/PID/task/*/schedstat（排队等待时间，需要 CONFIG_SCHED_INFO）、非自愿切换、
#                运行队列长度、latprobe 唤醒延迟（简化版 cyclictest）、UDP 接收队列和丢包（BACnet 47808）
#   内存         RSS/VmData 增长趋势、缺页、内存回收（pgscan/allocstall）、OOM、brk/mmap 调用次数
#                按线程统计新占用的内存（/proc/PID/task/*/stat 缺页计数）
#                smaps 内存分布：堆、各线程栈（用 /proc/TID/syscall 的栈指针对应线程）、匿名映射、库
#                perf record -e page-faults -g：每次缺页（第一次写入新内存页）记录线程和调用栈，
#                定位“哪个线程在哪个函数里让内存增长”（函数名在主机上用 gen_flame.sh 解析）
#
# 结果目录 <输出目录>/<进程名>_bn_<日期时间>/：
#   bottleneck_report.md  汇总报告（Markdown：各项指标 + 【注意】提示 + 结论）
#   cpu/          CPU 热点原始数据（perf.data、kallsyms、info.txt），可拷到主机：
#                 ./gen_flame.sh <结果目录>/cpu 生成带函数名的火焰图
#   mem/          内存缺页原始数据（同上），./gen_flame.sh <结果目录>/mem 生成内存火焰图
#   raw/          各阶段原始数据
#
# 用法示例：
#   ./perf_bottleneck.sh                         # ApplicationServices，每段 30 秒
#   ./perf_bottleneck.sh -P 457 -t 60            # 指定 PID，每段 60 秒
#   ./perf_bottleneck.sh -s 0                    # 不用 strace（strace 会明显拖慢被测进程）
#   ./perf_bottleneck.sh -x cpu,cs               # 跳过 CPU 热点和上下文切换两段
#   ./perf_bottleneck.sh -x mem                  # 跳过内存缺页调用栈采集
#   ./perf_bottleneck.sh -c -s 0                 # 所有阶段同时采集 30 秒（不用 strace）
#   LATPROBE=/data/latprobe ./perf_bottleneck.sh # 指定 latprobe 路径

set -u

# ---------------------------------------------------------------------------
# 默认参数
# ---------------------------------------------------------------------------
PROC="ApplicationServices"   # 进程名
PID=""                       # 直接指定 PID（优先于进程名）
DURATION=30                  # 每段采集秒数
FREQ=999                     # CPU 热点采样频率
STRACE_SEC=10                # strace 时长，0 表示不用 strace
SLOW_MS=20                   # 慢系统调用阈值（毫秒）
LAT_PRIO=80                  # latprobe 实时线程的 SCHED_FIFO 优先级
OUTDIR="/data/perfwork"      # 输出目录
SKIP=""                      # 跳过的阶段：stat,cpu,cs,mem,strace,lat
REGEN=""                     # 只用已有结果目录重新生成报告
REPORT_NAME="bottleneck_report.md"   # 报告文件名
CONCURRENT=0                 # 1 = 所有阶段同时采集
PERF="${PERF:-perf}"
STRACE="${STRACE:-strace}"
LATPROBE="${LATPROBE:-}"

usage() {
    cat << EOF
用法: $0 [选项]

选项：
  -p 进程名     被测进程（默认 $PROC）
  -P PID        直接指定进程号（优先于 -p）
  -t 秒数       每段采集时长（默认 $DURATION）。共 4 段 + strace，总时长约 4×t + strace 秒数
  -F 频率       CPU 热点采样频率 Hz（默认 $FREQ）
  -s 秒数       strace 时长（默认 $STRACE_SEC，0 = 不用 strace）
  -S 毫秒       慢系统调用阈值（默认 $SLOW_MS）
  -r 优先级     latprobe 实时线程优先级（默认 $LAT_PRIO）
  -o 目录       输出目录（默认 $OUTDIR）
  -x 列表       跳过的阶段，逗号分隔：stat,cpu,cs,mem,strace,lat（mem = 内存缺页调用栈）
  -c            所有阶段同时采集（总时长约 t 秒；默认依次采集，约 4×t + strace 秒）
  -R 结果目录   不采集，用已有结果目录的原始数据重新生成 bottleneck_report.md（可在主机上运行）
  -h            显示帮助
环境变量: PERF / STRACE / LATPROBE = 对应命令路径（latprobe 默认在 PATH 和脚本所在目录查找）
EOF
}

log()  { echo "[$(date '+%H:%M:%S')] $*"; }
warn() { echo "[$(date '+%H:%M:%S')] 警告: $*" >&2; }
die()  { echo "[$(date '+%H:%M:%S')] 错误: $*" >&2; exit 1; }
is_uint() { case "$1" in ''|*[!0-9]*) return 1 ;; *) return 0 ;; esac; }
skipped() { case ",$SKIP," in *",$1,"*) return 0 ;; *) return 1 ;; esac; }

while getopts "p:P:t:F:s:S:r:o:x:R:ch" opt; do
    case "$opt" in
        p) PROC="$OPTARG" ;;
        P) PID="$OPTARG" ;;
        t) DURATION="$OPTARG" ;;
        F) FREQ="$OPTARG" ;;
        s) STRACE_SEC="$OPTARG" ;;
        S) SLOW_MS="$OPTARG" ;;
        r) LAT_PRIO="$OPTARG" ;;
        o) OUTDIR="$OPTARG" ;;
        x) SKIP="$OPTARG" ;;
        R) REGEN="$OPTARG" ;;
        c) CONCURRENT=1 ;;
        h) usage; exit 0 ;;
        *) usage; exit 1 ;;
    esac
done
shift $((OPTIND - 1))
[ $# -eq 0 ] || { echo "多余的参数: $*" >&2; usage; exit 1; }

for v in DURATION FREQ STRACE_SEC SLOW_MS LAT_PRIO; do
    eval "val=\$$v"
    is_uint "$val" || die "$v 必须是非负整数: $val"
done
[ "$DURATION" -gt 0 ] || die "采集时长必须大于 0"

if [ -n "$REGEN" ]; then
    DIR=${REGEN%/}; RAW="$DIR/raw"
    [ -f "$RAW/params" ] || die "$RAW/params 不存在，不是 perf_bottleneck.sh 的结果目录"
    . "$RAW/params"
    PAGE_KB=${PAGE_KB:-4}
else
# ---------------------------------------------------------------------------
# 环境检查
# ---------------------------------------------------------------------------
[ "$(id -u)" -eq 0 ] || die "请用 root 运行"

if [ -n "$PID" ]; then
    is_uint "$PID" || die "PID 必须是数字: $PID"
    [ -d "/proc/$PID" ] || die "进程 $PID 不存在"
    PROC=$(cat "/proc/$PID/comm" 2>/dev/null)
else
    pids=$(pidof "$PROC" 2>/dev/null)
    [ -n "$pids" ] || die "找不到进程 $PROC（可用 -P 指定 PID）"
    PID=$(echo "$pids" | awk '{print $1}')
    [ "$(echo "$pids" | wc -w)" -gt 1 ] && warn "有多个 $PROC 进程（$pids），只分析 $PID"
fi

HAVE_PERF=0; command -v "$PERF" > /dev/null 2>&1 && HAVE_PERF=1
HAVE_STRACE=0; command -v "$STRACE" > /dev/null 2>&1 && HAVE_STRACE=1
if [ -z "$LATPROBE" ]; then
    if command -v latprobe > /dev/null 2>&1; then
        LATPROBE=latprobe
    elif [ -x "$(dirname "$0")/latprobe" ]; then
        LATPROBE="$(dirname "$0")/latprobe"
    fi
fi
HAVE_LAT=0; [ -n "$LATPROBE" ] && command -v "$LATPROBE" > /dev/null 2>&1 && HAVE_LAT=1

[ "$HAVE_PERF" -eq 1 ] || warn "找不到 perf，跳过 perf 相关阶段"
[ "$HAVE_STRACE" -eq 1 ] || { [ "$STRACE_SEC" -gt 0 ] && warn "找不到 strace，跳过锁地址和慢系统调用分析"; }
[ "$HAVE_LAT" -eq 1 ] || warn "找不到 latprobe，跳过唤醒延迟测量（编译方法见 latprobe.c 开头）"

NCPU=$(grep -c '^processor' /proc/cpuinfo)
[ "$NCPU" -gt 0 ] 2>/dev/null || NCPU=1
HZ=$(getconf CLK_TCK 2>/dev/null)
is_uint "$HZ" || HZ=100
PAGE_KB=$(( $(getconf PAGESIZE 2>/dev/null || echo 4096) / 1024 ))
[ "$PAGE_KB" -gt 0 ] 2>/dev/null || PAGE_KB=4

STAMP=$(date '+%Y%m%d_%H%M%S')
DIR="$OUTDIR/${PROC}_bn_${STAMP}"
RAW="$DIR/raw"
mkdir -p "$RAW" "$DIR/cpu" "$DIR/mem" || die "无法创建 $DIR"

# 内核参数：放开 perf 和 kallsyms 限制，退出时恢复
PARANOID_FILE=/proc/sys/kernel/perf_event_paranoid
KPTR_FILE=/proc/sys/kernel/kptr_restrict
OLD_PARANOID=$(cat "$PARANOID_FILE" 2>/dev/null)
OLD_KPTR=$(cat "$KPTR_FILE" 2>/dev/null)
BG_PIDS=""
on_exit() {
    for p in $BG_PIDS; do kill -TERM "$p" 2>/dev/null; done
    [ -n "$BG_PIDS" ] && wait 2>/dev/null
    [ -n "$OLD_PARANOID" ] && { echo "$OLD_PARANOID" > "$PARANOID_FILE"; } 2>/dev/null
    [ -n "$OLD_KPTR" ] && { echo "$OLD_KPTR" > "$KPTR_FILE"; } 2>/dev/null
}
trap on_exit EXIT
trap 'warn "收到中断，停止采集"; exit 130' INT TERM
{ echo -1 > "$PARANOID_FILE"; } 2>/dev/null
{ echo 0 > "$KPTR_FILE"; } 2>/dev/null

alive() { [ -d "/proc/$PID" ]; }

{
    echo "开始时间: $(date '+%Y-%m-%d %H:%M:%S')"
    echo "主机名:   $(hostname 2>/dev/null)"
    echo "内核:     $(uname -a)"
    echo "perf:     $([ "$HAVE_PERF" -eq 1 ] && $PERF --version 2>&1 | head -n 1 || echo 无)"
    echo "进程:     $PROC pid=$PID"
    exe=$(readlink "/proc/$PID/exe" 2>/dev/null)
    echo "程序:     $exe"
    [ -n "$exe" ] && echo "md5:      $(md5sum "$exe" 2>/dev/null | awk '{print $1}')"
    echo "CPU 数:   $NCPU，HZ=$HZ"
    echo "参数:     每段时长=${DURATION}s 采样频率=${FREQ}Hz strace=${STRACE_SEC}s 慢调用阈值=${SLOW_MS}ms 跳过=${SKIP:-无} 模式=$([ "$CONCURRENT" -eq 1 ] && echo 同时采集 || echo 依次采集)"
    echo "schedstat: $([ -r "/proc/$PID/schedstat" ] && echo 可用 || echo 不可用)"
} > "$DIR/info.txt"
cp "/proc/$PID/maps" "$RAW/maps.txt" 2>/dev/null
# 生成报告需要的参数（-R 重新生成报告时读取）
cat > "$RAW/params" << EOF
PID=$PID
PROC='$PROC'
NCPU=$NCPU
HZ=$HZ
PAGE_KB=$PAGE_KB
DURATION=$DURATION
STRACE_SEC=$STRACE_SEC
SLOW_MS=$SLOW_MS
EOF

# ---------------------------------------------------------------------------
# /proc 快照：线程、进程 IO、CPU、磁盘、内存、UDP 套接字
# ---------------------------------------------------------------------------
# 线程行：tid 线程名 状态 utime stime 自愿切换 非自愿切换 运行ns 等待ns 时间片数 次缺页 主缺页
threads_snapshot() {
    for t in /proc/"$PID"/task/*; do
        tid=${t##*/}
        comm=$(tr ' ' '_' < "$t/comm" 2>/dev/null) || continue
        st=$(cat "$t/stat" 2>/dev/null) || continue
        st=${st##*) }
        # shellcheck disable=SC2086
        set -- $st
        state=$1; minflt=$8; majflt=${10}; utime=${12}; stime=${13}
        cs=$(awk '/^voluntary_ctxt_switches/ {v=$2} /^nonvoluntary_ctxt_switches/ {n=$2} END {print v+0, n+0}' "$t/status" 2>/dev/null)
        sched=$(cat "$t/schedstat" 2>/dev/null) || sched="- - -"
        echo "$tid $comm $state $utime $stime $cs $sched $minflt $majflt"
    done
}

# 进程的 UDP 套接字：本地端口 本地IP 发送队列 接收队列 丢包数
# （同一端口可能绑定在多个网卡上，例如 BACnet 的 eth0/eth1 各一个 47808，用本地 IP 区分）
udp_snapshot() {
    inodes=$(ls -l /proc/"$PID"/fd 2>/dev/null | sed -n 's/.*socket:\[\([0-9]*\)\].*/\1/p' | tr '\n' ' ')
    [ -n "$inodes" ] || return 0
    cat /proc/net/udp /proc/net/udp6 2>/dev/null | awk -v inodes=" $inodes " '
        NR > 1 && $1 ~ /:$/ {
            if (index(inodes, " " $10 " ") == 0) next
            n = split($2, a, ":"); port = a[n]
            split($5, q, ":")
            printf "%d %s %d %d %s\n", hex(port), ip(a[1]), hex(q[1]), hex(q[2]), $NF
        }
        function hex(s,   i, c, v) {
            v = 0
            for (i = 1; i <= length(s); i++) {
                c = index("0123456789abcdef", tolower(substr(s, i, 1))) - 1
                v = v * 16 + c
            }
            return v
        }
        # /proc/net/udp 中的 IPv4 地址是小端序十六进制，如 0100007F = 127.0.0.1
        function ip4(s) { return hex(substr(s, 7, 2)) "." hex(substr(s, 5, 2)) "." hex(substr(s, 3, 2)) "." hex(substr(s, 1, 2)) }
        function ip(s) {
            if (length(s) == 8) return ip4(s)
            if (s ~ /^0+$/) return "::"
            if (substr(s, 1, 16) ~ /^0+$/ && toupper(substr(s, 17, 8)) == "FFFF0000") return ip4(substr(s, 25, 8))
            return "ipv6"
        }'
}

snapshot() {
    d="$RAW/snap_$1"
    mkdir -p "$d"
    date +%s > "$d/time"
    threads_snapshot > "$d/threads"
    cat "/proc/$PID/io" > "$d/pio" 2>/dev/null
    cat "/proc/$PID/status" > "$d/pstatus" 2>/dev/null
    cat "/proc/$PID/smaps_rollup" > "$d/smaps_rollup" 2>/dev/null
    cat "/proc/$PID/smaps" > "$d/smaps" 2>/dev/null
    # 线程的用户态栈指针（/proc/TID/syscall 倒数第二列，线程在系统调用中时才有），用来找出各线程的栈
    awk '{ split(FILENAME, p, "/"); if (NF >= 3) print p[5], $(NF - 1) }' /proc/"$PID"/task/*/syscall > "$d/thread_sp" 2>/dev/null
    cat /proc/stat > "$d/stat"
    cat /proc/diskstats > "$d/diskstats" 2>/dev/null
    cat /proc/vmstat > "$d/vmstat" 2>/dev/null
    cat /proc/meminfo > "$d/meminfo"
    cat /proc/loadavg > "$d/loadavg"
    cat /proc/net/snmp > "$d/snmp" 2>/dev/null
    udp_snapshot > "$d/udp"
}

# 每秒采样：线程状态（R/S/D）、RSS、可用内存、运行队列和阻塞进程数
# 每秒只启动一次 awk 读取全部文件，尽量减少采样本身的开销（单核板子上 fork 很贵）
sample_loop() {
    i=0
    while [ "$i" -lt "$DURATION" ] && alive; do
        awk -v ts="$i" '
            FILENAME ~ /\/task\/[0-9]+\/stat$/ {
                s = $0; sub(/.*\) /, "", s); split(FILENAME, p, "/")
                print "S", ts, p[5], substr(s, 1, 1); next
            }
            FILENAME ~ /\/status$/ && /^VmRSS:/ { rss = $2 }
            FILENAME == "/proc/meminfo" && /^MemAvailable:/ { av = $2 }
            FILENAME == "/proc/stat" && /^procs_running/ { r = $2 - 1; if (r < 0) r = 0 }   # 扣除 awk 自己
            FILENAME == "/proc/stat" && /^procs_blocked/ { b = $2 }
            END { print "M", ts, rss + 0, av + 0, r + 0, b + 0 }
        ' /proc/"$PID"/task/*/stat "/proc/$PID/status" /proc/meminfo /proc/stat 2>/dev/null
        sleep 1
        i=$((i + 1))
    done
}

# ---------------------------------------------------------------------------
# 各阶段：start_* 在后台启动采集（不等待），post_* 在采集结束后整理数据
# ---------------------------------------------------------------------------
want_stat()   { [ "$HAVE_PERF" -eq 1 ] && ! skipped stat; }
want_lat()    { [ "$HAVE_LAT" -eq 1 ] && ! skipped lat; }
want_cpu()    { [ "$HAVE_PERF" -eq 1 ] && ! skipped cpu; }
want_cs()     { [ "$HAVE_PERF" -eq 1 ] && ! skipped cs; }
want_mem()    { [ "$HAVE_PERF" -eq 1 ] && ! skipped mem; }
want_strace() { [ "$HAVE_STRACE" -eq 1 ] && [ "$STRACE_SEC" -gt 0 ] && ! skipped strace; }

# 阶段 A 的后台部分：perf stat 计数 + latprobe 唤醒延迟（/proc 采样由 sample_loop 在前台进行）
start_stat_lat() {
    if want_stat; then
        "$PERF" stat -x, --per-thread -p "$PID" -o "$RAW/stat_sw.csv" \
            -e task-clock,context-switches,cpu-migrations,page-faults,major-faults,minor-faults \
            -- sleep "$DURATION" > /dev/null 2>"$RAW/stat_sw.log" &
        BG_PIDS="$BG_PIDS $!"
        "$PERF" stat -x, --per-thread -p "$PID" -o "$RAW/stat_hw.csv" \
            -e cycles,instructions,cache-references,cache-misses,branches,branch-misses,stalled-cycles-frontend \
            -- sleep "$DURATION" > /dev/null 2>"$RAW/stat_hw.log" &
        BG_PIDS="$BG_PIDS $!"
    fi
    if want_lat; then
        "$LATPROBE" -q -d "$DURATION" -p 0 > "$RAW/lat_other.txt" 2>&1 &
        BG_PIDS="$BG_PIDS $!"
        "$LATPROBE" -q -d "$DURATION" -p "$LAT_PRIO" > "$RAW/lat_fifo.txt" 2>&1 &
        BG_PIDS="$BG_PIDS $!"
    fi
}

# 阶段 B：CPU 热点
start_cpu() {
    {
        grep -E '^(开始时间|主机名|内核|perf|进程|程序|md5):' "$DIR/info.txt"
        echo "参数:     时长=${DURATION}s 频率=${FREQ}Hz 事件=cpu-clock"
    } > "$DIR/cpu/info.txt"
    cp "/proc/$PID/maps" "$DIR/cpu/maps.txt" 2>/dev/null
    "$PERF" record -e cpu-clock -F "$FREQ" --call-graph fp -p "$PID" -o "$DIR/cpu/perf.data" \
        -- sleep "$DURATION" > "$DIR/cpu/record.log" 2>&1 &
    BG_PIDS="$BG_PIDS $!"
}
post_cpu() {
    cat /proc/kallsyms > "$DIR/cpu/kallsyms" 2>/dev/null
    if [ -s "$DIR/cpu/perf.data" ]; then
        "$PERF" report -i "$DIR/cpu/perf.data" --stdio --no-children -g none --sort comm \
            2>/dev/null | grep -v '^#' | grep -v '^$' > "$RAW/cpu_by_thread.txt"
        "$PERF" report -i "$DIR/cpu/perf.data" --stdio --no-children -g none --sort dso,sym \
            --percent-limit 0.5 2>/dev/null | grep -v '^#' | grep -v '^$' > "$RAW/cpu_by_sym.txt"
    else
        warn "CPU 热点采集失败，详见 $DIR/cpu/record.log"
    fi
}

# 阶段 C：上下文切换调用栈（每次让出 CPU 都记录，按内核栈归类）
start_cs() {
    "$PERF" record -e context-switches -c 1 -g -p "$PID" -o "$RAW/cs.data" \
        -- sleep "$DURATION" > "$RAW/cs_record.log" 2>&1 &
    BG_PIDS="$BG_PIDS $!"
}
post_cs() {
    if [ -s "$RAW/cs.data" ]; then
        "$PERF" script -i "$RAW/cs.data" 2>/dev/null > "$RAW/cs_script.txt"
    else
        warn "上下文切换采集失败，详见 $RAW/cs_record.log"
    fi
}

# 阶段 D：内存缺页调用栈。每次缺页（第一次写入一页新内存）记录一个样本，-c 1 不抽样，样本数 = 缺页数
start_mem() {
    {
        grep -E '^(开始时间|主机名|内核|perf|进程|程序|md5):' "$DIR/info.txt"
        echo "参数:     事件=page-faults 每次缺页记录一次（${PAGE_KB} KB/页），采集 ${DURATION}s"
    } > "$DIR/mem/info.txt"
    cp "/proc/$PID/maps" "$DIR/mem/maps.txt" 2>/dev/null
    "$PERF" record -e page-faults -c 1 --call-graph fp -p "$PID" -o "$DIR/mem/perf.data" \
        -- sleep "$DURATION" > "$DIR/mem/record.log" 2>&1 &
    BG_PIDS="$BG_PIDS $!"
}
post_mem() {
    cat /proc/kallsyms > "$DIR/mem/kallsyms" 2>/dev/null
    if [ -s "$DIR/mem/perf.data" ]; then
        "$PERF" report -i "$DIR/mem/perf.data" --stdio --no-children -g none --sort comm \
            2>/dev/null | grep -v '^$' > "$RAW/mem_by_thread.txt"
        "$PERF" report -i "$DIR/mem/perf.data" --stdio --no-children -g none --sort comm,dso,sym \
            --percent-limit 1 2>/dev/null | grep -v '^#' | grep -v '^$' > "$RAW/mem_by_sym.txt"
    else
        warn "内存缺页采集失败，详见 $DIR/mem/record.log"
    fi
}

# 阶段 E：strace（mutex 争用、慢系统调用），到时由后台子进程发 SIGTERM 结束（后台命令的 SIGINT 可能被 shell 忽略）
start_strace() {
    pargs=""
    for t in /proc/"$PID"/task/*; do pargs="$pargs -p ${t##*/}"; done
    # shellcheck disable=SC2086
    "$STRACE" -f -T -tt -o "$RAW/strace.txt" $pargs 2> "$RAW/strace.log" &
    spid=$!
    BG_PIDS="$BG_PIDS $spid"
    ( sleep "$STRACE_SEC"; kill -TERM "$spid" 2>/dev/null ) &
    BG_PIDS="$BG_PIDS $!"
}

log "进程 $PROC (pid $PID)，$(ls /proc/"$PID"/task | wc -l) 个线程，CPU $NCPU 个；结果目录 $DIR"

if [ "$CONCURRENT" -eq 1 ]; then
    # 同时模式：所有阶段在同一个时间窗口内采集
    items="/proc 采样"
    want_stat && items="$items、perf stat"
    want_lat && items="$items、latprobe"
    want_cpu && items="$items、CPU 热点"
    want_cs && items="$items、上下文切换"
    want_mem && items="$items、内存缺页"
    want_strace && items="$items、strace ${STRACE_SEC} 秒"
    log "同时采集 ${DURATION} 秒：$items"
    want_strace && warn "strace 期间被测进程会明显变慢，同时段的 CPU 热点、切换次数和唤醒延迟都会受影响"
    snapshot start
    start_stat_lat
    want_cpu && start_cpu
    want_cs && start_cs
    want_mem && start_mem
    want_strace && start_strace
    sample_loop > "$RAW/samples.txt"
    wait; BG_PIDS=""
    snapshot end
    alive || die "进程 $PID 在采集过程中退出了"
    want_cpu && post_cpu
    want_cs && post_cs
    want_mem && post_mem
else
    # 依次模式（默认）：开销大的阶段单独运行，互不干扰
    log "阶段 A：/proc 采样、perf stat 计数、latprobe 唤醒延迟，${DURATION} 秒"
    snapshot start
    start_stat_lat
    sample_loop > "$RAW/samples.txt"
    wait; BG_PIDS=""
    snapshot end
    alive || die "进程 $PID 在采集过程中退出了"
    if want_cpu; then
        log "阶段 B：CPU 热点采样 ${FREQ} Hz，${DURATION} 秒"
        start_cpu; wait; BG_PIDS=""; post_cpu
    fi
    if want_cs; then
        log "阶段 C：上下文切换调用栈，${DURATION} 秒"
        start_cs; wait; BG_PIDS=""; post_cs
    fi
    if want_mem; then
        log "阶段 D：内存缺页调用栈，${DURATION} 秒"
        start_mem; wait; BG_PIDS=""; post_mem
    fi
    if want_strace; then
        log "阶段 E：strace ${STRACE_SEC} 秒（期间被测进程会明显变慢）"
        start_strace; wait; BG_PIDS=""
    fi
fi

fi  # 采集结束

log "生成报告"

# ===========================================================================
# 报告
# ===========================================================================
S="$RAW/snap_start"; E="$RAW/snap_end"
T0=$(cat "$S/time"); T1=$(cat "$E/time")
SPAN=$((T1 - T0)); [ "$SPAN" -gt 0 ] || SPAN=1
FLAGS="$RAW/flags.txt"; : > "$FLAGS"
flag() { echo "$*" >> "$FLAGS"; echo "  【注意】$*"; }

# 线程名表：tid -> 名称
awk '{print $1, $2}' "$S/threads" "$E/threads" | sort -u -k1,1 > "$RAW/tidnames"

# Markdown 输出：每节一个二级标题，正文放在代码块里以保持列对齐
IN_BLOCK=0
close_block() { if [ "$IN_BLOCK" -eq 1 ]; then echo '```'; IN_BLOCK=0; fi; }
section() { close_block; echo; echo "## $*"; echo; echo '```text'; IN_BLOCK=1; }

# 把 awk 输出中以 "FLAG " 开头的行转成提示
emit() { while IFS= read -r line; do case "$line" in "FLAG "*) flag "${line#FLAG }" ;; *) echo "$line" ;; esac; done; }

report() {
PCPU=$(awk -v hz="$HZ" -v span="$SPAN" 'FNR == 1 { f++ } f == 1 { u0[$1] = $4 + $5; next } ($1 in u0) { t += $4 + $5 - u0[$1] } END { printf "%.1f", t / hz / span * 100 }' "$S/threads" "$E/threads")
echo "# 进程软件瓶颈分析报告"
echo
echo '```text'
IN_BLOCK=1
cat "$DIR/info.txt"
echo "/proc 统计区间: ${SPAN} 秒"

# ---------------------------------------------------------------------------
section "一、CPU 占用与热点"
awk -v hz="$HZ" -v span="$SPAN" -v ncpu="$NCPU" '
    FNR == 1 { f++ }
    f == 1 { u0[$1] = $4 + $5; next }
    f == 2 && ($1 in u0) {
        d = ($4 + $5 - u0[$1]) / hz / span * 100
        tot += d; name[$1] = $2; pct[$1] = d
    }
    END {
        printf "进程 CPU 占用: %.1f%%（单核为 100%%，共 %d 核，占整机 %.1f%%）\n", tot, ncpu, tot / ncpu
        print "线程 CPU 占用（前 10）:"
        for (t in pct) printf "%s %s %.1f\n", t, name[t], pct[t] | "sort -k3,3nr | head -n 10 | awk '\''{printf \"  %-8s %-18s %6.1f%%\\n\", $1, $2, $3}'\''"
        close("sort -k3,3nr | head -n 10 | awk '\''{printf \"  %-8s %-18s %6.1f%%\\n\", $1, $2, $3}'\''")
        for (t in pct) if (pct[t] >= 80) print "FLAG 线程 " name[t] "(" t ") CPU 占用 " sprintf("%.0f", pct[t]) "%，接近占满一个核，检查是否有忙等/死循环或计算过重"
        if (tot / ncpu >= 70) print "FLAG 进程占整机 CPU " sprintf("%.0f", tot / ncpu) "%，CPU 资源紧张，其他线程的调度延迟会变大"
    }' "$S/threads" "$E/threads" | emit

awk '/^cpu / {print $2+$3, $4, $5, $6, $7+$8, $9}' "$S/stat" "$E/stat" | awk -v pcpu="$PCPU" -v ncpu="$NCPU" '
    NR == 1 { for (i = 1; i <= 6; i++) a[i] = $i; next }
    { t = 0; for (i = 1; i <= 6; i++) { d[i] = $i - a[i]; t += d[i] } if (t <= 0) t = 1
      printf "整机 CPU: 用户 %.1f%%  系统 %.1f%%  空闲 %.1f%%  IO 等待 %.1f%%  中断 %.1f%%\n", d[1]*100/t, d[2]*100/t, d[3]*100/t, d[4]*100/t, d[5]*100/t
      if (d[5] * 100 / t >= 15) print "FLAG 中断/软中断占 CPU " sprintf("%.0f", d[5]*100/t) "%，检查网络包量或中断风暴"
      other = (d[1] + d[2]) * 100 / t - pcpu / ncpu
      if (other > 30) print "FLAG 被测进程之外的进程或内核占用整机 CPU 约 " sprintf("%.0f", other) "%，用 top 或 perf_capture.sh -a 查明来源" }' | emit

if [ -s "$RAW/cpu_by_sym.txt" ]; then
    echo
    echo "CPU 热点（perf record，按库/函数，≥0.5%）:"
    head -n 25 "$RAW/cpu_by_sym.txt" | sed 's/^/  /'
    echo "  （用户态程序已 strip，只显示地址；把 $DIR/cpu 拷到主机执行 gen_flame.sh 可解析函数名并生成火焰图）"
fi

if [ -s "$RAW/stat_hw.csv" ]; then
    echo
    echo "硬件计数器（perf stat，按线程）:"
    awk -F, -v pcpu="$PCPU" '
        NF >= 4 && $1 !~ /^#/ {
            th = $1; ev = $4; v = $2
            if (v ~ /^</) { ns[ev] = 1; next }
            val[th, ev] = v; tot[ev] += v; ths[th] = 1
        }
        END {
            for (e in ns) if (!(e in tot)) printf "  %s 不支持或未计数\n", e
            c = tot["cycles"]; i = tot["instructions"]
            if (c > 0) {
                printf "  进程合计: IPC %.2f", i / c
                if (tot["cache-references"] > 0) printf "，cache miss 率 %.1f%%", tot["cache-misses"] * 100 / tot["cache-references"]
                if (tot["branches"] > 0) printf "，分支预测失败率 %.1f%%", tot["branch-misses"] * 100 / tot["branches"]
                if (tot["stalled-cycles-frontend"] > 0) printf "，前端停顿 %.1f%%", tot["stalled-cycles-frontend"] * 100 / c
                printf "\n"
                for (t in ths) if (val[t, "cycles"] > 0)
                    printf "%s %.0f %.2f %.1f\n", t, val[t, "cycles"], val[t, "instructions"] / val[t, "cycles"], (val[t, "cache-references"] > 0 ? val[t, "cache-misses"] * 100 / val[t, "cache-references"] : -1) | "sort -k2,2nr | head -n 8 | awk '\''{printf \"    %-24s cycles %-12s IPC %-5s cache miss %s%%\\n\", $1, $2, $3, $4}'\''"
                close("sort -k2,2nr | head -n 8 | awk '\''{printf \"    %-24s cycles %-12s IPC %-5s cache miss %s%%\\n\", $1, $2, $3, $4}'\''")
                if (pcpu < 20) { print "  （进程 CPU 占用仅 " pcpu "%，多为短暂唤醒后又睡眠，缓存和分支预测器处于冷状态，IPC 偏低、预测失败率偏高属正常现象，不作为问题提示）"; exit }
                if (i / c < 0.5) print "FLAG IPC 仅 " sprintf("%.2f", i / c) "，大量周期在等内存，热点代码可能存在随机访存、缓存不友好的数据结构"
                if (tot["cache-references"] > 0 && tot["cache-misses"] * 100 / tot["cache-references"] > 10) print "FLAG cache miss 率 " sprintf("%.0f", tot["cache-misses"] * 100 / tot["cache-references"]) "% 偏高"
                if (tot["branches"] > 0 && tot["branch-misses"] * 100 / tot["branches"] > 5) print "FLAG 分支预测失败率 " sprintf("%.1f", tot["branch-misses"] * 100 / tot["branches"]) "% 偏高"
            }
        }' "$RAW/stat_hw.csv" | emit
fi

# ---------------------------------------------------------------------------
section "二、让出 CPU 的原因（锁竞争 / IO / 等待事件 / 被抢占）"
: > "$RAW/select_wakeups"   # 各线程 select/poll 唤醒次数，第四节与 UDP 收包数对比
if [ -s "$RAW/cs_script.txt" ]; then
    awk -v span="$DURATION" -v tidnames="$RAW/tidnames" -v selfile="$RAW/select_wakeups" '
        BEGIN { while ((getline l < tidnames) > 0) { split(l, a, " "); tname[a[1]] = a[2] } }
        function flush(   cat) {
            if (tid == "") return
            cat = classify()
            n[cat]++; total++
            nt[cat, tid]++; tt[tid]++
            if (uleaf != "") nl[cat, uleaf]++
            tid = ""; kst = ""; uleaf = ""
        }
        function classify() {
            if (kst ~ / (preempt_schedule|preempt_schedule_irq|_cond_resched|do_work_pending|slow_work_pending|__irq_usr|__irq_svc)/) return "11 被抢占（时间片用完或更高优先级线程唤醒）"
            if (kst ~ / (futex_wait|futex_wait_queue_me|do_futex|futex_lock_pi)/) return "1 futex 等待（pthread 锁/条件变量/信号量）"
            if (kst ~ / (__mutex_lock|mutex_lock|rwsem_down|down_read|down_write|__down|rt_mutex)/) return "2 内核锁等待（mutex/rwsem/semaphore）"
            if (kst ~ / (do_page_fault|handle_mm_fault|filemap_fault|do_DataAbort|do_PrefetchAbort)/) return "3 缺页"
            if (kst ~ / (io_schedule|wait_on_page_bit|__lock_page|blk_|submit_bio|bit_wait_io|jbd2|ubifs|jffs2|mmc_|nfs_|do_sync|fsync|wait_on_buffer)/) return "4 磁盘/文件 IO 等待"
            if (kst ~ / (sk_wait_data|skb_recv|__skb_wait|wait_for_more_packets|sock_|inet_|tcp_|udp_|unix_|wait_woken|sk_stream_wait)/) return "6 socket 收发等待"
            if (kst ~ / (do_select|core_sys_select|do_sys_poll|ep_poll|poll_schedule)/) return "5 select/poll/epoll 等待事件"
            if (kst ~ / (pipe_wait|pipe_read|pipe_write)/) return "7 管道等待"
            if (kst ~ / (wq_sleep|mqueue|mq_timed)/) return "8 POSIX 消息队列等待"
            if (kst ~ / (do_nanosleep|hrtimer_nanosleep|msleep|usleep)/) return "9 主动睡眠（sleep/nanosleep）"
            if (kst ~ / (do_wait|sigsuspend|sys_pause|sigtimedwait|do_sigtimedwait)/) return "10 等待信号/子进程"
            return "12 其他: " firstk
        }
        /^[^ \t]/ {
            flush()
            for (i = 1; i <= NF; i++) if ($i ~ /^[0-9]+(\/[0-9]+)?$/) { t = $i; sub(/.*\//, "", t); tid = t; break }
            kst = " "; firstk = ""; uleaf = ""
            next
        }
        /^[ \t]+[0-9a-f]+ / {
            if (tid == "") next
            sym = $2; sub(/\+0x[0-9a-f]+$/, "", sym)
            dso = $NF
            if (dso ~ /kernel|vmlinux/) {
                kst = kst sym " "
                if (firstk == "" && sym !~ /^(__schedule|schedule|preempt_schedule_common|schedule_hrtimeout_range_clock|schedule_hrtimeout_range|schedule_timeout|__switch_to)$/) firstk = sym
            } else if (uleaf == "") {
                gsub(/[()]/, "", dso); n2 = split(dso, p, "/")
                uleaf = p[n2] "+" $1 (sym != "[unknown]" ? "(" sym ")" : "")
            }
        }
        END {
            flush()
            if (total == 0) { print "没有采到上下文切换"; exit }
            for (k in nt) { split(k, a, SUBSEP); if (a[1] == "5 select/poll/epoll 等待事件") print a[2], (a[2] in tname ? tname[a[2]] : "?"), nt[k] > selfile }
            close(selfile)
            printf "共 %d 次切换（%.0f 次/秒），按原因:\n", total, total / span
            for (c in n) printf "%s\t%d\n", c, n[c] | "sort -n | awk -F\"\t\" '\''{sub(/^[0-9]+ /, \"\", $1); printf \"  %-44s %7d\\n\", $1, $2}'\''"
            close("sort -n | awk -F\"\t\" '\''{sub(/^[0-9]+ /, \"\", $1); printf \"  %-44s %7d\\n\", $1, $2}'\''")
            print ""
            print "各原因的主要线程和用户态位置（用户态只有第一层可信，多为 libc 中的系统调用封装函数）:"
            for (c in n) {
                if (n[c] * 100 / total < 3) continue
                cname = c; sub(/^[0-9]+ /, "", cname)
                print "  [" cname "]"
                cmd = "sort -k3,3nr | head -n 4"
                for (k in nt) { split(k, a, SUBSEP); if (a[1] == c) printf "    线程 %s(%s) %d 次\n", tname[a[2]], a[2], nt[k] | cmd }
                close(cmd)
                for (k in nl) { split(k, a, SUBSEP); if (a[1] == c) printf "    位置 %s %d 次\n", a[2], nl[k] | "sort -k3,3nr | head -n 3" }
                close("sort -k3,3nr | head -n 3")
            }
            print ""
            print "切换最频繁的线程:"
            for (t in tt) printf "  %-8s %-18s %7d 次  %6.0f 次/秒\n", t, tname[t], tt[t], tt[t] / span | "sort -k3,3nr | head -n 8"
            close("sort -k3,3nr | head -n 8")
            f = "1 futex 等待（pthread 锁/条件变量/信号量）"
            if (n[f] / span > 2000) print "FLAG futex 等待 " sprintf("%.0f", n[f] / span) " 次/秒，锁或条件变量非常频繁，结合第五节 strace 的 mutex 争用数据确认是否为锁竞争"
            f = "2 内核锁等待（mutex/rwsem/semaphore）"
            if (n[f] * 100 / total > 5) print "FLAG 内核锁等待占切换的 " sprintf("%.0f", n[f] * 100 / total) "%，多个线程在内核里争同一把锁（常见于同一文件/设备的并发读写）"
            f = "4 磁盘/文件 IO 等待"
            if (n[f] * 100 / total > 5) print "FLAG 磁盘/文件 IO 等待占切换的 " sprintf("%.0f", n[f] * 100 / total) "%，见第三节"
            f = "3 缺页"
            if (n[f] / span > 10) print "FLAG 因缺页让出 CPU " sprintf("%.0f", n[f] / span) " 次/秒（需要读盘的缺页），见第六节"
            f = "11 被抢占（时间片用完或更高优先级线程唤醒）"
            if (n[f] * 100 / total > 20) print "FLAG 被抢占占切换的 " sprintf("%.0f", n[f] * 100 / total) "%，CPU 竞争激烈，见第四节"
            for (t in tt) if (tt[t] / span > 1000) print "FLAG 线程 " tname[t] "(" t ") 每秒切换 " sprintf("%.0f", tt[t] / span) " 次，检查是否有短超时轮询或过细粒度的锁"
        }' "$RAW/cs_script.txt" | emit
else
    echo "（未采集）"
fi

# ---------------------------------------------------------------------------
section "三、IO 竞争"
if [ -s "$S/pio" ] && [ -s "$E/pio" ]; then
    awk -v span="$SPAN" '
        FNR == 1 { f++ }
        { sub(/:$/, "", $1) }
        f == 1 { a[$1] = $2; next }
        { d[$1] = $2 - a[$1] }
        END {
            printf "进程 IO: 读调用 %.0f 次/秒，写调用 %.0f 次/秒，实际读盘 %.1f KB/s，实际写盘 %.1f KB/s\n", d["syscr"] / span, d["syscw"] / span, d["read_bytes"] / 1024 / span, d["write_bytes"] / 1024 / span
            if (d["write_bytes"] / 1024 / span > 512) print "FLAG 进程写盘 " sprintf("%.0f", d["write_bytes"] / 1024 / span) " KB/s，Flash 写入量大，影响寿命且容易阻塞"
            if ((d["syscr"] + d["syscw"]) / span > 5000) print "FLAG 读写系统调用 " sprintf("%.0f", (d["syscr"] + d["syscw"]) / span) " 次/秒，小块读写过多，考虑合并或加缓冲"
        }' "$S/pio" "$E/pio" | emit
else
    echo "进程 IO: /proc/$PID/io 不可用（内核未开 TASK_IO_ACCOUNTING）"
fi

awk -v span="$SPAN" '
    FNR == 1 { f++ }
    $3 ~ /^(loop|ram|zram)/ { next }
    f == 1 { r[$3] = $4; rt[$3] = $7; w[$3] = $8; wt[$3] = $11; io[$3] = $13; rs[$3] = $6; ws[$3] = $10; next }
    ($3 in r) {
        dr = $4 - r[$3]; dw = $8 - w[$3]
        if (dr + dw == 0) next
        await = ($7 - rt[$3] + $11 - wt[$3]) / (dr + dw)
        util = ($13 - io[$3]) / (span * 1000) * 100
        printf "  %-12s 读 %6.1f 次/秒 %8.1f KB/s  写 %6.1f 次/秒 %8.1f KB/s  平均等待 %6.1f ms  繁忙 %5.1f%%\n", $3, dr / span, ($6 - rs[$3]) / 2 / span, dw / span, ($10 - ws[$3]) / 2 / span, await, util
        if (util > 60) print "FLAG 磁盘 " $3 " 繁忙度 " sprintf("%.0f", util) "%，IO 饱和"
        if (await > 50) print "FLAG 磁盘 " $3 " 平均每次 IO 等待 " sprintf("%.0f", await) " ms"
    }' "$S/diskstats" "$E/diskstats" > "$RAW/disk.txt"
if [ -s "$RAW/disk.txt" ]; then
    echo "磁盘（统计区间内有 IO 的设备）:"
    emit < "$RAW/disk.txt"
else
    echo "磁盘: 统计区间内没有 IO"
fi

awk -v tidnames="$RAW/tidnames" '
    BEGIN { while ((getline l < tidnames) > 0) { split(l, a, " "); tname[a[1]] = a[2] } }
    $1 == "S" { n++; s[$4]++; if ($4 == "D") d[$3]++; if ($4 == "R") r[$3]++; ts[$2] = 1 }
    $1 == "M" { m++; rq += $5; bl += $6; if ($6 > bmax) bmax = $6 }
    END {
        if (m == 0) exit
        printf "阻塞在不可中断状态（D，多为 IO）的进程数: 平均 %.2f，最多 %d\n", bl / m, bmax
        hasd = 0
        for (t in d) { if (!hasd) print "被测进程中处于 D 状态的线程（采样次数/共 " m " 次）:"; hasd = 1; printf "  %-8s %-18s %d\n", t, tname[t], d[t] }
        if (!hasd) print "被测进程的线程在采样中没有出现 D 状态"
        for (t in d) if (d[t] * 100 / m >= 10) print "FLAG 线程 " tname[t] "(" t ") " sprintf("%.0f", d[t] * 100 / m) "% 的时间处于 D 状态，被 IO 或内核锁阻塞"
    }' "$RAW/samples.txt" | emit

# ---------------------------------------------------------------------------
section "四、调度延迟与响应延迟"
awk -v span="$SPAN" -v ncpu="$NCPU" '
    FNR == 1 { f++ }
    f == 1 { v0[$1] = $6; n0[$1] = $7; r0[$1] = $8; w0[$1] = $9; p0[$1] = $10; next }
    ($1 in v0) {
        name[$1] = $2
        dv = $6 - v0[$1]; dn = $7 - n0[$1]
        tv += dv; tn += dn
        nv[$1] = dn
        if ($8 != "-" && r0[$1] != "-") {
            has = 1
            dr = ($8 - r0[$1]) / 1e6; dw = ($9 - w0[$1]) / 1e6; dp = $10 - p0[$1]
            run[$1] = dr; wt[$1] = dw; sl[$1] = dp
            trun += dr; twt += dw; tsl += dp
        }
    }
    END {
        printf "上下文切换（/proc）: 自愿 %.0f 次/秒，非自愿（被抢占）%.0f 次/秒\n", tv / span, tn / span
        if (tv + tn > 0 && tn * 100 / (tv + tn) > 30) print "FLAG 非自愿切换占 " sprintf("%.0f", tn * 100 / (tv + tn)) "%，线程经常被抢占，CPU 竞争激烈"
        if (!has) { print "就绪等待时间: /proc/PID/task/*/schedstat 不可用（需要 CONFIG_SCHED_INFO），只能参考上面的非自愿切换和下面的 latprobe 结果"; exit }
        printf "就绪等待（可运行但没拿到 CPU）: 合计 %.0f ms，运行 %.0f ms，平均每次调度等待 %.3f ms\n", twt, trun, (tsl > 0 ? twt / tsl : 0)
        print "就绪等待最长的线程:"
        for (t in wt) printf "%s %s %.1f %.1f %.3f %d\n", t, name[t], wt[t], run[t], (sl[t] > 0 ? wt[t] / sl[t] : 0), sl[t] | "sort -k3,3nr | head -n 10 | awk '\''{printf \"  %-8s %-18s 等待 %8.1f ms  运行 %8.1f ms  平均每次等待 %7.3f ms（%d 次）\\n\", $1, $2, $3, $4, $5, $6}'\''"
        close("sort -k3,3nr | head -n 10 | awk '\''{printf \"  %-8s %-18s 等待 %8.1f ms  运行 %8.1f ms  平均每次等待 %7.3f ms（%d 次）\\n\", $1, $2, $3, $4, $5, $6}'\''")
        for (t in wt) {
            if (sl[t] >= 10 && wt[t] / sl[t] > 2) print "FLAG 线程 " name[t] "(" t ") 平均每次要等 " sprintf("%.1f", wt[t] / sl[t]) " ms 才能拿到 CPU，响应会被拖慢"
            if (wt[t] > span * 1000 * 0.1) print "FLAG 线程 " name[t] "(" t ") 有 " sprintf("%.0f", wt[t] * 100 / (span * 1000)) "% 的时间在排队等 CPU"
        }
    }' "$S/threads" "$E/threads" | emit

awk -v ncpu="$NCPU" '$1 == "M" { m++; rq += $5; if ($5 > mx) mx = $5 }
    END { if (m) { printf "运行队列（整机可运行任务数）: 平均 %.1f，最多 %d，CPU %d 个\n", rq / m, mx, ncpu
          if (rq / m > ncpu * 1.5) print "FLAG 平均可运行任务数 " sprintf("%.1f", rq / m) " 超过 CPU 数的 1.5 倍，CPU 过载" } }' "$RAW/samples.txt" | emit
echo "系统负载: $(cat "$E/loadavg")"

for f in other fifo; do
    [ -s "$RAW/lat_$f.txt" ] || continue
    awk -v kind="$f" '
        /samples=/ {
            for (i = 1; i <= NF; i++) { split($i, kv, "="); v[kv[1]] = kv[2] }
            label = kind == "other" ? "普通线程（SCHED_OTHER）" : "实时线程（SCHED_FIFO " v["prio"] "）"
            printf "唤醒延迟 %s: 平均 %d us，P99 %d us，P99.9 %d us，最大 %d us；超过 1ms %d 次，超过 10ms %d 次\n", label, v["avg_us"], v["p99_us"], v["p999_us"], v["max_us"], v["ge1ms"], v["ge10ms"]
            if (kind == "fifo" && v["max_us"] > 1000) print "FLAG 实时线程最大唤醒延迟 " v["max_us"] " us，系统存在长时间关中断/关抢占或更高优先级任务占用 CPU"
            if (kind == "other" && v["p99_us"] > 10000) print "FLAG 普通线程 P99 唤醒延迟 " v["p99_us"] " us，普通优先级的业务线程响应会明显变慢"
            ok = 1
        }
        END { if (!ok) { getline msg < FILENAME; print "唤醒延迟 " (kind == "other" ? "普通线程" : "实时线程") ": latprobe 运行失败（" msg "）" } }' "$RAW/lat_$f.txt" | emit
done

if [ -s "$S/udp" ] || [ -s "$E/udp" ]; then
    echo "进程的 UDP 套接字（接收队列积压或丢包说明处理不及时）:"
    # 新格式 5 列：端口 IP 发送队列 接收队列 丢包；旧结果目录是 4 列（没有 IP），-R 时兼容
    awk 'FNR == 1 { f++ }
        { if (NF >= 5) { ip = $2; rq = $4; dr = $5 } else { ip = ""; rq = $3; dr = $4 }
          k = ip ":" $1; k = k "#" (++seen[f, k]) }
        f == 1 { d0[k] = dr; next }
        { addr = (ip == "" ? "端口 " : ip ":") $1
          printf "  %-22s 接收队列 %6d 字节  丢包 %d（区间内 +%d）%s\n", addr, rq, dr, dr - d0[k], $1 == 47808 ? "  ← BACnet/IP" : ""
          if (dr - d0[k] > 0) print "FLAG UDP " addr " 在统计区间内丢包 " dr - d0[k] " 个，接收线程处理不过来或接收缓冲区太小" }' "$S/udp" "$E/udp" | emit
fi

# 整机 UDP 收包数（/proc/net/snmp），与各线程 select/poll 唤醒次数对比：唤醒远多于收包说明是超时返回（轮询）
if [ -s "$S/snmp" ] && [ -s "$E/snmp" ]; then
    awk -v span="$SPAN" -v cspan="$DURATION" -v selfile="$RAW/select_wakeups" '
        FNR == 1 { f++ }
        $1 == "Udp:" {
            if ($2 !~ /^[0-9]+$/) { for (i = 2; i <= NF; i++) h[i] = $i }
            else { for (i = 2; i <= NF; i++) v[f, h[i]] = $i }
        }
        function d(name) { return v[2, name] - v[1, name] }
        END {
            rx = d("InDatagrams") / span
            printf "整机 UDP: 收包 %.1f 个/秒，发包 %.1f 个/秒，发往无人监听端口 %.1f 个/秒，接收错误 %d 个（其中接收缓冲区满 %d 个）\n", rx, d("OutDatagrams") / span, d("NoPorts") / span, d("InErrors"), d("RcvbufErrors")
            if (d("RcvbufErrors") > 0) print "FLAG 整机 UDP 因接收缓冲区满丢包 " d("RcvbufErrors") " 个，接收线程处理不及时或 SO_RCVBUF 太小"
            n = 0
            while ((getline l < selfile) > 0) {
                split(l, a, " "); w = a[3] / cspan
                if (w < 5) continue
                if (!n++) print "select/poll 唤醒次数与 UDP 收包对比（唤醒远多于整机收包数，说明多数唤醒是超时返回，即短超时轮询）:"
                printf "  %-8s %-18s 唤醒 %6.1f 次/秒  整机收包 %6.1f 个/秒\n", a[1], a[2], w, rx
                if (w >= 20 && w > rx * 2) print "FLAG 线程 " a[2] "(" a[1] ") select/poll 每秒唤醒 " sprintf("%.0f", w) " 次，而整机 UDP 收包只有 " sprintf("%.1f", rx) " 个/秒，大部分唤醒不是收到包（多为超时返回），可加长超时或改为纯事件驱动以减少 CPU 占用和调度干扰"
            }
        }' "$S/snmp" "$E/snmp" | emit
fi

# ---------------------------------------------------------------------------
section "五、锁竞争与慢系统调用（strace）"
if [ -s "$RAW/strace.txt" ]; then
    awk -v span="$STRACE_SEC" -v slow="$SLOW_MS" -v tidnames="$RAW/tidnames" '
        BEGIN { while ((getline l < tidnames) > 0) { split(l, a, " "); tname[a[1]] = a[2] }
                idle = " select pselect6 _newselect poll ppoll epoll_wait epoll_pwait nanosleep clock_nanosleep futex recv recvfrom recvmsg accept accept4 wait4 waitid pause rt_sigsuspend rt_sigtimedwait mq_timedreceive read "
        }
        {
            tid = $1
            if ($3 ~ /^<\.\.\./) { name = $4; args = pend[tid]; delete pend[tid] }
            else { name = $3; sub(/\(.*/, "", name); args = $0 }
            if ($0 ~ /<unfinished \.\.\.>$/) { pend[tid] = $0; next }
            if ($NF !~ /^<[0-9.]+>$/) next
            dur = substr($NF, 2, length($NF) - 2) * 1000
            cnt[name]++; tm[name] += dur; if (dur > mx[name]) mx[name] = dur
            if (name == "futex" && args ~ /FUTEX_WAIT(_PRIVATE)?, 2, NULL/) {
                a = args; sub(/.*futex\(/, "", a); sub(/,.*/, "", a)
                mc++; mt += dur; lc[a]++; lt[a] += dur; lth[a] = lth[a] " " tid
                tc[tid]++; ttm[tid] += dur
            }
            if (dur >= slow && index(idle, " " name " ") == 0) { a2 = args; sub(/^[0-9]+ +[0-9:.]+ +/, "", a2); sub(/ *<unfinished \.\.\.>$/, "", a2); printf "%.1f %s %s %s\n", dur, tid, name, substr(a2, 1, 100) > "/dev/stderr" }
        }
        END {
            print "系统调用耗时（strace -T，含等待时间，前 12）:"
            for (s in cnt) printf "  %-18s %8d 次 %7.0f 次/秒  总 %9.1f ms  最长 %8.1f ms\n", s, cnt[s], cnt[s] / span, tm[s], mx[s] | "sort -k7,7nr | head -n 12"
            close("sort -k7,7nr | head -n 12")
            print ""
            if (mc == 0) { print "没有发现 pthread mutex 争用（futex WAIT 值为 2）"; exit }
            printf "pthread mutex 争用: %d 次（%.0f 次/秒），共等待 %.1f ms\n", mc, mc / span, mt
            print "争用最多的锁（地址可在主机上结合 maps 和未 strip 的程序定位到全局变量或对象）:"
            for (a in lc) { split(lth[a], q, " "); u = ""; split("", seen); for (i in q) if (!(q[i] in seen)) { seen[q[i]] = 1; u = u " " (q[i] in tname ? tname[q[i]] : "?") "(" q[i] ")" }
                printf "  %-12s %6d 次  等待 %8.1f ms  线程:%s\n", a, lc[a], lt[a], u | "sort -k2,2nr | head -n 8" }
            close("sort -k2,2nr | head -n 8")
            print "等锁时间最长的线程:"
            for (t in tc) printf "  %-8s %-18s %6d 次  等待 %8.1f ms\n", t, (t in tname ? tname[t] : "?"), tc[t], ttm[t] | "sort -k6,6nr | head -n 8"
            close("sort -k6,6nr | head -n 8")
            if (mt > span * 1000 * 0.05) print "FLAG mutex 争用累计等待 " sprintf("%.0f", mt) " ms（strace 期间 " span " 秒），存在明显锁竞争；strace 会放大竞争，以争用次数和热点锁地址为主要参考"
        }' "$RAW/strace.txt" 2> "$RAW/strace_slow.txt" | emit
    if [ -s "$RAW/strace_slow.txt" ]; then
        echo
        echo "非等待类慢系统调用（≥ ${SLOW_MS} ms，前 15，按耗时排序；不含 read，它常是阻塞读 socket/管道）:"
        sort -k1,1nr "$RAW/strace_slow.txt" | head -n 15 | awk -v tidnames="$RAW/tidnames" '
            BEGIN { while ((getline l < tidnames) > 0) { split(l, a, " "); tname[a[1]] = a[2] } }
            { printf "  %8.1f ms  %s(%s)  %s  ", $1, ($2 in tname ? tname[$2] : "?"), $2, $3; for (i = 4; i <= NF; i++) printf "%s ", $i; printf "\n" }'
        n=$(wc -l < "$RAW/strace_slow.txt")
        flag "有 $n 次非等待类系统调用超过 ${SLOW_MS} ms（read/write/fsync/ioctl/open 等），会直接拖慢响应"
    fi
    echo "注意：strace 期间进程运行明显变慢，耗时数据偏大，适合看相对比例和定位具体调用。"
else
    echo "（未采集）"
fi

# ---------------------------------------------------------------------------
section "六、内存"
awk -v span="$SPAN" '
    FNR == 1 { f++ }
    /^(VmRSS|VmData|VmSize|VmSwap|RssAnon):/ { v[f, $1] = $2 }
    END {
        printf "进程内存: RSS %d → %d KB，VmData %d → %d KB，VmSize %d → %d KB", v[1, "VmRSS:"], v[2, "VmRSS:"], v[1, "VmData:"], v[2, "VmData:"], v[1, "VmSize:"], v[2, "VmSize:"]
        if (v[2, "VmSwap:"] > 0) printf "，Swap %d KB", v[2, "VmSwap:"]
        printf "\n"
    }' "$S/pstatus" "$E/pstatus"

awk -v span="$SPAN" '$1 == "M" { n++; t[n] = $2; r[n] = $3; if (min == "" || $4 < min) min = $4 }
    END {
        if (n < 3) exit
        # 最小二乘法拟合 RSS 增长速度
        for (i = 1; i <= n; i++) { sx += t[i]; sy += r[i] }
        mx = sx / n; my = sy / n
        for (i = 1; i <= n; i++) { dx = t[i] - mx; sxx += dx * dx; sxy += dx * (r[i] - my) }
        k = sxx > 0 ? sxy / sxx * 60 : 0
        up = 0; for (i = 2; i <= n; i++) if (r[i] > r[i - 1]) up++
        printf "RSS 趋势: %+.1f KB/分钟（%d 次采样中上升 %d 次），系统可用内存最低 %d KB\n", k, n, up, min
        if (k > 50 && up * 2 > n) print "FLAG RSS 持续增长约 " sprintf("%.0f", k) " KB/分钟，疑似内存泄漏，建议延长采集时间（如 -t 600）或多次运行比较"
    }' "$RAW/samples.txt" | emit

if [ -s "$RAW/stat_sw.csv" ]; then
    awk -F, -v span="$DURATION" 'NF >= 4 && $2 !~ /^</ { t[$4] += $2 }
        END { printf "缺页（perf stat）: 次缺页 %.0f 次/秒，主缺页（需要读盘）%.0f 次/秒\n", t["minor-faults"] / span, t["major-faults"] / span
              if (t["major-faults"] / span > 5) print "FLAG 主缺页 " sprintf("%.0f", t["major-faults"] / span) " 次/秒，代码或文件页被回收后重新读盘，内存紧张或 mmap 文件访问频繁"
              if (t["minor-faults"] / span > 2000) print "FLAG 次缺页 " sprintf("%.0f", t["minor-faults"] / span) " 次/秒，频繁申请/释放大块内存（malloc 大于 128KB 走 mmap），考虑复用缓冲区" }' "$RAW/stat_sw.csv" | emit
fi

awk -v span="$SPAN" 'FNR == 1 { f++ }
    $1 ~ /^(pgmajfault|pswpin|pswpout|pgscan_kswapd|pgscan_direct|pgsteal_kswapd|pgsteal_direct|allocstall|allocstall_normal|allocstall_movable|oom_kill|compact_stall)$/ { v[f, $1] = $2; k[$1] = 1 }
    END {
        printf "系统内存活动（区间内增量）:"
        for (x in k) { d[x] = v[2, x] - v[1, x]; printf " %s=%d", x, d[x] }
        printf "\n"
        if (d["pgscan_direct"] + d["allocstall"] + d["allocstall_normal"] > 0) print "FLAG 发生直接内存回收（申请内存时同步回收），申请内存的线程会被卡住"
        if (d["oom_kill"] > 0) print "FLAG 统计区间内发生 OOM kill"
        if (d["pswpout"] > 0) print "FLAG 有内存被换出到 swap"
    }' "$S/vmstat" "$E/vmstat" | emit

# 按线程：区间内的缺页次数（/proc/PID/task/*/stat），次缺页 × 页大小 ≈ 线程新占用的物理内存
awk -v page="$PAGE_KB" -v span="$SPAN" '
    FNR == 1 { f++ }
    NF < 12 { next }
    f == 1 { mi[$1] = $11; ma[$1] = $12; next }
    ($1 in mi) { d = $11 - mi[$1]; dm = $12 - ma[$1]; tot += d
        if (d + dm > 0) printf "%s %s %d %d %.0f %.0f\n", $1, $2, d, dm, d * page, d * page * 60 / span > "/dev/stderr" }
    END {
        if (f < 2) exit
        printf "\n线程新占用内存（/proc 缺页计数，区间内次缺页 × %d KB，进程合计约 %.0f KB，%.0f KB/分钟）:\n", page, tot * page, tot * page * 60 / span
    }' "$S/threads" "$E/threads" 2> "$RAW/mem_threads.txt"
if [ -s "$RAW/mem_threads.txt" ]; then
    sort -k3,3nr "$RAW/mem_threads.txt" | head -n 10 | awk '{ printf "  %-8s %-18s 次缺页 %7d  主缺页 %5d  约 %8d KB  %8.0f KB/分钟\n", $1, $2, $3, $4, $5, $6 }'
    echo "  （次缺页 = 第一次写入新内存页，包括 malloc 后使用、栈加深、free 后被系统回收又重新使用；累计值不等于净增长）"
    sort -k6,6nr "$RAW/mem_threads.txt" | awk '$6 > 2048 { print "FLAG 线程 " $2 "(" $1 ") 每分钟新占用约 " $6 " KB 内存（缺页），若 RSS 持续增长，优先检查该线程的内存分配（调用栈见下方缺页位置和 mem 火焰图）" }' | head -n 3 | emit
elif [ -s "$E/threads" ]; then
    echo "线程新占用内存: 统计区间内各线程都没有缺页"
fi

# smaps：按类别统计 RSS（开始 → 结束）。线程栈：栈指针落在哪个匿名映射里，该映射就是哪个线程的栈
if [ -s "$S/smaps" ] && [ -s "$E/smaps" ]; then
    echo
    awk -v sps="$S/thread_sp" -v spe="$E/thread_sp" -v tidnames="$RAW/tidnames" '
        function hex(s,   i, c, v) {
            sub(/^0x/, "", s); v = 0
            for (i = 1; i <= length(s); i++) { c = index("0123456789abcdef", tolower(substr(s, i, 1))) - 1; if (c < 0) return -1; v = v * 16 + c }
            return v
        }
        function loadsp(file, k,   l, a) { while ((getline l < file) > 0) { split(l, a, " "); nsp[k]++; sptid[k, nsp[k]] = a[1]; spv[k, nsp[k]] = hex(a[2]) } }
        # 映射的类别和名称
        function label(k, lo, hi, path,   i, n, b) {
            if (path == "[heap]") return "heap|堆 [heap]（主 arena 的 malloc）"
            if (path == "[stack]") return "stack|主线程栈 [stack]"
            if (path == "") {
                for (i = 1; i <= nsp[k]; i++) if (spv[k, i] >= lo && spv[k, i] < hi)
                    return "tstack|线程栈 " (sptid[k, i] in tname ? tname[sptid[k, i]] : "?") "(" sptid[k, i] ")"
                return "anon|匿名映射"
            }
            if (path ~ /^\[/) return "other|" path
            n = split(path, b, "/")
            return "file|" b[n]
        }
        BEGIN {
            while ((getline l < tidnames) > 0) { split(l, a, " "); tname[a[1]] = a[2] }
            loadsp(sps, 1); loadsp(spe, 2)
        }
        FNR == 1 { f++ }
        /^[0-9a-f]+-[0-9a-f]+ / {
            split($1, r, "-"); lo = hex(r[1]); hi = hex(r[2])
            # 不写成 path (…)：BusyBox awk 会把“变量名 (”当成函数调用
            path = ""; for (i = 6; i <= NF; i++) path = (i > 6) ? path " " $i : $i
            cur = label(f, lo, hi, path); key = $1
            next
        }
        /^Rss:/ {
            split(cur, c, "|"); cat = c[1]; nm = c[2]
            rc[f, cat] += $2
            if (cat != "anon") { rn[f, nm] += $2; ncat[nm] = cat }
            if (f == 2 && cat == "anon") { an++; arss[an] = $2; akey[an] = key; asz[an] = (hi - lo) / 1024 }
            if (f == 1 && cat == "anon") a0[key] = $2
            if (cat == "tstack" || cat == "stack") nst[f]++
        }
        END {
            print "内存分布（/proc/PID/smaps 的 RSS，KB）:"
            print "      开始 →     结束     增长  类别"
            split("heap anon tstack stack file other", order, " ")
            split("堆 [heap]|匿名映射（线程 malloc arena、mmap 大块、其他）|线程栈|主线程栈 [stack]|文件映射（程序、库的代码和数据）|其他（vdso 等）", desc, "|")
            for (i = 1; i <= 6; i++) { k = order[i]; t1 += rc[1, k]; t2 += rc[2, k]
                printf "  %8d → %8d  %+7d  %s\n", rc[1, k], rc[2, k], rc[2, k] - rc[1, k], desc[i] }
            printf "  %8d → %8d  %+7d  %s\n", t1, t2, t2 - t1, "合计"
            if (rc[2, "heap"] - rc[1, "heap"] > 1024) print "FLAG 堆 [heap] 在统计区间内增长 " (rc[2, "heap"] - rc[1, "heap"]) " KB（主线程和未分配到独立 arena 的 malloc），结合缺页位置定位分配点"
            if (rc[2, "anon"] - rc[1, "anon"] > 1024) print "FLAG 匿名映射在统计区间内增长 " (rc[2, "anon"] - rc[1, "anon"]) " KB（线程 malloc arena 或 mmap 大块），结合缺页位置定位分配点"

            print "最大的匿名映射（结束时 RSS 前 8；线程的 malloc arena 一般在这里，32 位系统每个 arena 最大 1 MB）:"
            for (i = 1; i <= an; i++) printf "%d %s %d %s\n", arss[i], akey[i], asz[i], (akey[i] in a0 ? sprintf("%+d", arss[i] - a0[akey[i]]) : "新映射") | "sort -k1,1nr | head -n 8 | awk '\''{ printf \"  %-20s 大小 %7d KB  RSS %7d KB  区间内 %s\\n\", $2, $3, $1, $4 }'\''"
            close("sort -k1,1nr | head -n 8 | awk '\''{ printf \"  %-20s 大小 %7d KB  RSS %7d KB  区间内 %s\\n\", $2, $3, $1, $4 }'\''")

            nt = 0
            for (nm in ncat) if (ncat[nm] == "tstack" || ncat[nm] == "stack") { nt++
                printf "%d %d %s\n", rn[2, nm], rn[2, nm] - rn[1, nm], nm > "/dev/stderr"
                if (rn[2, nm] > 1024) print "FLAG " nm " 栈已使用 " rn[2, nm] " KB，检查是否有大的局部数组或深递归"
            }
            for (nm in ncat) if (ncat[nm] == "file") printf "FILE %d %d %s\n", rn[2, nm], rn[2, nm] - rn[1, nm], nm
        }' "$S/smaps" "$E/smaps" 2> "$RAW/mem_stacks.txt" > "$RAW/mem_smaps.txt"
    grep -v '^FILE ' "$RAW/mem_smaps.txt" | emit
    if [ -s "$RAW/mem_stacks.txt" ]; then
        echo "线程栈（RSS 前 8，KB；只能识别结束时正处于系统调用中的线程）:"
        sort -k1,1nr "$RAW/mem_stacks.txt" | head -n 8 | awk '{ n = $3; for (i = 4; i <= NF; i++) n = n " " $i; printf "  %7d KB  区间内 %+6d  %s\n", $1, $2, n }'
    fi
    if grep -q '^FILE ' "$RAW/mem_smaps.txt"; then
        echo "文件映射 RSS 前 6（KB，程序和库的代码、数据段）:"
        grep '^FILE ' "$RAW/mem_smaps.txt" | sort -k2,2nr | head -n 6 | awk '{ n = $4; for (i = 5; i <= NF; i++) n = n " " $i; printf "  %7d KB  区间内 %+6d  %s\n", $2, $3, n }'
    fi
fi

# perf record -e page-faults：按线程、按函数统计缺页（用户态函数名需在主机上解析）
if [ -s "$RAW/mem_by_thread.txt" ]; then
    echo
    n=$(sed -n 's/^# Event count (approx\.): *//p' "$RAW/mem_by_thread.txt" | head -n 1)
    rows=$(grep -v '^#' "$RAW/mem_by_thread.txt" | grep -c .)
    if [ "$rows" -eq 0 ] || { is_uint "$n" && [ "$n" -eq 0 ]; }; then
        # 没有样本时 perf report 只输出注释行，没有 Event count
        echo "缺页位置（perf record -e page-faults）: 采集期间没有缺页（进程没有使用新的内存页）"
    else
        is_uint "$n" && kb=$((n * PAGE_KB)) || kb="?"
        printf '缺页位置（perf record -e page-faults，共 %s 次缺页 ≈ %s KB）:\n' "${n:-?}" "$kb"
        echo "  按线程:"
        grep -v '^#' "$RAW/mem_by_thread.txt" | head -n 8 | sed 's/^/  /'
        if [ -s "$RAW/mem_by_sym.txt" ]; then
            echo "  按线程/库/函数（≥1%）:"
            head -n 20 "$RAW/mem_by_sym.txt" | sed 's/^/  /'
        fi
        echo "  （用户态函数只显示地址；把 $DIR/mem 拷到主机执行 gen_flame.sh <目录> 生成内存火焰图，可看到完整调用栈和函数名）"
    fi
fi

if [ -s "$RAW/strace.txt" ]; then
    awk -v span="$STRACE_SEC" '{ n = ($3 ~ /^<\.\.\./) ? $4 : $3; sub(/\(.*/, "", n); if (n == "brk" || n == "mmap" || n == "mmap2" || n == "munmap" || n == "mprotect") c[n]++ }
        END { printf "内存相关系统调用（strace）:"; for (k in c) printf " %s %.0f 次/秒", k, c[k] / span; printf "\n"
              if ((c["mmap2"] + c["mmap"] + c["munmap"]) / span > 50) print "FLAG mmap/munmap " sprintf("%.0f", (c["mmap2"] + c["mmap"] + c["munmap"]) / span) " 次/秒，频繁申请释放大块内存" }' "$RAW/strace.txt" | emit
fi

# ---------------------------------------------------------------------------
close_block
echo
echo "## 七、结论（自动检测到的问题）"
echo
if [ -s "$FLAGS" ]; then
    awk '{ printf "%d. %s\n", NR, $0 }' "$FLAGS"
else
    echo "没有指标超过阈值。如果问题是偶发的，请在问题出现时重新采集。"
fi
echo
echo "阈值为经验值，结论需要结合业务判断。CPU 热点的函数名请在主机上解析：拷贝 \`$DIR/cpu\` 到主机后执行 \`./gen_flame.sh -p ss <目录>\`；内存缺页的调用栈同理：\`./gen_flame.sh -p ss $DIR/mem\`。"
}

report > "$DIR/$REPORT_NAME" 2>&1
log "完成：$DIR/$REPORT_NAME"
echo
sed -n '/^## 七、结论/,$p' "$DIR/$REPORT_NAME"
