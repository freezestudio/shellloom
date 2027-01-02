# ShellLoom 教程

这套教程带你从“跑起来”走到“读懂并能修改”ShellLoom：一个纯 C11 的单工具智能体运行框架。教程与源码放在同一个 Git 仓库里，每一章都对应可验证的代码或命令。

所有示例都可以**完全离线**运行：`build/tests/fake_server` 在本机回放模型协议帧，不需要真实 API key。

## 适合谁

- 想用一个“只给模型一个 bash”的极简编码智能体的开发者；
- 想读懂或修改 C 版 agent harness 的工程师；
- 想在自己的项目里复用 ShellLoom 会话目录、协议适配或测试思路的人。

## 开始之前

需要 macOS 或 Linux、C11 编译器、`make` 和 libcurl 开发头文件（Ubuntu/Debian：`libcurl4-openssl-dev`）。可选：`python3`（只用于 PTY 测试）。

在仓库根目录执行：

```bash
make              # 构建 build/bin/shellloom（所有产物都在 build/ 下）
make test         # 120 项单元检查 + 916 项端到端检查（使用假模型服务）
make tutorial-check   # 运行教程里的两个离线示例
```

教程中的命令都默认在**仓库根目录**执行；以 `$` 开头的行表示终端输入。离线示例使用 `fake-model`、`dummy` key 和本机端口，不会产生真实费用。

## 学习路径

| 阶段 | 章节 | 你会学到 |
|---|---|---|
| 入门 | [01 构建与第一次运行](01-build-and-first-run.md) | 依赖、构建、测试基线；离线跑通完整工具循环并读懂输出 |
| 入门 | [02 模型与服务提供方](02-models-and-providers.md) | 三种协议、`login`、环境变量、CLI 覆盖项、effort、费用与限额 |
| 入门 | [03 交互模式与斜杠命令](03-interactive-and-commands.md) | 交互会话、`/help` `/model` `/context` `/cost`、续跑/恢复/分叉 |
| 入门 | [04 会话目录与可编辑 transcript](04-sessions-and-transcript.md) | 会话目录布局、规范条目、编辑采纳与回退、列表/导出/删除 |
| 入门 | [05 bash 工具与上下文](05-bash-tool-and-context.md) | 唯一工具的参数/超时/输出截断、上下文块、`AGENTS.md`、技能、信任机制 |
| 进阶 | [06 架构走读](06-architecture-walkthrough.md) | 模块分层、一次请求的完整生命周期、状态与日志 |
| 进阶 | [07 三种模型协议](07-provider-protocols.md) | 规范 transcript 与各协议的互转、SSE、推理块往返、错误分类与重试 |
| 进阶 | [08 测试与假模型服务](08-testing-with-fake-server.md) | 测试体系、`fake_server` 场景、如何新增一项端到端测试 |
| 进阶 | [09 扩展练习](09-extending-shellloom.md) | 新增斜杠命令、调整工具行为、添加协议场景的练习路径 |
| 参考 | [10 安全边界与排障](10-safety-and-troubleshooting.md) | 无沙箱模型、密钥处理、未实现能力、常见错误排查 |
| 集成 | [11 Web 界面与集成](11-web-and-integrations.md) | `shellloom web`、MCP、ACP、ChatGPT OAuth / Google ADC、Persistent reasoning 与运行中插话 |

只想先把流程跑通：读第 1 章并运行 `make tutorial-check` 即可。

## 教程目录结构

```
tutorials/
├── README.md                     本导览
├── 01-build-and-first-run.md
├── 02-models-and-providers.md
├── 03-interactive-and-commands.md
├── 04-sessions-and-transcript.md
├── 05-bash-tool-and-context.md
├── 06-architecture-walkthrough.md
├── 07-provider-protocols.md
├── 08-testing-with-fake-server.md
├── 09-extending-shellloom.md
├── 10-safety-and-troubleshooting.md
├── 11-web-and-integrations.md
└── examples/
    ├── 01-offline-quickstart.sh   离线完整工具循环演示
    ├── 02-session-tour.sh         会话目录、列表、导出、续跑演示
    └── sample-project/            可直接复制使用的 AGENTS.md 与技能示例
```

## 相关文档

- [项目 README](../README.md)：特性、CLI、与上游 FreeHand 的对照
- [架构说明](../docs/architecture.md)：模块职责、调用链、数据格式
- [测试说明](../docs/testing.md)：测试分层与假模型服务场景
- [命名评估](../docs/naming.md)：ShellLoom 名称的由来与查重记录

## 项目结构一览

```
src/
├── cli/         命令行入口与子命令
├── ui/          交互式终端、行编辑与本机 Web 服务
├── integrations/ ACP 服务与 MCP 客户端
├── runtime/     智能体循环、会话、快照/worktree、事件流
├── provider/    模型协议适配
├── config/      配置、凭据（API key / ChatGPT OAuth / Google ADC）与价格表查询
├── core/        工具、JSON、SHA-256、HTTP
└── generated/   内置提示词、默认配置、模型表
assets/web/      Web 页面模板（构建时嵌入）
tools/           文本资源嵌入脚本
tests/           unit/、e2e/、fixtures/ 测试源码与夹具
docs/            架构、测试与命名文档
tutorials/       本教程与离线示例
build/           所有构建产物（.gitignore 忽略）
```
