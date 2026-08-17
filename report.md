# MacrohardCompiler 编译系统分析、设计与实现报告

> 本文描述仓库当前提交的实现。Pass 名称及 O1 默认状态以 `src/mir/mir_pass_registry.cpp` 为准；
> 当前性能结论以可复现脚本、官方结果和本地忽略归档中的原始记录为准。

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
4. **保守证明，激进消除不可观察工作**：只有在效果、别名、范围和用途分析证明后，才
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

### 3.1 决赛固定向量准备

决赛预告在 `BType`/`FuncType` 中保留了尚未公布正式 EBNF 的 `VecType`，并提示决赛阶段会开放 SIMD 指令文档。当前代码以集中式表面语法适配器隔离候选拼写，统一生成 `Type(element, lanes)`，并贯通 MacroIR/CFG 第一类向量值、向量构造与 lane 操作、SSA/phi/调用、`Vec64`/`Vec128` MachineIR、活跃性寄存器分配、对齐 spill 和基础 AArch64 NEON lowering。

适配器临时接受 `VecType<int><4>`、`Vec4<int>`、`int4`、固定四 lane 的 `VecType<int>` 等候选，只用于准备和端到端回归；正式关键字、合法 lane 集合、字面量、比较和 ABI 仍等待规格公布。类型拼写和点积拼写分别由 `MACROHARD_FINALS_VECTOR_TYPE_SYNTAX` 与 `MACROHARD_FINALS_VECTOR_DOT_SYNTAX` 选择，每次构建只接受各自的一种文法。`MACROHARD_FINALS_VECTOR_IMPLICIT_CONVERSIONS` 则独立选择是否允许同 lane 数 `int`/`float` 向量按标量元素规则隐式转换；该开关不启用标量广播。

第一类向量已支持逐 lane `+`、`-`、`*`、整数/浮点 `/`，以及返回标量的整数/浮点点积。点积候选
表面语法为 `dot(a,b)` 或 `a ^ b`，二者互斥并统一生成 `VectorDotExpr`。SysY 没有源码级
位运算；caret 配置中的 `^` 只表示向量点积，标量操作数会在语义阶段拒绝，其他配置则不产生
该 token。整数向量除以编译期一致非零常量时，CFG 保留 `fixed_vector_sdiv_const_i32`
pseudo，A53 emitter 用幂次偏置移位或 signed magic-number 的 `smull/smull2 + shrn/shrn2`
序列一次处理所有 lane；未知标量或非一致向量除数则只求值一次，逐 lane 执行标量 `sdiv` 并
重组向量。两条路径均保持带符号向零截断语义，不使用浮点近似。

向量隐式转换覆盖初始化、赋值、函数实参、返回值、混合算术和点积。CFG 使用标准向量
`sitofp/fptosi`，MachineIR 保留独立 conversion opcode，AArch64 直接发射
`scvtf/fcvtzs` 的 64/128-bit 向量形式。关闭语义开关时，异构元素向量在前端被拒绝，同类型
向量路径和全部后端表示不受影响。

当前另有 28 个向量程序和 42 个纯标量 SysY2022 程序组成的决赛准备测试集，每个程序使用
小规模、非规则值和较大规模三组输入，共 210 个程序/数据组合。它们同时由 GCC/Clang `-O2`、
本项目 Apple 后端和真实 Cortex-A53 执行。`--trace-mir-passes` 会逐次输出 pass 名称及
`changed/no-change`，测试脚本把每个程序的 trace 保存在
`artifacts/finals_programs/pass_traces/`。当前 70 个程序实际激活生产 `-O1` 管线 81 个唯一
MacroIR pass 中的 60 个（74.1%）；未激活项继续由专门的 optimizer-compliance 正反例验证。
覆盖报告由 `scripts/report_finals_pass_coverage.py` 从 trace 随时重新生成，不作为静态设计文档提交。

新增的长向量程序覆盖整数 MLA、浮点 triad、调用 ABI、寄存器压力、动态/稀疏 lane、copy/update
和 branch phi。真实 Cortex-A53 上三组 profile 共 36 组均通过输出校验，相对修改前汇编的
几何平均加速为 1.029569x；优化主要来自直接 lane 内存访问和安全的固定向量 MLA。

## 4. 前端设计与实现

### 4.1 Lexer 与 Parser

前端采用手写 lexer 和递归下降 parser。Lexer 处理关键字、标识符、十进制/八进制/十六进制整数、十进制/十六进制浮点数、字符串、运算符、注释和空白。Parser 按声明、表达式、语句拆分为多个编译单元，使用优先级分层解析表达式，并为每个节点保留源码位置。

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

这也是大多数高层优化的工作层级。MacroIR pass 只在 O1 预设下运行。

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

下表覆盖当前注册的全部 91 个名称。状态“默认”表示 `-O1` 预设启用；“实验”表示实现保留但只可显式开启（这种大概率是启用后会更慢）；“别名”表示兼容旧 CLI 名称，不是独立算法。

### 7.1 跨过程、递归与递推

