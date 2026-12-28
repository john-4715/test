#!/bin/bash
# setup.sh - install the perf flame graph analysis web service (perfAnalyzer/web) and its runtime environment on an Ubuntu VM
#
# Contents of the bundle (made by build_package.sh):
#   src/perfAnalyzer   perfAnalyzer project: perf_analyzer source, script/gen_flame.sh,
#                      web/ (web pages, CGI source, worker, install.sh)
#   src/FlameGraph     flamegraph.pl and other scripts
#   perf/              host perf and its libraries (used when the system has no working perf)
#   toolchain/<name>/  (optional) cross toolchain: for cross-compiling; the web service does not need it
# Symbol tables are not in the bundle: after deployment, upload the <rootfs>.syms.tar.gz built by G4 in the web page
#
# Install locations:
#   /opt/perf-web/{perfAnalyzer,FlameGraph,perf} (the /opt/perf-web/G4 symbol directory of older bundles is deleted on update)
#   /opt/<toolchain name>  same path as on the development machine (the path used in gen_flame.sh and the project Makefile)
#   web pages, CGI, lighttpd configuration, systemd units and /var/lib/perf-web are installed by perfAnalyzer/web/install.sh
#
# Usage (run in the extracted bundle directory):
#   sudo ./setup.sh                    install/update
#   sudo ./setup.sh --no-apt           offline install: do not call apt, only report missing packages
#   sudo ./setup.sh --force-toolchain  overwrite the toolchain directory even if it exists
#   sudo ./setup.sh --user NAME        run the worker as NAME (default: the user running sudo)
#   sudo ./setup.sh uninstall          uninstall the web service and /opt/perf-web (keep job data and toolchain)
#   sudo ./setup.sh purge              same as above, and delete the job data /var/lib/perf-web

set -uo pipefail

BUNDLE=$(cd "$(dirname "$0")" && pwd)
PREFIX=/opt/perf-web
WEB_DIR=$PREFIX/perfAnalyzer/web     # web service source (install.sh deploys from here)
OLD_WEB_DIR=$PREFIX/perf_web         # location used by older bundles (before perf_web was merged into perfAnalyzer)
USE_APT=1
FORCE_TOOLCHAIN=0
WORKER_USER=${SUDO_USER:-}
ACTION=install

# Packages needed to run the web service and gen_flame.sh
APT_PKGS="lighttpd g++ make python3 perl file binutils tar gzip sudo util-linux coreutils"
# The matching commands (cannot continue without them)
NEED_CMDS="lighttpd g++ make python3 perl file sudo flock timeout tar"

log()  { echo "[$(date '+%H:%M:%S')] $*"; }
step() { echo; echo "==== $* ===="; }
warn() { echo "[$(date '+%H:%M:%S')] WARNING: $*" >&2; }
die()  { echo "[$(date '+%H:%M:%S')] ERROR: $*" >&2; exit 1; }

usage() { sed -n '2,/^$/p' "$0" | sed 's/^# \{0,1\}//'; }

while [ $# -gt 0 ]; do
    case "$1" in
        install|uninstall|purge) ACTION=$1 ;;
        --no-apt) USE_APT=0 ;;
        --force-toolchain) FORCE_TOOLCHAIN=1 ;;
        --user) shift; WORKER_USER=${1:-} ;;
        -h|--help) usage; exit 0 ;;
        *) usage; die "unknown argument: $1" ;;
    esac
    shift
done

[ "$(id -u)" -eq 0 ] || die "run as root: sudo $0 $*"
case "$WORKER_USER" in
    ""|root) die "run through sudo as a normal user, or give the worker user with --user (must not be root)" ;;
    *[!A-Za-z0-9._-]*) die "unsupported user name format: $WORKER_USER" ;;
esac
id -u "$WORKER_USER" > /dev/null 2>&1 || die "user does not exist: $WORKER_USER"

