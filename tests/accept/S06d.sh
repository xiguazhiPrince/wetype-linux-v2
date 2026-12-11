#!/usr/bin/env bash
# S06d 固定验收脚本（选词健壮性：长候选与重复选词；由 lead 维护）
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
APP="${WETYPE_APP:-/home/x/文档/wetype-core-3.0.2.689/WeType.app}"
cd "$ROOT"
fail() { echo "FAIL: $*" >&2; exit 1; }
ok()   { echo "ok   $*"; }

[ -d "$APP" ] || fail "找不到官方 App: $APP"
make -s wetype >/tmp/s06d-build.log 2>&1 || { cat /tmp/s06d-build.log; fail "构建失败"; }

TMP="$(mktemp -d /tmp/wetype-s06d.XXXXXX)"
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

python3 - "$SOCK" <<'PY' || fail "长候选/重复选词断言失败"
import json, socket, sys
s = socket.socket(socket.AF_UNIX); s.settimeout(60); s.connect(sys.argv[1])
buf = b""
def call(o):
    global buf
    s.sendall((json.dumps(o, ensure_ascii=False) + "\n").encode())
    while b"\n" not in buf:
        c = s.recv(65536)
        if not c:
            raise SystemExit("宿主断开（worker 崩溃）")
        buf += c
    line, buf = buf.split(b"\n", 1)
    return json.loads(line.decode())
def fail(m):
    print("FAIL: " + m, file=sys.stderr); sys.exit(1)

def restarts():
    return int(call({"op": "health"}).get("restarts", 0))

base = restarts()

# 1) 长句：首个候选必须是整句，且能上屏
for word, expect in (("jintiantianqihenhao", "今天天气很好"),
                     ("womenyiqiquchifan", "我们一起去吃饭"),
                     ("zhegeyiduanwenzihenduan", "这个一段文字很短")):
    sid = call({"op": "open"})["session"]
    last = None
    for ch in word:
        last = call({"op": "key", "session": sid, "key": ch})
    if not last.get("ok"):
        fail("%s 按键失败: %r" % (word, last))
    texts = [c["text"] for c in last.get("candidates") or []]
    if not texts or texts[0] != expect:
        fail("%s 首个候选应为 %r，实际 %r" % (word, expect, texts[:3]))
    r = call({"op": "select", "session": sid, "index": 1})
    if not r.get("ok") or r.get("committed") != expect:
        fail("%s 上屏失败: %r" % (word, r))
    call({"op": "close", "session": sid})
print("ok   长句候选可上屏：今天天气很好 / 我们一起去吃饭 / 这个一段文字很短")

# 2) 上屏后连续 select（模拟按住空格）必须优雅失败且不崩溃
sid = call({"op": "open"})["session"]
for ch in "nihao":
    call({"op": "key", "session": sid, "key": ch})
r = call({"op": "select", "session": sid, "index": 1})
if not r.get("ok") or r.get("committed") != "你好":
    fail("首次上屏失败: %r" % r)
for i in range(2, 10):
    r = call({"op": "select", "session": sid, "index": 1})
    if r.get("ok"):
        fail("第 %d 次重复 select 不应成功: %r" % (i, r))
if restarts() != base:
    fail("重复选词导致 worker 重启（restarts %d -> %d）" % (base, restarts()))
print("ok   上屏后连续 8 次 select 均优雅失败，worker 未重启")

# 3) 失败后仍能继续输入
for ch in "nihao":
    call({"op": "key", "session": sid, "key": ch})
r = call({"op": "select", "session": sid, "index": 2})
if not r.get("ok") or not r.get("committed"):
    fail("重复选词后无法继续输入: %r" % r)
call({"op": "close", "session": sid})
print("ok   重复选词后仍能继续输入并上屏")
s.sendall(b'{"op":"shutdown"}\n')
PY
ok "选词健壮性断言通过"

for _ in $(seq 1 100); do kill -0 "$HOST_PID" 2>/dev/null || break; sleep 0.1; done
kill -9 "$HOST_PID" 2>/dev/null || true; wait "$HOST_PID" 2>/dev/null || true; HOST_PID=""

echo "S06d PASS"
