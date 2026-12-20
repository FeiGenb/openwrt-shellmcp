# openwrt-shellmcp -- development-machine build (NOT the OpenWrt build)
#
# [Intent / 意图] Compile only the modules that do not depend on OpenWrt
# libraries and link them against test stubs, so the protocol layer can be
# unit-tested on a stock Linux box. Cross-compilation and packaging are done by
# mcpd/Makefile (the OpenWrt package makefile), never by this file.
# 只编译不依赖 OpenWrt 库的模块,并链接测试替身,从而在普通 Linux 上单元测试
# 协议层。交叉编译与打包由 mcpd/Makefile(OpenWrt 包 Makefile)负责,与本文件无关。

CC       ?= gcc
CSTD     ?= -std=gnu99
OPT      ?= -O2 -g
WARN     ?= -Wall -Wextra -Wformat=2 -Wshadow -Wpointer-arith \
            -Wstrict-prototypes -Wmissing-prototypes -Wno-unused-parameter

CFLAGS   ?= $(CSTD) $(OPT) $(WARN)
LDFLAGS  ?=

# 由 scripts/fetch-devdeps.sh 生成;缺失时回退到 pkg-config / 系统路径。
-include .devdeps/jsonc.mk
JSONC_CFLAGS ?= $(shell pkg-config --cflags json-c 2>/dev/null)
JSONC_LIBS   ?= $(shell pkg-config --libs json-c 2>/dev/null)

ifeq ($(strip $(JSONC_LIBS)),)
$(warning json-c development files not found.)
$(warning Run ./scripts/fetch-devdeps.sh first, or install libjson-c-dev.)
endif

SRC_DIR   := mcpd/src
TEST_DIR  := tests/unit
STUB_DIR  := tests/stubs
E2E_DIR   := tests/e2e
BUILD_DIR := build

# 不依赖 OpenWrt 库的模块:可在开发机完整编译与测试。
PORTABLE_SRCS := \
	$(SRC_DIR)/mcp_log.c \
	$(SRC_DIR)/mcp_util.c \
	$(SRC_DIR)/jsonrpc.c \
	$(SRC_DIR)/mcp_transport.c \
	$(SRC_DIR)/acl_engine.c \
	$(SRC_DIR)/hints_loader.c \
	$(SRC_DIR)/plugins_loader.c \
	$(SRC_DIR)/mcp_approval.c \
	$(SRC_DIR)/mcp_tools.c \
	$(SRC_DIR)/mcp_protocol.c

# 依赖 ubus/uci 的模块:开发机用 tests/stubs 中的替身顶替。
STUB_SRCS := $(wildcard $(STUB_DIR)/*.c)

TEST_SRCS := $(wildcard $(TEST_DIR)/test_*.c)
TEST_BINS := $(patsubst $(TEST_DIR)/%.c,$(BUILD_DIR)/%,$(TEST_SRCS))

# 开发机服务器:与生产 mcpd.c 共用协议/工具/传输层,只把后端换成替身,
# 事件循环换成阻塞 read。用途是让 Python e2e 脚本能驱动真实 stdio 进程。
HOST_BIN := $(BUILD_DIR)/mcpd-host

INCLUDES := -I$(SRC_DIR) $(JSONC_CFLAGS) -I$(TEST_DIR)

.PHONY: all test test-import test-sync luci-check host e2e sdk-verify sdk-verify-device clean devdeps format-check

all: $(TEST_BINS) $(HOST_BIN)

devdeps:
	./scripts/fetch-devdeps.sh

$(BUILD_DIR):
	@mkdir -p $(BUILD_DIR)

$(BUILD_DIR)/%: $(TEST_DIR)/%.c $(PORTABLE_SRCS) $(STUB_SRCS) | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(INCLUDES) -o $@ $< $(PORTABLE_SRCS) $(STUB_SRCS) \
		$(LDFLAGS) $(JSONC_LIBS)

$(HOST_BIN): $(E2E_DIR)/host_main.c $(PORTABLE_SRCS) $(STUB_SRCS) | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(INCLUDES) -o $@ $< $(PORTABLE_SRCS) $(STUB_SRCS) \
		$(LDFLAGS) $(JSONC_LIBS)

host: $(HOST_BIN)

e2e: $(HOST_BIN)
	python3 $(E2E_DIR)/mcp_stdio_test.py $(HOST_BIN)

# 用官方 MCP SDK(@modelcontextprotocol/client)验证协议实现。
# [Why / 为什么] 其它测试用的都是我们自己写的客户端,只能证明 mcpd 与我们对规范的
# 理解一致;只有独立实现通过,才证明消息分帧与握手对第三方成立。
# 需要 tests/e2e/node_modules/@modelcontextprotocol/client 符号链接到 DSH 自带的
# 官方 SDK(见 tests/e2e/README.md)。
# The official SDK ships inside DSH's own node_modules; link it so a plain
# package-name import resolves. Override SDK_DIR if DSH lives elsewhere.
# 官方 SDK 位于 DSH 自己的 node_modules 里;建链接让按包名 import 能解析。
# DSH 装在别处时用 SDK_DIR 覆盖。
# [Intent / 意图] The SDK path moves with every node upgrade (24.21 -> 24.22
# already happened), so probe the highest installed version instead of pinning one.
SDK_DIR ?= $(shell ls -d $(HOME)/.nvm/versions/node/*/lib/node_modules/@deepseek-ai/dsh/node_modules/@modelcontextprotocol/client 2>/dev/null | sort -V | tail -1)

