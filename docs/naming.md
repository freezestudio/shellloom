# 项目命名评估与推荐

> 评估日期：2027-01-01。检索范围：GitHub 仓库名搜索、PyPI JSON API、npm registry、公开网页搜索与 DNS 解析。
> 这是命名初筛与风险提示，**不构成商标或法律意见**；正式发布前仍需在目标市场（如 USPTO、EUIPO、CNIPA）做第 9/42 类商标检索。

## 1. 命名约束

这个项目是 `microsoft/FreeHand` 核心运行框架的纯 C 重写。命名需要同时满足：

1. **避开原名与同族词**：`FreeHand` 本身是 Microsoft 的项目名，也是历史上 Macromedia/Adobe FreeHand 矢量绘图软件的商标；`hand` 家族还有 OpenHands、BareHand 等智能体项目，继续用 “hand” 极易混淆。
2. **体现理念**：只给模型一个 shell、由模型自己管理上下文（可编辑的 transcript）、一块计量表，其余决策交给模型。
3. **可检索、可注册**：避免与现有智能体运行框架重名，尤其是同品类的 “单 bash 工具 / 极简 harness” 项目。
4. **适合作为 C 项目标识**：短、好拼、好念，能自然衍生 CLI 名、环境变量、配置目录和域名。
5. **不暗示与 Microsoft 或 Adobe 的关联**。

## 2. 候选名与初步查重

| 候选名 | 含义 / 理念关联 | GitHub 仓库名搜索 | PyPI | npm | 其他冲突与风险 | 结论 |
|---|---|---|---|---|---|---|
| **ShellLoom** | shell（唯一的工具）+ loom（织机：编织、裁剪、重组上下文） | 0 条 | 404（未占用） | 404（未占用） | 未发现同名软件；需注意 “Loom” 是视频品牌，且存在 LoomShell、Sheetloom、Helploom 等近似词 | **推荐** |
| OneBash | 一个 bash 工具，直白 | 3 条（SS-Rust 安装工具等，无直接同类 harness） | 404 | 404 | “bash” 命名拥挤，描述性强、显著性弱，商标保护范围窄，容易被理解为 bash 包装器 | 备选 |
| Bareloop | 裸循环 / 极简 loop | 多个：npm 上已有 `bareloop`，另有 BareLoop（Python OpenAI-compatible agent runtime）、loopctl 的 Rust 引擎 BareLoop 等 | 404 | **200（已占用）** | 与现有智能体项目直接重名，且同类 | 淘汰 |
| BareHand | 裸手：不设框架约束 | 有 mrv777/barehand（单 bash 工具的最小 coding agent harness）、Hermes 插件、Ulpi 插件 | 404 | 404 | 与同品类项目直接冲突；与 FreeHand/OpenHands 同族 | 淘汰 |
| Looseleaf | 活页本：模型可自由重排上下文页面 | 多个（kevintngo/looseleaf 手绘组件库、david-engelmann/looseleaf 智能体记忆、LooseLeaf 论文等） | 404 | **200（已占用）** | 多个 AI/智能体领域项目在用，混淆度高 | 淘汰 |
| Handloop | hand + loop | 11 条（HandLoop 3D 手部动作、handloop 修 bug 的 coding agent 等） | 404 | 404 | 与 “hand” 家族及现有 agent 重叠 | 淘汰 |
| ShellMoor | shell + moor（停泊） | 2 条（shellmoor TypeScript 项目、Swift SSH 客户端） | 404 | 404 | 已有同名软件，语义也不够直接 | 淘汰 |
| Loopwright | 循环的匠人 | 43 条（含 gpustack/loopwright 智能体 harness、loopwright 飞行记录器等） | 404 | **200（已占用）** | 同类 harness 已在用 | 淘汰 |
| Selfloop | 自循环 | 16 条（含自改进 loop harness） | 404 | 404 | 与自改进智能体项目撞名 | 淘汰 |
| Unharness | 解除套具 | 未命中同名仓库 | **200（已占用）** | **200（已占用）** | 包名已被占用，且否定式命名不利传播 | 淘汰 |

> 说明：GitHub 仓库名搜索使用 `GET /search/repositories?q=<name>+in:name`；PyPI 使用 `/pypi/<name>/json` 的 HTTP 状态码；npm 使用 `registry.npmjs.org/<name>`。

