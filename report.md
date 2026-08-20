# MacrohardCompiler 编译系统分析、设计与实现报告

> 本文描述仓库当前提交的实现。Pass 名称及 O1 默认状态以 `src/mir/mir_pass_registry.cpp` 为准；
> 当前性能以官方测试为准。

## 1. 项目概述

MacrohardCompiler 是面向 2026 编译系统设计赛 ARM 赛道的 SysY 编译器。编译器完成词法分析、语法分析、语义检查、中间表示构造、优化、指令选择、寄存器分配和 AArch64 汇编发射。该编译器支持生成 LLVM IR 作为调试，但最终不使用 LLVM 或 Clang 生成汇编。

项目的核心设计目标是：

1. **正确性可分层验证**：各层级（AST、MacroIR 和 SSA CFG）均可输出 XML 以供验证；CFG 和 MachineIR 有
   独立校验；最终程序运行结果与公开输入输出比较。
2. **高层与低层优化各司其职**：让所有优化运行在“最适合他”的地方。结构化 MacroIR 保留循环、数组对象和调用效果，适合
   范式、循环、向量化和自动并行；SSA CFG 适合 lattice 数据流和标量优化；MachineIR
   处理目标指令、活跃区间、寄存器压力和 Cortex-A53 调度。
3. **目标后端开发**：LLVM IR 只是开发期的对照输出。比赛 `.s` 由本项目的指令选择、
   图着色寄存器分配和 AArch64 emitter 生成。
4. **保守证明**：只有在效果、别名、范围和用途分析证明后，才
   删除中间数组、死写、重复状态或顺序无关的工作；证明失败时保留原程序或运行时回退。
5. **针对 Cortex-A53 的成本模型**：考虑顺序执行、双发射约束、load-use 延迟、NEON、
   cache 连续性、线程创建和 barrier 成本。本地测试使用 Apple Silicon，但实验表明
   A53 的性能特征与 Apple Silicon 有显著差异，因此本机性能测试结果仅供参考。

## 2. 系统架构

```mermaid
flowchart TD
  SRC["SysY source"] --> LEX["Lexer"]
  LEX --> PARSE["Recursive-descent parser"]
  PARSE --> AST["AST"]
  AST --> SEM["Semantic analysis"]
  SEM --> MIR["Structured MacroIR"]
  MIR --> MIROPT["MacroIR O1 pipeline"]
  MIROPT --> CFG["CFG lowering + sealed-block SSA"]
  CFG --> CFGOPT["SSA CFG optimization"]
  CFGOPT --> ISEL["AArch64 instruction selection"]
  ISEL --> PRE["Pre-RA MachineIR optimization"]
  PRE --> RA["Liveness + interference coloring + spill"]
  RA --> POST["Post-RA A53 scheduling"]
  POST --> ASM["Handwritten AArch64 assembly emitter"]
  CFGOPT -. "validation output" .-> LLVM["LLVM IR writer"]
  AST -. "debug" .-> XML["pugixml XML"]
  MIR -. "debug" .-> XML
  CFG -. "debug" .-> XML
```

实际主路径为：

```text
SysY -> AST -> Semantic -> Structured MacroIR -> SSA CFG
     -> AArch64 MachineIR -> register allocation -> ARMv8-A .s
```

LLVM IR writer 在实际竞赛中（即源代码直接生成 .s）不被调用。开发时可以用 Clang 检查 `.ll` 的结构和运行结果；对于本机调试，我们制作了另外一套生成对应 Apple Mach-O 格式的后端（尽量复用 A53 后端）以生成 .s，Clang 也只负责汇编、链接本项目已经生成的 `.s`。仍然不使用 LLVM。

## 3. 模块划分

