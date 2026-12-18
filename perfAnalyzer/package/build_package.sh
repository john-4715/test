#!/bin/bash
# build_package.sh - 生成 perf 火焰图分析网页服务的安装包（在开发机上运行，不需要 root）
#
# 安装包把部署到另一台 Ubuntu 虚拟机所需的东西打在一起：
#   perfAnalyzer 工程（perf_analyzer、script/gen_flame.sh、web/ 网页和 worker）、FlameGraph、
#   主机版 perf 及其依赖库、交叉编译工具链
# 符号表不打包，部署后在网页上传 G4 编译生成的 <rootfs>.syms.tar.gz。
# 在目标机上解压后执行 sudo ./setup.sh 安装（见 package/README.md）。
# 安装包里带有卸载脚本：在解压出的目录中执行 sudo ./uninstall.sh。
#
# 用法：
#   ./build_package.sh                              默认内容，输出到 <工程目录>/dist/
#   ./build_package.sh -t none                      不含工具链（约 20 MB）
#   ./build_package.sh -o /data/release             指定输出目录
#
# 路径可用环境变量覆盖：FLAMEGRAPH、PERF_BIN（perf 的 ELF 程序，不是 Ubuntu 的包装脚本）

set -euo pipefail

HERE=$(cd "$(dirname "$0")" && pwd)
PROJECT_DIR=$(dirname "$HERE")        # perfAnalyzer 工程根目录（本脚本在其 package/ 下）
FLAMEGRAPH=${FLAMEGRAPH:-/home/hejr/FlameGraph}
TOOLCHAINS="/opt/arm-buildroot-linux-gnueabihf_sdk-buildroot"
OUT_DIR="$PROJECT_DIR/dist"

log()  { echo "[$(date '+%H:%M:%S')] $*"; }
die()  { echo "[$(date '+%H:%M:%S')] 错误: $*" >&2; exit 1; }