## 3. 加权评分

权重：语义契合 25%、独特性/可检索性 25%、初步可注册性 20%、发音拼写记忆 15%、生态延展（CLI/包名/域名）15%。1–5 分。

| 候选名 | 语义 25% | 独特 25% | 可用 20% | 拼写 15% | 延展 15% | 加权总分 |
|---|---:|---:|---:|---:|---:|---:|
| **ShellLoom** | 5.0 | 5.0 | 5.0 | 4.0 | 4.0 | **4.70** |
| OneBash | 5.0 | 2.5 | 4.0 | 5.0 | 3.0 | 3.88 |
| Looseleaf | 4.0 | 2.0 | 2.5 | 4.0 | 3.5 | 3.13 |
| Unharness | 4.0 | 2.5 | 2.0 | 4.0 | 2.5 | 3.00 |
| ShellMoor | 3.0 | 2.0 | 2.0 | 4.0 | 3.0 | 2.70 |
| Bareloop | 4.0 | 1.0 | 1.5 | 4.5 | 3.0 | 2.68 |
| BareHand | 4.5 | 1.0 | 1.0 | 5.0 | 2.0 | 2.63 |
| Handloop | 3.5 | 1.5 | 2.0 | 4.5 | 2.0 | 2.63 |
| Loopwright | 3.5 | 1.5 | 1.5 | 3.5 | 3.0 | 2.53 |

## 4. 推荐：ShellLoom

**推荐名称：ShellLoom**（命令与包名 `shellloom`，配置目录 `~/.shellloom`，环境变量 `SHELLLOOM_HOME`、`SHELLLOOM_SESSION`）。

理由：

- **语义准确**：`shell` 对应唯一工具 `bash`；`loom` 对应把上下文当作可裁剪、重组、编织的材料——正好是 FreeHand “让模型自己管理上下文”的核心差异点。名字不把实现锁死为 “agent” 或 “harness”，将来扩展界面、协议或库形态都不违和。
- **初步查重干净**：截至 2027-01-01，GitHub 仓库名搜索 0 条，PyPI 与 npm 的 `shellloom` 均未被占用；`shellloom.com/.dev/.ai/.org/.io` 当前均无 DNS 解析记录（注册状态仍需 whois 确认）。
- **避开高风险词族**：不含 `hand`、`free`、`agent`、`bash`，不会与 FreeHand、OpenHands、BareHand、BareLoop、OneBash 之类项目直接混淆。
- **工程上自然**：CLI 名 `shellloom` 长度适中；会话目录 `~/.shellloom`、环境变量 `SHELLLOOM_*` 都直接可读；缩写可考虑 `sl` 或 `loom`，但正式标识建议统一用 `shellloom`。

风险与缓解：

- “loom” 在协作视频、开发工具中并不稀有（Loom、LoomShell、Sheetloom 等）。`ShellLoom` 作为整体组合词仍足够独特，但正式发布前应做第 9/42 类商标检索，并准备备选名。
- 备选顺序：**OneBash**（描述性最强、最直白，但显著性弱）→ 新造词路线（若 `ShellLoom` 商标受阻，可用 `C-loom`/`loomctl` 等变体，但需重新查重）。
- 域名：建议优先争取 `shellloom.dev` 或 `shellloom.ai`；如均不可得，可在 README 只使用 GitHub 与包名，不绑定域名。

## 5. 改名落地清单

若正式采用 ShellLoom，至少替换以下位置（本仓库已按此命名实现）：

| 位置 | 名称 |
|---|---|
| 可执行文件 | `shellloom` |
| 用户配置 / 凭据目录 | `~/.shellloom`（`SHELLLOOM_HOME`） |
| 容器式会话目录变量 | `SHELLLOOM_SESSION` |
| 会话内传给 bash 的变量 | `SHELLLOOM_SESSION` |
| 会话存储 | `~/.shellloom/sessions/<YYYYMMDD-HHMMSS>-<6hex>` |
| `User-Agent` | `shellloom/<version>` |
| PyPI / npm（若发布） | `shellloom`（当前均未占用） |
| 文档与提示词里的命令名 | `shellloom login`、`shellloom web` 等 |
