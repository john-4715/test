#!/bin/sh
# dev-server.sh - 不安装、不需要 root，直接用当前目录的代码启动测试用 lighttpd 和 worker
#
# 用法：./dev-server.sh [端口]   （默认 8081），然后访问 http://localhost:8081/perf/
# lighttpd、CGI 和 worker 都以当前用户运行，数据放在临时目录，Ctrl+C 退出后删除。

SRC_DIR=$(cd "$(dirname "$0")" && pwd)
PORT=${1:-8081}
TMP=$(mktemp -d)
WORKER_PID=""
cleanup() {
    [ -n "$WORKER_PID" ] && kill "$WORKER_PID" 2>/dev/null
    rm -rf "$TMP"
}
trap cleanup EXIT
trap 'exit 130' INT TERM

make -s -C "$SRC_DIR/cgi-src" || exit 1

mkdir -p "$TMP/root" "$TMP/data/tmp" "$TMP/data/incoming" "$TMP/data/jobs" "$TMP/data/symfs"
# 用软链接让 URL 路径与正式部署一致（/perf/...）
ln -s "$SRC_DIR/www" "$TMP/root/perf"

cat > "$TMP/lighttpd.conf" <<CONF
server.modules = ( "mod_indexfile", "mod_access", "mod_setenv", "mod_cgi", "mod_staticfile" )
server.document-root = "$TMP/root"
server.port = $PORT
server.bind = "127.0.0.1"
server.errorlog = "$TMP/error.log"
server.upload-dirs = ( "$TMP" )
server.follow-symlink = "enable"
index-file.names = ( "index.html" )
mimetype.assign = ( ".html" => "text/html; charset=utf-8", ".css" => "text/css", ".js" => "text/javascript" )
setenv.add-environment = ( "PERF_WEB_DATA" => "$TMP/data" )
include "$SRC_DIR/lighttpd/20-perf-web.conf"
CONF

# 代替 systemd 的 path 单元：每 2 秒检查一次是否有新任务
(
    while :; do
        PERF_WEB_DATA="$TMP/data" PERF_WEB_CONF="$SRC_DIR/worker/perf-web.conf" \
            "$SRC_DIR/worker/perf-web-worker.sh" >> "$TMP/worker.log" 2>&1
        sleep 2
    done
) &
WORKER_PID=$!

echo "perf 火焰图分析测试服务：http://localhost:$PORT/perf/  （Ctrl+C 退出）"
echo "worker 日志：$TMP/worker.log"
lighttpd -D -f "$TMP/lighttpd.conf"
