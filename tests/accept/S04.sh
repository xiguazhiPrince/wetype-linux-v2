#!/usr/bin/env bash
# S04 固定验收脚本（由 lead 维护，实现者不得修改）
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
APP="${WETYPE_APP:-/home/x/文档/wetype-core-3.0.2.689/WeType.app}"
cd "$ROOT"
fail() { echo "FAIL: $*" >&2; exit 1; }
ok()   { echo "ok   $*"; }

[ -d "$APP" ] || fail "找不到官方 App: $APP"
make -s wetype >/tmp/s04-build.log 2>&1 || { cat /tmp/s04-build.log; fail "构建失败"; }
ok "构建成功"

# 1) 基本调用
set +e
./build/wetype call --app "$APP" wxime_get_version >/tmp/s04.out 2>/tmp/s04.err
rc=$?
set -e
[ "$rc" -eq 0 ] || { echo '--- stderr ---'; cat /tmp/s04.err; fail "call 退出码 $rc"; }
python3 - /tmp/s04.out <<'PY' || fail "版本串非法"
import sys,re
s=open(sys.argv[1],encoding='utf-8',errors='replace').read().strip()
assert 1 <= len(s) <= 64, len(s)
assert all(32 <= ord(c) <= 126 for c in s), repr(s)
assert re.match(r'[0-9]+(\.[0-9]+)+', s), repr(s)
PY
ok "wxime_get_version 返回 $(cat /tmp/s04.out)"

# 2) JSON
./build/wetype call --app "$APP" wxime_get_version --json >/tmp/s04.json 2>/tmp/s04-json.err \
  || { cat /tmp/s04-json.err; fail "JSON 调用失败"; }
python3 - /tmp/s04.json <<'PY' || fail "JSON 断言未通过"
import json,sys,re
d=json.load(open(sys.argv[1]))
assert d["symbol"]=="wxime_get_version", d
r=d["result"]
assert isinstance(r,str) and 1<=len(r)<=64, r
assert all(32 <= ord(c) <= 126 for c in r), repr(r)
assert re.match(r'[0-9]+(\.[0-9]+)+', r), repr(r)
PY
ok "JSON 断言通过"

# 3) 未知符号
set +e
./build/wetype call --app "$APP" _wetype_no_such_symbol >/dev/null 2>/dev/null
rc=$?
set -e
[ "$rc" -eq 3 ] || fail "未知符号应退出 3，实际 $rc"
ok "未知符号退出 3"

# 4) 无网络（可选）
if command -v strace >/dev/null 2>&1; then
    strace -f -e trace=network -o /tmp/s04-strace.log \
        ./build/wetype call --app "$APP" wxime_get_version >/dev/null 2>&1 || true
    if grep -qE 'socket\(|connect\(' /tmp/s04-strace.log; then
        cat /tmp/s04-strace.log; fail "调用期间出现网络系统调用"
    fi
    ok "无网络系统调用"
else
    ok "strace 不可用，跳过网络断言"
fi

echo "S04 PASS"
