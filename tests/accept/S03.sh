#!/usr/bin/env bash
# S03 固定验收脚本（由 lead 维护，实现者不得修改）
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
APP="${WETYPE_APP:-/home/x/文档/wetype-core-3.0.2.689/WeType.app}"
cd "$ROOT"
fail() { echo "FAIL: $*" >&2; exit 1; }
ok()   { echo "ok   $*"; }

[ -d "$APP" ] || fail "找不到官方 App: $APP"

make -s wetype >/tmp/s03-build.log 2>&1 || { cat /tmp/s03-build.log; fail "构建失败"; }
[ -x build/wetype ] || fail "缺少 build/wetype"
ok "构建成功"

./build/wetype bind --app "$APP" --json >/tmp/s03.json 2>/tmp/s03.err \
  || { cat /tmp/s03.err; fail "bind 执行失败"; }
python3 - /tmp/s03.json <<'PY' || fail "JSON 断言未通过"
import json,sys
d=json.load(open(sys.argv[1]))
assert d["arch"]=="x86_64", d["arch"]
assert d["unique_symbols"]==4081, d["unique_symbols"]
assert d["resolved"]>=100, ("resolved 太少", d["resolved"])
assert d["trapped"]>=2000, ("trapped 太少", d["trapped"])
assert d["resolved"]+d["trapped"]==d["unique_symbols"], d
assert d["binds"]+d["weak_binds"]+d["lazy_binds"]>=4081, d
assert d["rebases"]>0, d["rebases"]
assert d["all_targets_in_image"] is True, d
assert d["write_outside_image"]==0, d
PY
ok "统计不变量通过"

# 已知分类：malloc 可解析，dispatch_async 必须进陷阱
./build/wetype bind --app "$APP" --dump-binds /tmp/s03-binds.json >/dev/null 2>&1 \
  || fail "--dump-binds 执行失败"
python3 - /tmp/s03-binds.json <<'PY' || fail "绑定明细断言未通过"
import json,sys
rows=json.load(open(sys.argv[1]))
assert isinstance(rows,list) and len(rows)>=4081, len(rows)
by={}
for r in rows:
    by.setdefault(r["symbol"], r)
assert "_malloc" in by, "缺少 _malloc"
assert by["_malloc"]["target"]!="trap", by["_malloc"]
assert "_dispatch_async" in by, "缺少 _dispatch_async"
assert by["_dispatch_async"]["target"]=="trap", by["_dispatch_async"]
PY
ok "符号分类正确"

# --probe 命中陷阱：退出 7 且输出符号名
set +e
./build/wetype bind --app "$APP" --probe _dispatch_async >/tmp/s03-probe.out 2>/tmp/s03-probe.err
rc=$?
set -e
[ "$rc" -eq 7 ] || { cat /tmp/s03-probe.err; fail "probe 陷阱应退出 7，实际 $rc"; }
grep -q "dispatch_async" /tmp/s03-probe.err || { cat /tmp/s03-probe.err; fail "陷阱输出缺少符号名"; }
ok "--probe 命中陷阱退出 7"

# --probe 解析成功的真实符号：退出 3（真实调用留给 S04）
set +e
./build/wetype bind --app "$APP" --probe _malloc >/dev/null 2>/tmp/s03-probe2.err
rc=$?
set -e
[ "$rc" -eq 3 ] || fail "probe 已解析符号应退出 3，实际 $rc"
ok "--probe 已解析符号退出 3"

# 未知符号
set +e
./build/wetype bind --app "$APP" --probe _wetype_no_such_symbol >/dev/null 2>/dev/null
rc=$?
set -e
[ "$rc" -eq 3 ] || fail "未知 probe 应退出 3，实际 $rc"
ok "未知符号退出 3"

echo "S03 PASS"
