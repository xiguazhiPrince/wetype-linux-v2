# 便捷入口；Python 侦察工具与 S02 C 宿主共用。
PY ?= python3
CC ?= gcc
CXX ?= g++
APP ?= /home/x/文档/wetype-core-3.0.2.689/WeType.app

# 引擎镜像是用 macOS libc++ 16 编译的（[abi:v160006]），宿主自带的
# libc++（Ubuntu 24.04 是 22）在 std::thread 的 __thread_struct 上
# ABI 不兼容，线程退出会崩在 __nptl_deallocate_tsd。这里固定链接
# LLVM 16 运行时，并经 rpath 写进 ELF，运行时不依赖 LD_LIBRARY_PATH。
LLVM16_PREFIX ?= $(HOME)/.local/opt/llvm16
LLVM16_LIBDIR := $(LLVM16_PREFIX)/usr/lib/x86_64-linux-gnu
WETYPE_RUNTIME_LIBS := -Wl,--no-as-needed -L$(LLVM16_LIBDIR) \
	-Wl,-rpath,$(LLVM16_LIBDIR) -lc++ -lc++abi -lunwind -ldl

WETYPE_CFLAGS ?= -std=c11 -Wall -Wextra -O2 -g
WETYPE_CXXFLAGS ?= -std=c++17 -Wall -Wextra -O2 -g
WETYPE_CPPFLAGS ?= -D_GNU_SOURCE -D_FILE_OFFSET_BITS=64 -Isrc

WETYPE_SRCS := \
	src/common/log.c \
	src/common/timing.c \
	src/common/util.c \
	src/common/md5.c \
	src/install/common.c \
	src/install/config.c \
	src/install/dicts.c \
	src/install/doctor.c \
	src/install/install.c \
	src/install/uninstall.c \
	src/store/sha256.c \
	src/store/store.c \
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
	src/engine/patch.c \
	src/engine/loop.c \
	src/engine/required.c \
	src/engine/session.c \
	src/engine/type.c \
	src/client/client.c \
	src/host/config.c \
	src/host/engine.c \
	src/host/protocol.c \
	src/host/server.c \
	src/host/sandbox.c \
	src/host/supervisor.c \
	src/shim/resolver.c \
	src/shim/trap.c \
	src/shim/data.c \
	cli/main.c
WETYPE_OBJS := $(patsubst %.c,build/obj/%.o,$(WETYPE_SRCS))
WETYPE_DEPS := $(WETYPE_OBJS:.o=.d)

FCITX5_CFLAGS := $(shell pkg-config --cflags Fcitx5Core 2>/dev/null)
FCITX5_LIBS := $(shell pkg-config --libs Fcitx5Core 2>/dev/null)
FCITX5CONFIG_CFLAGS := $(shell pkg-config --cflags Fcitx5Config 2>/dev/null)
FCITX5CONFIG_LIBS := $(shell pkg-config --libs Fcitx5Config 2>/dev/null)

.PHONY: all check unit accept inspect clean wetype fcitx5 test-config

all: check

wetype: build/wetype build/fcitx5/wetype.so

fcitx5: build/fcitx5/wetype.so

build/fcitx5/wetype.so: src/fcitx5/addon.cpp src/fcitx5/engine.cpp \
		src/fcitx5/engine.h src/fcitx5/config.h src/client/client.h \
		build/fcitx5/client.o data/wetype.conf
	@mkdir -p $(dir $@)
	@if [ -z "$(FCITX5_LIBS)" ]; then \
		echo "错误：缺少 fcitx5 开发包（pkg-config Fcitx5Core）" >&2; \
		exit 1; \
	fi
	$(CXX) $(WETYPE_CXXFLAGS) -std=c++20 -fPIC -shared -Isrc \
		$(FCITX5_CFLAGS) \
		-o $@ src/fcitx5/addon.cpp src/fcitx5/engine.cpp \
		build/fcitx5/client.o $(FCITX5_LIBS)

build/fcitx5/client.o: src/client/client.c src/client/client.h
	@mkdir -p $(dir $@)
	$(CC) $(WETYPE_CPPFLAGS) $(WETYPE_CFLAGS) -fPIC -c -o $@ $<

build/tests/test-config: src/fcitx5/config_test.cpp src/fcitx5/config.h
	@mkdir -p $(dir $@)
	@if [ -z "$(FCITX5CONFIG_LIBS)" ]; then \
		echo "错误：缺少 fcitx5 配置库（pkg-config Fcitx5Config）" >&2; \
		exit 1; \
	fi
	$(CXX) $(WETYPE_CXXFLAGS) -std=c++20 -Isrc $(FCITX5CONFIG_CFLAGS) \
		-o $@ src/fcitx5/config_test.cpp $(FCITX5CONFIG_LIBS)

test-config: build/tests/test-config

build/wetype: $(WETYPE_OBJS)
	@mkdir -p $(dir $@)
	@if [ ! -f "$(LLVM16_LIBDIR)/libc++.so" ]; then \
		echo "错误：缺少 libc++16 运行时 $(LLVM16_LIBDIR)/libc++.so" >&2; \
		echo "请先运行 tools/fetch-llvm16.sh，或用 LLVM16_PREFIX=... 指定前缀" >&2; \
		exit 1; \
	fi
	$(CC) $(WETYPE_CFLAGS) $(LDFLAGS) -rdynamic -o $@ $(WETYPE_OBJS) \
		$(WETYPE_RUNTIME_LIBS)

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
