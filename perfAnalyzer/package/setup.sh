#!/bin/bash
# setup.sh - 在 Ubuntu 虚拟机上安装 perf 火焰图分析网页服务（perfAnalyzer/web）及其运行环境
#
# 安装包（build_package.sh 生成）的内容：
#   src/perfAnalyzer   perfAnalyzer 工程：perf_analyzer 源码、script/gen_flame.sh、
#                      web/（网页、CGI 源码、worker、install.sh）
#   src/FlameGraph     flamegraph.pl 等脚本
#   perf/              主机版 perf 及其依赖库（系统里没有能用的 perf 时使用）
#   toolchain/<名称>/  交叉编译工具链（gen_flame.sh 用其中的 strip 核对板子上程序的版本，也可用于编译）
#   G4/<rootfs>/rootfs_partition_unstripped   （可选，旧版安装包）未 strip 的符号目录；现在在网页上传
#
# 安装位置：
#   /opt/perf-web/{perfAnalyzer,FlameGraph,perf,G4}
#   /opt/<工具链名称>      与开发机路径相同（gen_flame.sh 和工程 Makefile 中写的是这个路径）
#   网页、CGI、lighttpd 配置、systemd 单元、/var/lib/perf-web 由 perfAnalyzer/web/install.sh 安装
#
# 用法（在解压出的安装包目录中执行）：
#   sudo ./setup.sh                    安装/更新
#   sudo ./setup.sh --no-apt           离线安装：不调用 apt，缺少的软件包只提示
#   sudo ./setup.sh --force-toolchain  工具链目录已存在时也覆盖
#   sudo ./setup.sh --user NAME        worker 以 NAME 身份运行（默认执行 sudo 的用户）
#   sudo ./setup.sh uninstall          卸载网页服务和 /opt/perf-web（保留任务数据和工具链）
#   sudo ./setup.sh purge              同上，并删除任务数据 /var/lib/perf-web

set -uo pipefail

BUNDLE=$(cd "$(dirname "$0")" && pwd)
PREFIX=/opt/perf-web
WEB_DIR=$PREFIX/perfAnalyzer/web     # 网页服务源码（install.sh 从这里部署）
OLD_WEB_DIR=$PREFIX/perf_web         # 旧版安装包的位置（perf_web 与 perfAnalyzer 合并前）
USE_APT=1
FORCE_TOOLCHAIN=0
WORKER_USER=${SUDO_USER:-}
ACTION=install

# 运行网页服务和 gen_flame.sh 需要的软件包
APT_PKGS="lighttpd g++ make python3 perl file binutils tar gzip sudo util-linux coreutils"
# 对应的命令（缺少时无法继续）
NEED_CMDS="lighttpd g++ make python3 perl file sudo flock timeout tar"

log()  { echo "[$(date '+%H:%M:%S')] $*"; }
step() { echo; echo "==== $* ===="; }
warn() { echo "[$(date '+%H:%M:%S')] 警告: $*" >&2; }
die()  { echo "[$(date '+%H:%M:%S')] 错误: $*" >&2; exit 1; }

usage() { sed -n '2,/^$/p' "$0" | sed 's/^# \{0,1\}//'; }

while [ $# -gt 0 ]; do
    case "$1" in
        install|uninstall|purge) ACTION=$1 ;;
        --no-apt) USE_APT=0 ;;
        --force-toolchain) FORCE_TOOLCHAIN=1 ;;
        --user) shift; WORKER_USER=${1:-} ;;
        -h|--help) usage; exit 0 ;;
        *) usage; die "未知参数：$1" ;;
    esac
    shift
done

[ "$(id -u)" -eq 0 ] || die "请用 root 运行：sudo $0 $*"
case "$WORKER_USER" in
    ""|root) die "请用普通用户通过 sudo 运行，或用 --user 指定 worker 的运行用户（不能是 root）" ;;
    *[!A-Za-z0-9._-]*) die "用户名格式不支持：$WORKER_USER" ;;
esac
id -u "$WORKER_USER" > /dev/null 2>&1 || die "用户不存在：$WORKER_USER"

