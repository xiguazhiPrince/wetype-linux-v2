#!/usr/bin/env bash
# S13 固定验收脚本（性能：启动、延迟、内存、长跑、孤儿；由 lead 维护）
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
APP="${WETYPE_APP:-/home/x/文档/wetype-core-3.0.2.689/WeType.app}"
cd "$ROOT"
fail() { echo "FAIL: $*" >&2; exit 1; }
ok()   { echo "ok   $*"; }

[ -d "$APP" ] || fail "找不到官方 App: $APP"
make -s wetype >/tmp/s13-build.log 2>&1 || { cat /tmp/s13-build.log; fail "构建失败"; }
ok "构建成功"

TMP="$(mktemp -d /tmp/wetype-s13.XXXXXX)"
export HOME="$TMP/home"
unset XDG_DATA_HOME XDG_CONFIG_HOME XDG_RUNTIME_DIR
mkdir -p "$HOME"
SUP=""
cleanup() {
    if [ -n "$SUP" ] && kill -0 "$SUP" 2>/dev/null; then
        kill -9 "$SUP" 2>/dev/null || true
        wait "$SUP" 2>/dev/null || true
    fi
    rm -rf "$TMP"
}
trap cleanup EXIT

# start_host 设置两个全局变量：SUP（监督进程 pid）与 START_MS（启动耗时）。
# 注意：不能用 $(start_host ...) 取结果——命令替换会跑在子 shell 里，
# $! 传不回父 shell，stop_host 就杀不掉这次启动的宿主（会真的留下孤儿）。
START_MS=0
start_host() { # $1=socket $2..=flags
    local sock="$1"; shift
    : >"$TMP/h.log"
    local s e
    s=$(date +%s%N)
    ./build/wetype host --app "$APP" --socket "$sock" "$@" >"$TMP/h.log" 2>"$TMP/h.err" &
    SUP=$!
    for _ in $(seq 1 2000); do
        grep -q '"ready"' "$TMP/h.log" 2>/dev/null && break
        kill -0 "$SUP" 2>/dev/null || { tail -20 "$TMP/h.err" >&2; fail "宿主提前退出"; }
        sleep 0.005
    done
    e=$(date +%s%N)
    grep -q '"ready"' "$TMP/h.log" || fail "宿主未就绪"
    START_MS=$(( (e - s) / 1000000 ))
}

stop_host() {
    if [ -n "$SUP" ] && kill -0 "$SUP" 2>/dev/null; then
        kill -9 "$SUP" 2>/dev/null || true
        wait "$SUP" 2>/dev/null || true
    fi
    SUP=""
    sleep 0.5
}

median() { printf '%s\n' "$@" | sort -n | awk '{a[NR]=$1} END {print a[int((NR+1)/2)]}'; }

# ---------- 1) 启动时间 ----------
TIMES=()
for i in 1 2 3; do
    start_host "$TMP/boot$i.sock" --no-sandbox
    TIMES+=("$START_MS")
    stop_host
done
M_DIRECT=$(median "${TIMES[@]}")
[ "$M_DIRECT" -le 150 ] || fail "--no-sandbox 启动中位数 ${M_DIRECT}ms > 150ms"
ok "--no-sandbox 启动中位数 ${M_DIRECT}ms（三次：${TIMES[*]}）"

TIMES=()
for i in 1 2 3; do
    start_host "$TMP/sboot$i.sock" --sandbox
    TIMES+=("$START_MS")
    stop_host
done
M_SANDBOX=$(median "${TIMES[@]}")
[ "$M_SANDBOX" -le 200 ] || fail "--sandbox 启动中位数 ${M_SANDBOX}ms > 200ms"
ok "--sandbox 启动中位数 ${M_SANDBOX}ms（三次：${TIMES[*]}）"

# ---------- 2) 按键延迟 / 选词 / 内存 ----------
SOCK="$TMP/main.sock"
start_host "$SOCK" --no-sandbox

python3 - "$SOCK" <<'PY' || fail "延迟/内存断言失败"
import json, socket, sys, time, os, subprocess
s = socket.socket(socket.AF_UNIX); s.settimeout(60); s.connect(sys.argv[1])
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

def worker_pids():
    out = subprocess.run(["pgrep", "-P", str(int(health()["pid"]))],
                         capture_output=True, text=True)
    return [int(x) for x in out.stdout.split()]

def health():
    return call({"op": "health"})

def rss_kb(pid):
    try:
        with open("/proc/%d/status" % pid) as f:
            for line in f:
                if line.startswith("VmRSS:"):
                    return int(line.split()[1])
    except OSError:
        return 0
    return 0

def engine_rss():
    # worker 在沙箱里，health.pid 是宿主命名空间里可观测的 pid
    return rss_kb(int(health()["pid"]))

