#!/usr/bin/env bash
# S08 固定验收脚本（fcitx5 插件；由 lead 维护，实现者不得修改）
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
APP="${WETYPE_APP:-/home/x/文档/wetype-core-3.0.2.689/WeType.app}"
cd "$ROOT"
fail() { echo "FAIL: $*" >&2; exit 1; }
ok()   { echo "ok   $*"; }

[ -d "$APP" ] || fail "找不到官方 App: $APP"
make -s wetype >/tmp/s08-build.log 2>&1 || { cat /tmp/s08-build.log; fail "构建失败"; }
ok "构建成功"

SO="build/fcitx5/wetype.so"
[ -f "$SO" ] || fail "缺少 $SO"
ok "插件已产出"

# 1) 是合法共享库
file -b "$SO" | grep -q 'shared object' || { file -b "$SO"; fail "$SO 不是共享库"; }
ok "插件是共享库"

# 2) 导出 fcitx5 addon 工厂符号
nm -D --defined-only "$SO" | grep -q 'fcitx_addon_factory_instance' \
    || { nm -D --defined-only "$SO" | head -20; fail "未导出 fcitx_addon_factory_instance"; }
ok "导出 fcitx_addon_factory_instance"

TMP="$(mktemp -d /tmp/wetype-s08.XXXXXX)"
SOCK="$TMP/host.sock"
LOG="$TMP/host.log"
HOST_PID=""
cleanup() {
    if [ -n "$HOST_PID" ] && kill -0 "$HOST_PID" 2>/dev/null; then
        kill -9 "$HOST_PID" 2>/dev/null || true
        wait "$HOST_PID" 2>/dev/null || true
    fi
    rm -rf "$TMP"
}
trap cleanup EXIT

# 3) 元数据
CONF="data/wetype.conf"
[ -f "$CONF" ] || fail "缺少 $CONF"
grep -q '^\[Addon\]' "$CONF" || fail "$CONF 缺少 [Addon] 段"
for key in 'Name' 'Category=InputMethod' 'Type=SharedLibrary' 'Library=wetype'; do
    grep -q "$key" "$CONF" || { cat "$CONF"; fail "$CONF 缺少 $key"; }
done
ok "插件元数据完整"

# 3b) 真实 fcitx5 加载（隔离实例：私有 dbus + 临时 XDG/HOME，不碰用户正在运行的 fcitx5）
if command -v dbus-run-session >/dev/null 2>&1; then
    FX="$TMP/fcitx5"
    mkdir -p "$FX/home/.local/share/fcitx5/addon" "$FX/home/.config" "$FX/lib" "$FX/run"
    cp "$CONF" "$FX/home/.local/share/fcitx5/addon/wetype.conf"
    cp "$SO" "$FX/lib/wetype.so"
    timeout 40 env -u DISPLAY -u WAYLAND_DISPLAY -u XDG_DATA_HOME \
        HOME="$FX/home" XDG_CONFIG_HOME="$FX/home/.config" XDG_RUNTIME_DIR="$FX/run" \
        FCITX_ADDON_DIRS="$FX/lib" \
        dbus-run-session -- fcitx5 -D --ui=none --verbose='*=4' \
        >"$FX/out.log" 2>&1 || true
    grep -q 'Loaded addon wetype' "$FX/out.log" \
        || { grep -iE 'wetype|Could not locate' "$FX/out.log" | head -10; fail "fcitx5 未能加载 wetype 插件"; }
    grep -q 'input method(s) in addon wetype' "$FX/out.log" \
        || { grep -iE 'wetype' "$FX/out.log" | head -10; fail "插件未注册输入法条目"; }
    ok "真实 fcitx5 能加载插件并注册输入法条目"
else
    ok "dbus-run-session 不可用，跳过真实加载断言"
fi

# 4) 自检：宿主 + 客户端全流程
mkdir -p "$TMP/home"

HOME="$TMP/home" ./build/wetype host --app "$APP" --socket "$SOCK" \
    >"$LOG" 2>"$TMP/host.err" &
HOST_PID=$!
for _ in $(seq 1 600); do
    grep -q '"ready"' "$LOG" 2>/dev/null && break
    kill -0 "$HOST_PID" 2>/dev/null || { tail -30 "$TMP/host.err" >&2; fail "宿主提前退出"; }
    sleep 0.1
done
grep -q '"ready"' "$LOG" || { tail -30 "$TMP/host.err" >&2; fail "宿主未就绪"; }

./build/wetype selftest --socket "$SOCK" --json >"$TMP/self.json" 2>"$TMP/self.err" \
    || { cat "$TMP/self.err" >&2; cat "$TMP/self.json" >&2; fail "selftest 失败"; }
python3 - "$TMP/self.json" <<'PY' || fail "selftest 断言失败"
import json, sys
d = json.load(open(sys.argv[1]))
assert d.get("ok") is True, d
assert "你好" in (d.get("candidates") or []), d.get("candidates")
assert d.get("committed") == "你好", d.get("committed")
PY
ok "selftest 全流程通过（候选含「你好」，上屏为「你好」）"

# 5) 宿主不可达时 selftest 必须失败
if ./build/wetype selftest --socket "$TMP/does-not-exist.sock" --json >/dev/null 2>&1; then
    fail "宿主不可达时 selftest 仍返回成功"
fi
ok "宿主不可达时 selftest 正确失败"

# 6) 网络断言（宿主侧）
if command -v strace >/dev/null 2>&1; then
    SOCK2="$TMP/net.sock"
    : >"$TMP/net.out"
    HOME="$TMP/home" strace -f -e trace=network -o "$TMP/net.log" \
        ./build/wetype host --app "$APP" --socket "$SOCK2" >"$TMP/net.out" 2>/dev/null &
    NET_PID=$!
    for _ in $(seq 1 600); do
        grep -q '"ready"' "$TMP/net.out" 2>/dev/null && break
        kill -0 "$NET_PID" 2>/dev/null || break
        sleep 0.1
    done
    ./build/wetype selftest --socket "$SOCK2" --json >/dev/null 2>&1 || true
    python3 - "$SOCK2" <<'PY' || true
import json, socket, sys
try:
    s = socket.socket(socket.AF_UNIX); s.settimeout(10); s.connect(sys.argv[1])
    f = s.makefile("rwb")
    f.write(b'{"op":"shutdown"}\n'); f.flush(); f.readline(); s.close()
except Exception:
    pass
PY
    for _ in $(seq 1 100); do
        kill -0 "$NET_PID" 2>/dev/null || break
        sleep 0.1
    done
    kill -9 "$NET_PID" 2>/dev/null || true
    wait "$NET_PID" 2>/dev/null || true
    if [ -f "$TMP/net.log" ] && grep -qE 'socket\(AF_INET|socket\(AF_INET6|connect\(' "$TMP/net.log"; then
        cat "$TMP/net.log" >&2
        fail "宿主出现网络系统调用"
    fi
    ok "无网络系统调用（AF_UNIX 监听除外）"
else
    ok "strace 不可用，跳过网络断言"
fi

# 7) 不得重启或替换用户已在运行的 fcitx5
if pgrep -x fcitx5 >/dev/null 2>&1; then
    FIRST="$(pgrep -x fcitx5 | sort | head -1)"
    sleep 0.2
    pgrep -x fcitx5 >/dev/null 2>&1 || fail "用户正在运行的 fcitx5 消失了"
    ok "用户 fcitx5 未被重启或替换（pid ${FIRST} 仍在）"
fi

echo "S08 PASS"