# 复制目录：先复制到 <目标>.new，完成后再替换，失败时原目录保持不变
install_tree() {
    local src=$1 dest=$2 owner=$3
    rm -rf "$dest.new"
    mkdir -p "$(dirname "$dest")"
    cp -a "$src" "$dest.new" || { rm -rf "$dest.new"; die "复制 $src 失败"; }
    chown -R "$owner" "$dest.new"
    rm -rf "$dest"
    mv "$dest.new" "$dest"
}

# ---------------------------------------------------------------------------
# 卸载
# ---------------------------------------------------------------------------
if [ "$ACTION" != install ]; then
    inst=""
    for f in "$WEB_DIR/install.sh" "$OLD_WEB_DIR/install.sh" "$BUNDLE/src/perfAnalyzer/web/install.sh"; do
        [ -x "$f" ] && { inst=$f; break; }
    done
    if [ -n "$inst" ]; then
        SUDO_USER=$WORKER_USER "$inst" "$ACTION" || warn "网页服务卸载出错"
    fi
    if [ -L /usr/local/bin/perf ] && [ "$(readlink /usr/local/bin/perf)" = "$PREFIX/perf/perf" ]; then
        rm -f /usr/local/bin/perf
    fi
    rm -rf "$PREFIX"
    log "已删除 $PREFIX"
    for tc in "$BUNDLE"/toolchain/*/; do
        [ -d "$tc" ] && log "交叉编译工具链保留在 /opt/$(basename "$tc")，不需要时执行：sudo rm -rf /opt/$(basename "$tc")"
    done
    exit 0
fi

[ -x "$BUNDLE/src/perfAnalyzer/web/install.sh" ] && [ -d "$BUNDLE/src/FlameGraph" ] ||
    die "$BUNDLE 不是完整的安装包（缺少 src/perfAnalyzer/web 或 src/FlameGraph）"
[ "$(uname -m)" = x86_64 ] || warn "本机是 $(uname -m)，安装包中的 perf 和工具链是 x86_64 版本"

log "安装包：$BUNDLE"
[ -f "$BUNDLE/MANIFEST.txt" ] && sed 's/^/    /' "$BUNDLE/MANIFEST.txt"

# ---------------------------------------------------------------------------
step "[1/7] 检查依赖的软件包"
# ---------------------------------------------------------------------------
missing=""
for p in $APT_PKGS; do
    dpkg -s "$p" > /dev/null 2>&1 || missing="$missing $p"
done
if [ -n "$missing" ]; then
    if [ "$USE_APT" -eq 1 ]; then
        log "安装：$missing"
        export DEBIAN_FRONTEND=noninteractive
        # shellcheck disable=SC2086
        if ! apt-get install -y $missing; then
            log "安装失败，先更新软件源再试"
            # shellcheck disable=SC2086
            apt-get update && apt-get install -y $missing || warn "apt 安装失败，请检查网络或软件源"
        fi
    else
        warn "缺少软件包：$missing（--no-apt：请手动安装）"
    fi
else
    log "软件包齐全"
fi
for c in $NEED_CMDS; do
    command -v "$c" > /dev/null 2>&1 || die "找不到命令 $c，请先安装（apt-get install$missing）"
done

# lighttpd 使用 80 端口，被其他服务占用时网页无法访问
if command -v ss > /dev/null 2>&1; then
    owner=$(ss -ltnpH 'sport = :80' 2>/dev/null | sed -n 's/.*users:(("\([^"]*\)".*/\1/p' | head -n 1)
    [ -n "$owner" ] && [ "$owner" != lighttpd ] && warn "80 端口已被 $owner 占用，lighttpd 将无法启动（停用 $owner 或修改 /etc/lighttpd/lighttpd.conf 的 server.port）"
fi

