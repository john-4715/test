#!/bin/bash
# uninstall.sh - 卸载 setup.sh 安装的 perf 火焰图分析网页服务（单独使用，不需要完整安装包）
#
# 默认删除：
#   网页服务    /var/www/html/perf、lighttpd 配置 20-perf-web.conf（mod_cgi 保持启用）
#   worker      perf-web-worker.{path,service}、/usr/local/lib/perf-web、/etc/perf-web
#   程序        /opt/perf-web（perfAnalyzer、FlameGraph、perf）
#   perf 链接   /usr/local/bin/perf（只在指向 /opt/perf-web 时删除）
# 默认保留（用选项删除）：
#   任务数据和网页上传的符号表  /var/lib/perf-web          --purge
#   交叉编译工具链                /opt/<工具链名称>          --toolchain
# 不卸载 apt 安装的软件包（lighttpd、g++ 等，其他程序可能也在用）。
#
# 用法：
#   sudo ./uninstall.sh                  卸载，保留任务数据和工具链
#   sudo ./uninstall.sh --purge          同时删除任务数据和上传的符号表
#   sudo ./uninstall.sh --all            同时删除任务数据和交叉编译工具链
#   sudo ./uninstall.sh --toolchain      同时删除交叉编译工具链
#   加 -y 不询问确认

set -uo pipefail

PREFIX=/opt/perf-web
WEB_DEST=/var/www/html/perf
LIB_DIR=/usr/local/lib/perf-web
ETC_DIR=/etc/perf-web
WORKER_CONF=$ETC_DIR/perf-web.conf
LIGHTTPD_CONF=/etc/lighttpd/conf-available/20-perf-web.conf
UNITS="perf-web-worker.path perf-web-worker.service"
# setup.sh 安装到 /opt 下的交叉编译工具链（build_package.sh 生成卸载包时按实际打包的工具链改写这一行）
TOOLCHAINS="arm-buildroot-linux-gnueabihf_sdk-buildroot"

PURGE=0
DEL_TOOLCHAIN=0
YES=0

log()  { echo "[$(date '+%H:%M:%S')] $*"; }
warn() { echo "[$(date '+%H:%M:%S')] 警告: $*" >&2; }
die()  { echo "[$(date '+%H:%M:%S')] 错误: $*" >&2; exit 1; }
usage() { sed -n '2,/^$/p' "$0" | sed 's/^# \{0,1\}//'; }

while [ $# -gt 0 ]; do
    case "$1" in
        --purge) PURGE=1 ;;
        --toolchain) DEL_TOOLCHAIN=1 ;;
        --all) PURGE=1; DEL_TOOLCHAIN=1 ;;
        -y|--yes) YES=1 ;;
        -h|--help) usage; exit 0 ;;
        *) usage; die "未知参数：$1" ;;
    esac
    shift
done

[ "$(id -u)" -eq 0 ] || die "请用 root 运行：sudo $0 $*"

# 数据目录：以 worker 配置为准，只接受 /var/lib 下的路径，避免配置异常时误删
DATA_DIR=/var/lib/perf-web
if [ -f "$WORKER_CONF" ]; then
    d=$(sed -n 's/^DATA_DIR=//p' "$WORKER_CONF" | tail -n 1 | tr -d '"'"'"' ')
    case "$d" in
        /var/lib/?*) case "$d" in *..*) ;; *) DATA_DIR=$d ;; esac ;;
        "") ;;
        *) warn "配置中的 DATA_DIR=$d 不在 /var/lib 下，--purge 时只删除默认的 $DATA_DIR" ;;
    esac
fi

# ---------------------------------------------------------------------------
# 列出将要删除的内容
# ---------------------------------------------------------------------------
targets=()
for p in "$WEB_DEST" "$LIB_DIR" "$ETC_DIR" "$LIGHTTPD_CONF" "$PREFIX"; do
    [ -e "$p" ] && targets+=("$p")
done
for u in $UNITS; do
    [ -e "/etc/systemd/system/$u" ] && targets+=("/etc/systemd/system/$u")
