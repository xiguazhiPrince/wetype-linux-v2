#!/usr/bin/env bash
# 下载并解包 LLVM 16 的 libc++ / libc++abi / libunwind 运行时。
#
# 为什么需要：引擎镜像是 macOS libc++ 16 编译的（[abi:v160006]），
# Ubuntu 自带的 libc++（22）在 std::thread 的 __thread_struct 上 ABI
# 不兼容，线程退出会崩在 __nptl_deallocate_tsd。宿主必须链接 16 版运行时。
#
# 用法：
#   tools/fetch-llvm16.sh
#   LLVM16_PREFIX=/opt/llvm16 tools/fetch-llvm16.sh
#   WETYPE_LLVM16_DEBS=/path/to/debs tools/fetch-llvm16.sh   # 离线，三个 deb 放一起
#
# 可重复执行：deb 已缓存就跳过下载，解包覆盖到 PREFIX，补 libc++.so 等
# 无版本号符号链接（-lc++ / -lunwind 需要）。
set -euo pipefail

PREFIX="${LLVM16_PREFIX:-$HOME/.local/opt/llvm16}"
CACHE="${WETYPE_LLVM16_CACHE:-/tmp/wetype-llvm16-debs}"
LIBDIR="$PREFIX/usr/lib/x86_64-linux-gnu"
PKGS=(libc++1-16 libc++abi1-16 libunwind-16)

if [ -n "${WETYPE_LLVM16_DEBS:-}" ]; then
    CACHE="$WETYPE_LLVM16_DEBS"
fi
mkdir -p "$PREFIX" "$CACHE"

missing=()
for pkg in "${PKGS[@]}"; do
    if ! compgen -G "$CACHE/${pkg}_*.deb" >/dev/null 2>&1; then
        missing+=("$pkg")
    fi
done

if [ "${#missing[@]}" -gt 0 ]; then
    if ! command -v apt-get >/dev/null 2>&1; then
        echo "错误：找不到 apt-get，请把 ${missing[*]} 的 deb 放到 $CACHE 后重跑" >&2
        exit 1
    fi
    echo "下载：${missing[*]}（apt.llvm.org jammy-16 源）"
    if ! (cd "$CACHE" && apt-get download "${missing[@]}"); then
        cat >&2 <<EOF
错误：apt-get download 失败。需要先配置 LLVM jammy-16 源：
  deb http://apt.llvm.org/jammy/ llvm-toolchain-jammy-16 main
或者手动下载 ${missing[*]} 三个 deb 放到 $CACHE（设置 WETYPE_LLVM16_DEBS）。
EOF
        exit 1
    fi
fi

for deb in "$CACHE"/*.deb; do
    [ -f "$deb" ] || continue
    echo "解包：$(basename "$deb")"
    dpkg-deb -x "$deb" "$PREFIX"
done

if [ ! -f "$LIBDIR/libc++.so.1.0" ]; then
    echo "错误：解包后 $LIBDIR/libc++.so.1.0 不存在，deb 可能不完整" >&2
    exit 1
fi
ln -sfn libc++.so.1.0 "$LIBDIR/libc++.so"
ln -sfn libc++abi.so.1.0 "$LIBDIR/libc++abi.so"
ln -sfn libunwind.so.1.0 "$LIBDIR/libunwind.so"

echo "libc++16 已就绪：$LIBDIR"
echo "重新构建：make -s wetype"