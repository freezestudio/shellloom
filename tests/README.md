# 测试目录

测试源码与运行产物分离：本目录只保存源码、脚本与夹具；所有编译结果和临时运行目录都在 `build/` 下（由 `make clean` 清理）。

```text
tests/
├── unit/
│   └── test_unit.c      单元测试（120 项检查）
├── e2e/
│   ├── fake_server.c    本机假模型服务源码（编译到 build/tests/fake_server）
│   ├── run_tests.sh     端到端测试脚本（848 项检查，含可选 PTY）
│   └── test_pty.py      可选的真实 PTY 行编辑与运行中插话测试（需要 python3，仅测试阶段使用）
├── fixtures/
│   └── mcp_stub.sh      端到端测试用的最小 stdio MCP 服务器
└── README.md
```

常用命令（在仓库根目录执行）：

```bash
make test             # 构建并运行单元 + 端到端测试
make test-unit        # 只运行 build/tests/test_unit
make test-e2e         # 只构建并运行端到端测试
make build/tests/fake_server
./build/tests/fake_server 18765 basic /tmp/requests.log --json &
```

直接运行脚本时可覆盖路径：

```bash
SHELLLOOM_BIN="$PWD/build/bin/shellloom" \
SHELLLOOM_FAKE_SERVER="$PWD/build/tests/fake_server" \
bash tests/e2e/run_tests.sh
```

详细测试分层、假模型场景与扩展步骤见 [docs/testing.md](../docs/testing.md) 与 [教程第 8 章](../tutorials/08-testing-with-fake-server.md)。
