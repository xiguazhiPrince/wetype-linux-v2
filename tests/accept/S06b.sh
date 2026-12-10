#!/usr/bin/env bash
# S06b 固定验收（词典装载；由 lead 维护，实现者不得修改）
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
APP="${WETYPE_APP:-/home/x/文档/wetype-core-3.0.2.689/WeType.app}"
LLVM16="${LLVM16_PREFIX:-$HOME/.local/opt/llvm16}"
cd "$ROOT"
fail() { echo "FAIL: $*" >&2; exit 1; }
ok()   { echo "ok   $*"; }

[ -d "$APP" ] || fail "找不到官方 App: $APP"
[ -f "$LLVM16/usr/lib/x86_64-linux-gnu/libc++.so.1" ] || fail "缺少 libc++16"
make -s wetype >/tmp/s06b-build.log 2>&1 || { cat /tmp/s06b-build.log; fail "构建失败"; }
ok "构建成功"

./build/wetype dicts --app "$APP" --json >/tmp/s06b.json 2>/tmp/s06b.err \
  || { tail -30 /tmp/s06b.err; fail "dicts 失败"; }
python3 - /tmp/s06b.json <<'PY' || fail "词典清单断言失败"
import json,sys
d=json.load(open(sys.argv[1]))
loaded=d.get("loaded") or []
names={e.get("name","") for e in loaded}
assert d.get("count",0)>=7, d.get("count")
for need in ("bwcnmac.bin","bccn.bin","nlrgpt2_nnlm.bin"):
    assert any(need in n for n in names), (need, sorted(names))
kinds={e.get("kind") for e in loaded}
assert 0 in kinds, kinds
assert 2 in kinds, kinds
assert d.get("network")=="denied", d.get("network")
PY
ok "装载清单包含必需词典"

./build/wetype call --app "$APP" wxime_get_version >/tmp/s06b-ver.out 2>/dev/null \
  || fail "get_version 回归失败"
grep -Eq '^[0-9]+(\.[0-9]+)+' /tmp/s06b-ver.out || fail "版本串非法"
ok "get_version 回归通过"

if command -v strace >/dev/null 2>&1; then
    strace -f -e trace=network -o /tmp/s06b-net.log \
        ./build/wetype dicts --app "$APP" --json >/dev/null 2>&1 || true
    grep -qE 'socket\(|connect\(' /tmp/s06b-net.log && { cat /tmp/s06b-net.log; fail "出现网络系统调用"; }
    ok "无网络系统调用"
else
    ok "strace 不可用，跳过网络断言"
fi

echo "S06b PASS"