| 模块 | 主要路径 | 职责 |
| --- | --- | --- |
| 驱动与 CLI | `src/main.cpp` | 解析 `--parse`、`--check`、`--emit-*`、`-S`、优化级别和目标 ABI |
| 公共设施 | `src/common/` | 源位置、类型、诊断、XML 序列化和并行配置 |
| 前端 | `src/frontend/` | token、lexer、parser、AST、作用域、常量求值和语义检查 |
| Structured MacroIR | `src/mir/ir.h`、`ir_builder.cpp` | AST 到内存中的高层 IR，保存结构化控制流和内存对象 |
| MacroIR Pass | `src/mir/mir_pass_*.cpp` | 跨过程、递推、循环、内存、向量和并行优化 |
| CFG/SSA | `src/cfg/` | Structured MacroIR 降级、sealed-block SSA、CFG 验证和 SSA 优化 |
| LLVM 调试输出 | `src/llvm/llvm_writer.cpp` | 从 CFG 输出合法 `.ll`，不参与最终 `.s` 生成 |
| MachineIR | `src/machine/` | 指令选择、phi 消除、MachineIR 优化、活跃性和寄存器分配 |
| AArch64 后端 | `src/backend/aarch64/` | Linux/Apple ABI、标量/向量指令和最终汇编文本发射 |
| 本地运行库 | `runtime/` | 本地输入输出回归使用的 SysY runtime 兼容实现 |
| 第三方库 | `third_party/pugixml/` | 用于 XML 序列化 |
| 测试与实验 | `scripts/`、`cases/`、`artifacts/` | 测试（含 SQLite 提供的同一汇编缓存）、A53 实机比较、消融和调试产物；历史性能记录放在本地忽略归档 |

CMake 使用 C++17，并采用 out-of-tree 构建，源码按前端、IR、CFG、机器层和目标后端拆成独立编译单元。

### 3.1 决赛

决赛在前端支持了 tensor 类型的 lex、parse 和 semant，并可以将 Tensor 属性送入 MIR。

在 MIR pipeline 最前端（无论 O0 还是 O1）强制运行一次 `eliminate-tensor`。

`eliminate-tensor` 为赛时设计，较为粗糙，主要工作是：拆掉 tensor local 的声明和初始化；物化 `@` 的左右子表达式和其本身；将其他二元和一元和标量混合运算转化成循环嵌套的标量运算，具体可参照代码，应该还有一些 bug。

## 4. 前端设计与实现

### 4.1 Lexer 与 Parser

前端采用 lexer 和递归下降 parser。Lexer 处理关键字、标识符、十进制/八进制/十六进制整数、十进制/十六进制浮点数、字符串、运算符、注释和空白。Parser 按声明、表达式、语句拆分为多个编译单元，使用优先级分层解析表达式，并为每个节点保留源码位置。

AST 保留源码结构，不进行任何优化。AST 内容包括：

- 全局与局部变量、常量、函数、数组形参和嵌套初始化器；
- `if`、`while`、`break`、`continue`、`return`；
- 算术、关系、逻辑短路、一元运算和函数调用；
- 原始字面量拼写、字符串实参和 source span。

`compiler --parse input.sy -o output.ast.xml` 使用 pugixml 输出完整 AST XML。

### 4.2 语义分析

语义阶段维护嵌套作用域和符号表，完成：

- 重定义、未定义符号和函数签名检查；
- 标量、数组、指针式数组形参和返回类型检查；
- 常量表达式计算、数组维度和初始化器合法性检查；
- `break`/`continue` 循环上下文检查；
- `int`/`float` 隐式转换和运行时函数调用检查；
- `starttime()`、`stoptime()` 的行号语义。

语义表同时把 `starttime()`、`stoptime()` 标记为 instrumentation barrier。该属性随
MacroIR extern、CFG call 和 MachineIR call 贯穿后端，优化器不再通过字符串识别计时函数。
普通 `get*`/`put*` 仍是不可删除、不可互换次序的有副作用调用，但独立的纯寄存器计算可以在
依赖允许时跨过它们以缩短 live range；计时 barrier 两侧则禁止 CSE、load forwarding、LICM、
producer-consumer 融合和 machine sinking 改变计算归属。

