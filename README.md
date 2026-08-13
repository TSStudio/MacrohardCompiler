# MacrohardCompiler

面向 2026 编译系统设计赛 ARM 赛道的 SysY 编译器项目。

详细文档请查阅 [Report](report.md)。

决赛 `VecType` 尚未公布正式语法。仓库已准备集中式候选语法适配器、固定向量 AST/MacroIR/SSA、MachineIR、寄存器分配与基础 NEON 后端；候选拼写只供决赛准备和端到端测试，正式语义仍以届时文档为准。实现边界见 [决赛向量类型准备](docs/finals_vector_type_readiness.md)，现场修改步骤见 [VecType 现场适配教程](docs/finals_vectype_on_site_guide.md)。

规划管线：

```text
SysY Code -> AST -> MacroIR -> LLVM IR -> ARMv8-A .s
```

当前编译管线：

```text
SysY -> AST -> Semantic -> Structured MacroIR -> CFG SSA
      -> Machine IR -> register allocation -> ARMv8-A assembly (.s)
```

开发期可以用 Clang 解析生成的 `.ll`，仅用于检查 LLVM IR 是否合法。Clang/LLVM
不会参与比赛要求的 `-S` 代码生成；Apple Silicon 回归中，Clang 也只负责汇编和
链接编译器手写后端产生的 `.s`。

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

只做语义检查：

```sh
build/compiler --check input.sy
```

输出 MacroIR XML：

```sh
build/compiler --emit-mir input.sy -O1 -o input.mir.xml
```

单独开启或关闭 MIR pass：

```sh
build/compiler --emit-mir input.sy -O1 --mir-disable=licm-lite -o input.mir.xml
build/compiler --emit-mir input.sy -O0 --mir-opt=const-fold,dce -o input.mir.xml
build/compiler --emit-mir input.sy -O0 \
  --mir-pipeline=const-fold,const-prop,const-fold,dce -o input.mir.xml
build/compiler --list-mir-pipeline -O1
```

`--mir-pipeline` 精确指定执行序列，允许同一个 pass 出现多次；`--mir-disable`
会删除该 pass 的所有 invocation。O1 默认管线也会在关键变换阶段之间重复标量清理、
LICM 和循环规范化。

输出 SSA CFG 调试 XML：

```sh
build/compiler --emit-cfg input.sy -O1 -o input.cfg.xml
```

输出 LLVM IR：

```sh
build/compiler --emit-llvm input.sy -O1 -o input.ll
```

输出 Cortex-A53 / AArch64 Linux 汇编：

```sh
build/compiler -S input.sy -O1 -o input.s
```

输出用于本机验证的 Apple Silicon 汇编：

```sh
build/compiler -S input.sy -O1 --target=apple-silicon -o input.s
```

优化级别只有两个：默认 `-O0` 关闭全部优化，`-O1` 使用生产环境的 Structured MIR、
SSA CFG、MachineIR 和 A53 优化预设。部分通用 MIR pass 保留为显式 opt-in，可用
`--mir-opt` 恢复；`--emit-mir` 也支持按 pass 名称关闭，便于调试和消融。

## 本地运行验证

`runtime/sylib.cpp` 是用于本机输入输出回归测试的 SysY 运行库兼容实现。正式比赛
仍应链接组委会提供的目标平台 `libsysy.a`，这个本地库不属于编译器后端。

构建后可运行全部公开输入输出用例：

```sh
scripts/run_full_tests.sh
COMPILER_OPT_LEVEL=1 HOST_OPT_LEVEL=0 RUN_TIMEOUT=20 scripts/run_llvm_ir_tests.sh
COMPILER_OPT_LEVEL=1 RUN_TIMEOUT=20 scripts/run_apple_asm_tests.sh
```

标准全量回归由 `run_full_tests.sh` 执行：`functional` 与 `h_functional` 使用 O0，
`performance` 使用 O1，并采用 30 秒单例上限。测试脚本逐例显示 `current/total`
进度；功能测试默认 4 路并发，性能测试保持单线程。可用 `FUNCTIONAL_JOBS`、
`FUNCTIONAL_TIMEOUT` 和 `PERFORMANCE_TIMEOUT` 覆盖默认配置。

Apple 汇编回归使用 SQLite 持久缓存
`artifacts/test-cache/apple_asm_results.sqlite3`。每次仍重新生成 `.s`；仅当完整汇编、
输入、期望输出、本地 runtime、Clang/宿主指纹和超时配置均一致，且历史结果成功时，
跳过链接与执行并复用计时。报告中的 `cache_hit` 列标记命中情况。设置
`TEST_CACHE_ENABLED=0` 可禁用，`TEST_CACHE_REFRESH=1` 可强制重跑并刷新，
`TEST_CACHE_CLEAR=1` 可在测试前清空；也可运行
`python3 scripts/asm_test_cache.py stats|clear` 检查或清理默认缓存。`TEST_CASE_FILTER`
接受正则表达式，可用于定向验证缓存。消融和重复采样 benchmark 不使用该缓存，因为它们
本身需要重新计时。

`HOST_OPT_LEVEL` 只控制 Clang 如何生成本机测试程序，不会改变编译器产生的 `.ll`，
也不会用于 `compiler -S`。每个用例的标准输出、标准错误、实际结果和失败 diff 按
编译器/宿主优化级别保存在 `build/runtime-tests/compiler-Ox-host-Oy/`。该脚本只验证
LLVM IR 正确性；目标性能应使用 `run_apple_asm_tests.sh` 或 Cortex-A53 实机测量。

