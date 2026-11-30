#!/bin/bash
# build_package.sh - 生成 perf 火焰图分析网页服务的安装包（在开发机上运行，不需要 root）
#
# 安装包把部署到另一台 Ubuntu 虚拟机所需的东西打在一起：
#   perfAnalyzer 工程（perf_analyzer、script/gen_flame.sh、web/ 网页和 worker）、FlameGraph、
#   主机版 perf 及其依赖库、交叉编译工具链、未 strip 的符号目录（rootfs_partition_unstripped）
# 在目标机上解压后执行 sudo ./setup.sh 安装（见 package/README.md）。
#
# 用法：
#   ./build_package.sh                              默认内容，输出到 <工程目录>/dist/
#   ./build_package.sh -s "rootfs_newarm"           只打包 SS 的符号目录
#   ./build_package.sh -s "rootfs_newarm rootfs_arm64-short rootfs_arm64-full"   加上 E3 完整版（约 1.1 GB）
#   ./build_package.sh -s none -t none              不含符号目录和工具链（约 20 MB，符号目录可在网页上传）
#   ./build_package.sh -o /data/release             指定输出目录
#
# 路径可用环境变量覆盖：FLAMEGRAPH、G4_DIR、PERF_BIN（perf 的 ELF 程序，不是 Ubuntu 的包装脚本）

set -euo pipefail

HERE=$(cd "$(dirname "$0")" && pwd)
PROJECT_DIR=$(dirname "$HERE")        # perfAnalyzer 工程根目录（本脚本在其 package/ 下）
FLAMEGRAPH=${FLAMEGRAPH:-/home/hejr/FlameGraph}
G4_DIR=${G4_DIR:-/home/hejr/workspace/facsplat_sw/G4_small}
TOOLCHAINS="/opt/arm-buildroot-linux-gnueabihf_sdk-buildroot"
SYMFS_LIST="rootfs_newarm rootfs_arm64-short"
OUT_DIR="$PROJECT_DIR/dist"

log()  { echo "[$(date '+%H:%M:%S')] $*"; }
die()  { echo "[$(date '+%H:%M:%S')] 错误: $*" >&2; exit 1; }

usage() {
    cat << EOF
用法: $0 [选项]
  -s 列表   打包的符号目录（$G4_DIR 下的 rootfs 名称，空格分隔；none = 不打包）
            默认 "$SYMFS_LIST"
  -t 列表   打包的交叉编译工具链目录（空格分隔；none = 不打包），默认 "$TOOLCHAINS"
  -o 目录   输出目录（默认 $OUT_DIR）
  -h        显示帮助
EOF
}

while getopts "s:t:o:h" opt; do
    case "$opt" in
        s) SYMFS_LIST=$OPTARG ;;
        t) TOOLCHAINS=$OPTARG ;;
        o) OUT_DIR=$OPTARG ;;
        h) usage; exit 0 ;;
        *) usage; exit 1 ;;
    esac
done
[ "$SYMFS_LIST" = none ] && SYMFS_LIST=""
[ "$TOOLCHAINS" = none ] && TOOLCHAINS=""

# ---------------------------------------------------------------------------
# 检查输入
# ---------------------------------------------------------------------------
[ -f "$PROJECT_DIR/Makefile" ] && [ -f "$PROJECT_DIR/script/gen_flame.sh" ] && [ -x "$PROJECT_DIR/web/install.sh" ] ||
    die "工程目录不完整：$PROJECT_DIR（需要 Makefile、script/gen_flame.sh、web/install.sh）"
[ -x "$FLAMEGRAPH/flamegraph.pl" ] || die "找不到 $FLAMEGRAPH/flamegraph.pl"
[ -x "$HERE/setup.sh" ] || die "找不到 $HERE/setup.sh"
for tc in $TOOLCHAINS; do
    [ -d "$tc/bin" ] || die "工具链目录不存在：$tc"
done
for r in $SYMFS_LIST; do
    [ -d "$G4_DIR/$r/rootfs_partition_unstripped" ] || die "符号目录不存在：$G4_DIR/$r/rootfs_partition_unstripped"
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
    --exclude="$P/build" --exclude="$P/report" --exclude="$P/dist" --exclude="$P/perf_analyzer" \
    --exclude='*.o' --exclude='*.d' --exclude="$P/web/www/cgi-bin/*.cgi" --exclude="$P/web/cgi-src/.config" \
    "$P" | tar -C "$B/src" -xf -
[ "$P" = perfAnalyzer ] || mv "$B/src/$P" "$B/src/perfAnalyzer"

tar -C "$(dirname "$FLAMEGRAPH")" -cf - --exclude="$(basename "$FLAMEGRAPH")/.git" \
    --exclude="$(basename "$FLAMEGRAPH")/perf.data" "$(basename "$FLAMEGRAPH")" | tar -C "$B/src" -xf -
[ "$(basename "$FLAMEGRAPH")" = FlameGraph ] || mv "$B/src/$(basename "$FLAMEGRAPH")" "$B/src/FlameGraph"

cp "$HERE/setup.sh" "$B/setup.sh"
cp "$HERE/README.md" "$B/README.md"
chmod 755 "$B/setup.sh"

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
{
    echo "生成时间:   $(date '+%Y-%m-%d %H:%M:%S')"
    echo "生成环境:   $(lsb_release -ds 2>/dev/null || uname -sr)，$(uname -m)"
    echo "perf:       $("$PERF_BIN" --version 2>&1)（依赖库 $(ls "$B/perf/lib" | wc -l) 个）"
    for tc in $TOOLCHAINS; do
        gcc=$(find "$tc/bin" -maxdepth 1 -name '*-gcc' ! -name '*-cc*' | sort | head -n 1)
        echo "工具链:     /opt/$(basename "$tc")（$("$gcc" --version 2>/dev/null | head -n 1)）"
    done
    [ -n "$TOOLCHAINS" ] || echo "工具链:     （未打包）"
    for r in $SYMFS_LIST; do
        app="$G4_DIR/$r/rootfs_partition_unstripped/opt/ApplicationServices/ApplicationServices"
        if [ -f "$app" ]; then
            echo "符号目录:   $r（ApplicationServices 编译时间 $(date -r "$app" '+%Y-%m-%d %H:%M')，md5 $(md5sum "$app" | cut -d' ' -f1)）"
        else
            echo "符号目录:   $r"
        fi
    done
    [ -n "$SYMFS_LIST" ] || echo "符号目录:   （未打包，可在网页上传）"
} > "$B/MANIFEST.txt"
sed 's/^/    /' "$B/MANIFEST.txt"

# ---------------------------------------------------------------------------
# 打包：工具链和符号目录很大，不复制，直接从原位置打进包里（--transform 改成包内路径）
# ---------------------------------------------------------------------------
args=(-C "$STAGE" "$NAME")
for tc in $TOOLCHAINS; do
    base=$(basename "$tc")
    re=$(printf '%s' "$base" | sed 's/[.[\*^$]/\\&/g')
    # S：不修改符号链接的目标
    args+=(--transform "s,^$re/,$NAME/toolchain/$base/,S" -C "$(dirname "$tc")" "$base/")
done
for r in $SYMFS_LIST; do
    re=$(printf '%s' "$r" | sed 's/[.[\*^$]/\\&/g')
    args+=(--transform "s,^$re/,$NAME/G4/$r/,S" -C "$G4_DIR" "$r/rootfs_partition_unstripped")
done

pkg="$OUT_DIR/$NAME.tar.gz"
log "打包 $pkg（工具链和符号目录较大，需要几分钟）"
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
