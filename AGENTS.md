# MacrohardCompiler Agent Guide

本文件适用于整个仓库。修改子目录代码前，也应检查该目录是否存在更具体的 `AGENTS.md`。

## 1. 项目目标与硬约束

MacrohardCompiler 是一个 C++17 实现的 SysY 编译器。生产编译管线为：

```text
SysY source
  -> AST
  -> semantic analysis
  -> structured MacroIR
  -> SSA CFG
  -> MachineIR
  -> register allocation
  -> handwritten AArch64 assembly
```

必须保持以下边界：

- 比赛使用的 `.s` 必须由项目自己的 AArch64 后端生成。
- LLVM IR 和 Clang 只用于开发期对照、汇编、链接和运行验证，不能代替 `ll -> .s` 后端。
- XML 是 AST、MacroIR 和 CFG 的调试输出；使用仓库内 vendored pugixml，不手写 XML 转义器。
- 只公开 `-O0` 和 `-O1`：`-O0` 关闭可选优化，`-O1` 使用生产优化管线。
- O1 优化必须基于语义、数据流、依赖、别名、范围或成本证明，不能识别公开样例身份。

## 2. 代码结构

| 路径 | 职责 |
| --- | --- |
| `src/frontend/` | lexer、parser、AST 和语义分析 |
| `src/common/` | 类型、诊断、source location、XML 和共享整数区间格 |
| `src/mir/` | MacroIR 类模型、构建、XML、分析和高层优化 pass |
| `src/cfg/` | MacroIR lowering、sealed-block SSA、CFG 校验和 SSA 优化 |
| `src/machine/` | 指令选择、MachineIR、活跃性、寄存器分配和机器优化 |
| `src/backend/aarch64/` | Linux Cortex-A53 与 Apple Silicon 汇编发射 |
| `src/llvm/` | 仅供开发期验证的 LLVM IR writer |
| `runtime/` | 本地测试用 SysY runtime 兼容实现，不属于目标后端 |
| `third_party/pugixml/` | vendored pugixml；除升级依赖外不要修改 |
| `cases/` | functional、h_functional、performance 和 optimizer compliance 用例 |
| `scripts/` | 全量回归、定向测试、消融、A53 测量和报告比较 |
| `docs/` | 当前优化说明、SysY 规范和决赛现场指南；历史说明在本地忽略归档 |
| `artifacts/` | 本地生成的 AST/MIR/CFG/LLVM/assembly 调试产物 |
| `build/` | CMake out-of-tree 构建及测试临时文件 |

进一步阅读：

- `report.md`：当前系统架构、实现和结果总览。
- `docs/optimization_reference.md`：当前完整编译管线与优化实现。
- `docs/sysy_language_standard.md`：当前 SysY 语言工作规范。
- `docs/finals_vectype_on_site_guide.md`：正式 VecType EBNF 公布后的现场接入步骤。

## 3. 构建与常用命令

始终使用 out-of-tree CMake 构建，不要在 `src/` 中留下 `.o`：

```sh
cmake -S . -B build -G Ninja
cmake --build build -j4
```

若现有构建目录使用其他 generator，不要强行改 generator；直接运行：

```sh
cmake --build build -j4
```

常用编译器入口：

```sh
build/compiler --parse input.sy -o input.ast.xml
build/compiler --check input.sy
build/compiler --emit-mir input.sy -O1 -o input.mir.xml
build/compiler --emit-cfg input.sy -O1 -o input.cfg.xml
build/compiler --emit-llvm input.sy -O1 -o input.ll
build/compiler -S input.sy -O1 -o input.s
build/compiler -S input.sy -O1 --target=apple-silicon -o input.apple.s
build/compiler --list-mir-pipeline -O1
build/compiler --emit-mir input.sy -O1 --trace-mir-passes -o input.mir.xml
```

`--mir-pipeline=a,b,a` 可以精确指定顺序并重复 pass；`--mir-opt` 在预设上增量启用，
`--mir-disable` 删除该 pass 的全部 invocation。
`--trace-mir-passes` 向 stderr 输出每次 pass invocation 的 `changed/no-change`，适合确认定向
用例实际覆盖了哪些 pass。

## 4. 测试策略

### 4.1 修改后的最低检查

所有代码修改至少执行：

```sh
cmake --build build -j4
git diff --check
```

随后运行与改动层级最接近的定向用例。新增优化必须同时提供可命中的正例和必须拒绝的反例。

### 4.2 优化合规与定向正确性

