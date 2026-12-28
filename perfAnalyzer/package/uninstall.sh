#!/bin/bash
# uninstall.sh - uninstall the perf flame graph analysis web service installed by setup.sh (standalone, no full bundle needed)
#
# Deleted by default:
#   web service  /var/www/html/perf, lighttpd configuration 20-perf-web.conf (mod_cgi stays enabled)
#   worker       perf-web-worker.{path,service}, /usr/local/lib/perf-web, /etc/perf-web
#   programs     /opt/perf-web (perfAnalyzer, FlameGraph, perf)
#   perf link    /usr/local/bin/perf (deleted only when it points to /opt/perf-web)
# Kept by default (delete with an option):
#   job data and symbol tables uploaded in the web page  /var/lib/perf-web          --purge
#   cross toolchain                                      /opt/<toolchain name>      --toolchain
# Packages installed with apt (lighttpd, g++, etc.) are not removed; other programs may use them too.
#
# Usage:
#   sudo ./uninstall.sh                  uninstall, keep job data and toolchain
#   sudo ./uninstall.sh --purge          also delete job data and uploaded symbol tables
#   sudo ./uninstall.sh --all            also delete job data and the cross toolchain
#   sudo ./uninstall.sh --toolchain      also delete the cross toolchain
#   add -y to skip the confirmation

set -uo pipefail

PREFIX=/opt/perf-web
WEB_DEST=/var/www/html/perf
LIB_DIR=/usr/local/lib/perf-web
ETC_DIR=/etc/perf-web
WORKER_CONF=$ETC_DIR/perf-web.conf
LIGHTTPD_CONF=/etc/lighttpd/conf-available/20-perf-web.conf
UNITS="perf-web-worker.path perf-web-worker.service"
# Cross toolchains installed under /opt by setup.sh (build_package.sh rewrites this line with the toolchains actually packed)
TOOLCHAINS="arm-buildroot-linux-gnueabihf_sdk-buildroot"

PURGE=0
DEL_TOOLCHAIN=0
YES=0

log()  { echo "[$(date '+%H:%M:%S')] $*"; }
warn() { echo "[$(date '+%H:%M:%S')] WARNING: $*" >&2; }
die()  { echo "[$(date '+%H:%M:%S')] ERROR: $*" >&2; exit 1; }
usage() { sed -n '2,/^$/p' "$0" | sed 's/^# \{0,1\}//'; }

while [ $# -gt 0 ]; do
    case "$1" in
        --purge) PURGE=1 ;;
        --toolchain) DEL_TOOLCHAIN=1 ;;
        --all) PURGE=1; DEL_TOOLCHAIN=1 ;;
        -y|--yes) YES=1 ;;
        -h|--help) usage; exit 0 ;;
        *) usage; die "unknown argument: $1" ;;
    esac
    shift
done

[ "$(id -u)" -eq 0 ] || die "run as root: sudo $0 $*"

# Data directory: taken from the worker configuration, only paths under /var/lib are accepted, to avoid deleting the wrong thing when the configuration is broken
DATA_DIR=/var/lib/perf-web
if [ -f "$WORKER_CONF" ]; then
    d=$(sed -n 's/^DATA_DIR=//p' "$WORKER_CONF" | tail -n 1 | tr -d '"'"'"' ')
    case "$d" in
        /var/lib/?*) case "$d" in *..*) ;; *) DATA_DIR=$d ;; esac ;;
        "") ;;
        *) warn "DATA_DIR=$d in the configuration is not under /var/lib, --purge deletes only the default $DATA_DIR" ;;
    esac
fi

# ---------------------------------------------------------------------------
# List what will be deleted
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
    log "No installed perf flame graph analysis service found, nothing to uninstall"
    exit 0
fi

echo "Will delete:"
for t in "${targets[@]}"; do
    if [ -d "$t" ] && [ ! -L "$t" ]; then
        echo "    $t ($(du -sh "$t" 2>/dev/null | cut -f1))"
    else
        echo "    $t"
    fi
done
echo "Will keep:"
[ "$PURGE" -eq 1 ] || { [ -d "$DATA_DIR" ] && echo "    $DATA_DIR (job data, uploaded symbol tables; delete with --purge)"; }
if [ "$DEL_TOOLCHAIN" -eq 0 ]; then
    for tc in $TOOLCHAINS; do
        [ -d "/opt/$tc" ] && echo "    /opt/$tc (cross toolchain; delete with --toolchain)"
    done
fi
echo "    packages installed with apt (lighttpd, g++, etc.)"

if [ "$YES" -eq 0 ]; then
    [ -t 0 ] || die "when not running interactively, add -y to confirm"
    read -r -p "Uninstall? [y/N] " ans
    case "$ans" in y|Y|yes|YES) ;; *) log "Cancelled"; exit 0 ;; esac
fi

# ---------------------------------------------------------------------------
# Uninstall
# ---------------------------------------------------------------------------
log "Stopping and removing the worker"
for u in $UNITS; do
    systemctl disable --now "$u" > /dev/null 2>&1 || true
    rm -f "/etc/systemd/system/$u"
done
systemctl daemon-reload 2>/dev/null || true
systemctl reset-failed perf-web-worker.service > /dev/null 2>&1 || true

log "Removing the web pages and lighttpd configuration"
if command -v lighty-disable-mod > /dev/null 2>&1; then
    lighty-disable-mod perf-web > /dev/null 2>&1 || true
fi
rm -f /etc/lighttpd/conf-enabled/20-perf-web.conf "$LIGHTTPD_CONF"
rm -rf "$WEB_DEST" "$LIB_DIR" "$ETC_DIR"
if systemctl is-active --quiet lighttpd 2>/dev/null; then
    systemctl restart lighttpd || warn "lighttpd restart failed (journalctl -u lighttpd)"
fi

log "Deleting $PREFIX"
[ -n "$PERF_LINK" ] && rm -f "$PERF_LINK"
rm -rf "$PREFIX"

if [ "$PURGE" -eq 1 ]; then
    log "Deleting job data $DATA_DIR"
    rm -rf "$DATA_DIR"
fi
for tc in "${tc_dirs[@]}"; do
    log "Deleting cross toolchain $tc"
    rm -rf "$tc"
done

echo
log "Uninstall complete"
[ "$PURGE" -eq 0 ] && [ -d "$DATA_DIR" ] && log "Job data kept in $DATA_DIR (when no longer needed: sudo rm -rf $DATA_DIR)"
if [ "$DEL_TOOLCHAIN" -eq 0 ]; then
    for tc in $TOOLCHAINS; do
        [ -d "/opt/$tc" ] && log "Cross toolchain kept in /opt/$tc (when no longer needed: sudo rm -rf /opt/$tc)"
    done
fi
command -v perf > /dev/null 2>&1 || log "The system no longer has a perf command (the perf from the bundle was used before)"
exit 0
