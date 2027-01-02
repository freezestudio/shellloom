# ShellLoom — 纯 C 智能体运行框架
#
# 目录约定：
#   src/           C 源码（core/config/provider/runtime/integrations/ui/cli/generated）
#   assets/        非代码资源（Web 页面模板等）
#   tools/         构建辅助脚本（将文本资源嵌入 C 头文件）
#   tests/unit/    单元测试源码
#   tests/e2e/     端到端测试脚本与假模型服务源码
#   tests/fixtures/ 测试夹具（MCP stub 等）
#   build/         所有生成物（目标文件、依赖文件、可执行文件、生成的头文件）；可安全删除
#
# 常用目标：
#   make / make all        构建 build/bin/shellloom
#   make test              运行单元测试 + 端到端测试（make test-unit / make test-e2e 可分开）
#   make tutorial-check    运行教程离线示例
#   make install           安装到 $(PREFIX)/bin/shellloom（默认 /usr/local/bin）
#   make clean             删除 build/ 与旧布局遗留产物

CC ?= cc
PKG_CONFIG ?= pkg-config
CURL_CFLAGS := $(shell $(PKG_CONFIG) --cflags libcurl 2>/dev/null)
CURL_LIBS := $(shell $(PKG_CONFIG) --libs libcurl 2>/dev/null)
ifeq ($(strip $(CURL_LIBS)),)
CURL_LIBS := -lcurl
endif

PREFIX ?= /usr/local
BUILD_DIR := build
OBJ_DIR := $(BUILD_DIR)/obj
GENDIR := $(BUILD_DIR)/generated
BIN_DIR := $(BUILD_DIR)/bin
TEST_DIR := $(BUILD_DIR)/tests

BIN := $(BIN_DIR)/shellloom
FAKE_SERVER := $(TEST_DIR)/fake_server
UNIT_TEST := $(TEST_DIR)/test_unit

CFLAGS ?= -O2 -g
EXTRA_CFLAGS ?=
EXTRA_LDFLAGS ?=
# 头文件按领域模块加入包含路径；生成的 Web 资源头也作为生成物参与构建。
INCLUDES := -Isrc/core -Isrc/config -Isrc/provider -Isrc/runtime -Isrc/integrations -Isrc/ui -Isrc/cli -Isrc/generated -I$(GENDIR)
CFLAGS += -std=c11 -Wall -Wextra -MMD -MP -pthread $(INCLUDES) $(CURL_CFLAGS) $(EXTRA_CFLAGS)
LDLIBS += $(CURL_LIBS) -lm -pthread $(EXTRA_LDFLAGS)

SRC := $(sort $(wildcard src/*/*.c))
OBJ := $(patsubst src/%.c,$(OBJ_DIR)/%.o,$(SRC))
DEPS := $(OBJ:.o=.d)

all: $(BIN)

$(BIN_DIR) $(TEST_DIR):
	@mkdir -p $@

$(BIN): $(OBJ) | $(BIN_DIR)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $(OBJ) $(LDLIBS)

$(OBJ_DIR)/%.o: src/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

# Web UI 页面模板 -> build/generated/web_assets.h（不把生成物写入源码树）
$(GENDIR)/web_assets.h: assets/web/index.html tools/embed.sh
	@mkdir -p $(dir $@)
	sh tools/embed.sh assets/web/index.html $@ SL_WEB_HTML

$(OBJ_DIR)/ui/web.o: $(GENDIR)/web_assets.h

$(FAKE_SERVER): tests/e2e/fake_server.c | $(TEST_DIR)
	$(CC) -O2 -Wall -Wextra -o $@ $<

# 单元测试只链接库式模块，不链接 CLI、终端界面、会话循环与外部集成服务。
UNIT_EXCLUDE := \
	$(OBJ_DIR)/cli/main.o \
	$(OBJ_DIR)/cli/eval.o \
	$(OBJ_DIR)/ui/repl.o \
	$(OBJ_DIR)/ui/tui.o \
	$(OBJ_DIR)/ui/lineedit.o \
	$(OBJ_DIR)/ui/web.o \
	$(OBJ_DIR)/runtime/session.o \
	$(OBJ_DIR)/runtime/agent.o \
	$(OBJ_DIR)/runtime/events.o \
	$(OBJ_DIR)/integrations/acp.o \
	$(OBJ_DIR)/integrations/rpc.o

$(UNIT_TEST): tests/unit/test_unit.c $(OBJ) | $(TEST_DIR)
	$(CC) $(CFLAGS) -o $@ tests/unit/test_unit.c $(filter-out $(UNIT_EXCLUDE),$(OBJ)) $(LDLIBS)

test-unit: $(UNIT_TEST)
	$(UNIT_TEST)

test-e2e: $(BIN) $(FAKE_SERVER)
	SHELLLOOM_BIN="$(abspath $(BIN))" SHELLLOOM_FAKE_SERVER="$(abspath $(FAKE_SERVER))" bash tests/e2e/run_tests.sh

# 使用 AddressSanitizer + UndefinedBehaviorSanitizer 构建并运行测试（独立 build-asan/ 目录）
asan:
	$(MAKE) BUILD_DIR=build-asan EXTRA_CFLAGS="-O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer" EXTRA_LDFLAGS="-fsanitize=address,undefined" test

test: test-unit test-e2e
	@:

# 教程示例完全离线运行（使用构建出的假模型服务，不需要真实 API key）。
tutorial-check: $(BIN) $(FAKE_SERVER)
	SHELLLOOM_BIN="$(abspath $(BIN))" SHELLLOOM_FAKE_SERVER="$(abspath $(FAKE_SERVER))" \
	SHELLLOOM_NO_CATALOG_SYNC=1 bash tutorials/examples/01-offline-quickstart.sh
	SHELLLOOM_BIN="$(abspath $(BIN))" SHELLLOOM_FAKE_SERVER="$(abspath $(FAKE_SERVER))" \
	SHELLLOOM_NO_CATALOG_SYNC=1 bash tutorials/examples/02-session-tour.sh

install: $(BIN)
	install -d "$(DESTDIR)$(PREFIX)/bin"
	install -m 755 "$(BIN)" "$(DESTDIR)$(PREFIX)/bin/shellloom"

uninstall:
	rm -f "$(DESTDIR)$(PREFIX)/bin/shellloom"

clean:
	rm -rf $(BUILD_DIR) build-asan
	# 兼容清理旧布局遗留产物
	rm -rf shellloom tests/fake_server tests/test_unit tests/test_unit.d tests/test_unit.dSYM

-include $(DEPS)

.PHONY: all test test-unit test-e2e tutorial-check asan install uninstall clean
