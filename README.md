# MacrohardCompiler

面向 2026 编译系统设计赛 ARM 赛道的 SysY 编译器项目。

规划管线：

```text
SysY Code -> AST -> MacroIR -> LLVM IR -> ARMv8-A .s
```

当前阶段只实现 `Code -> AST`，用于打好前端、调试 XML 和后续 IR lowering 的基础。

## 构建

使用 CMake out-of-tree 构建，所有对象文件都留在 `build/` 下：

```sh
cmake -S . -B build
cmake --build build
```

生成的可执行文件：

```text
build/compiler
```

## 当前用法

输出 AST XML：

```sh
build/compiler --parse input.sy -o input.ast.xml
```

也可以把输入文件放在前面：

```sh
build/compiler input.sy --parse -o input.ast.xml
```

竞赛最终命令形式暂未实现：

```sh
compiler testcase.sy -S -o testcase.s
compiler testcase.sy -S -o testcase.s -O1
```

当前执行 `-S` 会明确报错，避免误以为已经有后端。

## 文档

- [SysY 语言标准整理](docs/sysy_language_standard.md)
- [编译器架构与 MacroIR 设计](docs/compiler_ir_design.md)
- [AI 辅助开发说明](docs/ai_disclosure.md)

原始赛题材料仍保留在 `docs/` 和根目录压缩包中。

## 样例与本地产物

- `cases/functional/`：公开基础功能用例。
- `cases/h_functional/`：公开增强功能用例。
- `cases/performance/`：公开性能用例。
- `artifacts/ast/`：本地生成的代表性 AST XML 和最近一次全量 parse 输出。
- `build/`：CMake 构建目录，所有 `.o`、静态库和 `compiler` 可执行文件都在这里。

## 第三方代码

XML 输出使用 vendored `pugixml`：

- 路径：`third_party/pugixml/`
- 版本：`v1.14`
- 许可证：MIT，见 `third_party/pugixml/LICENSE.md`

## 当前前端覆盖

Parser 当前覆盖 SysY2022 初赛公开用例中的主要语法：

- `int`、`float`、`void`
- 全局/局部变量与常量声明
- 多维数组声明、数组形参与嵌套初始化
- 函数定义与函数调用
- `if`、`else`、`while`、`break`、`continue`、`return`
- 算术、关系、相等、逻辑与/或、一元运算
- 十进制/八进制/十六进制整数
- 十进制和十六进制浮点常量
- C 风格注释和自由空白
- `putf` 所需的字符串字面量实参

语义分析、类型检查、常量求值、MacroIR、LLVM IR 和 ARM 汇编生成尚未实现。