公开数据中的浮点输出使用 C99 `%a` 十六进制格式，因此本地 `putfloat` 和
`putfarray` 以公开 `.out` 的实际格式为准。

也可以把输入文件放在前面：

```sh
build/compiler input.sy --parse -o input.ast.xml
```

竞赛命令形式：

```sh
compiler testcase.sy -S -o testcase.s
compiler testcase.sy -S -o testcase.s -O1
```

## 文档

- [编译系统分析、设计及实现报告](report.md)
- [SysY 语言标准整理](docs/sysy_language_standard.md)
- [编译器架构与 MacroIR 设计](docs/compiler_ir_design.md)
- [`bb9c8cc` 之后的 MacroIR pass 与既有 pass 演进](docs/macroir_passes_since_bb9c8cc.md)
- [MacroIR 之后的优化与 AArch64 后端实现](docs/post_macroir_optimizations.md)
- [`bb9c8cc` 之后的优化通用性审计](docs/optimization_audit_since_bb9c8cc.md)
- [优化通用性与竞赛合规说明](docs/optimization_compliance.md)
- [AI 辅助开发说明](docs/ai_disclosure.md)

原始赛题材料仍保留在 `docs/` 和根目录压缩包中。

## 样例与本地产物

- `cases/functional/`：公开基础功能用例。
- `cases/h_functional/`：公开增强功能用例。
- `cases/performance/`：公开性能用例。
- `artifacts/ast/`：本地生成的 AST XML。
- `artifacts/mir/`：本地生成的 MacroIR XML。
- `artifacts/cfg/`：本地生成的 SSA CFG XML。
- `artifacts/llvm/`：本地生成的 LLVM IR `.ll`。
- `artifacts/asm/linux/`：Cortex-A53 / AArch64 Linux 汇编。
- `artifacts/asm/apple/`：Apple Silicon 本机验证汇编。
- `build/`：CMake 构建目录，所有 `.o`、静态库和 `compiler` 可执行文件都在这里。
- `runtime/`：仅供本地回归测试链接的 SysY runtime 兼容实现。
- `scripts/run_llvm_ir_tests.sh`：验证 LLVM IR 并比较公开 `.in/.out`。
- `scripts/run_apple_asm_tests.sh`：汇编、链接并运行手写 Apple AArch64 `.s`。
- 本地 performance 计时默认在首个样例前冷却 5 秒、每个后续样例前冷却 1 秒；可用
  `PERFORMANCE_INITIAL_COOLDOWN_SECONDS` 和 `PERFORMANCE_CASE_COOLDOWN_SECONDS` 覆盖。
- `scripts/run_full_tests.sh`：按 O0 功能、O1 性能的标准组合运行全量回归，并更新
  `docs/performance/local/latest_full_test.csv`；可用 `FULL_TEST_REPORT` 改写报告路径。
- `scripts/check_optimizer_compliance.sh`：静态检查优化器是否引用测试身份或输入路径。
- `scripts/run_optimizer_compliance_tests.sh`：运行泛化 idiom 与缓存隔离定向回归。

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

当前语义阶段已覆盖符号表、类型检查、函数调用检查、常量表达式求值、数组维度检查、初始化器检查和 `break`/`continue` 上下文检查。LLVM IR lowering 已覆盖标量 SSA、phi、结构化控制流、短路逻辑、数组寻址、初始化器、隐式数值转换和 SysY runtime 声明。手写 AArch64 后端已覆盖 phi 消除、指令选择、图着色寄存器分配、合并、spill、栈帧和 Linux/Apple 两套目标汇编格式。

MacroIR 已经是独立的内存类模型，并支持结构化 MIR pass pipeline。当前 pass 包括
`memoize-pure-recursion`、`repeat-reduction`、`bitwise-loop-idiom`、
`arithmetic-recurrence`（兼容别名 `modular-multiply-idiom`）、
`inline-tail-recursive`、
`recursive-base-inline`、`nonzero-prop`、`tail-recursion`、`inline-simple`、`const-fold`、
`algebraic-simplify`、`const-prop`、`cf-simplify`、`dce`、`copy-store-back`、
`loop-canon`、`loop-guard-clamp`、`fixed-point-loop-collapse`、
`repeat-div-rem-pow2`、`loop-unroll`、`licm-lite`、
`memory-cell-promote`、`vectorize-muladd`、`vectorize-fill`、`partial-unroll` 和
`parallel-mark`。SSA CFG 的 O1 管线包括
lattice SCCP、trivial phi 消除、循环热调用点的受限叶函数内联、代数化简、局部 CSE、
DCE、自然循环与归纳变量分析、
LICM、常量乘法强度削减、派生归纳变量与指针归纳变量强度削减。AArch64 后端还会把
有符号常数除法和取模降为移位或 magic-number 高半乘法序列，并执行比较分支融合、
fallthrough 布局、空块穿透、位测试分支、`madd`/`msub` 选择、寄存器偏移访存、
NEON 周期 iota fill 和叶函数 frame record 省略。

所有已实现优化、匹配边界、管线协同关系和 Cortex-A53 后端性能设计见
[`docs/optimization_reference.md`](docs/optimization_reference.md)。
