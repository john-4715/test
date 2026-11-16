#!/bin/sh
# install.sh - 把 MIB 浏览器部署到 lighttpd，并配置 snmptrapd（trap 转发、Trap 查看页面的记录器）
#
# 用法：sudo ./install.sh            安装/更新
#       sudo ./install.sh uninstall  卸载
#
# 页面部署到 /var/www/html/mib（lighttpd 以 www-data 运行，读不到 /home/hejr 下的文件）

set -e

# snmptrapd 收到的 trap 转发到这里（snmptrapd.conf 中的 forward default）
TRAP_FORWARD=10.166.64.7

SRC_DIR=$(cd "$(dirname "$0")" && pwd)
DEST=/var/www/html/mib
CONF_NAME=20-mib-browser.conf
CONF=/etc/lighttpd/conf-available/$CONF_NAME
CPU_SERVICE=mib-browser-cpu-trap.service

if [ "$(id -u)" -ne 0 ]; then
    echo "请用 root 运行：sudo $0 $*"
    exit 1
fi

# 路径与 cgi-src/Makefile 中的配置保持一致
mkvar() { make -s -C "$SRC_DIR/cgi-src" "print-$1"; }
SNMP_BIN=$(mkvar SNMP_BIN)
MIB_DIR=$(dirname "$SNMP_BIN")/share/snmp/mibs
TRAPD_CONF=$(mkvar SNMPTRAPD_CONF)
RECORDER=$(mkvar RECORDER_PATH)
TRAP_LOG=$(mkvar TRAP_LOG)
TRAP_MARK="# mib-browser：把收到的 trap 记录给网页“Trap 查看”页面"

if [ "$1" = "uninstall" ]; then
    systemctl disable --now "$CPU_SERVICE" 2>/dev/null || true
    rm -f "/etc/systemd/system/$CPU_SERVICE"
    systemctl daemon-reload
    lighty-disable-mod mib-browser || true
    rm -f "$CONF"
    rm -f "$MIB_DIR/MIB-BROWSER-DEMO-MIB.txt"
    rm -rf "$DEST"
    systemctl restart lighttpd
    # 去掉 traphandle，保留 forward 设置
    if [ -f "$TRAPD_CONF" ]; then
        sed -i "\|^traphandle default $RECORDER\$|d; \|^$TRAP_MARK\$|d" "$TRAPD_CONF"
        systemctl restart snmptrapd
    fi
    rm -f "$RECORDER"
    rmdir "$(dirname "$RECORDER")" 2>/dev/null || true
    rm -rf "$(dirname "$TRAP_LOG")"
    echo "已卸载。snmptrapd 的转发设置保持不变；mod_cgi 保持启用，如不需要可执行 lighty-disable-mod cgi"
    exit 0
fi

if [ ! -x "$SNMP_BIN/snmpget" ]; then
    echo "警告：$SNMP_BIN/snmpget 不存在，请修改 cgi-src/Makefile 中的 SNMP_BIN"
fi
case "$TRAP_FORWARD" in
    *[!A-Za-z0-9.:_-]*|"") echo "TRAP_FORWARD 格式不正确：$TRAP_FORWARD"; exit 1 ;;
esac

echo "[1/9] 编译 C++ 后端（cgi-src）"
# 用原来的普通用户编译，避免在源码目录里生成 root 所有的文件
if [ -n "$SUDO_USER" ]; then
    sudo -u "$SUDO_USER" make -C "$SRC_DIR/cgi-src"
else
    make -C "$SRC_DIR/cgi-src"
fi

echo "[2/9] 复制网页文件到 $DEST"
mkdir -p "$DEST"
# 先清空旧文件（如旧版的 snmp.py），再复制
rm -rf "$DEST/cgi-bin"
cp -r "$SRC_DIR/www/." "$DEST/"
chown -R root:root "$DEST"
find "$DEST" -type d -exec chmod 755 {} +
find "$DEST" -type f -exec chmod 644 {} +
chmod 755 "$DEST"/cgi-bin/*.cgi

echo "[3/9] 安装示例 MIB 到 $MIB_DIR"
install -m 644 "$SRC_DIR/cgi-src/MIB-BROWSER-DEMO-MIB.txt" "$MIB_DIR/"

echo "[4/9] 安装 trap 记录器 $RECORDER，记录文件 $TRAP_LOG"
install -D -m 755 "$SRC_DIR/cgi-src/trap-recorder" "$RECORDER"
mkdir -p "$(dirname "$TRAP_LOG")"
chmod 755 "$(dirname "$TRAP_LOG")"   # www-data 需要能读取记录文件

echo "[5/9] 修改 snmptrapd 配置 $TRAPD_CONF"
# 第一次修改前备份原始配置
[ -f "$TRAPD_CONF.mib-browser.orig" ] || cp -p "$TRAPD_CONF" "$TRAPD_CONF.mib-browser.orig"
# 文件末尾没有换行时先补上，避免追加的内容接在最后一行后面
[ -z "$(tail -c 1 "$TRAPD_CONF")" ] || echo >> "$TRAPD_CONF"
# 转发地址：已有 forward default 就替换，没有就添加
if grep -Eq '^[[:space:]]*forward[[:space:]]+default[[:space:]]' "$TRAPD_CONF"; then
    sed -i -E "s|^[[:space:]]*forward[[:space:]]+default[[:space:]].*|forward default $TRAP_FORWARD|" "$TRAPD_CONF"
else
    echo "forward default $TRAP_FORWARD" >> "$TRAPD_CONF"
fi
# 记录器：没有配置过才添加
if ! grep -Fqx "traphandle default $RECORDER" "$TRAPD_CONF"; then
    printf '%s\ntraphandle default %s\n' "$TRAP_MARK" "$RECORDER" >> "$TRAPD_CONF"
fi
echo "      当前生效的配置："
grep -Ev '^[[:space:]]*(#|$)' "$TRAPD_CONF" | sed 's/^/        /'

echo "[6/9] 重启 snmptrapd"
systemctl restart snmptrapd
sleep 1
systemctl is-active --quiet snmptrapd || { echo "snmptrapd 启动失败，请查看 journalctl -u snmptrapd"; exit 1; }

echo "[7/9] 安装定时上报 CPU 使用率的服务 $CPU_SERVICE（间隔 $(mkvar REPORT_INTERVAL) 秒）"
install -m 644 "$SRC_DIR/systemd/$CPU_SERVICE" "/etc/systemd/system/$CPU_SERVICE"
systemctl daemon-reload
systemctl enable "$CPU_SERVICE"
systemctl restart "$CPU_SERVICE"   # 重新安装时让新编译的程序生效

echo "[8/9] 安装并启用 lighttpd 配置 $CONF"
cp "$SRC_DIR/lighttpd/$CONF_NAME" "$CONF"
lighty-enable-mod cgi mib-browser || true   # 已启用时返回非 0，忽略

echo "[9/9] 检查配置并重启 lighttpd"
lighttpd -tt -f /etc/lighttpd/lighttpd.conf
systemctl restart lighttpd

echo
echo "安装完成，请访问：http://$(hostname -I | awk '{print $1}')/mib/"
echo "Trap 查看：http://$(hostname -I | awk '{print $1}')/mib/#traps"
echo "定时上报：每 $(mkvar REPORT_INTERVAL) 秒上报一次 CPU 使用率，查看日志：journalctl -u $CPU_SERVICE -f"
