#!/usr/bin/env bash
# S02 固定验收脚本（由 lead 维护，实现者不得修改）
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
APP="${WETYPE_APP:-/home/x/文档/wetype-core-3.0.2.689/WeType.app}"
cd "$ROOT"
fail() { echo "FAIL: $*" >&2; exit 1; }
ok()   { echo "ok   $*"; }

[ -d "$APP" ] || fail "找不到官方 App: $APP"

# 1) 构建
make -s wetype >/tmp/s02-build.log 2>&1 || { cat /tmp/s02-build.log; fail "make 构建失败"; }
[ -x build/wetype ] || fail "缺少 build/wetype"
ok "构建成功"

# 2) 正常映射 + JSON
./build/wetype load --app "$APP" --json >/tmp/s02.json 2>/tmp/s02.err \
  || { cat /tmp/s02.err; fail "load 执行失败"; }
python3 - /tmp/s02.json <<'PY' || fail "JSON 断言未通过"
import json,sys
d=json.load(open(sys.argv[1]))
assert d["arch"]=="x86_64", d["arch"]
assert d["base"]=="0x100000000", d["base"]
assert d["mapped"] is True and d["maps_verified"] is True, d
segs={s["name"]:s for s in d["segments"]}
assert len(d["segments"])==5, len(d["segments"])
want={"__PAGEZERO":(4294967296,0),"__TEXT":(38150144,38150144),"__DATA_CONST":(1208320,1208320),
      "__DATA":(1998848,1556480),"__LINKEDIT":(29638656,29626144)}
for name,(vm,fs) in want.items():
    assert name in segs, f"缺少段 {name}"
    assert segs[name]["vmsize"]==vm, (name,"vmsize",segs[name]["vmsize"],vm)
    assert segs[name]["filesize"]==fs, (name,"filesize",segs[name]["filesize"],fs)
assert segs["__TEXT"]["vmaddr"]=="0x100000000"
assert segs["__TEXT"]["initprot"]=="r-x", segs["__TEXT"]["initprot"]
assert segs["__DATA_CONST"]["initprot"]=="rw-", segs["__DATA_CONST"]["initprot"]
assert segs["__DATA"]["initprot"]=="rw-", segs["__DATA"]["initprot"]
PY
ok "JSON 断言通过"

# 3) 人读输出含成功标记
OUT="$(./build/wetype load --app "$APP" 2>/dev/null)"
printf '%s\n' "$OUT" | grep -q "^S02 MAPPED OK$" || { printf '%s\n' "$OUT"; fail "缺少 S02 MAPPED OK"; }
ok "人读输出包含 S02 MAPPED OK"

# 4) 错误路径
set +e
./build/wetype load --app /nonexistent-wetype >/dev/null 2>/tmp/s02-bad.err; rc=$?
set -e
[ "$rc" -eq 3 ] || fail "路径不存在应退出码 3，实际 $rc"
grep -q Traceback /tmp/s02-bad.err && fail "不应出现 traceback"
ok "错误路径退出码 3"

# 5) 不支持的架构
set +e
./build/wetype load --app "$APP" --arch mips64 >/dev/null 2>/tmp/s02-arch.err; rc=$?
set -e
[ "$rc" -eq 4 ] || fail "不支持架构应退出码 4，实际 $rc"
ok "架构错误退出码 4"

echo "S02 PASS"
