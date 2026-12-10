# 便捷入口；Python 侦察工具与 S02 C 宿主共用。
PY ?= python3
CC ?= gcc
APP ?= /home/x/文档/wetype-core-3.0.2.689/WeType.app

WETYPE_CFLAGS ?= -std=c11 -Wall -Wextra -O2 -g
WETYPE_CPPFLAGS ?= -D_GNU_SOURCE -D_FILE_OFFSET_BITS=64 -Isrc

WETYPE_SRCS := \
	src/common/log.c \
	src/common/util.c \
	src/macho/fat.c \
	src/macho/loadcmd.c \
	src/macho/symtab.c \
	src/macho/dyldinfo.c \
	src/macho/export.c \
	src/image/map.c \
	src/image/rebase.c \
	src/image/bind.c \
	src/engine/call.c \
	src/engine/init.c \
	src/shim/resolver.c \
	src/shim/trap.c \
	src/shim/data.c \
	cli/main.c
WETYPE_OBJS := $(patsubst %.c,build/obj/%.o,$(WETYPE_SRCS))
WETYPE_DEPS := $(WETYPE_OBJS:.o=.d)

.PHONY: all check unit accept inspect clean wetype

all: check

wetype: build/wetype

build/wetype: $(WETYPE_OBJS)
	@mkdir -p $(dir $@)
	$(CC) $(WETYPE_CFLAGS) $(LDFLAGS) -rdynamic -o $@ $(WETYPE_OBJS) \
		-Wl,--no-as-needed -lc++ -lc++abi -ldl

build/obj/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(WETYPE_CPPFLAGS) $(WETYPE_CFLAGS) $(CFLAGS) -MMD -MP -c -o $@ $<

check:
	bash scripts/check.sh

unit:
	$(PY) -m unittest discover -s tests/unit -p 'test_*.py'

accept: wetype
	bash tests/accept/S01.sh
	bash tests/accept/S02.sh

inspect:
	$(PY) tools/machoinspect.py inspect --app "$(APP)"

clean:
	rm -rf build tools/__pycache__ tests/unit/__pycache__

-include $(WETYPE_DEPS)
