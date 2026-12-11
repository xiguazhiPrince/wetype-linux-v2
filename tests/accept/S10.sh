#!/usr/bin/env bash
# S10 固定验收脚本（隔离、自愈与断网沙箱；由 lead 维护，实现者不得修改）
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
APP="${WETYPE_APP:-/home/x/文档/wetype-core-3.0.2.689/WeType.app}"
cd "$ROOT"
fail() { echo "FAIL: $*" >&2; exit 1; }
ok()   { echo "ok   $*"; }

[ -d "$APP" ] || fail "找不到官方 App: $APP"
command -v bwrap >/dev/null 2>&1 || fail "缺少 bwrap（S10 需要）"
make -s wetype >/tmp/s10-build.log 2>&1 || { cat /tmp/s10-build.log; fail "构建失败"; }
ok "构建成功"

TMP="$(mktemp -d /tmp/wetype-s10.XXXXXX)"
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

start_host() {   # $1=socket $2..=extra args
    local sock="$1"; shift
    : >"$TMP/host.log"
    ./build/wetype host --app "$APP" --socket "$sock" "$@" \
        >"$TMP/host.log" 2>"$TMP/host.err" &
    HOST_PID=$!
    for _ in $(seq 1 900); do
        grep -q '"ready"' "$TMP/host.log" 2>/dev/null && return 0
        kill -0 "$HOST_PID" 2>/dev/null || { tail -30 "$TMP/host.err" >&2; fail "宿主提前退出"; }
        sleep 0.1
    done
    tail -30 "$TMP/host.err" >&2
    fail "宿主 90 秒内未就绪"
}

probe() {  # $1=socket, python 断言脚本走 stdin
    python3 - "$1" <<'PY'
import json, socket, sys
s = socket.socket(socket.AF_UNIX); s.settimeout(30); s.connect(sys.argv[1])
buf = b""
def call(obj):
    global buf
    s.sendall((json.dumps(obj, ensure_ascii=False) + "\n").encode())
    while b"\n" not in buf:
        c = s.recv(65536)
        if not c: raise SystemExit("宿主断开")
        buf += c
    line, buf = buf.split(b"\n", 1)
    return json.loads(line.decode())

def fail(m):
    print("FAIL: " + m, file=sys.stderr); sys.exit(1)

h = call({"op": "health"})
if not h.get("ok"): fail("health 失败: %r" % h)
if h.get("sandbox") is not True: fail("sandbox 应为 true: %r" % h)
if not str(h.get("netns", "")).startswith("net:["): fail("netns 格式不对: %r" % h)
if not h.get("inet_probe_errno"): fail("沙箱内 AF_INET 探测未被拒绝: %r" % h)
print("ok   health：sandbox=true netns=%s inet_errno=%s" % (h["netns"], h["inet_probe_errno"]))

sid = call({"op": "open"})["session"]
last = None
for ch in "nihao":
    last = call({"op": "key", "session": sid, "key": ch})
    if not last.get("ok"): fail("key %r 失败: %r" % (ch, last))
texts = [c["text"] for c in last.get("candidates") or []]
if "你好" not in texts: fail("沙箱内候选中没有「你好」: %r" % texts[:8])
r = call({"op": "select", "session": sid, "index": texts.index("你好") + 1})
if not r.get("ok") or r.get("committed") != "你好": fail("沙箱内选词上屏失败: %r" % r)
print("ok   沙箱内正常输入并上屏「你好」")

pid = call({"op": "health"}).get("pid")
if not pid or int(pid) <= 0: fail("health.pid 非法: %r" % pid)
print("ok   health.pid=%s" % pid)
open("/tmp/.s10_pid", "w").write(str(pid))
PY
}

SOCK="$TMP/host.sock"
start_host "$SOCK" --sandbox
ok "沙箱宿主就绪"

probe "$SOCK" || fail "沙箱/自愈前置断言失败"
KID="$(cat /tmp/.s10_pid)"

# 自愈：杀死引擎子进程，应被监督进程重启
kill -9 "$KID" 2>/dev/null || fail "无法杀死引擎子进程 $KID"
RECOVERED=0
for _ in $(seq 1 60); do
    sleep 0.1
    if ./build/wetype health --socket "$SOCK" --json >"$TMP/h.json" 2>/dev/null; then
        python3 - "$TMP/h.json" "$KID" <<'PY' && { RECOVERED=1; break; } || true
import json, sys
d = json.load(open(sys.argv[1]))
assert d.get("ok") is True, d
assert int(d.get("restarts", 0)) >= 1, d
assert int(d.get("pid", 0)) != int(sys.argv[2]), d
PY
    fi
