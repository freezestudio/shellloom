---
name: release-checklist
description: 发布前检查版本号、测试与变更记录；当用户要求发版或生成发布说明时读取本文件。
---

# 发布检查清单

1. 确认 `src/core/util.h` 中的 `SL_VERSION` 已更新。
2. 运行 `make test`，确认单元测试与端到端测试全部通过。
3. 运行 `make tutorial-check`，确认教程示例仍然可执行。
4. 汇总本次改动，写入回复中作为发布说明草稿。