| Pass | 状态 | 识别与变换 | 正确性边界 |
| --- | --- | --- | --- |
| `affine-state-cache` | 默认 | 证明递归/迭代返回可写成初始深度加路径摘要，建立编译器私有幂等单字缓存和路径压缩；表容量按模块候选数从 64 MiB 总预算中分配 | 纯转移、稳定不变量、确定编码、终止路径和 cache 对象所有权；份额低于最小可盈利容量或未知效果即拒绝 |
| `affine-cache-fastpath` | 默认 | 在全部消费者完成分析和并行 outline 后，把已证明的 affine cache resolver 版本化为命中包装器与冷 resolver；命中只做一次普通对齐 load 和摘要解码 | 只消费 `affine-state-cache` 证书，校验参数角色、缓存类型/容量和无残留自递归；未命中、越界及零槽完整调用原 resolver |
| `memoize-pure-recursion` | 默认 | 对确定性纯递归结果按参数值记忆化 | 参数必须完整决定结果；可变全局、数组别名或 I/O 阻止变换 |
| `inline-tail-recursive` | 默认 | 在调用点内联小型尾递归路径，暴露 guard 和状态更新 | 成本限制、参数替换无副作用、递归边位置合法 |
| `recursive-base-inline` | 默认 | 将递归基例 guard 内联到调用点；有其他调用点时建立版本化 fast 函数 | 基例必须先于任何副作用；允许数组形参，但 guard/返回值不得访问数组；非全部调用点内联时保留通用版本 |
| `pure-call-cse` | 默认 | 合并相同实参、相同可见状态下返回标量或固定向量的纯函数调用 | call graph fixed point 证明第一类值参数/局部量的纯度；数组参数与未知调用拒绝，表达式 key 包含完整向量 lane/type |
| `nonzero-prop` | 默认 | 从 guard、除法和递归路径传播非零事实 | 控制流合流时取交集，证明不足回到 unknown |
| `exact-divisibility` | 默认 | 传播“被常量整除”等格事实，简化余数和除法 | 保留 signed `/`、`%` 的向零截断语义 |
| `tail-recursion` | 默认 | 将可证明的尾递归改成循环和参数更新 | 递归调用必须处于尾位置，返回和副作用顺序不变 |
| `guarded-recurrence-batching` | 默认 | 识别由 guard 控制的单状态纯递推，将连续转移批量执行 | 状态转移、guard 和退出用途完整证明；余数迭代走原路径 |
| `inline-simple` | 默认 | 内联小型非递归表达式或简单返回函数，函数体中的标量/固定向量局部临时值均可代换 | 数组、复杂 void、递归、类型不完全一致或有副作用实参拒绝 |
| `repeat-reduction` | 默认 | 把相同纯贡献的重复加/乘归约变为计数乘法或幂式摘要 | 运算语义和溢出模型必须允许；浮点不改变求值顺序 |
| `repeat-modular-add` | 默认 | 按 def-use 角色寻找唯一归纳更新和一至两个模状态更新，忽略透明 block、纯局部和纯 Eval 后合并重复模加归约 | 正模数、贡献范围、组合范围和 i32 首步无溢出必须证明，失败保留逐次 `%` |
| `bitwise-loop-idiom` | 默认 | 将任意数量 radix-2 bit extract 上的纯布尔谓词逐 lane 提升为整字按位表达式，同时支持定宽正向计数和倒计数 | 所有 extract/shift/weight/counter 顺序由 def-use 证明；signed 输入由非负 guard 和原循环 fallback 覆盖 |
| `arithmetic-recurrence` | 默认 | `ArithmeticRecurrenceProof` 识别 gcd、powmod、checksum、rolling hash、mulmod 等代数递推 | 用 def-use、代数身份和循环/递归终止证明，不检查函数名 |
| `arithmetic-recurrence-collapse` | 默认 | 闭式求解幂二除法递推和常量 trip count 的 i32 仿射加法归约；对最多 8 步的任意纯单状态 recurrence 使用带原条件的保序展开 | 仿射和在模 `2^32` 环中计算并恢复最终 induction；闭式优先于展开，动态边界、非仿射贡献或副作用均保留原循环 |
| `piecewise-affine-floor-sum` | 默认 | 将等差归纳变量上的一般分段仿射映射、仿射整除和双层有符号模归约闭式求和；也处理普通 `sum += (a*i+b)/m` | `AffineSegment` 证明覆盖 `i`、`C-i`、一般安全 affine 与 `max` 组合；运行时验证非负起点、正步长、无归纳/分子溢出，失败执行原循环；signed-mod 路径按符号段精确保留 C `%`；后端从 segment 语义识别常见双段 max，使用等价的紧凑 lowering |
| `modular-multiply-idiom` | 别名 | 兼容旧命令，实际创建 `arithmetic-recurrence` | 不存在单独的样例专用 matcher |
| `stage-recurrence-cache` | 实验 | 缓存多个阶段复用的标量状态流 | 需要稳定 key、容量 guard 和原循环 fallback；A53 收益不稳定 |
| `partitionable-recurrence` | 实验 | 标注满足幺半群结合关系的递推，供分区合并 | 只在单位元、精确宽乘模和非负域均证明时标注 |

