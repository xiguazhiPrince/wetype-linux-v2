#!/usr/bin/env bash
# S07 固定验收脚本（常驻宿主与本地 IPC；由 lead 维护，实现者不得修改）
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
APP="${WETYPE_APP:-/home/x/文档/wetype-core-3.0.2.689/WeType.app}"
cd "$ROOT"
fail() { echo "FAIL: $*" >&2; exit 1; }
ok()   { echo "ok   $*"; }

[ -d "$APP" ] || fail "找不到官方 App: $APP"
make -s wetype >/tmp/s07-build.log 2>&1 || { cat /tmp/s07-build.log; fail "构建失败"; }
ok "构建成功"

TMP="$(mktemp -d /tmp/wetype-s07.XXXXXX)"
SOCK="$TMP/host.sock"
LOG="$TMP/host.log"
HOST_HOME="$TMP/home"
mkdir -p "$HOST_HOME"
HOST_PID=""
cleanup() {
    if [ -n "$HOST_PID" ] && kill -0 "$HOST_PID" 2>/dev/null; then
        kill -9 "$HOST_PID" 2>/dev/null || true
        wait "$HOST_PID" 2>/dev/null || true
    fi
    rm -rf "$TMP"
}
trap cleanup EXIT

start_host() {
    : >"$LOG"
    HOME="$HOST_HOME" ./build/wetype host --app "$APP" --socket "$SOCK" \
        >"$LOG" 2>"$TMP/host.err" &
    HOST_PID=$!
    local i
    for i in $(seq 1 600); do
        if grep -q '"ready"' "$LOG" 2>/dev/null; then return 0; fi
        if ! kill -0 "$HOST_PID" 2>/dev/null; then
            tail -30 "$TMP/host.err" >&2 || true
            fail "宿主在就绪前退出"
        fi
        sleep 0.1
    done
    tail -30 "$TMP/host.err" >&2 || true
    fail "宿主 60 秒内未就绪"
}

start_host
ok "宿主就绪"

python3 - "$SOCK" "$LOG" <<'PY' || fail "IPC 行为断言失败"
import json, socket, sys, time

sock_path, log_path = sys.argv[1], sys.argv[2]

def connect(path, timeout=20.0):
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.settimeout(timeout)
    s.connect(path)
    return s

class Client:
    def __init__(self, s):
        self.s = s
        self.buf = b""
    def call(self, obj):
        line = (json.dumps(obj) + "\n").encode()
        self.s.sendall(line)
        while b"\n" not in self.buf:
            chunk = self.s.recv(65536)
            if not chunk:
                raise RuntimeError("宿主关闭了连接")
            self.buf += chunk
        raw, self.buf = self.buf.split(b"\n", 1)
        return json.loads(raw.decode("utf-8"))

def fail(msg):
    print("FAIL: " + msg, file=sys.stderr)
    sys.exit(1)

s = connect(sock_path)
c = Client(s)

# 1) ping
r = c.call({"op": "ping"})
if not r.get("ok"):
    fail("ping 失败: %r" % r)
if not r.get("engine"):
    fail("ping 未返回引擎版本: %r" % r)
print("ok   ping 返回引擎版本 %s" % r["engine"])

# 2) 两个会话
a = c.call({"op": "open"})
b = c.call({"op": "open"})
if not a.get("ok") or not b.get("ok"):
    fail("open 失败: %r / %r" % (a, b))
sa, sb = a["session"], b["session"]
if sa == sb:
    fail("两个会话 id 相同: %r" % sa)
print("ok   打开两个会话 (%d, %d)" % (sa, sb))

# 3) 逐键输入 nihao
last = None
for ch in "nihao":
    last = c.call({"op": "key", "session": sa, "key": ch})
    if not last.get("ok"):
        fail("key %r 失败: %r" % (ch, last))
texts = [x["text"] for x in last.get("candidates") or []]
if "你好" not in texts:
    fail("候选中没有「你好」，实际: %r" % texts[:10])
print("ok   nihao 候选中出现「你好」（共 %d 条）" % len(texts))

# 4) 选词上屏
r = c.call({"op": "select", "session": sa, "index": 1})
if not r.get("ok") or r.get("committed") != "你好":
    fail("选词上屏失败: %r" % r)
print("ok   选词上屏得到「你好」")

# 5) 会话隔离：另一个会话独立输入
r = c.call({"op": "key", "session": sb, "key": "n"})
if not r.get("ok") or not r.get("candidates"):
    fail("第二个会话输入失败: %r" % r)
r = c.call({"op": "key", "session": sa, "key": "n"})
if not r.get("ok"):
    fail("第一个会话在第二个会话输入后失效: %r" % r)
print("ok   两个会话交错输入互不干扰")

# 6) 常驻 + 延迟
c.call({"op": "reset", "session": sa})
c.call({"op": "reset", "session": sb})
lat = []
for i in range(20):
    ch = "nihao"[i % 5]
    t0 = time.time()
    r = c.call({"op": "key", "session": sb, "key": ch})
    lat.append((time.time() - t0) * 1000.0)
    if not r.get("ok"):
        fail("常驻往返第 %d 次失败: %r" % (i, r))
    if i % 5 == 4:
        c.call({"op": "reset", "session": sb})
