#!/bin/bash
# build_package.sh - build the install bundle of the perf flame graph analysis web service (run on the development machine, no root needed)
#
# The bundle packs together everything needed to deploy to another Ubuntu VM:
#   perfAnalyzer project (perf_analyzer, script/gen_flame.sh, web/ pages and worker), FlameGraph,
#   host perf and its libraries, cross toolchain
# Symbol tables are not packed; after deployment, upload the <rootfs>.syms.tar.gz built by G4 in the web page.
# On the target machine, extract it and run sudo ./setup.sh to install (see package/README.md).
# The bundle includes an uninstall script: run sudo ./uninstall.sh in the extracted directory.
#
# Usage:
#   ./build_package.sh                              default contents, output to <project dir>/dist/
#   ./build_package.sh -t none                      without toolchain (about 20 MB)
#   ./build_package.sh -o /data/release             give the output directory
#
# Paths can be overridden with environment variables: FLAMEGRAPH, PERF_BIN (the perf ELF program, not Ubuntu's wrapper script)

set -euo pipefail

HERE=$(cd "$(dirname "$0")" && pwd)
PROJECT_DIR=$(dirname "$HERE")        # perfAnalyzer project root (this script is in its package/)
FLAMEGRAPH=${FLAMEGRAPH:-/home/hejr/FlameGraph}
TOOLCHAINS="/opt/arm-buildroot-linux-gnueabihf_sdk-buildroot"
OUT_DIR="$PROJECT_DIR/dist"

log()  { echo "[$(date '+%H:%M:%S')] $*"; }
die()  { echo "[$(date '+%H:%M:%S')] ERROR: $*" >&2; exit 1; }

usage() {
    cat << EOF
Usage: $0 [options]
  -t list   cross toolchain directories to pack (space separated; none = do not pack), default "$TOOLCHAINS"
  -o dir    output directory (default $OUT_DIR)
  -h        show help
EOF
}

while getopts "t:o:h" opt; do
    case "$opt" in
        t) TOOLCHAINS=$OPTARG ;;
        o) OUT_DIR=$OPTARG ;;
        h) usage; exit 0 ;;
        *) usage; exit 1 ;;
    esac
done
[ "$TOOLCHAINS" = none ] && TOOLCHAINS=""

# ---------------------------------------------------------------------------
# Check the inputs
# ---------------------------------------------------------------------------
[ -x "$HERE/uninstall.sh" ] || die "cannot find $HERE/uninstall.sh"
[ -f "$PROJECT_DIR/Makefile" ] && [ -f "$PROJECT_DIR/script/gen_flame.sh" ] && [ -x "$PROJECT_DIR/web/install.sh" ] ||
    die "incomplete project directory: $PROJECT_DIR (needs Makefile, script/gen_flame.sh, web/install.sh)"
[ -x "$FLAMEGRAPH/flamegraph.pl" ] || die "cannot find $FLAMEGRAPH/flamegraph.pl"
[ -x "$HERE/setup.sh" ] || die "cannot find $HERE/setup.sh"
for tc in $TOOLCHAINS; do
    [ -d "$tc/bin" ] || die "toolchain directory does not exist: $tc"
done

