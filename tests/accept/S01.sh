#!/usr/bin/env bash
# S01 固定验收脚本（由 lead 维护，实现者不得修改）
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
APP="${WETYPE_APP:-/home/x/文档/wetype-core-3.0.2.689/WeType.app}"
cd "$ROOT"
fail() { echo "FAIL: $*" >&2; exit 1; }
ok()   { echo "ok   $*"; }

[ -d "$APP" ] || fail "找不到官方 App: $APP"
[ -f tools/machoinspect.py ] || fail "缺少 tools/machoinspect.py"

# 1) 单元测试
python3 -m unittest discover -s tests/unit -p 'test_*.py' >/tmp/s01-unit.log 2>&1 \
  || { cat /tmp/s01-unit.log; fail "单元测试未通过"; }
ok "单元测试通过"

# 2) --help 正常退出
python3 tools/machoinspect.py --help >/dev/null 2>&1 || fail "--help 未正常退出"
ok "--help 正常"

# 3) inspect --json 结构断言
python3 tools/machoinspect.py inspect --app "$APP" --json > /tmp/s01.json 2>/tmp/s01-err.log \
  || { cat /tmp/s01-err.log; fail "inspect 执行失败"; }
python3 - /tmp/s01.json <<'PY' || fail "JSON 断言未通过"
import json,sys
d=json.load(open(sys.argv[1]))
want_counts={"dylibs":80,"undefined":4081,"exports":20826,"wxime_exports":49,"inits":1675,"tlv":56}
for k,v in want_counts.items():
    assert d["counts"][k]==v, f"counts.{k}: {d['counts'][k]} != {v}"
want_imports={"swift":2173,"c":1225,"cxx":332,"objc":258,"cf":61,"security":32}
for k,v in want_imports.items():
    assert d["imports"][k]==v, f"imports.{k}: {d['imports'][k]} != {v}"
assert sum(d["imports"].values())==d["counts"]["undefined"], "imports 之和 != undefined"
assert d["base"]=="0x100000000", f"base={d['base']}"
segs={s["name"]:s for s in d["segments"]}
for name in ("__TEXT","__DATA_CONST","__DATA","__LINKEDIT"):
    assert name in segs, f"缺少段 {name}"
assert segs["__TEXT"]["vmsize"]==38150144, segs["__TEXT"]["vmsize"]
assert segs["__TEXT"]["vmaddr"]=="0x100000000"
assert segs["__DATA"]["vmsize"]==1998848, segs["__DATA"]["vmsize"]   # 0x1e8000
want_dyld={"rebase":80112,"bind":97888,"weak_bind":112560,"lazy_bind":115376,"export":696256}
for k,v in want_dyld.items():
    assert d["dyld_info"][k]==v, f"dyld_info.{k}: {d['dyld_info'][k]} != {v}"
assert len(d["wxime"])==49, len(d["wxime"])
for s in ("wxime_get_version","wxime_create_session","wxime_process_input","wxime_candidate_next"):
    assert s in d["wxime"], f"缺少导出 {s}"
PY
ok "JSON 断言通过"

# 4) 错误输入必须退出码 3 且无 traceback
set +e
python3 tools/machoinspect.py inspect --app /nonexistent-wetype --json >/tmp/s01-bad.out 2>/tmp/s01-bad.err
rc=$?
set -e
[ "$rc" -eq 3 ] || fail "路径不存在应退出码 3，实际 $rc"
grep -q "Traceback" /tmp/s01-bad.err && fail "错误路径输出了 traceback"
ok "错误路径退出码 3 且无 traceback"

# 5) fat 头损坏
printf '\xca\xfe\xba\xbe\x00\x00\x00\x01' > /tmp/s01-broken.bin
set +e
python3 tools/machoinspect.py inspect --app /tmp/s01-broken.bin --json >/dev/null 2>/tmp/s01-broken.err
rc=$?
set -e
[ "$rc" -eq 3 ] || fail "损坏 fat 应退出码 3，实际 $rc"
ok "损坏输入退出码 3"

echo "S01 PASS"