# ---------------------------------------------------------------------------
step "[2/7] 交叉编译工具链"
# ---------------------------------------------------------------------------
found_tc=0
for tc in "$BUNDLE"/toolchain/*/; do
    [ -d "$tc" ] || continue
    found_tc=1
    name=$(basename "$tc")
    dest="/opt/$name"
    if [ -d "$dest" ] && [ "$FORCE_TOOLCHAIN" -eq 0 ]; then
        log "$dest 已存在，跳过（覆盖请加 --force-toolchain）"
    else
        log "安装 $dest（约 $(du -sh "$tc" | cut -f1)）"
        install_tree "$tc" "$dest" root:root
    fi
    gcc=$(find "$dest/bin" -maxdepth 1 -name '*-gcc' ! -name '*-cc*' | sort | head -n 1)
    if [ -n "$gcc" ] && "$gcc" --version > /dev/null 2>&1; then
        log "  $(basename "$gcc")：$("$gcc" --version | head -n 1)"
    else
        warn "$dest 中的编译器无法运行"
    fi
done
[ "$found_tc" -eq 1 ] || log "安装包中没有工具链，跳过（gen_flame.sh 将无法核对板子上程序的版本）"

# ---------------------------------------------------------------------------
step "[3/7] 安装 perfAnalyzer、FlameGraph、符号目录到 $PREFIX"
# ---------------------------------------------------------------------------
mkdir -p "$PREFIX"
chmod 755 "$PREFIX"
# perfAnalyzer 由 worker 用户编译（make 会写 build/、web/cgi-src/），属主是 worker 用户
install_tree "$BUNDLE/src/perfAnalyzer" "$PREFIX/perfAnalyzer" "$WORKER_USER:$WORKER_USER"
install_tree "$BUNDLE/src/FlameGraph" "$PREFIX/FlameGraph" root:root
log "perfAnalyzer（含 web/）、FlameGraph 已安装"
for r in "$BUNDLE"/G4/*/; do
    [ -d "$r/rootfs_partition_unstripped" ] || continue
    name=$(basename "$r")
    log "符号目录 $name（约 $(du -sh "$r" | cut -f1)）"
    install_tree "$r" "$PREFIX/G4/$name" root:root
done
[ -d "$PREFIX/G4" ] || { mkdir -p "$PREFIX/G4"; log "符号目录不在安装包中：在网页“符号目录”上传 rootfs_partition_unstripped"; }
chmod 755 "$PREFIX/G4"

# ---------------------------------------------------------------------------
step "[4/7] perf"
# ---------------------------------------------------------------------------
# Ubuntu 的 /usr/bin/perf 是包装脚本，只找与当前内核版本匹配的 linux-tools，找不到时报错退出
perf_works() { "$1" --version > /dev/null 2>&1; }
sys_perf=$(command -v perf 2>/dev/null || true)
if [ -n "$sys_perf" ] && [ "$(readlink -f "$sys_perf")" != "$(readlink -f "$PREFIX/perf/perf" 2>/dev/null)" ] &&
   perf_works "$sys_perf"; then
    log "使用系统的 perf：$sys_perf（$("$sys_perf" --version 2>&1)）"
elif [ -x "$BUNDLE/perf/perf.bin" ]; then
    mkdir -p "$PREFIX/perf/lib"
    install -m 755 "$BUNDLE/perf/perf.bin" "$PREFIX/perf/perf.bin"
    # 只放系统中缺少的库，避免替换系统已有的版本
    nolib=""
    for so in $(ldd "$PREFIX/perf/perf.bin" 2>/dev/null | awk '/not found/ {print $1}'); do
        if [ -f "$BUNDLE/perf/lib/$so" ]; then
            install -m 644 "$BUNDLE/perf/lib/$so" "$PREFIX/perf/lib/$so"
            log "  补充依赖库 $so"
        else
            nolib="$nolib $so"
        fi
    done
    cat > "$PREFIX/perf/perf" << EOF
#!/bin/sh
# 安装包自带的 perf（setup.sh 生成）；lib/ 中只有系统缺少的库
LD_LIBRARY_PATH=$PREFIX/perf/lib\${LD_LIBRARY_PATH:+:\$LD_LIBRARY_PATH} exec $PREFIX/perf/perf.bin "\$@"
EOF
    chmod 755 "$PREFIX/perf/perf"
    # /usr/local/bin 在 PATH 中排在 /usr/bin 前面（包括 systemd 服务的默认 PATH）
    ln -sf "$PREFIX/perf/perf" /usr/local/bin/perf
    if perf_works /usr/local/bin/perf; then
        log "使用安装包自带的 perf：/usr/local/bin/perf（$(/usr/local/bin/perf --version 2>&1)）"
    else
        [ -n "$nolib" ] && warn "perf 缺少依赖库：$nolib"
        warn "安装包自带的 perf 无法运行，请安装与内核匹配的 perf：sudo apt-get install linux-tools-generic linux-tools-\$(uname -r)"
    fi