修改 MacroIR、CFG、MachineIR 或 AArch64 优化后运行：

```sh
scripts/check_optimizer_compliance.sh
RUN_TIMEOUT=20 scripts/run_optimizer_compliance_tests.sh
```

静态脚本检查 benchmark 名称、源码路径、固定 statement 位置等危险匹配；运行脚本还会检查
proof metadata、禁用 pass 后的行为和正反例输出。不要通过删除断言来处理失败，应先判断是实现
回归、成本模型变化，还是断言确实过时。

### 4.3 功能回归

标准功能正确性使用 O0，允许四路并发：

```sh
TEST_SUITES="functional h_functional" \
COMPILER_OPT_LEVEL=0 RUN_TIMEOUT=20 RUN_JOBS=4 \
scripts/run_apple_asm_tests.sh
```

O1 functional 较慢，只在高风险变换、发布检查或怀疑 O1 错编译时运行：

```sh
TEST_SUITES="functional h_functional" \
COMPILER_OPT_LEVEL=1 RUN_TIMEOUT=20 RUN_JOBS=4 \
scripts/run_apple_asm_tests.sh
```

### 4.4 标准全量回归

项目约定的全量标准是：O0 跑 functional/h_functional，O1 跑 performance：

```sh
scripts/run_full_tests.sh
```

默认 functional 四路并发；performance 单线程、单例 30 秒上限。脚本会更新本地性能 CSV 并
与上一份报告比较。可用 `FUNCTIONAL_JOBS`、`FUNCTIONAL_TIMEOUT`、
`PERFORMANCE_TIMEOUT` 和 `FULL_TEST_REPORT` 覆盖默认值。

### 4.5 测试缓存

Apple 汇编回归使用 SQLite 缓存。缓存 key 包含完整 `.s`、输入、期望输出、runtime、宿主工具
指纹和超时；只有历史成功结果可复用。常用控制：

```sh
TEST_CACHE_ENABLED=0 scripts/run_apple_asm_tests.sh
TEST_CACHE_REFRESH=1 scripts/run_apple_asm_tests.sh
python3 scripts/asm_test_cache.py stats
```

性能消融不要使用缓存。若 `.s` 完全相同，可以引用已有正确性和计时记录，但报告中必须标注。

### 4.6 A53 性能验证

Apple Silicon 主要用于快速正确性排雷；Cortex-A53 的收益必须在真实 A53 上判断。目标机地址、
用户和认证信息只能通过本地环境变量提供，不得写入源码、文档、脚本参数默认值或提交记录。

推荐三次运行取最小值，首个样例前冷却 5 秒，执行之间冷却 1 秒：

```sh
A53_RUN_REPETITIONS=3 \
A53_INITIAL_COOLDOWN_SECONDS=5 \
A53_CASE_COOLDOWN_SECONDS=1 \
A53_RESULT_CSV=.local-doc-archive/docs/performance/local/a53_experiment.csv \
scripts/run_a53_cases.sh case-name
```

The provisional finals vector/scalar suite has a wrapper that materializes all
program/profile pairs and applies the same correctness and timing protocol:

```sh
python3 scripts/run_a53_finals_program_suite.py
```

在 shell 或未跟踪的本地配置中设置 `A53_HOST`、`A53_USER`、`A53_PASSWORD` 等连接信息。
性能样例保持串行测试，避免相互抢占；并行程序本身仍按编译器生成的线程数运行。每次比较必须
同时检查退出码和 `.out`，不能只记录时间。

### 4.7 LLVM 对照验证

```sh
COMPILER_OPT_LEVEL=1 HOST_OPT_LEVEL=0 RUN_TIMEOUT=20 \
scripts/run_llvm_ir_tests.sh
```

这只证明 `.ll` 的结构和运行结果，不证明手写 AArch64 后端正确，也不代表目标性能。

## 5. 修改各层时的注意事项

### 5.1 Frontend

- 保留 source location 和原字面量信息，诊断必须指出源位置。
- Parser、AST 与语义规则同时演进；不要在 parser 中偷偷承担类型检查。
- 语法变更至少增加 parse、semantic accept 和 semantic reject 用例。

### 5.2 MacroIR 与 Pass