# 按键延迟
sid = call({"op": "open"})["session"]
lat = []
for i in range(200):
    ch = "abcdefghijklmnopqrstuvwxyz"[i % 26]
    t0 = time.perf_counter()
    call({"op": "key", "session": sid, "key": ch})
    lat.append((time.perf_counter() - t0) * 1000)
call({"op": "reset", "session": sid})
avg = sum(lat) / len(lat)
p99 = sorted(lat)[int(len(lat) * 0.99) - 1]
if avg > 3.0: fail("按键平均 %.2fms > 3ms" % avg)
if p99 > 6.0: fail("按键 p99 %.2fms > 6ms" % p99)
print("ok   按键往返 平均 %.2fms p99 %.2fms" % (avg, p99))

# 选词延迟
selects = []
for i in range(20):
    sid2 = call({"op": "open"})["session"]
    for ch in "jintiantianqihenhao":
        call({"op": "key", "session": sid2, "key": ch})
    t0 = time.perf_counter()
    r = call({"op": "select", "session": sid2, "index": 1})
    selects.append((time.perf_counter() - t0) * 1000)
    if not r.get("ok"):
        fail("选词失败: %r" % r)
    call({"op": "close", "session": sid2})
selects.sort()
med = selects[len(selects) // 2]
if med > 8.0: fail("选词中位数 %.2fms > 8ms" % med)
print("ok   选词上屏 中位数 %.2fms（最大 %.2fms）" % (med, selects[-1]))

# 连续输入 5000 字符后的 RSS 增长
base = engine_rss()
text = "jintiantianqihenhao"
n = 0
sid3 = call({"op": "open"})["session"]
while n < 5000:
    for ch in text:
        call({"op": "key", "session": sid3, "key": ch})
        n += 1
        if n >= 5000: break
    call({"op": "reset", "session": sid3})
call({"op": "close", "session": sid3})
time.sleep(0.5)
grown = engine_rss()
ratio = (grown - base) / base if base else 0
if ratio > 0.10:
    fail("连续输入 5000 字符后 RSS 增长 %.1f%% > 10%%（%dKB -> %dKB）"
         % (ratio * 100, base, grown))
print("ok   连续输入 5000 字符 RSS 增长 %.1f%%（%dKB -> %dKB）" % (ratio * 100, base, grown))

# 开关会话 200 次后的 RSS 增长
base2 = engine_rss()
for i in range(200):
    sid4 = call({"op": "open"})["session"]
    call({"op": "close", "session": sid4})
time.sleep(0.5)
grown2 = engine_rss()
ratio2 = (grown2 - base2) / base2 if base2 else 0
if ratio2 > 0.05:
    fail("开关会话 200 次后 RSS 增长 %.1f%% > 5%%（%dKB -> %dKB）"
         % (ratio2 * 100, base2, grown2))
print("ok   开关会话 200 次 RSS 增长 %.1f%%（%dKB -> %dKB）" % (ratio2 * 100, base2, grown2))

if engine_rss() > 140 * 1024:
    fail("worker 常驻 RSS %dKB > 140MB" % engine_rss())
print("ok   worker 常驻 RSS %dKB（<=140MB）" % engine_rss())
s.sendall(b'{"op":"shutdown"}\n')
PY
ok "延迟与内存断言通过"
stop_host

# ---------- 3) 孤儿进程 ----------
# 只检查本次监督进程的子树。全机 pgrep 'host-worker' 会命中用户正在使用的
# wetype-host.service（那是正常进程），断言永远为真，是脚本自己的 bug。
descendants() { # $1=pid，递归打印所有后代
    local c
    for c in $(cat "/proc/$1/task/$1/children" 2>/dev/null); do
        echo "$c"
        descendants "$c"
    done
}

SOCK2="$TMP/orphan.sock"
start_host "$SOCK2" --sandbox
ORPHAN_SUP="$SUP"
TREE="$(descendants "$ORPHAN_SUP")"
[ -n "$TREE" ] || fail "监督进程没有子进程（沙箱未生效？）"
TREE_COUNT=$(echo "$TREE" | wc -l)
kill -9 "$ORPHAN_SUP" 2>/dev/null || true
wait "$ORPHAN_SUP" 2>/dev/null || true
SUP=""
LEFT=0
for _ in $(seq 1 40); do
    LEFT=0
    for p in $TREE; do
        kill -0 "$p" 2>/dev/null && LEFT=$((LEFT + 1))
    done
    [ "$LEFT" = "0" ] && break
    sleep 0.05
done
if [ "$LEFT" != "0" ]; then
    for p in $TREE; do
        ps -o pid,args -p "$p" --no-headers 2>/dev/null || true
    done
    fail "监督进程被杀后仍残留 $LEFT 个进程（共 $TREE_COUNT 个后代）"
fi
ok "kill -9 监督进程后 2 秒内无残留（子树 $TREE_COUNT 个进程全部退出）"

echo "S13 PASS"
