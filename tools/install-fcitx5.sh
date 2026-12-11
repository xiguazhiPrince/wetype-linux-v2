#!/usr/bin/env bash
# 安装 wetype 的 fcitx5 插件（可重复执行）。
#
# 重要事实（fcitx5 5.1.19 实测）：
#   fcitx5 不会搜索任何用户级 lib 目录（~/.local/lib/fcitx5、
#   ~/.local/share/fcitx5/lib 等都不行）。插件库路径只有两个来源：
#     1. 编译期前缀（/usr/lib/<triplet>/fcitx5）
#     2. 环境变量 FCITX_ADDON_DIRS
#   所以 --user 安装必须同时设置 FCITX_ADDON_DIRS，否则 fcitx5 -r 后
#   只会看到 "Could not locate library wetype.so for addon wetype"。
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
SCRIPT="$ROOT/tools/install-fcitx5.sh"
MODE="${1:---user}"
SYSTEM_LIB_DIR="/usr/lib/x86_64-linux-gnu/fcitx5"
SYSTEM_ADDON_DIR="/usr/share/fcitx5/addon"

usage() {
    echo "用法: $0 [--user|--system]" >&2
    echo "  --user    安装到 ~/.local（默认），并写 environment.d 设置 FCITX_ADDON_DIRS" >&2
    echo "  --system  安装到 /usr（需要 root）" >&2
    exit 2
}

build_plugin() {
    make -s -C "$ROOT" fcitx5
}

install_user() {
    local lib_dir="${HOME}/.local/lib/fcitx5"
    local addon_dir="${HOME}/.local/share/fcitx5/addon"
    local env_dir="${XDG_CONFIG_HOME:-${HOME}/.config}/environment.d"
    local env_file="${env_dir}/wetype-fcitx5.conf"

    build_plugin
    install -d "$lib_dir" "$addon_dir" "$env_dir"
    install -m 0755 "$ROOT/build/fcitx5/wetype.so" "$lib_dir/wetype.so"
    install -m 0644 "$ROOT/data/wetype.conf" "$addon_dir/wetype.conf"

    # 注意：FCITX_ADDON_DIRS 是【替换】默认搜索路径，不是追加。
    # 只写我们自己的目录会导致 fcitx5 找不到 libdbus.so / librime.so 等系统
    # 插件，dbus addon 加载失败 → fcitx5 不注册 org.fcitx.Fcitx5 → 输入法
    # 完全不可用（实测踩过）。所以必须把系统前缀也列进去。
    cat >"$env_file" <<'ENVEOF'
# wetype fcitx5 addon: FCITX_ADDON_DIRS 会替换 fcitx5 的默认插件搜索路径，
# 所以必须同时保留系统前缀，否则 dbus/rime 等系统 addon 会加载失败。
FCITX_ADDON_DIRS=$HOME/.local/lib/fcitx5:/usr/lib/x86_64-linux-gnu/fcitx5:${FCITX_ADDON_DIRS}
ENVEOF

    echo "已安装（用户级）："
    echo "  $lib_dir/wetype.so"
    echo "  $addon_dir/wetype.conf"
    echo "  $env_file"
    echo
    echo "当前会话需要重启 fcitx5 才会生效。请你自己执行下面这一行"
    echo "（脚本不会自动执行，避免打断你正在用的输入法）："
    echo
    echo "  FCITX_ADDON_DIRS=${lib_dir}:/usr/lib/x86_64-linux-gnu/fcitx5 fcitx5 -r --replace"
    echo
    echo "下次登录后，${env_file} 会让 FCITX_ADDON_DIRS 自动生效。"
    print_verify "$lib_dir"
}

install_system() {
    build_plugin
    install -d "$SYSTEM_LIB_DIR" "$SYSTEM_ADDON_DIR"
    install -m 0755 "$ROOT/build/fcitx5/wetype.so" \
        "$SYSTEM_LIB_DIR/wetype.so"
    install -m 0644 "$ROOT/data/wetype.conf" "$SYSTEM_ADDON_DIR/wetype.conf"
    echo "已安装（系统级）："
    echo "  $SYSTEM_LIB_DIR/wetype.so"
    echo "  $SYSTEM_ADDON_DIR/wetype.conf"
    echo
    echo "重新加载 fcitx5 即可生效：fcitx5 -r"
    print_verify "$SYSTEM_LIB_DIR"
}

print_verify() {
    local lib_dir="$1"

    echo
    echo "验证方法（隔离实例，不影响当前的 fcitx5）："
    echo "  FCITX_ADDON_DIRS=${lib_dir}:/usr/lib/x86_64-linux-gnu/fcitx5 dbus-run-session -- \\"
    echo "      fcitx5 -D --ui=none --verbose='*=4' 2>&1 | grep wetype"
    echo "应看到：Loaded addon wetype 和 Found 1 input method(s) in addon wetype"
}

case "$MODE" in
--user)
    install_user
    ;;
--system)
    if [ "$(id -u)" -ne 0 ]; then
        if command -v sudo >/dev/null 2>&1; then
            echo "需要 root 权限，改用 sudo 重新执行（请在此输入密码）："
            exec sudo -E bash "$SCRIPT" --system
        fi
        echo "错误：--system 需要 root 权限，且找不到 sudo。" >&2
        echo "请用 root 直接运行：bash $SCRIPT --system" >&2
        exit 1
    fi
    install_system
    ;;
-h|--help)
    usage
    ;;
*)
    usage
    ;;
esac