### 7.2 标量、控制流、范围与内存

| Pass | 状态 | 识别与变换 | 正确性边界 |
| --- | --- | --- | --- |
| `wrap-affine` | 默认 | 识别 `i32` wrapping 下的仿射式并规范化常量和系数 | 不利用 C/C++ signed-overflow UB，按本项目 SysY `i32` 语义处理 |
| `const-fold` | 默认 | 折叠纯常量一元、二元、比较、转换和条件表达式；固定向量的 `+ - * /` 对精确常量逐 lane 折叠 | 任一 lane 除零、非法转换或表达式有副作用时不折叠整个向量式 |
| `algebraic-simplify` | 默认 | `x+0`、`x*1`、`!!x`、互补 min/max 等代数化简 | 被删除操作数必须无副作用，区间化简考虑 wrapping |
| `const-prop` | 默认 | 在结构化块内传播标量常量，并传播存储类型完全一致的固定向量常量 | store、未知 call、隐式向量元素转换和控制流边界使事实保守失效 |
| `cf-simplify` | 默认 | 选择常量 `if`、删除 `while(0)`、不可达尾部和空块，展平透明块 | 不越过可观察副作用 |
| `dce` | 默认 | 删除未使用的纯求值、不可达语句和无读取局部 | call、store、volatile 式 runtime 操作保留 |
| `dead-global-store` | 默认 | 从输出、返回和未知调用反向计算可观察全局数组/固定向量写，删除永不被观察的写和对象 | 全局逃逸、未知读取或 store 求值有副作用时保留 |
| `localize-entry-globals` | 默认 | 把单一函数私有使用的标量全局降为局部，使后续 SSA 和寄存器分配可见 | 地址不逃逸，且函数从入口至多执行一次，或存在支配全部使用的无条件初始化；递归和同名遮蔽时拒绝 |
| `local-array-init` | 默认 | 把局部数组清零延后到 guard 后，并只初始化可能读前未写的下标区间 | read-before-write 与逃逸分析；高地址未读区才可裁剪 |
| `copy-store-back` | 默认 | 转发临时副本中的写并删除无必要 copy-back/load | 对象、区间、方向和别名必须证明，重叠时保留原序 |
| `integer-range-prop` | 默认 | 用共享 `Empty/Bounded/Top` 格传播 i1/i32/i64、真假路径、循环 fixed point、调用实参和返回摘要；已证明的宽模乘向调用点传播 `[0,M)` | 内部函数从 `Empty` 求最小不动点；循环深度预算为 16/8/4，第四层起以 `Top` 保守遍历一次；溢出或未知 call 回到 `Top`，不以循环头事实删除退出 guard |
| `nonnegative-range-prop` | 兼容别名 | 调用完整 `integer-range-prop`，兼容旧 CLI | 不再存在独立、较弱的非负推断器 |
| `inline-modular-multiply-fastpath` | 默认 | 将已证明的 double-and-add 模乘调用改为内部 `i64` 宽乘模；递归证明还可消除负乘数冷路径 | 每个 guard 记录来源；只有唯一失败条件是“乘数为负”且递推证明该域恒返回 0 时才使用零 fallback，任何模数或溢出 guard 均保留原调用 |
| `array-region-range-prop` | 默认 | 总结函数对连续数组子区域的值域效果，在递归、迭代或 staged 调用点组合切片 proof | 依赖仿射地址、覆盖、不相交区域、正模数和无 clobber；不要求函数递归、固定语句数或固定调用数 |
| `divide-conquer-modular-domain` | 兼容别名 | 调用 `array-region-range-prop`，兼容旧 CLI | 不在 O1 中作为另一套识别器重复执行 |
| `bounded-remainder-reduce` | 默认 | 消费任意 producer 附加的模域 proof，把范围有限的 signed `% M` 改为有限次条件加减 | 不检查递归或函数名；区间、目标地址、布局和 guard contract 均须完整，失败保留原 `%` |
| `recursive-modular-range` | 兼容别名 | 依次执行上述 producer 与 consumer，兼容旧 CLI | 不在 O1 schedule 中重复运行；禁用旧名会同时禁用二者 |
| `modular-add-strength-reduce` | 默认 | 将有界 `(x+y)%M` 或 `(x-y+M)%M` 改成一次加减和条件修正 | 区间证明决定修正次数，并保持负余数语义 |

### 7.3 循环与可观察性驱动优化

