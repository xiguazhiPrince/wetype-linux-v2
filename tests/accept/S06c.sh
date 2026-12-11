#!/usr/bin/env bash
# S06c 固定验收脚本（由 lead 维护，实现者不得修改）
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
APP="${WETYPE_APP:-/home/x/文档/wetype-core-3.0.2.689/WeType.app}"
cd "$ROOT"
fail() { echo "FAIL: $*" >&2; exit 1; }
ok()   { echo "ok   $*"; }

[ -d "$APP" ] || fail "找不到官方 App: $APP"
make -s wetype >/tmp/s06-build.log 2>&1 || { cat /tmp/s06-build.log; fail "构建失败"; }
ok "构建成功"

set +e
./build/wetype type --app "$APP" --text nihao --json >/tmp/s06.json 2>/tmp/s06.err
rc=$?
set -e
[ "$rc" -eq 0 ] || { echo '--- stderr ---'; tail -40 /tmp/s06.err; fail "type 退出码 $rc"; }

python3 - /tmp/s06.json <<'PY' || fail "候选断言未通过"
import json,sys
d=json.load(open(sys.argv[1]))
assert d.get("input")=="nihao", d
cands=d.get("candidates") or []
assert cands, "候选为空"
texts=[c.get("text","") for c in cands]
assert any("你好" in t for t in texts), texts[:10]
PY
ok "nihao 候选中出现「你好」"

# 选词上屏
set +e
./build/wetype type --app "$APP" --text nihao --json --select 1 >/tmp/s06-sel.json 2>/tmp/s06-sel.err
rc=$?
set -e
[ "$rc" -eq 0 ] || { tail -20 /tmp/s06-sel.err; fail "select 退出码 $rc"; }
python3 - /tmp/s06-sel.json <<'PY' || fail "上屏断言未通过"
import json,sys
d=json.load(open(sys.argv[1]))
c=d.get("committed")
assert isinstance(c,str) and "你好" in c, c
PY
ok "选词上屏得到「你好」"

# 无网络
if command -v strace >/dev/null 2>&1; then
    strace -f -e trace=network -o /tmp/s06-net.log \
        ./build/wetype type --app "$APP" --text nihao --json >/dev/null 2>&1 || true
    if grep -qE 'socket\(|connect\(' /tmp/s06-net.log; then
        cat /tmp/s06-net.log; fail "出现网络系统调用"
    fi
    ok "无网络系统调用"
else
    ok "strace 不可用，跳过网络断言"
fi

echo "S06c PASS"