# Copy a directory: copy to <dest>.new first, then replace; on failure the original directory stays unchanged
install_tree() {
    local src=$1 dest=$2 owner=$3
    rm -rf "$dest.new"
    mkdir -p "$(dirname "$dest")"
    cp -a "$src" "$dest.new" || { rm -rf "$dest.new"; die "copying $src failed"; }
    chown -R "$owner" "$dest.new"
    rm -rf "$dest"
    mv "$dest.new" "$dest"
}

# ---------------------------------------------------------------------------
# Uninstall
# ---------------------------------------------------------------------------
if [ "$ACTION" != install ]; then
    inst=""
    for f in "$WEB_DIR/install.sh" "$OLD_WEB_DIR/install.sh" "$BUNDLE/src/perfAnalyzer/web/install.sh"; do
        [ -x "$f" ] && { inst=$f; break; }
    done
    if [ -n "$inst" ]; then
        SUDO_USER=$WORKER_USER "$inst" "$ACTION" || warn "error uninstalling the web service"
    fi
    if [ -L /usr/local/bin/perf ] && [ "$(readlink /usr/local/bin/perf)" = "$PREFIX/perf/perf" ]; then
        rm -f /usr/local/bin/perf
    fi
    rm -rf "$PREFIX"
    log "Deleted $PREFIX"
    for tc in "$BUNDLE"/toolchain/*/; do
        [ -d "$tc" ] && log "Cross toolchain kept in /opt/$(basename "$tc"); when no longer needed run: sudo rm -rf /opt/$(basename "$tc")"
    done
    exit 0
fi

[ -x "$BUNDLE/src/perfAnalyzer/web/install.sh" ] && [ -d "$BUNDLE/src/FlameGraph" ] ||
    die "$BUNDLE is not a complete bundle (src/perfAnalyzer/web or src/FlameGraph missing)"
[ "$(uname -m)" = x86_64 ] || warn "this machine is $(uname -m), the perf and toolchain in the bundle are x86_64 versions"

log "Bundle: $BUNDLE"
[ -f "$BUNDLE/MANIFEST.txt" ] && sed 's/^/    /' "$BUNDLE/MANIFEST.txt"

# ---------------------------------------------------------------------------
step "[1/7] Check required packages"
# ---------------------------------------------------------------------------
missing=""
for p in $APT_PKGS; do
    dpkg -s "$p" > /dev/null 2>&1 || missing="$missing $p"
done
if [ -n "$missing" ]; then
    if [ "$USE_APT" -eq 1 ]; then
        log "Installing:$missing"
        export DEBIAN_FRONTEND=noninteractive
        # shellcheck disable=SC2086
        if ! apt-get install -y $missing; then
            log "Install failed, updating the package sources and retrying"
            # shellcheck disable=SC2086
            apt-get update && apt-get install -y $missing || warn "apt install failed, check the network or the package sources"
        fi
    else
        warn "missing packages:$missing (--no-apt: install them manually)"
    fi
else
    log "All packages present"
fi
for c in $NEED_CMDS; do
    command -v "$c" > /dev/null 2>&1 || die "command $c not found, install it first (apt-get install$missing)"
done

# lighttpd uses port 80; when another service occupies it the web page cannot be reached
if command -v ss > /dev/null 2>&1; then
    owner=$(ss -ltnpH 'sport = :80' 2>/dev/null | sed -n 's/.*users:(("\([^"]*\)".*/\1/p' | head -n 1)
    [ -n "$owner" ] && [ "$owner" != lighttpd ] && warn "port 80 is already used by $owner, lighttpd will not start (stop $owner or change server.port in /etc/lighttpd/lighttpd.conf)"
fi