语义分析同时计算各个 tensor 的维度。

## 5. 中间表示设计

### 5.1 Structured MacroIR

MacroIR 是 AST 与 SSA CFG 之间的自定义的类模型。它有意保留源程序的结构化信息，而不在最早阶段完全压平成基本块。

主要节点包括：

- `MirModule`、`MirFunction`、全局和局部声明；
- `Local`、`Store`、`Eval`、`If`、`While`、`Break`、`Continue`、`Return`、`Block`；
- `Const`、`String`、`Address`、`Load`、`Unary`、`Binary`、`Select`、`Call`、`VectorDot`；
- 已证明的 vector、parallel 和 compiler-internal recurrence 节点。

每个节点携带 `Type`、source location 和 pass metadata。数组地址保留 base object、维度、下标表达式和元素类型，使 pass 能区分 `A[i][j]`、`A[j][i]`、连续行和未知别名。类型系统覆盖 SysY 的 `i32`、`f32`、数组和 void；另有仅供编译器内部精确累加与地址计算使用的 `i64`，以及已接通候选前端、等待正式语法确认的固定向量 `Type(element, lanes)`。源语言当前没有 `long`，`VecType` 的正式 EBNF 与完整语义也尚未公开。

这一层不转换为 SSA。它的目的是保留：

- canonical loop 的归纳变量、边界、步长和 trip-count metadata；
- 内存对象身份、读写集合、逃逸和 alias 关系；
- 纯函数与调用 effect summary；
- reduction、private scalar、shared object 和并行候选信息；
- 矩阵、stencil、AXPY、点积等常见工程计算的仿射地址结构。

这也是大多数高层优化的工作层级。MacroIR pass 只在 O1 预设下运行（除了 eliminate-tensor）。

### 5.2 SSA CFG

`src/cfg/cfg_lowering_*.cpp` 将 `if`、`while`、短路逻辑和条件表达式转换成基本块和显式 terminator。局部标量不直接使用栈内存，并在 lowering 时进行 mem2reg，而是在 lowering 时用 sealed-block 算法直接建立 SSA：

1. 未封口块首次读取变量时建立 incomplete phi；
2. 所有前驱已知后 `sealBlock()` 补齐 incoming；
3. 单前驱块直接读取前驱定义；
4. 多前驱块合并各边值，平凡 phi 随后消除。

`verifyCfg()` 检查块是否封口、前驱后继是否一致、terminator 是否完整、phi incoming 是否逐前驱对应以及值类型是否匹配。验证在 lowering 后和 CFG 优化后都执行。

### 5.3 MachineIR

MachineIR 表示接近 AArch64、但在寄存器分配前仍使用虚拟寄存器的指令。它保存：

- opcode、definition、uses、立即数、地址模式和基本块后继；
- GPR/FPR bank、copy preference、spill 权重和循环深度；
- 已证明向量/并行操作的 pseudo-op；
- 目标调用约定、物理寄存器 clobber 和栈帧需求。

第一类固定向量使用 `Vec64`/`Vec128` value class，与标量一样参与 SSA copy、活跃性、干涉图着色、调用参数/返回和 spill。固定向量点积选择为 `FixedVectorDotI32/F32`，在 emitter 中使用 `mul/fmul` 加 `addv/faddp` 归约；整数/浮点元素转换选择为独立的向量 conversion opcode，并发射 `scvtf/fcvtzs`。它不同于“执行整个已证明循环”的向量 pseudo-op；二者共享 SIMD register bank，分配器会把后者的临时寄存器破坏纳入 live-across-call 约束。

MacroIR 各个优化 pass 中已证明的 vector/parallel 节点把 mode、范围和 fallback 条件传到 CFG、MachineIR 与 emitter。

## 6. 优化级别与 Pass 管理

项目只暴露两个优化级别：

- `-O0`：关闭可选优化，但仍执行生成正确汇编所必需的 CFG 构造、phi 消除、寄存器分配 和 ABI lowering。
- `-O1`：开启生产使用的 MacroIR、SSA CFG、MachineIR 和 Cortex-A53 优化预设。

