# AI 辅助开发说明

本项目使用 **OpenAI Codex** 作为人工智能辅助开发工具。Codex 参与了工程骨架、部分
lexer/parser、AST/XML、语义分析、Structured MacroIR、MacroIR pass、CFG/SSA、MachineIR、
寄存器分配、AArch64 emitter、本地运行库、测试/消融脚本和项目文档的初稿生成、代码补全、
重构建议或自动化执行。

团队对生成结果进行了人工审阅和持续修改，包括确定整体架构与比赛约束，修正 signed `%`、
别名、phi copy、spill、ABI 和线程同步问题，将固定语句形状改为数据流/效果/范围/依赖证明，
并通过本地全量、官方评测和真实 Cortex-A53 消融调整 Pass 顺序、阈值及默认启用状态。所有
代码和文档保留 Git 历史，由团队承担最终正确性、性能和合规责任。

AI 不参与编译器运行时决策。提交的编译器是确定性的 C++17 程序，最终 AArch64 `.s` 由
仓库内手写后端产生。更完整的生成范围、人工修改情况和第三方工具边界见根目录
[`report.md`](../report.md) 的“AI 辅助开发披露”。