# perf: Ubuntu's /usr/bin/perf is a wrapper script, the real program is /usr/lib/linux-tools/<kernel version>/perf
if [ -z "${PERF_BIN:-}" ]; then
    PERF_BIN=/usr/lib/linux-tools/$(uname -r)/perf
    [ -e "$PERF_BIN" ] || PERF_BIN=$(ls -d /usr/lib/linux-tools/*/perf 2>/dev/null | sort -V | tail -n 1)
fi
PERF_BIN=$(readlink -f "$PERF_BIN" 2>/dev/null || true)
[ -n "$PERF_BIN" ] && file "$PERF_BIN" | grep -q ELF || die "cannot find the perf program (give it with PERF_BIN=<path>)"

NAME=perf-web-bundle-$(date +%Y%m%d)
mkdir -p "$OUT_DIR"
OUT_DIR=$(cd "$OUT_DIR" && pwd)
STAGE=$(mktemp -d "$OUT_DIR/.stage.XXXXXX")
trap 'rm -rf "$STAGE"' EXIT
B="$STAGE/$NAME"
mkdir -p "$B/src" "$B/perf/lib"

# ---------------------------------------------------------------------------
# Copy the small parts to the staging directory
# ---------------------------------------------------------------------------
log "Copying the perfAnalyzer project and FlameGraph"
# Build output, generated bundles and local sample output are not packed (rebuilt on the target machine)
P=$(basename "$PROJECT_DIR")
tar -C "$(dirname "$PROJECT_DIR")" -cf - \
    --exclude="$P/.git" --exclude="$P/script/latprobe" \
    --exclude="$P/build" --exclude="$P/report" --exclude="$P/dist" --exclude="$P/perf_analyzer" \
    --exclude='*.o' --exclude='*.d' --exclude="$P/web/www/cgi-bin/*.cgi" --exclude="$P/web/cgi-src/.config" \
    "$P" | tar -C "$B/src" -xf -
[ "$P" = perfAnalyzer ] || mv "$B/src/$P" "$B/src/perfAnalyzer"

tar -C "$(dirname "$FLAMEGRAPH")" -cf - --exclude="$(basename "$FLAMEGRAPH")/.git" \
    --exclude="$(basename "$FLAMEGRAPH")/perf.data" "$(basename "$FLAMEGRAPH")" | tar -C "$B/src" -xf -
[ "$(basename "$FLAMEGRAPH")" = FlameGraph ] || mv "$B/src/$(basename "$FLAMEGRAPH")" "$B/src/FlameGraph"

cp "$HERE/setup.sh" "$B/setup.sh"
# Change the toolchain names in uninstall.sh to the toolchains packed this time (deleted with --toolchain)
tcs=""
for tc in $TOOLCHAINS; do tcs="$tcs $(basename "$tc")"; done
[ -n "${tcs# }" ] && sed "s|^TOOLCHAINS=.*|TOOLCHAINS=\"${tcs# }\"|" "$HERE/uninstall.sh" > "$B/uninstall.sh" ||
    cp "$HERE/uninstall.sh" "$B/uninstall.sh"
cp "$HERE/README.md" "$B/README.md"
chmod 755 "$B/setup.sh" "$B/uninstall.sh"

log "Copying perf ($PERF_BIN) and its libraries"
cp "$PERF_BIN" "$B/perf/perf.bin"
chmod 755 "$B/perf/perf.bin"
# The target machine always has glibc's own libraries, so they are not packed; setup.sh uses the others only when the target machine lacks them
ldd "$PERF_BIN" | awk '/=> \// {print $3}' | while read -r lib; do
    so=$(basename "$lib")
    case "$so" in
        libc.so.*|libm.so.*|libpthread.so.*|libdl.so.*|librt.so.*|ld-linux*|libresolv.so.*) continue ;;
    esac
    cp -L "$lib" "$B/perf/lib/$so"
done

# ---------------------------------------------------------------------------
# Manifest
# ---------------------------------------------------------------------------
VJ=$PROJECT_DIR/web/www/version.json
{
    echo "Version:    $(sed -n 's/.*"version": *"\([^"]*\)".*/\1/p' "$VJ") (author $(sed -n 's/.*"author": *"\([^"]*\)".*/\1/p' "$VJ"))"
    echo "Built:      $(date '+%Y-%m-%d %H:%M:%S')"
    echo "Built on:   $(lsb_release -ds 2>/dev/null || uname -sr), $(uname -m)"
    echo "perf:       $("$PERF_BIN" --version 2>&1) ($(ls "$B/perf/lib" | wc -l) libraries)"
    for tc in $TOOLCHAINS; do
        gcc=$(find "$tc/bin" -maxdepth 1 -name '*-gcc' ! -name '*-cc*' | sort | head -n 1)
        echo "Toolchain:  /opt/$(basename "$tc") ($("$gcc" --version 2>/dev/null | head -n 1))"
    done
    [ -n "$TOOLCHAINS" ] || echo "Toolchain:  (not packed)"
    echo "Symbols:    (not packed, upload the <rootfs>.syms.tar.gz built by G4 in the web page)"
} > "$B/MANIFEST.txt"
sed 's/^/    /' "$B/MANIFEST.txt"

# ---------------------------------------------------------------------------
# Pack: the toolchain is large, so it is not copied but packed directly from its location (--transform changes it to the path inside the package)
# ---------------------------------------------------------------------------
args=(-C "$STAGE" "$NAME")
for tc in $TOOLCHAINS; do
    base=$(basename "$tc")
    re=$(printf '%s' "$base" | sed 's/[.[\*^$]/\\&/g')
    # S: do not change the targets of symbolic links
    args+=(--transform "s,^$re/,$NAME/toolchain/$base/,S" -C "$(dirname "$tc")" "$base/")
done

pkg="$OUT_DIR/$NAME.tar.gz"
log "Packing $pkg (the toolchain is large, this takes a few minutes)"
# Owner is root for everything, so extracting with sudo on the target machine does not show user IDs of the development machine
tar --owner=0 --group=0 --numeric-owner -czf "$pkg.part" "${args[@]}"
mv "$pkg.part" "$pkg"
(cd "$OUT_DIR" && sha256sum "$NAME.tar.gz" > "$NAME.tar.gz.sha256")

log "Done: $pkg ($(du -h "$pkg" | cut -f1))"
log "Checksum: $pkg.sha256"
echo
echo "On the target machine:"
echo "    sha256sum -c $NAME.tar.gz.sha256"
echo "    tar -xzf $NAME.tar.gz && cd $NAME && sudo ./setup.sh"
echo "    Uninstall: cd $NAME && sudo ./uninstall.sh"