| Pass | 状态 | 识别与变换 | 正确性边界 |
| --- | --- | --- | --- |
| `loop-canon` | 默认 | 识别归纳变量初值、比较、步长和 latch，写入 canonical metadata | 非单调、复杂逃逸控制流或不唯一 latch 不标注 |
| `loop-guard-clamp` | 默认 | 用单调上下界证明删除循环开头必为空的 continue 区间，支持上三角和下三角域 | 同时处理单调上界/下界；guard 之外有副作用则拒绝 |
| `fixed-point-loop-collapse` | 默认 | 静态覆盖时执行一次；否则先执行两次并比较全部持久状态，若到达 fixed point 则停止，未到达则从当前状态继续原循环 | 不靠固定五条语句；检查调用效果、数组快照、live-out、trip count 和控制逃逸；A53 栈快照总量硬限 1 MiB |
| `piecewise-loop-partition` | 默认 | 将固定步长、已知上界且包含单调常量阈值链的循环拆成连续迭代区间，在每个区间内删除不可能的分支 | 需要完整阈值、归纳变量和唯一 latch 证明；拒绝 `break/continue`、不受控代码膨胀和不确定边界，失败时保留原循环 |
| `demand-driven-affine-replay` | 默认 | 从最终可见 load 反向求仿射 transfer 的需求闭包，只重放所需元素 | 未知别名/调用或需求集合过大时保留完整数组循环 |
| `affine-aggregate-propagation` | 默认 | 跨纯函数传播数组总和等聚合量的仿射摘要，支持一个 reduction 后任意多个同宽线性 update pass，避免物化临时数组 | 每个 update 都必须按相同 accumulator 线性更新且 induction 有支配零初始化；聚合必须覆盖全部可观察用途 |
| `representative-aggregate-forwarding` | 默认 | 将链式/并查集容器中只用于最终聚合的值前推到代表节点 | 容器不逃逸，节点值与遍历顺序不可单独观察 |
| `closed-container-repartition` | 默认 | 对模块内封闭整数 key 容器扩大或直接化桶域，移除冲突链 | key 范围、容器不逃逸、节点身份不可观察；否则原容器 |
| `pure-call-licm` | 默认 | 将返回标量或固定向量、参数循环不变的纯调用外提 | callee 纯度、实参不变和内存读集合不被循环写破坏；零迭代 guard 保留求值语义 |
| `licm-lite` | 默认 | 外提标量/固定向量第一类值的纯表达式局部初始化和安全 load | 不跨 call、未知 store 或可能 alias 的写 |
| `lexicographic-sweep-forward` | 默认 | 在连续 sweep 间转发边界 def-use，删除重复初始化/读取 | 对象和仿射边界一致，中间无 clobber |
| `affine-array-contraction` | 默认 | 将只保留有限后向依赖、最终仅输出少数切片的任意维仿射数组收缩为环形平面与输出快照 | 闭世界对象用途、规范循环域、唯一当前点写、无未来读/调用；无法完整证明则拒绝 |
| `lexicographic-wavefront` | 默认 | 对任意秩规范 affine sweep 自动选择调度轴与正整数权重，构造 frontier 并行；常见首两轴调度复用 ring/row-snapshot 快路径，其他轴组合使用完整存储物化 | 每条跨任务依赖必须严格指向更早 frontier；无法证明、域为空或物化失败均保留原循环 |
| `interval-dp-wavefront` | 默认 | 将按左端点递减、右端点递增求值的区间 DP 改为分块副对角线 wavefront | 每个目标写必须唯一，所有同表读取必须是当前单元或被当前区间包含的严格子区间；tile 内保留原序，frontier 间 barrier；仅对循环外声明且确有 live-out 的 induction/split 写回，循环局部量由 worker 自有局部承载；证明失败保留串行循环 |
| `triangular-frontier` | 实验 | 把三角域改写为 frontier 推进并并行同一前沿 | 证明正确但同步成本过高，默认关闭 |
| `loop-unroll` | 默认 | 对小常量或成本合适的规范循环完整/定长展开 | 控制逃逸、代码膨胀和寄存器压力受限 |
| `partial-unroll` | 默认 | 对一般规范循环生成定长展开主体和余数循环；按目标 lowering 成本估算 call、除余和宽模乘的复制代价 | 动态 trip count 保留精确 remainder 路径；高成本主体受代码增长预算约束；第一类向量/lane 以及 `Vector*`/`ParallelFor` 隐含内存效果节点不进入标量只读索引展开，也不能被外层嵌套展开跨越 |
| `ordered-recurrence-unroll` | 默认 | 对有顺序状态依赖的纯递推做多步组合，保留迭代顺序 | 不把非结合状态重排，尾部逐次执行 |
| `unroll-and-jam` | 默认 | 依据嵌套循环、地址和依赖证明展开外层并合并内层 | 不要求固定语句数；别名、跨迭代依赖或压力过高即拒绝 |
| `annihilator-recurrence-skip` | 默认 | 当状态进入代数吸收元后跳过后续无效果迭代 | 必须证明吸收性质和后续无其他可观察作用 |

### 7.4 内存布局、矩阵和向量化