- 新 pass 实现在独立编译单元，并在 `mir_pass_registry.cpp` 注册 factory、名称和 O1 顺序。
- 优先复用 `mir_pass_support.h`、共享 alias/effect/range API，不复制一套较弱分析。
- 修改 IR 后，旧 metadata 必须失效或重建；不能消费变换前的陈旧证明。
- pass 可以重复执行，因此应尽量幂等，并用 metadata 防止重复物化 helper、global 或 worker。
- 保留 fallback。版本化 guard 失败时必须执行原始语义路径。
- XML metadata 是调试协议；重命名 proof 时同步更新文档和 compliance 断言。

### 5.3 SSA CFG

- 保持基本块 terminator、前驱/后继和 phi incoming 一致。
- lowering 和 CFG 优化后都应能通过 `verifyCfg()`。
- SCCP 负责常量与可达性，整数区间分析负责有界值；不要用循环头区间直接删除退出分支。
- signed `/` 和 `%` 使用向零截断语义；强度削减必须覆盖负数和除零边界。

### 5.4 MachineIR、寄存器分配与后端

- 寄存器分配必须基于 liveness，并正确处理 call clobber、spill、phi copy 和物理寄存器重叠。
- scheduler 的依赖边优先于启发式评分；call、branch、flags、SP、spill 和未知内存效果是 barrier
  或显式依赖。
- Cortex-A53 是顺序执行核心。调度应避免紧邻的 producer/use 和 load/use，但不能增加 spill、
  move 或明显代码膨胀来换取表面上的间隔。
- `ldp/stp`、带偏移寻址、`madd/msub`、`csel` 和 NEON 只在编码约束与语义证明满足时使用。
- 修改 Linux emitter 后也检查 Apple emitter；两者共享语义，但目标对象格式和符号规则不同。

## 6. 优化合规要求

严禁以下做法：

- 比较函数名、变量名、测试路径、源码文件名或公开 benchmark 字符串来选择优化。
- 根据参数个数、公开输入值、固定输出或运行环境猜测测试身份。
- 依赖固定 statement 数量、固定 child 下标或无关语句一插入就失效的源码轮廓。
- 硬编码某个程序的答案，或用预处理读取比赛输入计算答案。
- 利用未定义行为获得只对公开数据成立的结果。

允许识别常见计算范式，例如矩阵乘、stencil、AXPY、归约、模运算和 affine sweep，但必须以
类型、地址、def-use、别名、范围、依赖和可观察性证明描述，且应支持透明 block、无关局部语句、
不同变量名和等价循环写法。不能完整证明时保留原实现。

## 7. 代码风格与工作区卫生

- C++ 标准是 C++17。
- 修改 C/C++ 文件后运行仓库根目录 `.clang-format`：

```sh
clang-format -i path/to/changed.cpp path/to/changed.h
clang-format --dry-run --Werror path/to/changed.cpp path/to/changed.h
```

- 优先使用 `rg` / `rg --files` 搜索。
- 手工编辑保持改动聚焦，不顺带重排无关文件。
- 不回滚、覆盖或提交不属于当前任务的工作区改动。
- 不在 `src/` 写生成文件；调试产物进入 `artifacts/`，构建产物进入 `build/`。
- `cases/` 被 `.gitignore` 忽略。新增需要提交的测试必须显式 `git add -f`，并确认没有大输入或
  私有数据被误加。
- 性能数据写入被 Git 忽略的 `.local-doc-archive/docs/performance/local/`，文件名应包含轮次或
  变更目的，并保留比较基线；不要将性能报告提交到 Git。
- 重要优化按独立、可回退的提交保存；提交前检查 `git status` 和 staged diff。

## 8. 文档与敏感信息

新增、删除、重命名或改变默认 pass 时，同步更新：

- `report.md`
- `docs/optimization_reference.md`
- 必要时更新 `docs/finals_vectype_on_site_guide.md`；性能 CSV 只更新本地归档，不提交

不要在仓库中记录真实主机地址、账号、密码、密钥、个人绝对路径、提交令牌或未公开评测数据。
连接和认证信息使用环境变量或仓库外本地配置。日志和文档引用命令时也必须去除这些内容。

## 9. 完成标准

一个编译器改动只有在以下条件满足后才算完成：

1. 代码完成并通过 clang-format。
2. CMake 构建成功，相关定向用例通过。
3. 优化修改通过静态合规检查及正反例测试。
4. 按风险完成 O0 functional、O1 performance 或高风险 O1 functional 回归。
5. 性能声明有正确性校验、基线、重复采样和 A53 数据支持。
6. 文档与 pass 管线保持一致。
7. 工作区中没有意外生成物、敏感信息或无关 staged 文件。
