# 教程示例

这里的脚本全部可以**离线**运行：使用 `build/tests/fake_server`（本机假模型服务）与临时 `SHELLLOOM_HOME`，不需要真实 API key，也不会修改仓库里的文件。运行前会通过 `make` 构建 `build/bin/shellloom` 与 `build/tests/fake_server`。

从仓库根目录运行：

```bash
make tutorial-check
# 等价于依次运行：
bash tutorials/examples/01-offline-quickstart.sh
bash tutorials/examples/02-session-tour.sh
```

| 文件 | 内容 | 对应章节 |
|---|---|---|
| `01-offline-quickstart.sh` | 启动 `basic` 场景，跑通“模型调用 → bash 工具 → 最终回复”，打印 stdout/stderr、生成的文件、会话目录、meta 与请求数 | [第 1 章](../01-build-and-first-run.md) |
| `02-session-tour.sh` | 跑一次会话后查看 `sessions` 列表、会话目录布局、`session.json`、Markdown 导出，并用 `-c` 续跑 | [第 4 章](../04-sessions-and-transcript.md) |
| `sample-project/AGENTS.md` | 可复制到你自己项目的项目指令示例 | [第 5 章](../05-bash-tool-and-context.md) |
| `sample-project/.shellloom/skills/release-checklist/SKILL.md` | 可复制的技能示例（YAML front matter + 正文） | [第 5 章](../05-bash-tool-and-context.md) |

## 约定与可调项

- 脚本从 `18765`（示例 1）与 `18805`（示例 2）开始依次尝试最多 21 个本机端口，避免端口冲突；可用环境变量 `SHELLLOOM_TUTORIAL_PORT` 改变起始端口：

  ```bash
  SHELLLOOM_TUTORIAL_PORT=20000 bash tutorials/examples/01-offline-quickstart.sh
  ```

- 每次运行用 `mktemp -d` 创建临时目录，退出时删除（包括假服务进程）。
- 假模型只回放固定内容；示例脚本末尾会检查退出码与关键产物，不以模型输出质量为判断依据。
- 示例只依赖 bash、`make`、`seq`、`grep`、`head`、`tail` 等常见工具；不需要 `python3`。

## 使用示例项目

```bash
cp tutorials/examples/sample-project/AGENTS.md /path/to/your/project/AGENTS.md
mkdir -p /path/to/your/project/.shellloom/skills
cp -R tutorials/examples/sample-project/.shellloom/skills/release-checklist \
      /path/to/your/project/.shellloom/skills/
cd /path/to/your/project && shellloom   # 首次会询问是否信任，回答 y
```
