#!/usr/bin/env bash
# S11 固定验收脚本（fcitx5 原生配置页与输入选项；由 lead 维护，实现者不得修改）
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
APP="${WETYPE_APP:-/home/x/文档/wetype-core-3.0.2.689/WeType.app}"
cd "$ROOT"
fail() { echo "FAIL: $*" >&2; exit 1; }
ok()   { echo "ok   $*"; }

[ -d "$APP" ] || fail "找不到官方 App: $APP"
make -s wetype >/tmp/s11-build.log 2>&1 || { cat /tmp/s11-build.log; fail "构建失败"; }
make -s test-config >/tmp/s11-tb.log 2>&1 || { cat /tmp/s11-tb.log; fail "test-config 构建失败"; }
ok "构建成功"

[ -x build/tests/test-config ] || fail "缺少 build/tests/test-config"
build/tests/test-config >/tmp/s11-tc.log 2>&1 || { cat /tmp/s11-tc.log; fail "配置类单元测试失败"; }
ok "配置类单元测试通过"

SO="build/fcitx5/wetype.so"
[ -f "$SO" ] || fail "缺少 $SO"
CONF="data/wetype.conf"
grep -q 'Configurable=True' "$CONF" || { cat "$CONF"; fail "元数据缺少 Configurable=True"; }
nm -D --defined-only "$SO" | grep -q 'fcitx_addon_factory_instance' \
    || fail "未导出 fcitx_addon_factory_instance"
ok "元数据与插件符号正确"

TMP="$(mktemp -d /tmp/wetype-s11.XXXXXX)"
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

# 1) 隔离 fcitx5 仍能加载插件
if command -v dbus-run-session >/dev/null 2>&1; then
    FX="$TMP/fx"; mkdir -p "$FX/home/.local/share/fcitx5/addon" "$FX/home/.config" "$FX/lib" "$FX/run"
    cp "$CONF" "$FX/home/.local/share/fcitx5/addon/wetype.conf"
    cp "$SO" "$FX/lib/wetype.so"
    timeout 40 env -u DISPLAY -u WAYLAND_DISPLAY -u XDG_DATA_HOME \
        HOME="$FX/home" XDG_CONFIG_HOME="$FX/home/.config" XDG_RUNTIME_DIR="$FX/run" \
        FCITX_ADDON_DIRS="$FX/lib" \
        dbus-run-session -- fcitx5 -D --ui=none --verbose='*=4' >"$FX/out.log" 2>&1 || true
    grep -q 'Loaded addon wetype' "$FX/out.log" \
        || { grep -iE 'wetype|Could not locate' "$FX/out.log" | head; fail "隔离 fcitx5 未能加载插件"; }
    grep -q 'input method(s) in addon wetype' "$FX/out.log" || fail "插件未注册输入法条目"
    ok "隔离 fcitx5 加载插件并注册输入法条目"
else
    ok "dbus-run-session 不可用，跳过加载断言"
fi

# 2) 宿主配置往返 + session_bytes 映射
SOCK="$TMP/host.sock"; LOG="$TMP/host.log"
./build/wetype host --app "$APP" --socket "$SOCK" --no-sandbox >"$LOG" 2>"$TMP/host.err" &
HOST_PID=$!
for _ in $(seq 1 900); do
    grep -q '"ready"' "$LOG" 2>/dev/null && break
    kill -0 "$HOST_PID" 2>/dev/null || { tail -30 "$TMP/host.err" >&2; fail "宿主提前退出"; }
    sleep 0.1
done
grep -q '"ready"' "$LOG" || fail "宿主未就绪"

python3 - "$SOCK" <<'PY' || fail "配置协议断言失败"
import json, socket, sys
s = socket.socket(socket.AF_UNIX); s.settimeout(30); s.connect(sys.argv[1])
buf = b""
def call(o):
    global buf
    s.sendall((json.dumps(o, ensure_ascii=False) + "\n").encode())
    while b"\n" not in buf:
        c = s.recv(65536)
        if not c: raise SystemExit("宿主断开")
        buf += c
    line, buf = buf.split(b"\n", 1)
    return json.loads(line.decode())
def fail(m):
    print("FAIL: " + m, file=sys.stderr); sys.exit(1)

r = call({"op": "config_get"})
if not r.get("ok"): fail("config_get 失败: %r" % r)
sb = r.get("session_bytes")
if not isinstance(sb, str) or len(sb) != 38:
    fail("session_bytes 应为 19 字节十六进制（38 字符）: %r" % (sb,))
if any(b != "00" for b in [sb[i:i+2] for i in range(0, len(sb), 2)]):
    fail("默认模糊音应全为 0: %r" % sb)

# 只开 zh_z：0x0d..0x1f 里第 (0x16-0x0d)=9 个字节应为 01
r = call({"op": "config_set", "fuzzy": {"zh_z": True}, "page_size": 7,
          "phrases": True, "clipboard": False})
if not r.get("ok"): fail("config_set 失败: %r" % r)
r = call({"op": "config_get"})
if not r.get("ok"): fail("config_get 失败: %r" % r)
if r.get("fuzzy", {}).get("zh_z") is not True: fail("fuzzy.zh_z 未生效: %r" % r)
if r.get("page_size") != 7: fail("page_size 未生效: %r" % r)
if r.get("clipboard") is not False: fail("clipboard 未生效: %r" % r)
sb = r["session_bytes"]
by = [sb[i:i+2] for i in range(0, len(sb), 2)]
if by[9] != "01": fail("0x16(zh_z) 字节应为 01: %r" % sb)
if any(b != "00" for i, b in enumerate(by) if i != 9):
    fail("只开 zh_z 时其它字节应为 0: %r" % sb)

# 再开 an_ang(0x11 -> index 4) 与 en_eng(0x18 -> index 11)
r = call({"op": "config_set", "fuzzy": {"zh_z": True, "an_ang": True, "en_eng": True}})
if not r.get("ok"): fail("config_set 失败: %r" % r)
sb = call({"op": "config_get"})["session_bytes"]
by = [sb[i:i+2] for i in range(0, len(sb), 2)]
if by[9] != "01" or by[4] != "01" or by[11] != "01":
    fail("多模糊音映射不对: %r" % sb)
if sum(1 for b in by if b != "00") != 3:
    fail("多模糊音时多出了置位字节: %r" % sb)
print("ok   配置往返与 session_bytes 映射正确")

# 新会话仍能工作
sid = call({"op": "open"})["session"]
last = None
for ch in "nihao":
    last = call({"op": "key", "session": sid, "key": ch})
    if not last.get("ok"): fail("新会话 key 失败: %r" % last)
texts = [c["text"] for c in (last or {}).get("candidates") or []]
if "你好" not in texts: fail("新会话候选中没有「你好」: %r" % texts[:8])
print("ok   配置变更后新建会话仍能出「你好」")

s.sendall(b'{"op":"shutdown"}\n')
PY
ok "宿主配置协议与新建会话行为正确"

for _ in $(seq 1 100); do kill -0 "$HOST_PID" 2>/dev/null || break; sleep 0.1; done
kill -9 "$HOST_PID" 2>/dev/null || true; wait "$HOST_PID" 2>/dev/null || true; HOST_PID=""

echo "S11 PASS"