MacroIR pass manager 支持：

```text
--mir-opt=a,b          在预设上额外开启
--mir-disable=a,b      删除指定 pass 的所有 invocation
--mir-pipeline=a,b,a   精确指定顺序，并允许同一 pass 多次运行
--list-mir-passes      查看注册表和启用状态
--list-mir-pipeline    查看实际执行序列
```

O1 的顺序遵循“先改变复杂度，再建立范围与循环形式，再做内存和向量变换，最后并行 outline”的原则。`const-fold`、`algebraic-simplify`、`const-prop`、`cf-simplify`、`dce`、`loop-canon`、LICM 会在关键阶段之间重复运行，考虑收敛，但重复次数有固定上限，避免编译过慢。

## 7. Structured MacroIR 优化

请参考代码实际。需要注意，有些优化代码存在但并没有默认启用，在任何情况下都不应考虑这些东西，是历史遗留下来的（初赛、决赛均未启用）。

## 8. 对于高层模式识别，是否属于样例特判？

我的观点是：若高层优化只匹配函数名、固定输入、固定 X 条语句或固定数组尺寸，以及非常固定的结构（如第一条语句是 A、第二条是 B ...，并且不是很常见的结构），它确实会构成不合规的样例指纹。本项目当前实现采用以下判断标准：

1. **不读取测试身份**：优化器不读取 `cases/` 路径、`.sy` 文件名、公开 benchmark 名称或输入文件内容。
2. **不以源命名触发**：除 SysY ABI 和 `__macrohard_*` compiler runtime 外，不比较源函数名或变量名；参数数量也不是算法类别判断条件。（`__macrohard_*` 是编译器内部的 runtime 函数，由编译器自己创建）。但 `main` 函数是语言入口，`starttime()`/`stoptime()` 是 SysY ABI，`printf()`/`scanf()` 是标准 I/O，`__macrohard_*` 是编译器 runtime，都是合法的可观察点。
3. **按语义角色而非 raw child 位置**：`collectTransparentStatements()` 忽略 `Nop` 并展平透明 `Block`，matcher 通过 def-use、地址和效果找 kernel、latch、guard、reduction。所有真实语义语句必须被角色集合完整消费。
4. **证明可观察性**：但是，若最终输出、返回、I/O、未知调用和逃逸对象无法观察的情况，那么无法证明。
5. **版本化和回退**：依赖输入域、范围、alias 或布局的 fast path 都有运行时 guard；失败执行原程序。
6. **不利用未定义行为**：signed `/` 与 `%` 按向零截断处理，负余数不擅自改成非负；`i32` wrapping、浮点归约顺序和别名均单独建模。

## 9. SSA CFG 优化

MacroIR 降为 SSA 后，`CfgOptimizationPipeline` 运行以下通用优化：

1. **模块级常量与内联**：传播只初始化一次的标量全局；受成本模型限制地内联热叶函数和常量实参调用点。
2. **SCCP**：每个 SSA 值使用 `unknown -> constant -> overdefined` lattice，同时传播可达 CFG 边；收敛后替换常量、删除不可达块并修复 phi。
3. **SSA 整数区间**：在 phi 和循环上迭代 i1/i32/i64 区间，消除冗余 `srem`、安全的 2 次幂余数和已覆盖掩码；控制流常量化仍只交给带可达边证明的 SCCP。
4. **标量 fixed point**：平凡 phi、代数化简、常数乘除强度削减、余数测试简化、局部 CSE、单前驱 CSE、load/store forwarding、小 diamond if-conversion 和 DCE。
5. **纯度与全局本地化**：调用图 fixed point 证明无写函数；将安全函数内频繁全局标量提升为 SSA 局部值，在可观察边界写回。
6. **自然循环与 LICM**：基于 dominator 和 backedge 构造自然循环，只外提纯且内存安全的指令。
7. **归纳变量强度削减**：把 `base+i*stride` 转为派生 phi 的逐轮加法；GEP 转为指针 phi，减少循环中的乘法和地址物化。多维 `a[i+c][j]` 的常量偏移按目标维 stride 换算，无法整除或溢出时保留原 GEP。