$(E2E_DIR)/node_modules/@modelcontextprotocol/client:
	@test -d "$(SDK_DIR)" || { echo "official MCP SDK not found at $(SDK_DIR)"; \
		echo "set SDK_DIR=<path to @modelcontextprotocol/client>"; exit 1; }
	@mkdir -p $(E2E_DIR)/node_modules/@modelcontextprotocol
	@ln -sfn "$(SDK_DIR)" $@
	@echo "linked official MCP SDK from $(SDK_DIR)"

sdk-verify: $(HOST_BIN) $(E2E_DIR)/node_modules/@modelcontextprotocol/client
	node $(E2E_DIR)/sdk_client_verify.mjs

# 同一个脚本驱动真实 OpenWrt 设备(经 ssh -> 主机 -> 容器),跑的是真实 ubus/uci。
sdk-verify-device: $(E2E_DIR)/node_modules/@modelcontextprotocol/client
	node $(E2E_DIR)/sdk_client_verify.mjs --device

test: $(TEST_BINS) test-import test-sync luci-check
	@fail=0; \
	for t in $(TEST_BINS); do \
		printf '%-40s' "$$(basename $$t)"; \
		if out=$$(./$$t 2>&1); then \
			echo "ok"; \
		else \
			echo "FAILED"; echo "$$out"; fail=1; \
		fi; \
	done; \
	if [ $$fail -ne 0 ]; then echo "==> some tests FAILED"; exit 1; fi; \
	echo "==> all tests passed"

# luci-app-mcpd 的 JS 模块必须返回 LuCI Class 子类(见 common.js 的注释);
# 裸对象只会在浏览器里报 "factory yields invalid constructor"。
luci-check:
	node $(E2E_DIR)/luci_module_contract_test.mjs

# 运维侧规则库安装脚本的测试(纯 shell,不需要交叉编译)。
# [Why it runs here / 为何放在这里] It is the same class of unit test as the C
# ones: it stubs the parser with a fake mcpd so the test stays on the dev host.
test-import:
	python3 $(E2E_DIR)/acl_import_test.py

# 无人值守库同步脚本的测试(纯 shell)。
test-sync:
	python3 $(E2E_DIR)/mcp_sync_test.py

clean:
	rm -rf $(BUILD_DIR)

format-check:
	@command -v clang-format >/dev/null 2>&1 || { echo "clang-format missing"; exit 0; }
	@clang-format --dry-run --Werror $(SRC_DIR)/*.c $(SRC_DIR)/*.h