| Pass | 状态 | 识别与变换 | 正确性边界 |
| --- | --- | --- | --- |
| `axis-swapped-shadow` | 默认 | 为反复按转置方向读取的二维对象维护同步 shadow，使两种读取都连续 | 写点同步、对象身份、生命周期和额外内存成本受控 |
| `memory-cell-promote` | 默认 | 将循环中固定或可唯一定位的 DP cell 提升为标量并延迟写回 | MemorySSA 风格 clobber/alias 证明，退出时写回可见状态 |
| `row-update-interchange` | 默认 | 将矩阵行更新交换为 cache 连续的循环顺序 | 角色、仿射地址和无跨行依赖完整覆盖 |
| `row-recurrence-interchange` | 默认 | 对带行递推和归约的矩阵循环交换/分块 | 保留递推顺序；只重排独立维度 |
| `vectorize-copy` | 默认 | 连续 `i32` 前向 copy 生成 NEON 节点 | 运行时重叠 guard；可能破坏前向语义时标量 fallback |
| `vector-lane-simplify` | 默认 | 按常量 lane 需求折叠 construct/splat/insert/extract，把只消费少数 lane 的纯向量表达式转成标量表达式，并化简 uniform construct/splat 的整数零、一恒等式 | 直线区域可跟踪身份唯一的局部/全局对象；call、可能别名的参数数组写、循环入口和控制流合流杀死事实；浮点不套用整数零恒等式 |
| `vectorize-muladd` | 默认 | 连续数组 `dst += lhs * rhs` 或相应模式向量化；支持非负常量下界和纯标量临时量展开 | 唯一可见 store/latch、stride、类型、别名和 wrapping/float 语义匹配 |
| `vectorize-axpy` | 默认 | 连续 `y = a*x + y` 范式向量化；基址按非零 lower 归一化 | 标量系数不变，输入输出关系可证明，其他 store/call 拒绝 |
| `vectorize-dot-reduction` | 默认 | 连续整数点积使用多 lane NEON 归约；支持纯临时和非零 lower | 整数 wrapping 归并；浮点顺序敏感时不使用 |
| `vectorize-stencil` | 默认 | 固定有限邻域、零边界二维 stencil 分离 interior/boundary | kernel 只读、输入输出 noalias、边界语义精确 |
| `vectorize-divadd` | 默认 | 连续元素除法后加/归约的向量或批处理 lowering | 除数范围和 signed 修正规则必须证明 |
| `vectorize-fill` | 默认 | 角色扫描连续常量、iota 或周期值填充并转为 NEON/批量清零，允许透明语句、纯临时和非零 lower | 周期上限 256 是 A53 代码成本策略；保留尾部和最终绝对归纳变量值 |
| `vectorize-fixed-update` | 默认 | 把四个 lane-equivalent 展开块合并为 A53 128-bit fixed-vector 更新，表达式可读取任意数量的互异局部源数组 | 四 lane 是目标宽度；要求唯一 store/latch、连续 lane、局部对象不别名、表达式同构，且每个节点都是同质 i32；混合浮点/隐式转换拒绝 |
| `vectorize-affine` | 实验 | 一般连续仿射 map 的向量化 | guard 和代码膨胀在默认工作负载收益不稳 |
| `vector-noalias-propagation` | 默认 | 把已证明分区/noalias contract 传播到生成的向量 worker | metadata 只有在 producer ownership 与地址证明成立时可信 |
| `axis-swap-conditional-dot` | 默认 | 对条件选择轴的连续 dot 建立运行时版本，选择 cache 连续方向 | 两个版本均有完整范围和 alias guard |
| `symmetric-contraction` | 默认 | 证明双线性/条件点积在交换两个行索引后不变，只计算上三角并镜像写回 | 方阵、相同循环域、完整语义角色、同基址对称输入和 i32 回绕归约均须证明 |
| `axis-swap-conditional-row` | 实验 | 对条件选择轴的行更新建立双布局版本 | shadow/guard 成本不稳定，默认关闭 |

矩阵相关 pass 可能识别工程中常见的 row update、dot、AXPY、stencil 和 blocked matrix kernel，它们不匹配函数名、参数个数或公开样例尺寸。匹配条件是循环层级、地址仿射式、stride、读写角色、alias、escape 和完整效果覆盖；插入透明块或重命名，合理调整顺序不会改变优化结果，但如果加入一个真实未知副作用则会拒绝优化。这种“按计算范式选择内核”与编译器识别 memcpy、dot product 或 GEMM micro-kernel 属于同一类通用优化。

### 7.5 自动并行化

