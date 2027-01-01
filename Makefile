# ShellLoom — 纯 C 智能体运行框架
CC ?= cc
PKG_CONFIG ?= pkg-config
CURL_CFLAGS := $(shell $(PKG_CONFIG) --cflags libcurl 2>/dev/null)
CURL_LIBS := $(shell $(PKG_CONFIG) --libs libcurl 2>/dev/null)
ifeq ($(strip $(CURL_LIBS)),)
CURL_LIBS := -lcurl
endif
CFLAGS ?= -O2 -g
# 源码按职责分层（见 README“代码结构”），头文件按模块目录加入包含路径。
INCLUDES := -Isrc/core -Isrc/config -Isrc/provider -Isrc/runtime -Isrc/ui -Isrc/cli -Isrc/generated
CFLAGS += -std=c11 -Wall -Wextra -MMD -MP -pthread $(INCLUDES) $(CURL_CFLAGS)
LDLIBS += $(CURL_LIBS) -lm -pthread

SRC := $(sort $(wildcard src/*/*.c))
OBJ := $(patsubst src/%.c,build/%.o,$(SRC))
DEPS := $(OBJ:.o=.d)
BIN := shellloom

all: $(BIN)

$(BIN): $(OBJ)
	$(CC) $(CFLAGS) -o $@ $(OBJ) $(LDLIBS)

build/%.o: src/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

tests/fake_server: tests/fake_server.c
	$(CC) -O2 -Wall -Wextra -o $@ $<

# 单元测试只链接库式模块，不链接 CLI、终端界面与会话循环。
UNIT_EXCLUDE := build/cli/main.o build/ui/repl.o build/ui/lineedit.o build/runtime/session.o build/runtime/agent.o build/runtime/events.o build/runtime/acp.o build/runtime/web.o
tests/test_unit: tests/test_unit.c $(OBJ)
	$(CC) $(CFLAGS) -o $@ tests/test_unit.c $(filter-out $(UNIT_EXCLUDE),$(OBJ)) $(LDLIBS)

test: $(BIN) tests/fake_server tests/test_unit
	./tests/test_unit
	./tests/run_tests.sh

# 教程示例完全离线运行（使用 tests/fake_server，不需要真实 API key）。
tutorial-check: $(BIN) tests/fake_server
	SHELLLOOM_NO_CATALOG_SYNC=1 bash tutorials/examples/01-offline-quickstart.sh
	SHELLLOOM_NO_CATALOG_SYNC=1 bash tutorials/examples/02-session-tour.sh

clean:
	rm -rf build $(BIN) tests/fake_server tests/test_unit

-include $(DEPS)

.PHONY: all test tutorial-check clean
