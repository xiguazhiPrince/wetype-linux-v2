#!/usr/bin/env bash
# 总检查入口：单元测试 + 已启用阶段的验收脚本。
# 由 lead 维护；实现 agent 不得修改。
#
# 已启用阶段列在 tests/accept/ACTIVE 中，每次阶段合入后由 lead 追加。
# 尚未实现的阶段脚本即使已存在也不会被执行。
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"

PY="${PYTHON:-python3}"
export PYTHONDONTWRITEBYTECODE=1
ACTIVE="$ROOT/tests/accept/ACTIVE"

echo "== 单元测试 =="
"$PY" -m unittest discover -s tests/unit -p 'test_*.py'

while IFS= read -r stage || [ -n "$stage" ]; do
    case "$stage" in
        ''|'#'*) continue ;;
    esac
    f="tests/accept/${stage}.sh"
    if [ ! -f "$f" ]; then
        echo "FAIL: 已启用阶段缺少验收脚本 $f" >&2
        exit 1
    fi
    echo "== 验收 $f =="
    bash "$f" || { echo "FAIL: $f" >&2; exit 1; }
done < "$ACTIVE"

echo "check.sh: OK"
