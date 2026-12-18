#!/bin/sh
# install.sh - 把 perf 火焰图分析网页部署到 lighttpd，并安装后台 worker
#
# 用法：sudo ./install.sh            安装/更新
#       sudo ./install.sh uninstall  卸载（保留数据目录中的任务）
#       sudo ./install.sh purge      卸载并删除数据目录
#
# 部署位置：
#   /var/www/html/perf                      网页和 CGI（lighttpd 以 www-data 运行，读不到 /home 下的文件）
#   /var/lib/perf-web/{tmp,incoming,jobs,symfs}  上传文件、任务结果、上传的符号表（cgi-src/Makefile 的 DATA_DIR）
#   /usr/local/lib/perf-web/                worker 脚本
#   /etc/perf-web/perf-web.conf             worker 配置（perfAnalyzer、FlameGraph、符号表路径）
#   /etc/systemd/system/perf-web-worker.{path,service}
#   /etc/lighttpd/conf-available/20-perf-web.conf

set -e

SRC_DIR=$(cd "$(dirname "$0")" && pwd)
DEST=/var/www/html/perf
CONF_NAME=20-perf-web.conf
LIGHTTPD_CONF=/etc/lighttpd/conf-available/$CONF_NAME
LIB_DIR=/usr/local/lib/perf-web
ETC_DIR=/etc/perf-web
WORKER_CONF=$ETC_DIR/perf-web.conf
PATH_UNIT=perf-web-worker.path
SERVICE_UNIT=perf-web-worker.service

if [ "$(id -u)" -ne 0 ]; then
    echo "请用 root 运行：sudo $0 $*"
    exit 1
fi

# worker 以调用 sudo 的用户身份运行，才能访问其主目录下的 perfAnalyzer 等工具
WORKER_USER=${SUDO_USER:-hejr}
case "$WORKER_USER" in
    root|"") echo "请用普通用户通过 sudo 运行（worker 需要以该用户身份访问 perfAnalyzer）"; exit 1 ;;
    *[!A-Za-z0-9._-]*) echo "用户名格式不支持：$WORKER_USER"; exit 1 ;;
esac

