#!/usr/bin/env bash
# S09 固定验收脚本（常用语与剪贴板历史；由 lead 维护，实现者不得修改）
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
APP="${WETYPE_APP:-/home/x/文档/wetype-core-3.0.2.689/WeType.app}"
cd "$ROOT"
fail() { echo "FAIL: $*" >&2; exit 1; }
ok()   { echo "ok   $*"; }

[ -d "$APP" ] || fail "找不到官方 App: $APP"
make -s wetype >/tmp/s09-build.log 2>&1 || { cat /tmp/s09-build.log; fail "构建失败"; }
ok "构建成功"

TMP="$(mktemp -d /tmp/wetype-s09.XXXXXX)"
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

# 1) 常用语 CLI
./build/wetype phrase add dz "我的地址是北京市" >/dev/null || fail "phrase add 失败"
./build/wetype phrase add dz "我的地址是上海市" >/dev/null || fail "phrase add 覆盖失败"
./build/wetype phrase list --json >"$TMP/p.json" || fail "phrase list 失败"
python3 - "$TMP/p.json" <<'PY' || fail "常用语覆盖语义不对"
import json, sys
d = json.load(open(sys.argv[1]))
items = d.get("phrases") or []
assert len(items) == 1, items
assert items[0]["trigger"] == "dz", items
assert items[0]["text"] == "我的地址是上海市", items
PY
ok "phrase add 覆盖同一 trigger，list 正确"

if ./build/wetype phrase add "中文" "x" >/dev/null 2>&1; then
    fail "非法 trigger 未被拒绝"
fi
RC=0; ./build/wetype phrase add "ok" "x" >/dev/null 2>&1 || RC=$?
[ "$RC" = "0" ] || fail "合法 trigger 被拒绝（rc=$RC）"
./build/wetype phrase remove ok >/dev/null || fail "phrase remove 失败"
ok "非法 trigger 被拒绝，remove 正常"

# 2) 剪贴板 CLI
printf 'clip-one' | ./build/wetype clip add >/dev/null || fail "clip add (stdin) 失败"
./build/wetype clip add "clip-two" >/dev/null || fail "clip add 失败"
./build/wetype clip add "clip-one" >/dev/null || fail "clip add 去重失败"
./build/wetype clip list --json --limit 2 >"$TMP/c.json" || fail "clip list 失败"
python3 - "$TMP/c.json" <<'PY' || fail "剪贴板去重/排序不对"
import json, sys
d = json.load(open(sys.argv[1]))
items = d.get("items") or []
assert len(items) == 2, items
assert items[0]["text"] == "clip-one", items
assert items[1]["text"] == "clip-two", items
PY
ok "clip 去重与 --limit 正确"
[ "$(./build/wetype clip get 1)" = "clip-one" ] || fail "clip get 1 不对"
[ "$(./build/wetype clip get 2)" = "clip-two" ] || fail "clip get 2 不对"
ok "clip get 按 1 基索引正确"

# 2b) stdin 传入时保留内容、剥掉行尾换行
printf 'clip-lf\n' | ./build/wetype clip add >/dev/null || fail "clip add (stdin+LF) 失败"
CLIP_LF="$(./build/wetype clip get 1)"
[ "$CLIP_LF" = "clip-lf" ] || fail "stdin 行尾换行未被正确处理: [$CLIP_LF]"
ok "clip add 从 stdin 读入时剥掉行尾换行"

# 3) 持久化：新进程仍可读
./build/wetype phrase list --json | grep -q '我的地址是上海市' || fail "常用语未持久化"
./build/wetype clip list --json | grep -q 'clip-two' || fail "剪贴板未持久化"
ok "数据在新进程中持久化"

# 4) 宿主协议 + 候选注入
SOCK="$TMP/host.sock"; LOG="$TMP/host.log"
./build/wetype host --app "$APP" --socket "$SOCK" >"$LOG" 2>"$TMP/host.err" &
HOST_PID=$!
for _ in $(seq 1 600); do
    grep -q '"ready"' "$LOG" 2>/dev/null && break
    kill -0 "$HOST_PID" 2>/dev/null || { tail -20 "$TMP/host.err" >&2; fail "宿主提前退出"; }
    sleep 0.1
done
grep -q '"ready"' "$LOG" || fail "宿主未就绪"

