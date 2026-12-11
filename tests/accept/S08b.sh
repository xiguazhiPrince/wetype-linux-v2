#!/usr/bin/env bash
# S08b 固定验收脚本（IBus 引擎；由 lead 维护，实现者不得修改）
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
APP="${WETYPE_APP:-/home/x/文档/wetype-core-3.0.2.689/WeType.app}"
cd "$ROOT"
fail() { echo "FAIL: $*" >&2; exit 1; }
ok()   { echo "ok   $*"; }

[ -d "$APP" ] || fail "找不到官方 App: $APP"

[ -f tools/wetype-ibus ] || fail "缺少 tools/wetype-ibus"
[ -x tools/wetype-ibus ] || fail "tools/wetype-ibus 不可执行"
python3 -m py_compile tools/wetype-ibus || fail "tools/wetype-ibus 语法错误"
ok "引擎脚本存在且语法正确"

[ -f data/wetype-ibus.xml ] || fail "缺少 data/wetype-ibus.xml"
python3 - data/wetype-ibus.xml <<'PY' || fail "组件 XML 断言失败"
import sys, xml.etree.ElementTree as ET
t = ET.parse(sys.argv[1]).getroot()
assert t.tag == "component", t.tag
engines = t.findall("engines/engine")
assert engines, "缺少 <engine>"
e = engines[0]
assert e.get("name") == "wetype", e.get("name")
ln = e.findtext("longname") or ""
assert "微信输入法" in ln, ln
PY
ok "IBus 组件描述合法"

make -s wetype >/tmp/s08b-build.log 2>&1 || { cat /tmp/s08b-build.log; fail "构建失败"; }

TMP="$(mktemp -d /tmp/wetype-s08b.XXXXXX)"
export HOME="$TMP/home"
unset XDG_DATA_HOME XDG_CONFIG_HOME XDG_RUNTIME_DIR
mkdir -p "$HOME"
HOST_PID=""
cleanup() {
    if [ -n "$HOST_PID" ] && kill -0 "$HOST_PID" 2>/dev/null; then
        kill -9 "$HOST_PID" 2>/dev/null || true
        wait "$HOST_PID" 2>/dev/null || true
    fi
    rm -rf "$TMP"
}
trap cleanup EXIT

SOCK="$TMP/host.sock"
./build/wetype host --app "$APP" --socket "$SOCK" --no-sandbox >"$TMP/host.log" 2>"$TMP/host.err" &
HOST_PID=$!
for _ in $(seq 1 900); do
    grep -q '"ready"' "$TMP/host.log" 2>/dev/null && break
    kill -0 "$HOST_PID" 2>/dev/null || { tail -20 "$TMP/host.err" >&2; fail "宿主提前退出"; }
    sleep 0.1
done
grep -q '"ready"' "$TMP/host.log" || fail "宿主未就绪"

tools/wetype-ibus --selftest "$SOCK" --json >"$TMP/self.json" 2>"$TMP/self.err" \
    || { cat "$TMP/self.err" >&2; cat "$TMP/self.json" >&2; fail "引擎 selftest 失败"; }
python3 - "$TMP/self.json" <<'PY' || fail "selftest 结果断言失败"
import json, sys
d = json.load(open(sys.argv[1]))
assert d.get("ok") is True, d
assert "你好" in (d.get("candidates") or []), d.get("candidates")
assert d.get("committed") == "你好", d.get("committed")
PY
ok "引擎 selftest 通过（候选含「你好」，上屏「你好」）"

if timeout 15 tools/wetype-ibus --selftest "$TMP/nope.sock" --json >/dev/null 2>&1; then
    fail "宿主不可达时 selftest 未失败"
fi
ok "宿主不可达时 selftest 正确失败"

# 隔离 IBus 实例里能被发现
if command -v ibus-daemon >/dev/null 2>&1 && command -v dbus-run-session >/dev/null 2>&1; then
    FX="$TMP/ibus"
    mkdir -p "$FX/home/.local/share/ibus/component" "$FX/home/.local/lib/wetype" "$FX/run"
    cp data/wetype-ibus.xml "$FX/home/.local/share/ibus/component/wetype.xml"
    cp tools/wetype-ibus "$FX/home/.local/lib/wetype/ibus-engine-wetype"
    chmod +x "$FX/home/.local/lib/wetype/ibus-engine-wetype"
    python3 - "$FX/home/.local/share/ibus/component/wetype.xml" "$FX/home/.local/lib/wetype/ibus-engine-wetype" <<'PY'