mkvar() { make -s -C "$SRC_DIR/cgi-src" "print-$1"; }
DATA_DIR=$(mkvar DATA_DIR)
case "$DATA_DIR" in
    /*) ;;
    *) echo "DATA_DIR 必须是绝对路径：$DATA_DIR"; exit 1 ;;
esac
case "$DATA_DIR" in
    *[!A-Za-z0-9/._-]*|/) echo "DATA_DIR 只能包含字母、数字和 /._-：$DATA_DIR"; exit 1 ;;
esac

if [ "$1" = "uninstall" ] || [ "$1" = "purge" ]; then
    systemctl disable --now "$PATH_UNIT" 2>/dev/null || true
    systemctl stop "$SERVICE_UNIT" 2>/dev/null || true
    rm -f "/etc/systemd/system/$PATH_UNIT" "/etc/systemd/system/$SERVICE_UNIT"
    systemctl daemon-reload
    lighty-disable-mod perf-web || true
    rm -f "$LIGHTTPD_CONF"
    rm -rf "$DEST" "$LIB_DIR" "$ETC_DIR"
    systemctl restart lighttpd
    if [ "$1" = "purge" ]; then
        rm -rf "$DATA_DIR"
        echo "已卸载并删除数据目录 $DATA_DIR"
    else
        echo "已卸载。数据目录 $DATA_DIR 保留（删除请用：sudo $0 purge）；mod_cgi 保持启用"
    fi
    exit 0
fi

echo "[1/7] 编译 C++ 后端（cgi-src）"
# 用原来的普通用户编译，避免在源码目录里生成 root 所有的文件
sudo -u "$WORKER_USER" make -C "$SRC_DIR/cgi-src"

echo "[2/7] 复制网页文件到 $DEST"
mkdir -p "$DEST"
rm -rf "$DEST/cgi-bin"
cp -r "$SRC_DIR/www/." "$DEST/"
# app.js、style.css 加上版本参数：更新后浏览器不会继续用缓存的旧文件（旧 app.js 配新 index.html 会出错）
ver=$(cat "$DEST/app.js" "$DEST/style.css" | md5sum | cut -c1-8)
sed -i -e "s|src=\"app.js[^\"]*\"|src=\"app.js?v=$ver\"|" -e "s|href=\"style.css[^\"]*\"|href=\"style.css?v=$ver\"|" "$DEST/index.html"
# version.json 加上安装日期，网页右上角显示“版本 x · 安装于 日期 · 作者 x”
if [ -f "$DEST/version.json" ]; then
    sed -i "s|^}$|  ,\"build\": \"$(date '+%Y-%m-%d')\"\n}|" "$DEST/version.json"
fi
chown -R root:root "$DEST"
find "$DEST" -type d -exec chmod 755 {} +
find "$DEST" -type f -exec chmod 644 {} +
chmod 755 "$DEST"/cgi-bin/*.cgi

echo "[3/7] 创建数据目录 $DATA_DIR"
# 属主 www-data，setgid + 组可写：CGI（www-data）和 worker（$WORKER_USER，附加 www-data 组）都能读写
for d in "$DATA_DIR" "$DATA_DIR/tmp" "$DATA_DIR/incoming" "$DATA_DIR/jobs" "$DATA_DIR/symfs"; do
    mkdir -p "$d"
    chown www-data:www-data "$d"
    chmod 2775 "$d"
done

echo "[4/7] 安装 worker 到 $LIB_DIR，配置 $WORKER_CONF"
install -D -m 755 "$SRC_DIR/worker/perf-web-worker.sh" "$LIB_DIR/perf-web-worker.sh"
mkdir -p "$ETC_DIR"
if [ -f "$WORKER_CONF" ]; then
    # 保留现有配置，只同步数据目录
    sed -i "s|^DATA_DIR=.*|DATA_DIR=$DATA_DIR|" "$WORKER_CONF"
    echo "      保留现有配置（新版默认配置见 $SRC_DIR/worker/perf-web.conf）"
else
    sed "s|^DATA_DIR=.*|DATA_DIR=$DATA_DIR|" "$SRC_DIR/worker/perf-web.conf" > "$WORKER_CONF"
fi
chmod 644 "$WORKER_CONF"

# 检查 worker 需要的工具（以 worker 用户身份检查，确认它有权限访问）
# shellcheck disable=SC1090
. "$WORKER_CONF"
GEN_FLAME=${GEN_FLAME:-$ANALYZER_DIR/script/gen_flame.sh}
for f in "$GEN_FLAME" "$FLAMEGRAPH/flamegraph.pl"; do
    sudo -u "$WORKER_USER" test -x "$f" || echo "      警告：$WORKER_USER 无法执行 $f，请修改 $WORKER_CONF"
done
# 旧版配置中的 G4_DIR（网页不再使用工程中的符号目录，只用上传的符号表）
grep -q '^G4_DIR=' "$WORKER_CONF" && sed -i '/^# 工程根目录：gen_flame.sh 在其下按平台选择/d; /^G4_DIR=/d' "$WORKER_CONF"
command -v perf > /dev/null 2>&1 || echo "      警告：找不到 perf，火焰图将无法生成（apt install linux-tools-generic）"

echo "[5/7] 安装 systemd 单元（worker 以 $WORKER_USER 身份运行）"
for unit in "$PATH_UNIT" "$SERVICE_UNIT"; do
    sed -e "s|@DATA_DIR@|$DATA_DIR|g" -e "s|@WORKER_USER@|$WORKER_USER|g" \
        "$SRC_DIR/systemd/$unit" > "/etc/systemd/system/$unit"
    chmod 644 "/etc/systemd/system/$unit"
done
systemctl daemon-reload
systemctl enable --now "$PATH_UNIT"

echo "[6/7] 安装并启用 lighttpd 配置 $LIGHTTPD_CONF"
cp "$SRC_DIR/lighttpd/$CONF_NAME" "$LIGHTTPD_CONF"
lighty-enable-mod cgi perf-web || true   # 已启用时返回非 0，忽略

echo "[7/7] 检查配置并重启 lighttpd"
lighttpd -tt -f /etc/lighttpd/lighttpd.conf
systemctl restart lighttpd

echo
echo "安装完成，请访问：http://$(hostname -I | awk '{print $1}')/perf/"
echo "后台处理日志：journalctl -u $SERVICE_UNIT -f"
