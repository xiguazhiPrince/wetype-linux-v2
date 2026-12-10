# 便捷入口；本阶段环境没有 make/gcc，日常检查请直接用 scripts/check.sh。
PY ?= python3
APP ?= /home/x/文档/wetype-core-3.0.2.689/WeType.app

.PHONY: all check unit accept inspect clean

all: check

check:
	bash scripts/check.sh

unit:
	$(PY) -m unittest discover -s tests/unit -p 'test_*.py'

accept:
	bash tests/accept/S01.sh

inspect:
	$(PY) tools/machoinspect.py inspect --app "$(APP)"

clean:
	rm -rf tools/__pycache__ tests/unit/__pycache__
