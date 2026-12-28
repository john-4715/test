#!/bin/sh
# install.sh - deploy the perf flame graph analysis web page to lighttpd and install the background worker
#
# Usage: sudo ./install.sh            install/update
#       sudo ./install.sh uninstall  uninstall (keeps the jobs in the data directory)
#       sudo ./install.sh purge      uninstall and delete the data directory
#
# Locations:
#   /var/www/html/perf                      web page and CGI (lighttpd runs as www-data and cannot read files under /home)
#   /var/lib/perf-web/{tmp,incoming,jobs,symfs}  uploaded files, job results, uploaded symbol table (DATA_DIR in cgi-src/Makefile)
#   /usr/local/lib/perf-web/                worker script
#   /etc/perf-web/perf-web.conf             worker configuration (perfAnalyzer, FlameGraph, symbol table paths)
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
    echo "Please run as root: sudo $0 $*"
    exit 1
fi

# The worker runs as the user who called sudo, so it can access perfAnalyzer and other tools in that user's home directory
WORKER_USER=${SUDO_USER:-hejr}
case "$WORKER_USER" in
    root|"") echo "Please run through sudo as a normal user (the worker needs to access perfAnalyzer as that user)"; exit 1 ;;
    *[!A-Za-z0-9._-]*) echo "Unsupported user name format: $WORKER_USER"; exit 1 ;;
esac

mkvar() { make -s -C "$SRC_DIR/cgi-src" "print-$1"; }
DATA_DIR=$(mkvar DATA_DIR)
case "$DATA_DIR" in
    /*) ;;
    *) echo "DATA_DIR must be an absolute path: $DATA_DIR"; exit 1 ;;
esac
case "$DATA_DIR" in
    *[!A-Za-z0-9/._-]*|/) echo "DATA_DIR may only contain letters, digits and /._-: $DATA_DIR"; exit 1 ;;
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
        echo "Uninstalled and deleted the data directory $DATA_DIR"
    else
        echo "Uninstalled. Data directory $DATA_DIR kept (to delete it: sudo $0 purge); mod_cgi stays enabled"
    fi
    exit 0
fi

echo "[1/7] Build the C++ backend (cgi-src)"
# Build as the original normal user, so no root-owned files are created in the source directory
sudo -u "$WORKER_USER" make -C "$SRC_DIR/cgi-src"

echo "[2/7] Copy the web files to $DEST"
mkdir -p "$DEST"
rm -rf "$DEST/cgi-bin"
cp -r "$SRC_DIR/www/." "$DEST/"
# Add a version parameter to app.js and style.css: after an update the browser does not keep using the cached old files (an old app.js with a new index.html breaks)
ver=$(cat "$DEST/app.js" "$DEST/style.css" | md5sum | cut -c1-8)
sed -i -e "s|src=\"app.js[^\"]*\"|src=\"app.js?v=$ver\"|" -e "s|href=\"style.css[^\"]*\"|href=\"style.css?v=$ver\"|" "$DEST/index.html"
# Add the install date to version.json; the top right of the web page shows "Version x · Installed on date · Author x"
if [ -f "$DEST/version.json" ]; then
    sed -i "s|^}$|  ,\"build\": \"$(date '+%Y-%m-%d')\"\n}|" "$DEST/version.json"
fi
chown -R root:root "$DEST"
find "$DEST" -type d -exec chmod 755 {} +
find "$DEST" -type f -exec chmod 644 {} +
chmod 755 "$DEST"/cgi-bin/*.cgi

echo "[3/7] Create the data directory $DATA_DIR"
# Owner www-data, setgid + group-writable: both the CGI (www-data) and the worker ($WORKER_USER, with the extra www-data group) can read and write
for d in "$DATA_DIR" "$DATA_DIR/tmp" "$DATA_DIR/incoming" "$DATA_DIR/jobs" "$DATA_DIR/symfs"; do
    mkdir -p "$d"
    chown www-data:www-data "$d"
    chmod 2775 "$d"
done

echo "[4/7] Install the worker to $LIB_DIR, configuration $WORKER_CONF"
install -D -m 755 "$SRC_DIR/worker/perf-web-worker.sh" "$LIB_DIR/perf-web-worker.sh"
mkdir -p "$ETC_DIR"
if [ -f "$WORKER_CONF" ]; then
    # Keep the existing configuration, only sync the data directory
    sed -i "s|^DATA_DIR=.*|DATA_DIR=$DATA_DIR|" "$WORKER_CONF"
    echo "      Kept the existing configuration (the new default configuration is in $SRC_DIR/worker/perf-web.conf)"
else
    sed "s|^DATA_DIR=.*|DATA_DIR=$DATA_DIR|" "$SRC_DIR/worker/perf-web.conf" > "$WORKER_CONF"
fi
chmod 644 "$WORKER_CONF"

# Check the tools the worker needs (checked as the worker user, to confirm it has access)
# shellcheck disable=SC1090
. "$WORKER_CONF"
GEN_FLAME=${GEN_FLAME:-$ANALYZER_DIR/script/gen_flame.sh}
for f in "$GEN_FLAME" "$FLAMEGRAPH/flamegraph.pl"; do
    sudo -u "$WORKER_USER" test -x "$f" || echo "      WARNING: $WORKER_USER cannot execute $f, please edit $WORKER_CONF"
done
# G4_DIR from old configurations (the web page no longer uses the project's symbol directory, only the uploaded symbol table).
# OLD_G4_COMMENT is the start of the Chinese comment line that older versions wrote above G4_DIR
# into the installed configuration, as UTF-8 bytes ("# project root directory").
OLD_G4_COMMENT=$(printf '# \345\267\245\347\250\213\346\240\271\347\233\256\345\275\225')
grep -q '^G4_DIR=' "$WORKER_CONF" && sed -i "/^$OLD_G4_COMMENT/d; /^G4_DIR=/d" "$WORKER_CONF"
command -v perf > /dev/null 2>&1 || echo "      WARNING: perf not found, flame graphs cannot be generated (apt install linux-tools-generic)"

echo "[5/7] Install the systemd units (the worker runs as $WORKER_USER)"
for unit in "$PATH_UNIT" "$SERVICE_UNIT"; do
    sed -e "s|@DATA_DIR@|$DATA_DIR|g" -e "s|@WORKER_USER@|$WORKER_USER|g" \
        "$SRC_DIR/systemd/$unit" > "/etc/systemd/system/$unit"
    chmod 644 "/etc/systemd/system/$unit"
done
systemctl daemon-reload
systemctl enable --now "$PATH_UNIT"

echo "[6/7] Install and enable the lighttpd configuration $LIGHTTPD_CONF"
cp "$SRC_DIR/lighttpd/$CONF_NAME" "$LIGHTTPD_CONF"
lighty-enable-mod cgi perf-web || true   # returns non-zero when already enabled, ignore

echo "[7/7] Check the configuration and restart lighttpd"
lighttpd -tt -f /etc/lighttpd/lighttpd.conf
systemctl restart lighttpd

echo
echo "Installation complete, open: http://$(hostname -I | awk '{print $1}')/perf/"
echo "Background processing log: journalctl -u $SERVICE_UNIT -f"
