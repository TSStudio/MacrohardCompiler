# AI 辅助开发说明

本项目使用 OpenAI Codex 辅助生成了部分工程骨架、文档整理、手写 lexer/parser、AST XML 输出、语义分析、Structured MacroIR、MIR pass pipeline、CFG/SSA 构造、LLVM IR 文本 lowering、本地测试运行库、输入输出回归脚本和构建脚本。

人工确认与后续维护要求：

- 团队需要逐步审阅并理解所有生成代码。
- 后续修改应在代码评审或设计文档中记录关键实现决策。
- 若使用外部资料、第三方代码或生成工具，需要在相应源码文件头部或设计文档中继续补充说明。
