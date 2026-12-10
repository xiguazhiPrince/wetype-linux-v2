#!/usr/bin/env bash
# S05 固定验收脚本（由 lead 维护，实现者不得修改）
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
APP="${WETYPE_APP:-/home/x/文档/wetype-core-3.0.2.689/WeType.app}"
cd "$ROOT"
fail() { echo "FAIL: $*" >&2; exit 1; }
ok()   { echo "ok   $*"; }

[ -d "$APP" ] || fail "找不到官方 App: $APP"
make -s wetype >/tmp/s05-build.log 2>&1 || { cat /tmp/s05-build.log; fail "构建失败"; }
ok "构建成功"

set +e
./build/wetype init --app "$APP" --json >/tmp/s05.json 2>/tmp/s05.err
rc=$?
set -e
[ "$rc" -eq 0 ] || { echo '--- stderr ---'; cat /tmp/s05.err; fail "init 退出码 $rc"; }
python3 - /tmp/s05.json <<'PY' || fail "JSON 断言未通过"
import json,sys
d=json.load(open(sys.argv[1]))
assert d.get("initialized") is True, d
assert d.get("ret")==0, d
PY
ok "wxime_initialize 成功"

# 回归：版本调用仍然可用
./build/wetype call --app "$APP" wxime_get_version >/tmp/s05-ver.out 2>/tmp/s05-ver.err \
  || { cat /tmp/s05-ver.err; fail "get_version 回归失败"; }
grep -Eq '^[0-9]+(\.[0-9]+)+' /tmp/s05-ver.out || { cat /tmp/s05-ver.out; fail "版本串非法"; }
ok "get_version 回归通过"

# 用法错误
set +e
./build/wetype init --app "$APP" --no-such-flag >/dev/null 2>/dev/null
rc=$?
set -e
[ "$rc" -eq 2 ] || fail "未知参数应退出 2，实际 $rc"
ok "未知参数退出 2"

echo "S05 PASS"