else
    warn "找不到可用的 perf，火焰图将无法生成：sudo apt-get install linux-tools-generic linux-tools-\$(uname -r)"
fi

# ---------------------------------------------------------------------------
step "[5/7] 编译 perf_analyzer（主机版本）"
# ---------------------------------------------------------------------------
sudo -u "$WORKER_USER" make -s -C "$PREFIX/perfAnalyzer" || die "perf_analyzer 编译失败"
file "$PREFIX/perfAnalyzer/build/perf_analyzer" | grep -q 'x86-64' || warn "perf_analyzer 不是 x86-64 程序"

# ---------------------------------------------------------------------------
step "[6/7] 配置并安装网页服务（lighttpd、CGI、worker）"
# ---------------------------------------------------------------------------
# 新安装：worker 配置模板中的路径改成本机的安装位置
conf_tpl="$WEB_DIR/worker/perf-web.conf"
sed -i -e "s|^ANALYZER_DIR=.*|ANALYZER_DIR=$PREFIX/perfAnalyzer|" \
       -e "s|^FLAMEGRAPH=.*|FLAMEGRAPH=$PREFIX/FlameGraph|" \
       -e "s|^G4_DIR=.*|G4_DIR=$PREFIX/G4|" "$conf_tpl"
# 已安装过：install.sh 保留现有配置，只修正指向不存在目录的路径
conf=/etc/perf-web/perf-web.conf
if [ -f "$conf" ]; then
    for kv in "ANALYZER_DIR=$PREFIX/perfAnalyzer" "FLAMEGRAPH=$PREFIX/FlameGraph" "G4_DIR=$PREFIX/G4"; do
        key=${kv%%=*}
        cur=$(sed -n "s|^$key=||p" "$conf" | tail -n 1)
        if [ ! -d "$cur" ]; then
            sed -i "s|^$key=.*|$kv|" "$conf"
            log "  $conf：$key 由 ${cur:-（空）} 改为 ${kv#*=}"
        fi
    done
fi
SUDO_USER=$WORKER_USER "$WEB_DIR/install.sh" || die "网页服务安装失败"
# 旧版安装包把网页服务装在 $OLD_WEB_DIR，部署的文件已被上面覆盖，删除旧源码目录
if [ -d "$OLD_WEB_DIR" ]; then
    rm -rf "$OLD_WEB_DIR"
    log "已删除旧版目录 $OLD_WEB_DIR（网页服务现在在 $WEB_DIR）"
fi

# ---------------------------------------------------------------------------
step "[7/7] 检查"
# ---------------------------------------------------------------------------
ok=1
check_url() {
    python3 - "$1" << 'PY'
import sys, urllib.request
try:
    with urllib.request.urlopen(sys.argv[1], timeout=10) as r:
        sys.exit(0 if r.status == 200 else 1)
except Exception as e:
    print(e)
    sys.exit(1)
PY
}
for u in http://127.0.0.1/perf/ "http://127.0.0.1/perf/cgi-bin/jobs.cgi?op=list"; do
    if check_url "$u" > /dev/null; then log "  $u 正常"; else warn "$u 无法访问（journalctl -u lighttpd）"; ok=0; fi
done
systemctl is-active --quiet perf-web-worker.path && log "  perf-web-worker.path 已启动" ||
    { warn "perf-web-worker.path 没有运行（systemctl status perf-web-worker.path）"; ok=0; }
command -v perf > /dev/null 2>&1 && perf --version > /dev/null 2>&1 && log "  perf 可用" || { warn "perf 不可用"; ok=0; }
for r in "$PREFIX"/G4/*/; do
    [ -d "$r" ] && log "  符号目录 $(basename "$r")"
done

ip=$(hostname -I 2>/dev/null | awk '{print $1}')
echo
if [ "$ok" -eq 1 ]; then
    log "安装完成：http://${ip:-<本机IP>}/perf/"
else
    log "安装完成，但有警告（见上方）。网页地址：http://${ip:-<本机IP>}/perf/"
fi
log "后台处理日志：journalctl -u perf-web-worker.service -f"
command -v ufw > /dev/null 2>&1 && ufw status 2>/dev/null | grep -q 'Status: active' &&
    log "防火墙 ufw 已启用，其他机器访问需放行 80 端口：sudo ufw allow 80/tcp"
exit 0