不变量有符号除法的 reciprocal+correction 存在，但默认关闭，因为实测中 `sdiv` 对当前循环比展开序列更快。

## 10. 指令选择、phi 消除与寄存器分配

### 10.1 指令选择

`FunctionSelector` 延迟物化地址，先保存 `{base, offset, index, shift}`：常量下标折入 load/store offset，`i32` 动态下标优先使用 `sxtw #2`，2 的幂 stride 使用 shifted add，其他常量 stride 使用乘加。这样 `a[i+3]` 通常不会单独计算指针。

选择器还识别：

- compare + branch 融合；
- 纯整数 `select` 到 `csel`；
- `a*b+c` 和 `c-a*b` 到 `madd`/`msub`；
- 小栈数组直接 `str`/`ZeroMemoryRange` 清零，避免 `bl memset`；
- 立即数、移位操作数、寄存器偏移和连续地址模式。

### 10.2 Phi 消除

每条进入 phi 块的边建立 edge block，并把同一边上的 incoming 当作并行复制求解。无环 copy 先发射；遇到 `a<-b, b<-a` 这样的环，则用临时虚拟寄存器断开；恒等 copy 删除。因此 phi 不进入最终 MachineIR，交换语义也不会被错误的顺序 move 破坏。

### 10.3 Liveness、图着色与 spill

寄存器分配明确使用 CFG 数据流活跃性：

```text
liveOut[B] = union(liveIn[S])
liveIn[B]  = use[B] union (liveOut[B] - def[B])
```

收敛后逆序扫描指令建立干涉图，GPR/FPR 分 bank 图着色。copy 产生合并 preference；参数、调用实参和返回值还产生 ABI 物理颜色偏好。偏好只有在无干涉且不违反 live-across-call 颜色约束时才采用。循环深度和使用频率提高 spill cost；调用处依据 live-across-call 决定 caller/callee-saved 倾向。最终未合并的 ABI 参数按并行复制求解，自复制删除，置换环只用一个保留 scratch 打断。着色失败的虚拟值分配栈槽，选择器/发射器在合法 scratch 寄存器中插入 reload/store。

Pre-RA 还会：

- 简化 Machine CFG；
- 把纯计算后移到首次使用附近，缩短 live range；
- 对高压力循环做 live-through splitting；
- 在压力模型允许时调度虚拟指令；
- 只在成本有利时展开循环内常数除法。

## 11. Cortex-A53 后端

Cortex-A53 是顺序执行、可双发射的核心。没有硬件乱序执行替编译器隐藏所有依赖，因此 Post-RA 调度以 16 条左右的小窗口建立 DAG，覆盖 RAW、WAR、WAW、flags、call、branch、spill、栈指针和保守内存顺序。选择 ready 指令时综合：

- producer-consumer 距离和 critical path；
- load 后优先插入独立非 load 指令；
- 避免无意义地堆叠 load；
- issue class 互补；
- 为后续 `ldp/stp` formation 保留相邻访存机会；
- 不增加 spill、move 或寄存器压力。

Emitter 覆盖：

- Linux AArch64 与 Apple Silicon ABI；
- 合法逻辑/算术立即数和大常量 `movz/movk`；
- scaled/unscaled load/store、`ldp/stp`；
- `madd`、`msub`、`csel`、位测试分支；
- 2 的幂和 magic-number 有符号常数除法/取模；
- `ctz` 到 `rbit + clz`；
- NEON copy、fill、dot、AXPY/mul-add、stencil、条件行和矩阵 row block；
- 叶函数 frame record 省略和 fallthrough block layout。

