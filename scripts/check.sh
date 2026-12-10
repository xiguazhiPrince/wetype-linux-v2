#!/usr/bin/env bash
# 本地检查入口：单元测试 + CLI 冒烟 + 固定验收。
# 不依赖 make/gcc；所有步骤都可以在只有 python3 的机器上执行。
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"

PY="${PYTHON:-python3}"
APP="${WETYPE_APP:-/home/x/文档/wetype-core-3.0.2.689/WeType.app}"

# 不把 __pycache__ 留在工作区，保持仓库干净。
export PYTHONDONTWRITEBYTECODE=1

echo "== 单元测试 =="
"$PY" -m unittest discover -s tests/unit -p 'test_*.py'

echo "== CLI 冒烟（--help）=="
"$PY" tools/machoinspect.py --help >/dev/null

if [ -d "$APP" ]; then
    echo "== 固定验收 tests/accept/S01.sh =="
    bash tests/accept/S01.sh
else
    echo "ERROR: 找不到官方 App ($APP)，无法执行固定验收。" >&2
    echo "       只跑单元测试请用：$PY -m unittest discover -s tests/unit" >&2
    exit 1
fi

echo "check.sh: OK"
