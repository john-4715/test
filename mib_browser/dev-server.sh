#!/bin/sh
# dev-server.sh - 不安装、不需要 root，直接用当前目录的代码启动一个测试用 lighttpd
#
# 用法：./dev-server.sh [端口]   （默认 8080），然后访问 http://localhost:8080/mib/
# Ctrl+C 退出

SRC_DIR=$(cd "$(dirname "$0")" && pwd)
PORT=${1:-8080}
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT INT TERM

# 用软链接让 URL 路径与正式部署一致（/mib/...）
mkdir -p "$TMP/root"
ln -s "$SRC_DIR/www" "$TMP/root/mib"

cat > "$TMP/lighttpd.conf" <<CONF
server.modules = ( "mod_indexfile", "mod_access", "mod_cgi", "mod_staticfile" )
server.document-root = "$TMP/root"
server.port = $PORT
server.bind = "127.0.0.1"
server.errorlog = "$TMP/error.log"
server.follow-symlink = "enable"
index-file.names = ( "index.html" )
mimetype.assign = ( ".html" => "text/html; charset=utf-8", ".css" => "text/css", ".js" => "text/javascript" )
include "$SRC_DIR/lighttpd/20-mib-browser.conf"
CONF

echo "MIB 浏览器测试服务：http://localhost:$PORT/mib/  （Ctrl+C 退出）"
lighttpd -D -f "$TMP/lighttpd.conf"
