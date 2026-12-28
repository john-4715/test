#!/bin/sh
# dev-server.sh - start a test lighttpd and worker directly from the code in this directory, without installing and without root
#
# Usage: ./dev-server.sh [port]   (default 8081), then open http://localhost:8081/perf/
# lighttpd, the CGI and the worker all run as the current user; data is kept in a temporary directory that is deleted after Ctrl+C.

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
# Use a symbolic link so the URL path matches the real deployment (/perf/...)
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

# Replaces the systemd path unit: check for new jobs every 2 seconds
(
    while :; do
        PERF_WEB_DATA="$TMP/data" PERF_WEB_CONF="$SRC_DIR/worker/perf-web.conf" \
            "$SRC_DIR/worker/perf-web-worker.sh" >> "$TMP/worker.log" 2>&1
        sleep 2
    done
) &
WORKER_PID=$!

echo "perf flame graph analysis test server: http://localhost:$PORT/perf/  (Ctrl+C to quit)"
echo "worker log: $TMP/worker.log"
lighttpd -D -f "$TMP/lighttpd.conf"
