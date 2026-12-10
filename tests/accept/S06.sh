#!/usr/bin/env bash
# S06 固定验收（运行时适配；由 lead 维护，实现者不得修改）
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
APP="${WETYPE_APP:-/home/x/文档/wetype-core-3.0.2.689/WeType.app}"
LLVM16="${LLVM16_PREFIX:-$HOME/.local/opt/llvm16}"
cd "$ROOT"
fail() { echo "FAIL: $*" >&2; exit 1; }
ok()   { echo "ok   $*"; }

[ -d "$APP" ] || fail "找不到官方 App: $APP"
[ -f "$LLVM16/usr/lib/x86_64-linux-gnu/libc++.so.1" ] || fail "缺少 libc++16 运行时: $LLVM16"
make -s wetype >/tmp/s06-build.log 2>&1 || { cat /tmp/s06-build.log; fail "构建失败"; }
ok "构建成功"

# 1) 确实加载了 libc++16（不是系统 22）
ldd build/wetype | grep 'libc++.so.1' | grep -q "$LLVM16" \
  || { ldd build/wetype | grep 'libc++' || true; fail "未加载 libc++16"; }
ok "加载 libc++16"

# 2) 初始化
./build/wetype init --app "$APP" --json >/tmp/s06-init.json 2>/tmp/s06-init.err \
  || { tail -30 /tmp/s06-init.err; fail "init 失败"; }
python3 - /tmp/s06-init.json <<'PY' || fail "init JSON 断言失败"
import json,sys
d=json.load(open(sys.argv[1]))
assert d.get("initialized") is True, d
PY
ok "init 成功"

# 3) 运行时报告
./build/wetype runtime-report --app "$APP" --json >/tmp/s06-rep.json 2>/tmp/s06-rep.err \
  || { tail -30 /tmp/s06-rep.err; fail "runtime-report 失败"; }
python3 - /tmp/s06-rep.json <<'PY' || fail "runtime-report 断言失败"
import json,sys
d=json.load(open(sys.argv[1]))
assert d["libcxx"]["version"]=="16", d.get("libcxx")
assert d["log_appender"]=="patched", d.get("log_appender")
assert d["tlv"]=="tu-shared", d.get("tlv")
assert d["network"]=="denied", d.get("network")
assert d["engine"]["initialized"] is True, d.get("engine")
assert d["ctors"]["mode"] in ("safe","all"), d.get("ctors")
assert d["shims"]["stack_guard"] is True, d.get("shims")
PY
ok "运行时报告符合预期"

# 4) 版本调用回归
./build/wetype call --app "$APP" wxime_get_version >/tmp/s06-ver.out 2>/tmp/s06-ver.err \
  || { cat /tmp/s06-ver.err; fail "get_version 回归失败"; }
grep -Eq '^[0-9]+(\.[0-9]+)+' /tmp/s06-ver.out || fail "版本串非法"
ok "get_version 回归通过"

# 5) 无网络
if command -v strace >/dev/null 2>&1; then
    strace -f -e trace=network -o /tmp/s06-net.log \
        ./build/wetype init --app "$APP" --json >/dev/null 2>&1 || true
    grep -qE 'socket\(|connect\(' /tmp/s06-net.log && { cat /tmp/s06-net.log; fail "init 期间出现网络系统调用"; }
    ok "无网络系统调用"
else
    ok "strace 不可用，跳过网络断言"
fi

echo "S06 PASS"