`ldp/stp` 合并并非假设两条普通 load 会自动双发射，而是 emitter 确实生成成对访存指令。A53 调度的正确性优先于启发式分数：所有 barrier 和物理寄存器依赖先形成硬边，性能权重只能在 ready 集合内选择。

## 12. 测试、验证与可追溯性

### 12.1 回归标准

当前标准是：

- `functional`、`h_functional` 用 O0，并发；
- `performance` 用 O1，串行逐例计时，单例上限 30 秒；
- performance 首例前冷却 5 秒，样例间冷却 1 秒；
- O1 functional 在高风险优化和阶段验收时运行；
- Linux A53 与 Apple 汇编分别验证，目标性能取决于本地 A53 开发板测试结果；
- optimizer compliance 同时有静态扫描、正例和反例。

Apple 汇编测试使用 SQLite 持久缓存。缓存 key 包括完整 `.s`、输入、期望输出、runtime、
Clang/宿主指纹和超时配置；仅历史成功结果可复用。性能消融不使用缓存，以免复用旧计时。

## 14. AI 辅助开发披露

本项目使用 **OpenAI Codex** 作为人工智能辅助开发工具。为满足代码可追溯性和竞赛合规要求，生成范围和人工修改情况说明如下。

### 14.1 AI 生成或辅助范围

Codex 参与了以下工作的初稿生成、代码补全、重构建议或自动化执行：

- CMake 工程骨架和源文件模块拆分建议；
- lexer/parser、AST/XML、语义分析的部分实现，参考课内课程项目；
- Structured MacroIR 类模型、XML writer 和 pass manager 的部分实现；
- 部分 MacroIR、SSA CFG、MachineIR、寄存器分配、AArch64 emitter 和并行 runtime 代码，参考课内课程项目；
- 本地 SysY 运行库、回归/消融/A53 测试脚本、SQLite 测试缓存；
- 架构、优化、审计、性能记录。

### 14.2 人工设计、修改与确认

我对 AI 输出进行了持续人工修改和验证，主要包括：

- 确定 SysY 到 AST、MacroIR、SSA CFG、MachineIR、AArch64 的总体架构和比赛约束；
- 逐项审阅代码、拆分过大编译单元并修复跨平台 C++17 头文件和 ABI 问题；
- 修正 signed `%` 负余数、数组 alias、phi parallel copy、spill、线程同步和运行时回退错误；
- 将固定语句数、raw child 下标和过窄 whole-algorithm matcher 改为数据流、效果、范围、地址和依赖证明；
- 根据 Apple 全量回归、官方结果和真实 Cortex-A53 消融调整 Pass 顺序、线程数、阈值和默认启用状态；

第三方源码仅 vendored pugixml，许可证保留在 `third_party/pugixml/LICENSE.md`。Clang、
GCC、GDB 和系统 pthread 只作为构建、链接、调试或运行时设施，不是生成编译器优化逻辑的
AI 工具。

## 15. 构建与使用

```sh
cmake -S . -B build
cmake --build build
```

常用命令：

```sh
build/compiler --parse input.sy -o input.ast.xml
build/compiler --check input.sy
build/compiler --emit-mir input.sy -O1 -o input.mir.xml
build/compiler --emit-cfg input.sy -O1 -o input.cfg.xml
build/compiler --emit-llvm input.sy -O1 -o input.ll
build/compiler -S input.sy -O1 -o input.s
build/compiler -S input.sy -O1 --target=apple-silicon -o input.s
```

比赛命令形式：

```sh
compiler testcase.sy -S -o testcase.s
compiler testcase.sy -S -o testcase.s -O1
```

## 16. 总结

MacrohardCompiler 是完整的分层编译系统：MacroIR 承担中层语义和依赖证明，sealed-block SSA 承担 lattice 与标量优化，MachineIR 承担活跃区间和寄存器压力，AArch64 后端承担 Cortex-A53 指令质量。项目支持 AST/MIR XML、LLVM 对照输出、macOS 测试和真实 A53 开发板测试四种观察手段。