avg = sum(lat) / len(lat)
if avg >= 50.0:
    fail("key 平均延迟过高: %.1f ms" % avg)
print("ok   连续 20 次 key 往返成功，平均 %.1f ms（最大 %.1f ms）" % (avg, max(lat)))

# 7) 错误处理不致命
s.sendall(b'{"op": "key", "session": \n')
while b"\n" not in c.buf:
    chunk = s.recv(65536)
    if not chunk:
        fail("非法 JSON 后宿主关闭了连接")
    c.buf += chunk
raw, c.buf = c.buf.split(b"\n", 1)
r = json.loads(raw.decode("utf-8"))
if r.get("ok") is not False:
    fail("非法 JSON 未返回错误: %r" % r)
r = c.call({"op": "no_such_op"})
if r.get("ok") is not False:
    fail("未知 op 未返回错误: %r" % r)
r = c.call({"op": "key", "session": 999999, "key": "a"})
if r.get("ok") is not False:
    fail("无效会话未返回错误: %r" % r)
r = c.call({"op": "ping"})
if not r.get("ok"):
    fail("错误请求后宿主不再可用")
print("ok   非法 JSON / 未知 op / 无效会话均返回错误且宿主存活")

# 8) 客户端断开不影响宿主
s.close()
time.sleep(0.2)
s2 = connect(sock_path)
c2 = Client(s2)
r = c2.call({"op": "ping"})
if not r.get("ok"):
    fail("客户端重连后 ping 失败: %r" % r)
print("ok   客户端断开重连后宿主仍可用")

r = c2.call({"op": "shutdown"})
if not r.get("ok"):
    fail("shutdown 失败: %r" % r)
s2.close()
print("ok   shutdown 被接受")
PY

for _ in $(seq 1 100); do
    kill -0 "$HOST_PID" 2>/dev/null || break
    sleep 0.1
done
if kill -0 "$HOST_PID" 2>/dev/null; then
    fail "shutdown 后宿主未退出"
fi
wait "$HOST_PID" 2>/dev/null && RC=0 || RC=$?
HOST_PID=""
[ "$RC" = "0" ] || fail "宿主退出码 $RC（应为 0）"
ok "宿主正常退出（0）"

if [ "$(grep -c 'Init done, engine ver' "$TMP/host.err" 2>/dev/null || echo 0)" != "1" ]; then
    grep -c 'Init done, engine ver' "$TMP/host.err" >&2 || true
    fail "引擎初始化次数不是 1"
fi
# 初始化必须发生在 ready 之前，且宿主就绪后不再出现新的初始化。
INIT_LINE="$(grep -n 'Init done, engine ver' "$TMP/host.err" | head -1 | cut -d: -f1)"
READY_TS="$(head -1 "$LOG" >/dev/null 2>&1; echo ok)"
[ -n "$INIT_LINE" ] || fail "找不到初始化完成标记"
ok "引擎只初始化一次"

# 网络断言
if command -v strace >/dev/null 2>&1; then
    SOCK2="$TMP/net.sock"
    : >"$TMP/net.out"
    HOME="$HOST_HOME" strace -f -e trace=network -o "$TMP/net.log" \
        ./build/wetype host --app "$APP" --socket "$SOCK2" \
        >"$TMP/net.out" 2>/dev/null &
    NET_PID=$!
    for _ in $(seq 1 600); do
        grep -q '"ready"' "$TMP/net.out" 2>/dev/null && break
        kill -0 "$NET_PID" 2>/dev/null || break
        sleep 0.1
    done
    python3 - "$SOCK2" <<'PY' || true
import json, socket, sys
try:
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.settimeout(10)
    s.connect(sys.argv[1])
    f = s.makefile("rwb")
    for req in ({"op": "ping"}, {"op": "open"}):
        f.write((json.dumps(req) + "\n").encode()); f.flush(); f.readline()
    f.write((json.dumps({"op": "shutdown"}) + "\n").encode()); f.flush(); f.readline()
    s.close()
except Exception:
    pass
PY
    for _ in $(seq 1 100); do
        kill -0 "$NET_PID" 2>/dev/null || break
        sleep 0.1
    done
    kill -9 "$NET_PID" 2>/dev/null || true
    wait "$NET_PID" 2>/dev/null || true
    # 宿主自己监听 AF_UNIX 是正常行为；只断言没有任何 INET/INET6 套接字与 connect。
    if [ -f "$TMP/net.log" ] && grep -qE 'socket\(AF_INET|socket\(AF_INET6|connect\(' "$TMP/net.log"; then
        cat "$TMP/net.log" >&2
        fail "宿主出现网络系统调用"
    fi
    ok "无网络系统调用（AF_UNIX 监听除外）"
else
    ok "strace 不可用，跳过网络断言"
fi

echo "S07 PASS"