done
[ "$RECOVERED" = "1" ] || { cat "$TMP/h.json" 2>/dev/null; tail -20 "$TMP/host.err" >&2; fail "引擎子进程未被自动重启"; }
ok "引擎子进程被杀后自动重启（restarts>=1，pid 变化）"

python3 - "$SOCK" <<'PY' || fail "自愈后功能不可用"
import json, socket, sys
s = socket.socket(socket.AF_UNIX); s.settimeout(30); s.connect(sys.argv[1])
buf = b""
def call(o):
    global buf
    s.sendall((json.dumps(o) + "\n").encode())
    while b"\n" not in buf:
        c = s.recv(65536)
        if not c: raise SystemExit("宿主断开")
        buf += c
    line, buf = buf.split(b"\n", 1)
    return json.loads(line)
sid = call({"op": "open"})["session"]
last = None
for ch in "nihao":
    last = call({"op": "key", "session": sid, "key": ch})
texts = [c["text"] for c in (last or {}).get("candidates") or []]
assert "你好" in texts, texts[:8]
PY
ok "自愈后仍能输入并出「你好」"

# --no-sandbox 对照
python3 - "$SOCK" <<'PY' >/dev/null 2>&1 || true
import json, socket, sys
try:
    s = socket.socket(socket.AF_UNIX); s.settimeout(10); s.connect(sys.argv[1])
    f = s.makefile("rwb"); f.write(b'{"op":"shutdown"}\n'); f.flush(); f.readline(); s.close()
except Exception: pass
PY
for _ in $(seq 1 100); do kill -0 "$HOST_PID" 2>/dev/null || break; sleep 0.1; done
kill -9 "$HOST_PID" 2>/dev/null || true; wait "$HOST_PID" 2>/dev/null || true; HOST_PID=""

SOCK2="$TMP/host2.sock"
start_host "$SOCK2" --no-sandbox
python3 - "$SOCK2" <<'PY' || fail "--no-sandbox 下 health.sandbox 应为 false"
import json, socket, sys
s = socket.socket(socket.AF_UNIX); s.settimeout(20); s.connect(sys.argv[1])
f = s.makefile("rwb")
f.write(b'{"op":"health"}\n'); f.flush()
d = json.loads(f.readline())
assert d.get("ok") is True, d
assert d.get("sandbox") is False, d
PY
ok "--no-sandbox 时 health.sandbox=false"
for _ in $(seq 1 100); do kill -0 "$HOST_PID" 2>/dev/null || break; sleep 0.1; done
kill -9 "$HOST_PID" 2>/dev/null || true; wait "$HOST_PID" 2>/dev/null || true; HOST_PID=""

# 网络断言：监督进程不得有 INET 套接字
if command -v strace >/dev/null 2>&1; then
    SOCK3="$TMP/host3.sock"; : >"$TMP/net.out"
    # 只跟踪监督进程本身（不加 -f）：引擎子进程在沙箱里、由 seccomp 拦截 INET 套接字，
    # 它的 AF_INET 探测属于 health 的正常行为，不应计入“监督进程联网”的断言。
    strace -e trace=network -o "$TMP/net.log" \
        ./build/wetype host --app "$APP" --socket "$SOCK3" --sandbox >"$TMP/net.out" 2>/dev/null &
    NET_PID=$!
    for _ in $(seq 1 900); do
        grep -q '"ready"' "$TMP/net.out" 2>/dev/null && break
        kill -0 "$NET_PID" 2>/dev/null || break
        sleep 0.1
    done
    python3 - "$SOCK3" <<'PY' || true
import json, socket, sys
try:
    s = socket.socket(socket.AF_UNIX); s.settimeout(15); s.connect(sys.argv[1])
    f = s.makefile("rwb")
    for req in ({"op":"health"},{"op":"open"},{"op":"shutdown"}):
        f.write((json.dumps(req)+"\n").encode()); f.flush(); f.readline()
    s.close()
except Exception: pass
PY
    for _ in $(seq 1 100); do kill -0 "$NET_PID" 2>/dev/null || break; sleep 0.1; done
    kill -9 "$NET_PID" 2>/dev/null || true; wait "$NET_PID" 2>/dev/null || true
    if [ -f "$TMP/net.log" ] && grep -qE 'socket\(AF_INET|socket\(AF_INET6|connect\(' "$TMP/net.log"; then
        cat "$TMP/net.log" >&2; fail "监督进程出现网络系统调用"
    fi
    ok "监督进程无网络系统调用"
else
    ok "strace 不可用，跳过网络断言"
fi

echo "S10 PASS"