| Pass | 状态 | 识别与变换 | 正确性边界 |
| --- | --- | --- | --- |
| `parallel-mark` | 默认 | 对 canonical loop 做 affine dependence、private scalar、reduction、call effect 和 alias 分析，只写候选 metadata | 每次运行先清除自身旧 metadata 并重算；单位步长 signed 模归约可用逐贡献范围验证和精确顺序回退，非单位步长交给有序 map；其他未知 loop-carried dependence 均拒绝 |
| `parallel-modular-versioning` | 默认 | 为可结合的模归约建立范围守卫 fast path | 正模、非负贡献、宽累加和 fallback |
| `parallel-ordered-map` | 默认 | 对不能交换的非单位步长 signed 模归约，并行计算独立纯 `f(i)`，暂存结果后由主线程按源顺序更新状态 | map 无副作用、存储不冲突；递归或可能从并行区重入时拒绝共享缓冲；有序合并保持 signed `%` 等顺序语义 |
| `parallel-cyclic-schedule` | 默认 | 对依赖允许的循环选择 cyclic 静态分配改善负载均衡 | 依赖证明与 trip-count 阈值控制 |
| `parallel-outline` | 默认 | 把已证明循环体提取为 compiler-owned worker，并生成串行/并行版本 | worker metadata 由 producer 结构证明，保留顺序 fallback |
| `partitioned-row-update` | 默认 | 将已分区 worker 内连续行更新降为向量 row kernel | partition/noalias、完整语义角色和 def-use 偏序证明；不要求独立初始化具有固定源码顺序 |
| `persistent-parallel-fusion` | 默认 | 将连续并行区域复用到持久 pthread worker pool，减少创建成本 | worker 形参写集合先映射回 caller actual object，再检查循环不变量；acquire/release 同步和 task generation 隔离 |
| `partitioned-parallel-fusion` | 默认 | 融合同一分区和对象集合上的连续 parallel loops | 中间可观察点、alias 或 barrier 需求会阻止融合 |
| `parallel-worker-unroll` | 实验 | 展开 compiler-owned worker 内循环 | A53 上寄存器压力/代码增长可能抵消收益，默认关闭 |
| `parallel-reduction-unroll` | 默认 | 对已证明唯一 reduction 的 worker 使用双累加器 | 保留整数语义，尾部顺序明确 |
| `vectorize-pure-map-reduction` | 默认 | 将 ordered-map worker 的纯 map 与内部 `i64` 归约向量化 | 仅消费 compiler-owned proof metadata，溢出和尾部精确 |
| `parallel-row-interchange` | 默认 | 在并行外层不变时交换 worker 内矩阵循环以连续访存 | 分区间写集合不交，交换维度无依赖 |
| `partitioned-row-recurrence-block` | 默认 | 为分区行递推生成 A53 NEON/register tile block | 常见矩阵 kernel，入口由 stride、noalias、范围和 mode 证明 |

运行时使用 libc pthread。主线程参与计算，最多四路静态分块，线程数在 `src/common/parallel_config.h` 配置。小循环和不满足 guard 的输入，则执行顺序版本，不并行化。持久 worker 通过 generation 和 acquire/release 原子同步，以提供复用；有序 map 每参与线程可使用的贡献缓冲预算为可调常量，当前为 128 MiB。

同步策略由证明 pass 写入的 region metadata 选择，而不是全局固定。普通 interval-DP
frontier 使用低开销纯自旋 barrier；高频 lexicographic wavefront 使用“先短暂 `yield`
指令自旋、等待过久后调用 libc `sched_yield`”的 cooperative barrier。二者仍保持四个静态
分区，不改变依赖证明。真实 A53 的 CPU2-3 亲和消融中，合作式等待使三组 affine sweep 的
几何平均速度约提升 `1.99x`，而 interval-DP 不被迫承担函数调用式让出的成本。

## 8. 对于高层模式识别，是否属于样例特判？

我们的观点是：若高层优化只匹配函数名、固定输入、固定 X 条语句或固定数组尺寸，以及非常固定的结构（如第一条语句是 A、第二条是 B ...，并且不是很常见的结构），它确实会构成不合规的样例指纹。本项目当前实现采用以下约束：

1. **不读取测试身份**：优化器不读取 `cases/` 路径、`.sy` 文件名、公开 benchmark 名称或输入文件内容。
2. **不以源命名触发**：除 SysY ABI 和 `__macrohard_*` compiler runtime 外，不比较源函数名或变量名；参数数量也不是算法类别判断条件。（`__macrohard_*` 是编译器内部的 runtime 函数，由编译器自己创建）。但 `main` 函数是语言入口，`starttime()`/`stoptime()` 是 SysY ABI，`printf()`/`scanf()` 是标准 I/O，`__macrohard_*` 是编译器 runtime，都是合法的可观察点。
3. **按语义角色而非 raw child 位置**：`collectTransparentStatements()` 忽略 `Nop` 并展平透明 `Block`，matcher 通过 def-use、地址和效果找 kernel、latch、guard、reduction。所有真实语义语句必须被角色集合完整消费。
4. **证明可观察性**：不过，若最终输出、返回、I/O、未知调用和逃逸对象无法观察的情况，那么无法证明。
5. **版本化和回退**：依赖输入域、范围、alias 或布局的 fast path 都有运行时 guard；失败执行原程序。
6. **不利用未定义行为**：signed `/` 与 `%` 按向零截断处理，负余数不擅自改成非负；`i32` wrapping、浮点归约顺序和别名均单独建模。

本项目的优化中，几个“非特殊匹配”的具体例子：

### 8.1 Fixed-point loop collapse

该优化试图证明“循环不动点”，即如果循环本来需要执行 N 轮迭代，经过两轮后状态不变，则以后迭代不会改变状态，那么自动停止。