# ---------------------------------------------------------------------------
step "[2/7] Cross toolchain"
# ---------------------------------------------------------------------------
found_tc=0
for tc in "$BUNDLE"/toolchain/*/; do
    [ -d "$tc" ] || continue
    found_tc=1
    name=$(basename "$tc")
    dest="/opt/$name"
    if [ -d "$dest" ] && [ "$FORCE_TOOLCHAIN" -eq 0 ]; then
        log "$dest already exists, skipping (add --force-toolchain to overwrite)"
    else
        log "Installing $dest (about $(du -sh "$tc" | cut -f1))"
        install_tree "$tc" "$dest" root:root
    fi
    gcc=$(find "$dest/bin" -maxdepth 1 -name '*-gcc' ! -name '*-cc*' | sort | head -n 1)
    if [ -n "$gcc" ] && "$gcc" --version > /dev/null 2>&1; then
        log "  $(basename "$gcc"): $("$gcc" --version | head -n 1)"
    else
        warn "the compiler in $dest cannot run"
    fi
done
[ "$found_tc" -eq 1 ] || log "No toolchain in the bundle, skipping (gen_flame.sh will not be able to check the version of the program on the board)"

# ---------------------------------------------------------------------------
step "[3/7] Install perfAnalyzer, FlameGraph to $PREFIX"
# ---------------------------------------------------------------------------
mkdir -p "$PREFIX"
chmod 755 "$PREFIX"
# perfAnalyzer is built by the worker user (make writes build/, web/cgi-src/), so the worker user owns it
install_tree "$BUNDLE/src/perfAnalyzer" "$PREFIX/perfAnalyzer" "$WORKER_USER:$WORKER_USER"
install_tree "$BUNDLE/src/FlameGraph" "$PREFIX/FlameGraph" root:root
log "perfAnalyzer (with web/) and FlameGraph installed"
# G4 symbol directory installed by older bundles: the web page only uses uploaded symbol tables, no longer needed
if [ -d "$PREFIX/G4" ]; then
    log "Deleting the symbol directory of the older bundle $PREFIX/G4 (about $(du -sh "$PREFIX/G4" | cut -f1); the web page now only uses uploaded symbol tables)"
    rm -rf "${PREFIX:?}/G4"
fi
log "Symbol tables are not in the bundle: after deployment, upload the <rootfs>.syms.tar.gz built by G4 under \"Symbol Table\" in the web page"

# ---------------------------------------------------------------------------
step "[4/7] perf"
# ---------------------------------------------------------------------------
# Ubuntu's /usr/bin/perf is a wrapper script that only looks for linux-tools matching the running kernel and exits with an error when not found
perf_works() { "$1" --version > /dev/null 2>&1; }
sys_perf=$(command -v perf 2>/dev/null || true)
if [ -n "$sys_perf" ] && [ "$(readlink -f "$sys_perf")" != "$(readlink -f "$PREFIX/perf/perf" 2>/dev/null)" ] &&
   perf_works "$sys_perf"; then
    log "Using the system perf: $sys_perf ($("$sys_perf" --version 2>&1))"
elif [ -x "$BUNDLE/perf/perf.bin" ]; then
    mkdir -p "$PREFIX/perf/lib"
    install -m 755 "$BUNDLE/perf/perf.bin" "$PREFIX/perf/perf.bin"
    # Install only the libraries the system lacks, so existing system versions are not replaced
    nolib=""
    for so in $(ldd "$PREFIX/perf/perf.bin" 2>/dev/null | awk '/not found/ {print $1}'); do
        if [ -f "$BUNDLE/perf/lib/$so" ]; then
            install -m 644 "$BUNDLE/perf/lib/$so" "$PREFIX/perf/lib/$so"
            log "  Adding library $so"
        else
            nolib="$nolib $so"
        fi
    done
    cat > "$PREFIX/perf/perf" << EOF
#!/bin/sh
# perf shipped with the bundle (generated by setup.sh); lib/ holds only the libraries the system lacks
LD_LIBRARY_PATH=$PREFIX/perf/lib\${LD_LIBRARY_PATH:+:\$LD_LIBRARY_PATH} exec $PREFIX/perf/perf.bin "\$@"
EOF
    chmod 755 "$PREFIX/perf/perf"
    # /usr/local/bin comes before /usr/bin in PATH (including the default PATH of systemd services)
    ln -sf "$PREFIX/perf/perf" /usr/local/bin/perf
    if perf_works /usr/local/bin/perf; then
        log "Using the perf shipped with the bundle: /usr/local/bin/perf ($(/usr/local/bin/perf --version 2>&1))"
    else
        [ -n "$nolib" ] && warn "perf is missing libraries:$nolib"
        warn "the perf shipped with the bundle cannot run, install a perf matching the kernel: sudo apt-get install linux-tools-generic linux-tools-\$(uname -r)"
    fi
else
    warn "no working perf found, flame graphs cannot be generated: sudo apt-get install linux-tools-generic linux-tools-\$(uname -r)"
fi

# ---------------------------------------------------------------------------
step "[5/7] Build perf_analyzer (host version)"
# ---------------------------------------------------------------------------
sudo -u "$WORKER_USER" make -s -C "$PREFIX/perfAnalyzer" || die "perf_analyzer build failed"
file "$PREFIX/perfAnalyzer/build/perf_analyzer" | grep -q 'x86-64' || warn "perf_analyzer is not an x86-64 program"

# ---------------------------------------------------------------------------
step "[6/7] Configure and install the web service (lighttpd, CGI, worker)"
# ---------------------------------------------------------------------------
# New install: change the paths in the worker configuration template to the install locations on this machine
conf_tpl="$WEB_DIR/worker/perf-web.conf"
sed -i -e "s|^ANALYZER_DIR=.*|ANALYZER_DIR=$PREFIX/perfAnalyzer|" \
       -e "s|^FLAMEGRAPH=.*|FLAMEGRAPH=$PREFIX/FlameGraph|" "$conf_tpl"
# Already installed: install.sh keeps the existing configuration; only fix paths that point to directories that do not exist
conf=/etc/perf-web/perf-web.conf
if [ -f "$conf" ]; then
    for kv in "ANALYZER_DIR=$PREFIX/perfAnalyzer" "FLAMEGRAPH=$PREFIX/FlameGraph"; do
        key=${kv%%=*}
        cur=$(sed -n "s|^$key=||p" "$conf" | tail -n 1)
        if [ ! -d "$cur" ]; then
            sed -i "s|^$key=.*|$kv|" "$conf"
            log "  $conf: $key changed from ${cur:-(empty)} to ${kv#*=}"
        fi
    done
fi
SUDO_USER=$WORKER_USER "$WEB_DIR/install.sh" || die "web service installation failed"
# Older bundles installed the web service in $OLD_WEB_DIR; the deployed files were overwritten above, delete the old source directory
if [ -d "$OLD_WEB_DIR" ]; then
    rm -rf "$OLD_WEB_DIR"
    log "Deleted the old directory $OLD_WEB_DIR (the web service is now in $WEB_DIR)"
fi

# ---------------------------------------------------------------------------
step "[7/7] Check"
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
    if check_url "$u" > /dev/null; then log "  $u OK"; else warn "$u cannot be reached (journalctl -u lighttpd)"; ok=0; fi
done
systemctl is-active --quiet perf-web-worker.path && log "  perf-web-worker.path started" ||
    { warn "perf-web-worker.path is not running (systemctl status perf-web-worker.path)"; ok=0; }
command -v perf > /dev/null 2>&1 && perf --version > /dev/null 2>&1 && log "  perf available" || { warn "perf not available"; ok=0; }
if [ -f /var/lib/perf-web/symfs/rootfs_syms/.perf-syms ]; then
    log "  Symbol tables: $(sed -n 's/.*"name": "\([^"]*\)".*/\1/p' /var/lib/perf-web/symfs/status.json 2>/dev/null)"
else
    log "  Symbol tables: not uploaded (upload the <rootfs>.syms.tar.gz built by G4 under \"Symbol Table\" in the web page)"
fi

ip=$(hostname -I 2>/dev/null | awk '{print $1}')
echo
if [ "$ok" -eq 1 ]; then
    log "Installation complete: http://${ip:-<this machine IP>}/perf/"
else
    log "Installation complete, with warnings (see above). Web address: http://${ip:-<this machine IP>}/perf/"
fi
log "Background processing log: journalctl -u perf-web-worker.service -f"
command -v ufw > /dev/null 2>&1 && ufw status 2>/dev/null | grep -q 'Status: active' &&
    log "Firewall ufw is enabled; to allow access from other machines open port 80: sudo ufw allow 80/tcp"
exit 0
