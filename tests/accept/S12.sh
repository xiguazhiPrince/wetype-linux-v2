#!/usr/bin/env bash
# S12 固定验收脚本（安装、运行时导入与自检；由 lead 维护，实现者不得修改）
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
APP="${WETYPE_APP:-/home/x/文档/wetype-core-3.0.2.689/WeType.app}"
cd "$ROOT"
fail() { echo "FAIL: $*" >&2; exit 1; }
ok()   { echo "ok   $*"; }

[ -d "$APP" ] || fail "找不到官方 App: $APP"
make -s wetype >/tmp/s12-build.log 2>&1 || { cat /tmp/s12-build.log; fail "构建失败"; }
ok "构建成功"

TMP="$(mktemp -d /tmp/wetype-s12.XXXXXX)"
export HOME="$TMP/home"
unset XDG_DATA_HOME XDG_CONFIG_HOME XDG_RUNTIME_DIR
mkdir -p "$HOME"
PREFIX="$TMP/prefix"
cleanup() { rm -rf "$TMP"; }
trap cleanup EXIT

./build/wetype install --app "$APP" --prefix "$PREFIX" --json >"$TMP/inst.json" 2>"$TMP/inst.err" \
    || { cat "$TMP/inst.err" >&2; cat "$TMP/inst.json" >&2; fail "install 失败"; }
python3 - "$TMP/inst.json" <<'PY' || fail "install 输出断言失败"
import json, sys
d = json.load(open(sys.argv[1]))
assert d.get("ok") is True, d
assert d.get("app_path"), d
assert d.get("prefix"), d
PY
ok "install 成功"

for f in "$PREFIX/bin/wetype" \
         "$PREFIX/share/wetype-linux/config.json" \
         "$HOME/.local/share/fcitx5/addon/wetype.conf" \
         "$HOME/.local/lib/fcitx5/wetype.so" \
         "$HOME/.config/environment.d/wetype-fcitx5.conf" \
         "$HOME/.config/systemd/user/wetype-host.service"; do
    [ -e "$f" ] || fail "缺少产物: $f"
done
ok "安装产物齐全"

./build/wetype doctor --json >"$TMP/doc.json" 2>"$TMP/doc.err" \
    || { cat "$TMP/doc.err" >&2; cat "$TMP/doc.json" >&2; fail "doctor 失败"; }
python3 - "$TMP/doc.json" <<'PY' || fail "doctor 断言失败"
import json, sys
d = json.load(open(sys.argv[1]))
assert d.get("ok") is True, d
dicts = d.get("dicts") or {}
assert int(dicts.get("checked", 0)) >= 20, dicts
assert int(dicts.get("failed", 0)) == 0, dicts
assert d.get("plugin", {}).get("installed") is True, d.get("plugin")
assert d.get("binary", {}).get("installed") is True, d.get("binary")
PY
ok "doctor 体检通过（词典校验 >=20，0 失败）"

# 篡改检测：伪造一个缺 bccn.bin 的 App，doctor 必须失败
FAKE="$TMP/Fake.app"
mkdir -p "$FAKE/Contents/MacOS" "$FAKE/Contents/Resources/imeData.bundle"
: >"$FAKE/Contents/MacOS/WeType"
cp "$APP/Contents/Resources/imeData.bundle/index.json" "$FAKE/Contents/Resources/imeData.bundle/" 2>/dev/null || true
python3 - "$PREFIX/share/wetype-linux/config.json" "$FAKE" <<'PY'
import json, sys
p, fake = sys.argv[1], sys.argv[2]
d = json.load(open(p))
d["app_path"] = fake
json.dump(d, open(p, "w"))
PY
RC=0
./build/wetype doctor --json >"$TMP/doc2.json" 2>/dev/null || RC=$?
[ "$RC" = "9" ] || fail "伪造 App 时 doctor 未以 9 退出（rc=$RC）"
python3 - "$TMP/doc2.json" <<'PY' || fail "doctor 未指出缺失文件"
import json, sys
d = json.load(open(sys.argv[1]))
assert d.get("ok") is False, d
blob = json.dumps(d, ensure_ascii=False)
assert "bccn" in blob or "missing" in blob.lower(), blob[:400]
PY
ok "篡改/缺失检测生效（doctor 退出 9 并指出问题）"

# 恢复真实 App 后应恢复健康，并验证幂等安装
python3 - "$PREFIX/share/wetype-linux/config.json" "$APP" <<'PY'
import json, sys
p, app = sys.argv[1], sys.argv[2]
d = json.load(open(p)); d["app_path"] = app
json.dump(d, open(p, "w"))
PY
./build/wetype doctor --json >/dev/null 2>&1 || fail "恢复真实 App 后 doctor 仍失败"
./build/wetype install --app "$APP" --prefix "$PREFIX" --json >/dev/null 2>&1 || fail "重复安装（幂等）失败"
./build/wetype doctor --json >/dev/null 2>&1 || fail "重复安装后 doctor 失败"
ok "重复安装幂等，doctor 仍通过"

./build/wetype uninstall --prefix "$PREFIX" --json >/dev/null 2>&1 || fail "uninstall 失败"
for f in "$PREFIX/bin/wetype" \
         "$HOME/.local/share/fcitx5/addon/wetype.conf" \
         "$HOME/.local/lib/fcitx5/wetype.so" \
         "$HOME/.config/environment.d/wetype-fcitx5.conf" \
         "$HOME/.config/systemd/user/wetype-host.service"; do
    [ ! -e "$f" ] || fail "uninstall 后仍存在: $f"
done
ok "卸载清理干净"

# 网络断言
if command -v strace >/dev/null 2>&1; then
    rm -rf "$PREFIX" "$HOME/.local" "$HOME/.config"
    strace -f -e trace=network -o "$TMP/net.log" \
        ./build/wetype install --app "$APP" --prefix "$PREFIX" --json >/dev/null 2>&1 || true
    if [ -f "$TMP/net.log" ] && grep -qE 'socket\(AF_INET|socket\(AF_INET6|connect\(' "$TMP/net.log"; then
        cat "$TMP/net.log" >&2; fail "安装过程出现网络系统调用"
    fi
    ok "无网络系统调用"
else
    ok "strace 不可用，跳过网络断言"
fi

echo "S12 PASS"