它不是检查“循环体语句满足某种特征”后删除循环。它的运行有两种模式，静态和动态：静态路径要求每轮完整覆盖持久状态且不读取本轮之前尚未覆盖的旧状态，则循环只执行一次。动态路径先执行两轮，保存第一轮后的所有标量和一维数组状态，比较第二轮后是否相同；相同说明当前状态已是 `F(s)=s`，以后迭代不可改变状态，否则从已执行两轮后的归纳变量继续原循环。调用必须是可分析的用户函数，I/O、未知调用、escaping control、live-out 归纳变量和过大状态体都会拒绝。

### 8.2 Arithmetic recurrence

该优化试图证明各类代数递推的闭式或幂等形式，包括循环和递归实现。不匹配固定语句数，而是通过 def-use、代数恒等式和循环/递归终止证明，且收集了各类数学类函数的写法，并转换为本平台上的高效实现。

当前框架提取状态向量、转移式、guard、单位元、结合关系和终止度量，可用于 gcd reduction、powmod、checksum、polynomial rolling hash 与循环/递归 mulmod。可以做到“插入一个无关局部声明”不会导致优化实效；改变一条状态写，使代数证明不成立则不会优化。

### 8.3 可见性驱动数组消除

`demand-driven-affine-replay`、`affine-aggregate-propagation` 和 `representative-aggregate-forwarding` 使得程序不根据实际运算结果来输出数据。

它们从一般的 return/I/O/未知调用和逃逸内存反向追踪需求，保留能到达这些观察点的 transfer。例如一个临时数组只被后续求和读取，可以传递“总和变化量”；一旦任一元素地址逃逸或被单独输出，就保留数组。

相当于只计算最终产生可见结果的最小子集，避免了不必要的内存物化和访问。

### 8.4 矩阵与 stencil

矩阵计算是工程中高频范式，应当允许像成熟编译器和数值库一样选择 loop interchange、shadow layout、NEON row block。项目通过 affine access 和 dependence proof 识别，而不是匹配某个函数名或 `N=700`。运行时维度、stride、别名或边界不满足时，走通用版本。

## 9. SSA CFG 优化

MacroIR 降为 SSA 后，`CfgOptimizationPipeline` 运行以下通用优化：

1. **模块级常量与内联**：传播只初始化一次的标量全局；受成本模型限制地内联热叶函数和常量实参调用点。
2. **SCCP**：每个 SSA 值使用 `unknown -> constant -> overdefined` lattice，同时传播可达 CFG 边；收敛后替换常量、删除不可达块并修复 phi。
3. **SSA 整数区间**：在 phi 和循环上迭代 i1/i32/i64 区间，消除冗余 `srem`、安全的 2 次幂余数和已覆盖掩码；控制流常量化仍只交给带可达边证明的 SCCP。
4. **标量 fixed point**：平凡 phi、代数化简、常数乘除强度削减、余数测试简化、局部 CSE、单前驱 CSE、load/store forwarding、小 diamond if-conversion 和 DCE。
5. **纯度与全局本地化**：调用图 fixed point 证明无写函数；将安全函数内频繁全局标量提升为 SSA 局部值，在可观察边界写回。
6. **自然循环与 LICM**：基于 dominator 和 backedge 构造自然循环，只外提纯且内存安全的指令。
7. **归纳变量强度削减**：把 `base+i*stride` 转为派生 phi 的逐轮加法；GEP 转为指针 phi，减少循环中的乘法和地址物化。多维 `a[i+c][j]` 的常量偏移按目标维 stride 换算，无法整除或溢出时保留原 GEP。

不变量有符号除法的 reciprocal+correction 存在，但 A53 默认关闭，因为实测中 `sdiv` 对当前循环比展开序列更快。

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

## 12. 实验性方案与失败原因

这些方向曾实现或测量，但当前不作为 O1 默认能力：

| 方案 | 当前状态 | 结果与取舍 |
| --- | --- | --- |
| 仅使用完整数组的 `lexicographic-wavefront` | 已降为通用 fallback | 常见首两轴调度在真实 A53 上由 ring contraction 显著降低工作集；完整存储物化仍用于无法表示为 row-ring 的合法非首轴/加权调度，以保证能力不被专用存储布局限制 |
| `triangular-frontier` | opt-in | 三角域同步密度和任务粒度不适合 A53 默认工作负载 |
| `stage-recurrence-cache` | opt-in | table 填充、容量 guard 和 cache 流量抵消递推节省 |
| `partitionable-recurrence` | opt-in | 证明 metadata 保留，但缺少稳定获利的默认 consumer |
| `vectorize-affine` | opt-in | 一般 affine guard 与代码增长使全套几何均值不稳定 |
| `axis-swap-conditional-row` | opt-in | 双布局维护和版本 guard 可能大于连续访存收益 |
| `parallel-worker-unroll` | opt-in | worker 内寄存器压力、代码尺寸和 spill 风险偏高 |
| A53 reciprocal division | 后端默认关闭 | 对当前循环，流水化 `sdiv` 比乘法、修正和选择序列更便宜 |