usage() {
    cat << EOF
用法: $0 [选项]
  -t 列表   打包的交叉编译工具链目录（空格分隔；none = 不打包），默认 "$TOOLCHAINS"
  -o 目录   输出目录（默认 $OUT_DIR）
  -h        显示帮助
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
# 检查输入
# ---------------------------------------------------------------------------
[ -x "$HERE/uninstall.sh" ] || die "找不到 $HERE/uninstall.sh"
[ -f "$PROJECT_DIR/Makefile" ] && [ -f "$PROJECT_DIR/script/gen_flame.sh" ] && [ -x "$PROJECT_DIR/web/install.sh" ] ||
    die "工程目录不完整：$PROJECT_DIR（需要 Makefile、script/gen_flame.sh、web/install.sh）"
[ -x "$FLAMEGRAPH/flamegraph.pl" ] || die "找不到 $FLAMEGRAPH/flamegraph.pl"
[ -x "$HERE/setup.sh" ] || die "找不到 $HERE/setup.sh"
for tc in $TOOLCHAINS; do
    [ -d "$tc/bin" ] || die "工具链目录不存在：$tc"
done

# perf：Ubuntu 的 /usr/bin/perf 是包装脚本，真正的程序在 /usr/lib/linux-tools/<内核版本>/perf
if [ -z "${PERF_BIN:-}" ]; then
    PERF_BIN=/usr/lib/linux-tools/$(uname -r)/perf
    [ -e "$PERF_BIN" ] || PERF_BIN=$(ls -d /usr/lib/linux-tools/*/perf 2>/dev/null | sort -V | tail -n 1)
fi
PERF_BIN=$(readlink -f "$PERF_BIN" 2>/dev/null || true)
[ -n "$PERF_BIN" ] && file "$PERF_BIN" | grep -q ELF || die "找不到 perf 程序（可用 PERF_BIN=<路径> 指定）"

NAME=perf-web-bundle-$(date +%Y%m%d)
mkdir -p "$OUT_DIR"
OUT_DIR=$(cd "$OUT_DIR" && pwd)
STAGE=$(mktemp -d "$OUT_DIR/.stage.XXXXXX")
trap 'rm -rf "$STAGE"' EXIT
B="$STAGE/$NAME"
mkdir -p "$B/src" "$B/perf/lib"

# ---------------------------------------------------------------------------
# 小的部分复制到暂存目录
# ---------------------------------------------------------------------------
log "复制 perfAnalyzer 工程、FlameGraph"
# 编译产物、生成的安装包和本机的示例输出不打包（目标机上重新编译）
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
# uninstall.sh 中的工具链名称改成本次打包的工具链（--toolchain 时删除）
tcs=""
for tc in $TOOLCHAINS; do tcs="$tcs $(basename "$tc")"; done
[ -n "${tcs# }" ] && sed "s|^TOOLCHAINS=.*|TOOLCHAINS=\"${tcs# }\"|" "$HERE/uninstall.sh" > "$B/uninstall.sh" ||
    cp "$HERE/uninstall.sh" "$B/uninstall.sh"
cp "$HERE/README.md" "$B/README.md"
chmod 755 "$B/setup.sh" "$B/uninstall.sh"

log "复制 perf（$PERF_BIN）和依赖库"
cp "$PERF_BIN" "$B/perf/perf.bin"
chmod 755 "$B/perf/perf.bin"
# glibc 自身的库目标机一定有，不打包；其余的由 setup.sh 只在目标机缺少时使用
ldd "$PERF_BIN" | awk '/=> \// {print $3}' | while read -r lib; do
    so=$(basename "$lib")
    case "$so" in
        libc.so.*|libm.so.*|libpthread.so.*|libdl.so.*|librt.so.*|ld-linux*|libresolv.so.*) continue ;;
    esac
    cp -L "$lib" "$B/perf/lib/$so"
done

# ---------------------------------------------------------------------------
# 清单
# ---------------------------------------------------------------------------
VJ=$PROJECT_DIR/web/www/version.json
{
    echo "版本:       $(sed -n 's/.*"version": *"\([^"]*\)".*/\1/p' "$VJ")（作者 $(sed -n 's/.*"author": *"\([^"]*\)".*/\1/p' "$VJ")）"
    echo "生成时间:   $(date '+%Y-%m-%d %H:%M:%S')"
    echo "生成环境:   $(lsb_release -ds 2>/dev/null || uname -sr)，$(uname -m)"
    echo "perf:       $("$PERF_BIN" --version 2>&1)（依赖库 $(ls "$B/perf/lib" | wc -l) 个）"
    for tc in $TOOLCHAINS; do
        gcc=$(find "$tc/bin" -maxdepth 1 -name '*-gcc' ! -name '*-cc*' | sort | head -n 1)
        echo "工具链:     /opt/$(basename "$tc")（$("$gcc" --version 2>/dev/null | head -n 1)）"
    done
    [ -n "$TOOLCHAINS" ] || echo "工具链:     （未打包）"
    echo "符号表:     （不打包，在网页上传 G4 编译生成的 <rootfs>.syms.tar.gz）"
} > "$B/MANIFEST.txt"
sed 's/^/    /' "$B/MANIFEST.txt"

# ---------------------------------------------------------------------------
# 打包：工具链很大，不复制，直接从原位置打进包里（--transform 改成包内路径）
# ---------------------------------------------------------------------------
args=(-C "$STAGE" "$NAME")
for tc in $TOOLCHAINS; do
    base=$(basename "$tc")
    re=$(printf '%s' "$base" | sed 's/[.[\*^$]/\\&/g')
    # S：不修改符号链接的目标
    args+=(--transform "s,^$re/,$NAME/toolchain/$base/,S" -C "$(dirname "$tc")" "$base/")
done

pkg="$OUT_DIR/$NAME.tar.gz"
log "打包 $pkg（工具链较大，需要几分钟）"
# 属主统一为 root，目标机上用 sudo 解压时不会出现开发机的用户 ID
tar --owner=0 --group=0 --numeric-owner -czf "$pkg.part" "${args[@]}"
mv "$pkg.part" "$pkg"
(cd "$OUT_DIR" && sha256sum "$NAME.tar.gz" > "$NAME.tar.gz.sha256")

log "完成：$pkg（$(du -h "$pkg" | cut -f1)）"
log "校验：$pkg.sha256"
echo
echo "在目标机上："
echo "    sha256sum -c $NAME.tar.gz.sha256"
echo "    tar -xzf $NAME.tar.gz && cd $NAME && sudo ./setup.sh"
echo "    卸载：cd $NAME && sudo ./uninstall.sh"