import sys, xml.etree.ElementTree as ET
p, exe = sys.argv[1], sys.argv[2]
t = ET.parse(p); r = t.getroot()
r.find("exec").text = exe + " --ibus"
t.write(p, encoding="utf-8", xml_declaration=True)
PY
    # IBus 1.5.34 只扫描 /usr/share/ibus/component；用户级组件必须通过
    # IBUS_COMPONENT_PATH 显式加入，且该变量是【替换】语义，必须同时保留系统目录，
    # 否则 ibus-daemon 会因找不到配置组件而启动失败。
    timeout 60 env -u XDG_DATA_HOME HOME="$FX/home" XDG_RUNTIME_DIR="$FX/run" \
        IBUS_COMPONENT_PATH="/usr/share/ibus/component:$FX/home/.local/share/ibus/component" \
        "DISPLAY=${DISPLAY:-:0}" \
        dbus-run-session -- bash -c '
            ibus-daemon --panel=disable -d -r >"$HOME/ibus-daemon.log" 2>&1 || exit 1
            sleep 4
            ibus list-engine 2>/dev/null | grep -q wetype
        ' || { tail -20 "$FX/home/ibus-daemon.log" 2>/dev/null >&2; fail "隔离 IBus 实例中找不到 wetype 引擎"; }
    ok "隔离 IBus 实例能发现 wetype 引擎"
else
    ok "ibus-daemon 不可用，跳过 IBus 发现断言"
fi

# 安装集成
PREFIX="$TMP/prefix"
./build/wetype install --app "$APP" --prefix "$PREFIX" --json >"$TMP/inst.json" 2>/dev/null \
    || fail "install 失败（新增 IBus 集成后应仍成功）"
for f in "$PREFIX/lib/wetype/ibus-engine-wetype" \
         "$HOME/.local/share/ibus/component/wetype.xml"; do
    [ -e "$f" ] || fail "install 未安装: $f"
done
[ -x "$PREFIX/lib/wetype/ibus-engine-wetype" ] || fail "安装后的引擎不可执行"
./build/wetype doctor --json >"$TMP/doc.json" 2>/dev/null || fail "doctor 失败"
python3 - "$TMP/doc.json" <<'PY' || fail "doctor 缺少 ibus 项"
import json, sys
d = json.load(open(sys.argv[1]))
assert "ibus" in d, list(d)
PY
ok "install 安装 IBus 组件，doctor 含 ibus 项"

./build/wetype uninstall --prefix "$PREFIX" --json >/dev/null 2>&1 || fail "uninstall 失败"
[ ! -e "$HOME/.local/share/ibus/component/wetype.xml" ] || fail "uninstall 未删除 IBus 组件"
ok "uninstall 清理 IBus 组件"

if command -v strace >/dev/null 2>&1; then
    SOCK2="$TMP/net.sock"; : >"$TMP/net.out"
    strace -f -e trace=network -o "$TMP/net.log" \
        ./build/wetype host --app "$APP" --socket "$SOCK2" --no-sandbox >"$TMP/net.out" 2>/dev/null &
    NET_PID=$!
    for _ in $(seq 1 600); do
        grep -q '"ready"' "$TMP/net.out" 2>/dev/null && break
        kill -0 "$NET_PID" 2>/dev/null || break
        sleep 0.1
    done
    tools/wetype-ibus --selftest "$SOCK2" --json >/dev/null 2>&1 || true
    for _ in $(seq 1 100); do kill -0 "$NET_PID" 2>/dev/null || break; sleep 0.1; done
    kill -9 "$NET_PID" 2>/dev/null || true; wait "$NET_PID" 2>/dev/null || true
    if [ -f "$TMP/net.log" ] && grep -qE 'socket\(AF_INET|socket\(AF_INET6|connect\(' "$TMP/net.log"; then
        cat "$TMP/net.log" >&2; fail "宿主出现网络系统调用"
    fi
    ok "无网络系统调用（AF_UNIX 除外）"
else
    ok "strace 不可用，跳过网络断言"
fi

echo "S08b PASS"