done
PERF_LINK=""
if [ -L /usr/local/bin/perf ]; then
    case "$(readlink /usr/local/bin/perf)" in
        "$PREFIX"/*) PERF_LINK=/usr/local/bin/perf; targets+=("$PERF_LINK") ;;
    esac
fi
[ "$PURGE" -eq 1 ] && [ -d "$DATA_DIR" ] && targets+=("$DATA_DIR")
tc_dirs=()
if [ "$DEL_TOOLCHAIN" -eq 1 ]; then
    for tc in $TOOLCHAINS; do
        [ -d "/opt/$tc" ] && { tc_dirs+=("/opt/$tc"); targets+=("/opt/$tc"); }
    done
fi

if [ ${#targets[@]} -eq 0 ]; then
    log "没有找到已安装的 perf 火焰图分析服务，无需卸载"
    exit 0
fi

echo "将删除："
for t in "${targets[@]}"; do
    if [ -d "$t" ] && [ ! -L "$t" ]; then
        echo "    $t（$(du -sh "$t" 2>/dev/null | cut -f1)）"
    else
        echo "    $t"
    fi
done
echo "将保留："
[ "$PURGE" -eq 1 ] || { [ -d "$DATA_DIR" ] && echo "    $DATA_DIR（任务数据、上传的符号表；删除用 --purge）"; }
if [ "$DEL_TOOLCHAIN" -eq 0 ]; then
    for tc in $TOOLCHAINS; do
        [ -d "/opt/$tc" ] && echo "    /opt/$tc（交叉编译工具链；删除用 --toolchain）"
    done
fi
echo "    apt 安装的软件包（lighttpd、g++ 等）"

if [ "$YES" -eq 0 ]; then
    [ -t 0 ] || die "非交互运行时请加 -y 确认"
    read -r -p "确认卸载？[y/N] " ans
    case "$ans" in y|Y|yes|YES) ;; *) log "已取消"; exit 0 ;; esac
fi

# ---------------------------------------------------------------------------
# 卸载
# ---------------------------------------------------------------------------
log "停止并删除 worker"
for u in $UNITS; do
    systemctl disable --now "$u" > /dev/null 2>&1 || true
    rm -f "/etc/systemd/system/$u"
done
systemctl daemon-reload 2>/dev/null || true
systemctl reset-failed perf-web-worker.service > /dev/null 2>&1 || true

log "删除网页和 lighttpd 配置"
if command -v lighty-disable-mod > /dev/null 2>&1; then
    lighty-disable-mod perf-web > /dev/null 2>&1 || true
fi
rm -f /etc/lighttpd/conf-enabled/20-perf-web.conf "$LIGHTTPD_CONF"
rm -rf "$WEB_DEST" "$LIB_DIR" "$ETC_DIR"
if systemctl is-active --quiet lighttpd 2>/dev/null; then
    systemctl restart lighttpd || warn "lighttpd 重启失败（journalctl -u lighttpd）"
fi

log "删除 $PREFIX"
[ -n "$PERF_LINK" ] && rm -f "$PERF_LINK"
rm -rf "$PREFIX"

if [ "$PURGE" -eq 1 ]; then
    log "删除任务数据 $DATA_DIR"
    rm -rf "$DATA_DIR"
fi
for tc in "${tc_dirs[@]}"; do
    log "删除交叉编译工具链 $tc"
    rm -rf "$tc"
done

echo
log "卸载完成"
[ "$PURGE" -eq 0 ] && [ -d "$DATA_DIR" ] && log "任务数据保留在 $DATA_DIR（不需要时：sudo rm -rf $DATA_DIR）"
if [ "$DEL_TOOLCHAIN" -eq 0 ]; then
    for tc in $TOOLCHAINS; do
        [ -d "/opt/$tc" ] && log "交叉编译工具链保留在 /opt/$tc（不需要时：sudo rm -rf /opt/$tc）"
    done
fi
command -v perf > /dev/null 2>&1 || log "系统中已没有 perf 命令（之前用的是安装包中的 perf）"
exit 0