python3 - "$SOCK" <<'PY' || fail "协议或候选注入断言失败"
import json, socket, sys
s = socket.socket(socket.AF_UNIX); s.settimeout(20); s.connect(sys.argv[1])
buf = b""
def call(obj):
    global buf
    s.sendall((json.dumps(obj) + "\n").encode())
    while b"\n" not in buf:
        chunk = s.recv(65536)
        if not chunk: raise SystemExit("宿主断开")
        buf += chunk
    line, buf = buf.split(b"\n", 1)
    return json.loads(line.decode())

def fail(msg):
    print("FAIL: " + msg, file=sys.stderr); sys.exit(1)

r = call({"op": "phrase_add", "trigger": "dh", "text": "13800000000"})
if not r.get("ok"): fail("phrase_add 失败: %r" % r)
r = call({"op": "phrase_list"})
if not r.get("ok") or not any(p["trigger"] == "dh" for p in r.get("phrases") or []):
    fail("phrase_list 未包含新加条目: %r" % r)
r = call({"op": "clip_add", "text": "proto-clip"})
if not r.get("ok"): fail("clip_add 失败: %r" % r)
r = call({"op": "clip_list", "limit": 3})
if not r.get("ok") or not r.get("items"):
    fail("clip_list 失败: %r" % r)

sid = call({"op": "open"})["session"]
# 未命中 trigger 时不得注入
r = call({"op": "key", "session": sid, "key": "n"})
if not r.get("ok"): fail("key n 失败: %r" % r)
if any(c.get("source") == "phrase" for c in r.get("candidates") or []):
    fail("未命中 trigger 却注入了常用语: %r" % (r.get("candidates") or [])[:3])
call({"op": "reset", "session": sid})

# 命中 trigger：d,h → 首项为常用语
for ch in "dh":
    r = call({"op": "key", "session": sid, "key": ch})
    if not r.get("ok"): fail("key %r 失败: %r" % (ch, r))
cands = r.get("candidates") or []
if not cands or cands[0].get("source") != "phrase" or cands[0].get("text") != "13800000000":
    fail("trigger 命中后首项不是常用语: %r" % cands[:3])
r = call({"op": "select", "session": sid, "index": 1})
if not r.get("ok") or r.get("committed") != "13800000000":
    fail("选常用语上屏失败: %r" % r)
print("ok   宿主协议与候选注入正确")

s.close()
PY
ok "宿主协议与候选注入正确"

python3 - "$SOCK" <<'PY' || true
import json, socket, sys
try:
    s = socket.socket(socket.AF_UNIX); s.settimeout(10); s.connect(sys.argv[1])
    f = s.makefile("rwb")
    f.write(b'{"op":"shutdown"}\n'); f.flush(); f.readline(); s.close()
except Exception:
    pass
PY
for _ in $(seq 1 100); do kill -0 "$HOST_PID" 2>/dev/null || break; sleep 0.1; done
kill -9 "$HOST_PID" 2>/dev/null || true; wait "$HOST_PID" 2>/dev/null || true; HOST_PID=""

# 5) 网络断言
if command -v strace >/dev/null 2>&1; then
    SOCK2="$TMP/net.sock"
    : >"$TMP/net.out"
    strace -f -e trace=network -o "$TMP/net.log" \
        ./build/wetype host --app "$APP" --socket "$SOCK2" >"$TMP/net.out" 2>/dev/null &
    NET_PID=$!
    for _ in $(seq 1 600); do
        grep -q '"ready"' "$TMP/net.out" 2>/dev/null && break
        kill -0 "$NET_PID" 2>/dev/null || break
        sleep 0.1
    done
    python3 - "$SOCK2" <<'PY' || true
import json, socket, sys
try:
    s = socket.socket(socket.AF_UNIX); s.settimeout(10); s.connect(sys.argv[1])
    f = s.makefile("rwb")
    for req in ({"op": "phrase_list"}, {"op": "clip_list"}):
        f.write((json.dumps(req) + "\n").encode()); f.flush(); f.readline()
    f.write(b'{"op":"shutdown"}\n'); f.flush(); f.readline(); s.close()
except Exception:
    pass
PY
    for _ in $(seq 1 100); do kill -0 "$NET_PID" 2>/dev/null || break; sleep 0.1; done
    kill -9 "$NET_PID" 2>/dev/null || true; wait "$NET_PID" 2>/dev/null || true
    if [ -f "$TMP/net.log" ] && grep -qE 'socket\(AF_INET|socket\(AF_INET6|connect\(' "$TMP/net.log"; then
        cat "$TMP/net.log" >&2; fail "宿主出现网络系统调用"
    fi
    ok "无网络系统调用（AF_UNIX 监听除外）"
else
    ok "strace 不可用，跳过网络断言"
fi

echo "S09 PASS"
