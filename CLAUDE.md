# CLAUDE.md

@AGENTS.md

## Claude Code

- 用 `/memory` 检查本文件及导入是否已加载。若客户端未展开导入，直接读取同目录的 [AGENTS.md](AGENTS.md)。
- 仓库提供 [`/pr-loop`](.claude/commands/pr-loop.md) 和 [`/dev-loop`](.claude/commands/dev-loop.md)。按任务需要使用，通用入口、验收和权限见共享指南。
- 既有命令、脚本和文档引用的 CLAUDE.md 规则编号对应共享指南中的以下章节。
  - 规则 1、3、4、7 见 [开工与交付](AGENTS.md#开工与交付)，包括补丁、DCO、计划和文档同步。
  - 规则 2 见 [验证标准](AGENTS.md#验证标准)。
  - 规则 5、6 见 [实现约束](AGENTS.md#实现约束)，包括 x86-64 非回归、占位和 SKIP。