“证明正确”与“适合默认开启”是两件事。实验 pass 保留便于答辩、消融和后续成本模型研究，O1 只选择当前目标机器上收益较稳定的组合。

## 13. 测试、验证与可追溯性

### 13.1 回归标准

当前标准是：

- `functional`、`h_functional` 用 O0，默认 4 路并发；
- `performance` 用 O1，串行逐例计时，单例上限 30 秒；
- performance 首例前冷却 5 秒，样例间冷却 1 秒；
- O1 functional 只在高风险优化和阶段验收时全量运行，日常使用合规正反例和相关定向用例；
- XML 输出由 pugixml 重新 parse；
- Linux A53 与 Apple 汇编分别验证，目标性能只看真实 A53；
- optimizer compliance 同时有静态扫描、正例和必须拒绝的反例。

Apple 汇编测试使用 SQLite 持久缓存。缓存 key 包括完整 `.s`、输入、期望输出、runtime、
Clang/宿主指纹和超时配置；仅历史成功结果可复用。性能消融不使用缓存，以免复用旧计时。

当前提交的发布检查结果：

| 验证项 | 结果 |
| --- | --- |
| CMake 增量构建 | 通过 |
| CTest | 4/4 |
| 静态 optimizer compliance | 通过 |
| O1 compliance 定向用例 | 180/180 |
| O0 functional + h_functional | 140/140 |
| O1 functional + h_functional | 140/140 |
| O1 performance 输出正确性 | 60/60，无超时 |

本次 O1 functional 额外发现并修复了两类发布风险。`vectorize-fixed-update` 曾把混合
float/int lane 表达式误提升成 i32 NEON，现已逐节点验证同质类型并加入拒绝反例。统一整数
区间分析曾对每层循环各做最多 16 次 fixed point，深层嵌套最坏呈指数增长；当前前三层采用
16/8/4 预算，第四层起以 `Top` 保守遍历一次。三个病理用例的单文件 O1 编译由超过
17 分钟降至约 `0.5 s`、`0.5 s` 和 `1.5 s` 量级，且多层 `break/continue` 输出保持正确。

Apple Silicon 的 60 项 performance 只用于本地负优化排雷和输出校验，不能替代 Cortex-A53
计时。当前性能设计仍以连续内存、模运算范围、递推摘要、NEON、分块并行和 A53 顺序双发射
调度为主；无法由依赖、范围、alias 或成本模型证明的 whole-algorithm 替换不进入生产管线。

## 14. AI 辅助开发披露

本项目使用 **OpenAI Codex** 作为人工智能辅助开发工具。为满足代码可追溯性和竞赛合规要求，生成范围和人工修改情况说明如下。

### 14.1 AI 生成或辅助范围

Codex 参与了以下工作的初稿生成、代码补全、重构建议或自动化执行：

- CMake 工程骨架和源文件模块拆分建议；
- 手写 lexer/parser、AST/XML、语义分析的部分实现；
- Structured MacroIR 类模型、XML writer 和 pass manager 的部分实现；
- 部分 MacroIR、SSA CFG、MachineIR、寄存器分配、AArch64 emitter 和并行 runtime 代码；
- 本地 SysY 运行库、回归/消融/A53 测试脚本、SQLite 测试缓存；
- 架构、优化、审计、性能记录和本报告的文档初稿。

### 14.2 人工设计、修改与确认

团队对 AI 输出进行了持续人工修改和验证，主要包括：

- 确定 SysY 到 AST、MacroIR、SSA CFG、MachineIR、AArch64 的总体架构和比赛约束；
- 逐项审阅代码、拆分过大编译单元并修复跨平台 C++17 头文件和 ABI 问题；
- 修正 signed `%` 负余数、数组 alias、phi parallel copy、spill、线程同步和运行时回退错误；
- 将固定语句数、raw child 下标和过窄 whole-algorithm matcher 改为数据流、效果、范围、地址和依赖证明；
- 根据 Apple 全量回归、官方结果和真实 Cortex-A53 消融调整 Pass 顺序、线程数、阈值和默认启用状态；
- 对所有生成代码和文档保留 Git 提交历史，由团队承担最终正确性、性能和合规责任。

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

MacrohardCompiler 的主要特点不是单个 peephole，而是完整、可验证的分层编译系统：结构化 MacroIR 承担高层语义和依赖证明，sealed-block SSA 承担 lattice 与标量优化，MachineIR 承担活跃区间和寄存器压力，手写 AArch64 后端承担 Cortex-A53 指令质量。项目同时保留 XML、LLVM 对照输出、Apple 回归和真实 A53 消融四种观察手段。

当前 O1 已能把递归摘要、可观察性裁剪、矩阵布局、NEON 和 pthread 并行组合起来，并以 guard/fallback 保持一般输入正确。高同步或高代码膨胀实验即使证明正确，也不会在实测负收益时强行进入默认流水线。这样的设计让性能提升、正确性和竞赛合规都能由源码与测试记录追溯。
