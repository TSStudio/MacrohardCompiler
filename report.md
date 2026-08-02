# MacrohardCompiler 编译系统分析、设计与实现报告

> 本文描述仓库当前 `main` 分支的实现。Pass 名称及 O1 默认状态以
> `src/mir/mir_pass_registry.cpp` 为准，性能数据以仓库内已归档报告为准。

## 1. 项目概述

MacrohardCompiler 是面向 2026 编译系统设计赛 ARM 赛道的 SysY 编译器。编译器自行完成
词法分析、语法分析、语义检查、中间表示构造、优化、指令选择、寄存器分配和 AArch64
汇编发射。最终比赛路径不会调用 LLVM 或 Clang 生成汇编。

项目的核心设计目标是：

1. **正确性可分层验证**：AST、MacroIR 和 SSA CFG 均可输出 XML；CFG 和 MachineIR 有
   独立校验；最终程序与公开输入输出逐例比较。
2. **高层与低层优化各司其职**：结构化 MacroIR 保留循环、数组对象和调用效果，适合
   范式、循环、向量化和自动并行；SSA CFG 适合 lattice 数据流和标量优化；MachineIR
   处理目标指令、活跃区间、寄存器压力和 Cortex-A53 调度。
3. **手写目标后端**：LLVM IR 只是开发期的对照输出。比赛 `.s` 由本项目的指令选择、
   图着色寄存器分配和 AArch64 emitter 生成。
4. **保守证明，激进消除不可观察工作**：只有在效果、别名、范围和用途分析证明后，才
   删除中间数组、死写、重复状态或顺序无关的工作；证明失败时保留原程序或运行时回退。
5. **针对 Cortex-A53 的成本模型**：考虑顺序执行、双发射约束、load-use 延迟、NEON、
   cache 连续性、线程创建和 barrier 成本，而不把 Apple Silicon 本机计时当作目标结论。

## 2. 系统架构

```mermaid
flowchart LR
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

LLVM IR writer 不位于比赛汇编路径中。开发时可以用 Clang 检查 `.ll` 的结构和运行结果；
Apple Silicon 回归中，Clang 也只负责汇编、链接本项目已经生成的 `.s`。

## 3. 模块划分

| 模块 | 主要路径 | 职责 |
| --- | --- | --- |
| 驱动与 CLI | `src/main.cpp` | 解析 `--parse`、`--check`、`--emit-*`、`-S`、优化级别和目标 ABI |
| 公共设施 | `src/common/` | 源位置、类型、诊断、XML 公共写出和并行配置 |
| 前端 | `src/frontend/` | token、lexer、parser、AST、作用域、常量求值和语义检查 |
| Structured MacroIR | `src/mir/ir.h`、`ir_builder.cpp` | AST 到内存中的高层 IR，保存结构化控制流和内存对象 |
| MacroIR Pass | `src/mir/mir_pass_*.cpp` | 跨过程、递推、循环、内存、向量和并行优化 |
| CFG/SSA | `src/cfg/` | Structured MacroIR 降级、sealed-block SSA、CFG 验证和 SSA 优化 |
| LLVM 调试输出 | `src/llvm/llvm_writer.cpp` | 从 CFG 输出合法 `.ll`，不参与最终 `.s` 生成 |
| MachineIR | `src/machine/` | 指令选择、phi 消除、MachineIR 优化、活跃性和寄存器分配 |
| AArch64 后端 | `src/backend/aarch64/` | Linux/Apple ABI、标量/向量指令和最终汇编文本发射 |
| 本地运行库 | `runtime/` | 本地输入输出回归使用的 SysY runtime 兼容实现 |
| 第三方库 | `third_party/pugixml/` | AST、MacroIR、CFG 调试 XML；版本 v1.14，MIT 许可证 |
| 测试与实验 | `scripts/`、`cases/`、`docs/performance/` | 全量回归、SQLite 缓存、A53 实机比较、消融和报告归档 |

CMake 使用 C++17，并采用 out-of-tree 构建，所有对象文件进入 `build/`，不会散落在源码
目录。源码按前端、IR、CFG、机器层和目标后端拆成独立编译单元。

## 4. 前端设计与实现

### 4.1 Lexer 与 Parser

前端采用手写 lexer 和递归下降 parser。Lexer 处理关键字、标识符、十进制/八进制/十六
进制整数、十进制/十六进制浮点数、字符串、运算符、注释和空白。Parser 按声明、表达式、
语句拆分为多个编译单元，使用优先级分层解析表达式，并为每个节点保留源码位置。

AST 保留源码结构而不提前做优化，包括：

- 全局与局部变量、常量、函数、数组形参和嵌套初始化器；
- `if`、`while`、`break`、`continue`、`return`；
- 算术、关系、逻辑短路、一元运算和函数调用；
- 原始字面量拼写、字符串实参和 source span。

`compiler --parse input.sy -o output.ast.xml` 使用 pugixml 输出完整 AST。XML 仅是调试
序列化格式，优化器不通过 XML DOM 修改 IR。

### 4.2 语义分析

语义阶段维护嵌套作用域和符号表，完成：

- 重定义、未定义符号和函数签名检查；
- 标量、数组、指针式数组形参和返回类型检查；
- 常量表达式计算、数组维度和初始化器合法性检查；
- `break`/`continue` 循环上下文检查；
- `int`/`float` 隐式转换和运行时函数调用检查；
- `starttime()`、`stoptime()` 的行号语义。

前端不借助 Clang、LLVM parser 或外部 parser generator，因而语法和语义错误位置可以由本
项目一致地控制。

## 5. 中间表示设计

### 5.1 Structured MacroIR

MacroIR 是 AST 与 SSA CFG 之间的自定义、内存中的类模型。它故意保留源程序的结构化
信息，而不在最早阶段完全压平成基本块。

主要节点包括：

- `MirModule`、`MirFunction`、全局和局部声明；
- `Local`、`Store`、`Eval`、`If`、`While`、`Break`、`Continue`、`Return`、`Block`；
- `Const`、`String`、`Address`、`Load`、`Unary`、`Binary`、`Select`、`Call`；
- 已证明的 vector、parallel 和 compiler-internal recurrence 节点。

每个节点携带 `Type`、source location 和 pass metadata。数组地址保留 base object、维度、
下标表达式和元素类型，使 pass 能区分 `A[i][j]`、`A[j][i]`、连续行和未知别名。类型系统
覆盖 SysY 的 `i32`、`f32`、数组和 void；另有仅供编译器内部精确累加与地址计算使用的
`i64`。源语言当前不开放 `long`，但内部贯通为以后扩展保留了类型边界。

这一层不要求标量 SSA。它的价值是保留：

- canonical loop 的归纳变量、边界、步长和 trip-count metadata；
- 内存对象身份、读写集合、逃逸和 alias 关系；
- 纯函数与调用 effect summary；
- reduction、private scalar、shared object 和并行候选信息；
- 矩阵、stencil、AXPY、点积等常见工程计算的仿射地址结构。

### 5.2 SSA CFG

`src/cfg/cfg_lowering_*.cpp` 将 `if`、`while`、短路逻辑和条件表达式转换成基本块和显式
terminator。局部标量不先落栈再执行 mem2reg，而是在 lowering 时用 sealed-block 算法直接
建立 SSA：

1. 未封口块首次读取变量时建立 incomplete phi；
2. 所有前驱已知后 `sealBlock()` 补齐 incoming；
3. 单前驱块直接读取前驱定义；
4. 多前驱块合并各边值，平凡 phi 随后消除。

`verifyCfg()` 检查块是否封口、前驱后继是否一致、terminator 是否完整、phi incoming 是否
逐前驱对应以及值类型是否匹配。验证在 lowering 后和 CFG 优化后都执行。

### 5.3 MachineIR

MachineIR 表示接近 AArch64、但在寄存器分配前仍使用虚拟寄存器的指令。它保存：

- opcode、definition、uses、立即数、地址模式和基本块后继；
- GPR/FPR bank、copy preference、spill 权重和循环深度；
- 已证明向量/并行操作的 pseudo-op；
- 目标调用约定、物理寄存器 clobber 和栈帧需求。

高层 proof 不在指令选择时重新猜测。MacroIR 已证明的 vector/parallel 节点把 mode、范围和
fallback 条件传到 CFG、MachineIR 与 emitter。

## 6. 优化级别与 Pass 管理

项目只暴露两个优化级别：

- `-O0`：关闭可选优化，但仍执行生成正确汇编所必需的 CFG 构造、phi 消除、寄存器分配
  和 ABI lowering。
- `-O1`：开启生产使用的 MacroIR、SSA CFG、MachineIR 和 Cortex-A53 优化预设。

MacroIR pass manager 支持：

```text
--mir-opt=a,b          在预设上增量开启
--mir-disable=a,b      删除指定 pass 的所有 invocation
--mir-pipeline=a,b,a   精确指定顺序，并允许同一 pass 多次运行
--list-mir-passes      查看注册表和启用状态
--list-mir-pipeline    查看实际执行序列
```

O1 的顺序遵循“先改变复杂度，再建立范围与循环形式，再做内存和向量变换，最后并行
outline”的原则。`const-fold`、`algebraic-simplify`、`const-prop`、`cf-simplify`、`dce`、
`loop-canon`、LICM 会在关键阶段之间重复运行。重复次数有固定上限，避免编译时间依赖任意
程序的收敛速度。

## 7. Structured MacroIR 优化

下表覆盖当前注册的全部 78 个名称。状态“默认”表示 `-O1` 预设启用；“实验”表示实现
保留但只可显式开启；“别名”表示兼容旧 CLI 名称，不是独立算法。

### 7.1 跨过程、递归与递推

| Pass | 状态 | 识别与变换 | 正确性边界 |
| --- | --- | --- | --- |
| `affine-state-cache` | 默认 | 证明递归/迭代返回可写成初始深度加路径摘要，建立编译器私有幂等单字缓存和路径压缩 | 纯转移、稳定不变量、确定编码、终止路径和 cache 对象所有权；未知效果即拒绝 |
| `affine-cache-fastpath` | 默认 | 在全部消费者完成分析和并行 outline 后，把已证明的 affine cache resolver 版本化为命中包装器与冷 resolver；命中只做一次普通对齐 load 和摘要解码 | 只消费 `affine-state-cache` 证书，校验参数角色、缓存类型/容量和无残留自递归；未命中、越界及零槽完整调用原 resolver |
| `memoize-pure-recursion` | 默认 | 对确定性纯递归结果按参数值记忆化 | 参数必须完整决定结果；可变全局、数组别名或 I/O 阻止变换 |
| `inline-tail-recursive` | 默认 | 在调用点内联小型尾递归路径，暴露 guard 和状态更新 | 成本限制、参数替换无副作用、递归边位置合法 |
| `recursive-base-inline` | 默认 | 将递归基例 guard 内联到调用点；有其他调用点时建立版本化 fast 函数 | 基例必须先于任何副作用；非全部调用点内联时保留通用版本 |
| `pure-call-cse` | 默认 | 合并相同实参、相同可见状态下的纯函数调用 | call graph fixed point 证明纯度；未知调用清空事实 |
| `nonzero-prop` | 默认 | 从 guard、除法和递归路径传播非零事实 | 控制流合流时取交集，证明不足回到 unknown |
| `exact-divisibility` | 默认 | 传播“被常量整除”等格事实，简化余数和除法 | 保留 signed `/`、`%` 的向零截断语义 |
| `tail-recursion` | 默认 | 将可证明的尾递归改成循环和参数更新 | 递归调用必须处于尾位置，返回和副作用顺序不变 |
| `guarded-recurrence-batching` | 默认 | 识别由 guard 控制的单状态纯递推，将连续转移批量执行 | 状态转移、guard 和退出用途完整证明；余数迭代走原路径 |
| `inline-simple` | 默认 | 内联小型非递归表达式或简单返回函数 | 数组、复杂 void、递归、重复有副作用实参拒绝 |
| `repeat-reduction` | 默认 | 把相同纯贡献的重复加/乘归约变为计数乘法或幂式摘要 | 运算语义和溢出模型必须允许；浮点不改变求值顺序 |
| `repeat-modular-add` | 默认 | 合并正模域中的重复模加归约 | 正模数、贡献范围和组合范围必须证明，失败保留逐次 `%` |
| `bitwise-loop-idiom` | 默认 | 通过位级真值和归纳关系识别移位、掩码、ctz/clz 类循环 | 不依赖固定语句数；signed 输入和零输入均有显式边界 |
| `arithmetic-recurrence` | 默认 | `ArithmeticRecurrenceProof` 识别 gcd、powmod、checksum、rolling hash、mulmod 等代数递推 | 用 def-use、代数身份和循环/递归终止证明，不检查函数名 |
| `arithmetic-recurrence-collapse` | 默认 | 对已证明递推求闭式、数字提取或位操作形式，删除逐步循环 | 闭式必须覆盖所有输入域并保持 signed 截断和 wrapping 语义 |
| `modular-multiply-idiom` | 别名 | 兼容旧命令，实际创建 `arithmetic-recurrence` | 不存在单独的样例专用 matcher |
| `stage-recurrence-cache` | 实验 | 缓存多个阶段复用的标量状态流 | 需要稳定 key、容量 guard 和原循环 fallback；A53 收益不稳定 |
| `partitionable-recurrence` | 实验 | 标注满足幺半群结合关系的递推，供分区合并 | 只在单位元、精确宽乘模和非负域均证明时标注 |

### 7.2 标量、控制流、范围与内存

| Pass | 状态 | 识别与变换 | 正确性边界 |
| --- | --- | --- | --- |
| `wrap-affine` | 默认 | 识别 `i32` wrapping 下的仿射式并规范化常量和系数 | 不利用 C/C++ signed-overflow UB，按本项目 SysY `i32` 语义处理 |
| `const-fold` | 默认 | 折叠纯常量一元、二元、比较、转换和条件表达式 | 除零、非法转换和有副作用表达式不折叠 |
| `algebraic-simplify` | 默认 | `x+0`、`x*1`、`!!x`、互补 min/max 等代数化简 | 被删除操作数必须无副作用，区间化简考虑 wrapping |
| `const-prop` | 默认 | 在结构化块内传播标量和只读 aggregate initializer 常量 | store、未知 call 和控制流边界使事实保守失效 |
| `cf-simplify` | 默认 | 选择常量 `if`、删除 `while(0)`、不可达尾部和空块，展平透明块 | 不越过可观察副作用 |
| `dce` | 默认 | 删除未使用的纯求值、不可达语句和无读取局部 | call、store、volatile 式 runtime 操作保留 |
| `dead-global-store` | 默认 | 从输出、返回和未知调用反向计算可观察全局写，删除永不被观察的写 | 全局逃逸或未知读取时保留 |
| `localize-entry-globals` | 默认 | 把单一函数私有使用的标量全局降为局部，使后续 SSA 和寄存器分配可见 | 地址不逃逸，且函数从入口至多执行一次，或存在支配全部使用的无条件初始化；递归和同名遮蔽时拒绝 |
| `local-array-init` | 默认 | 把局部数组清零延后到 guard 后，并只初始化可能读前未写的下标区间 | read-before-write 与逃逸分析；高地址未读区才可裁剪 |
| `copy-store-back` | 默认 | 转发临时副本中的写并删除无必要 copy-back/load | 对象、区间、方向和别名必须证明，重叠时保留原序 |
| `nonnegative-range-prop` | 默认 | 在区间格上传播非负、上下界和 `[0,M)` 模域 metadata | signed 边界不明时回到 unknown，不把 C 负余数改成欧几里得余数 |
| `inline-modular-multiply-fastpath` | 默认 | 将已证明非负的宽乘模内联，去掉函数调用和多余检查 | 使用内部 `i64` 精确乘积、正模数和范围证明；否则原调用 |
| `recursive-modular-range` | 默认 | 给分治模运算建立 `[0,M)` 专用递归版本 | 入口范围扫描/静态证明、子区间不交、原版本 fallback |
| `modular-add-strength-reduce` | 默认 | 将有界 `(x+y)%M` 或 `(x-y+M)%M` 改成一次加减和条件修正 | 区间证明决定修正次数，并保持负余数语义 |

### 7.3 循环与可观察性驱动优化

| Pass | 状态 | 识别与变换 | 正确性边界 |
| --- | --- | --- | --- |
| `loop-canon` | 默认 | 识别归纳变量初值、比较、步长和 latch，写入 canonical metadata | 非单调、复杂逃逸控制流或不唯一 latch 不标注 |
| `loop-guard-clamp` | 默认 | 用单调上下界证明删除循环开头必为空的 continue 区间，支持上三角和下三角域 | 同时处理单调上界/下界；guard 之外有副作用则拒绝 |
| `fixed-point-loop-collapse` | 默认 | 静态覆盖时执行一次；否则先执行两次并比较全部持久状态，若到达 fixed point 则停止，未到达则从当前状态继续原循环 | 不靠固定五条语句；检查调用效果、数组快照、live-out、trip count 和控制逃逸 |
| `demand-driven-affine-replay` | 默认 | 从最终可见 load 反向求仿射 transfer 的需求闭包，只重放所需元素 | 未知别名/调用或需求集合过大时保留完整数组循环 |
| `affine-aggregate-propagation` | 默认 | 跨纯函数传播数组总和等聚合量的仿射摘要，避免物化临时数组 | 聚合必须是全部可观察用途；调用屏障使摘要失效 |
| `representative-aggregate-forwarding` | 默认 | 将链式/并查集容器中只用于最终聚合的值前推到代表节点 | 容器不逃逸，节点值与遍历顺序不可单独观察 |
| `closed-container-repartition` | 默认 | 对模块内封闭整数 key 容器扩大或直接化桶域，移除冲突链 | key 范围、容器不逃逸、节点身份不可观察；否则原容器 |
| `pure-call-licm` | 默认 | 将参数循环不变的纯调用外提 | callee 纯度、实参不变和内存读集合不被循环写破坏 |
| `licm-lite` | 默认 | 外提纯表达式局部初始化和安全 load | 不跨 call、未知 store 或可能 alias 的写 |
| `lexicographic-sweep-forward` | 默认 | 在连续 sweep 间转发边界 def-use，删除重复初始化/读取 | 对象和仿射边界一致，中间无 clobber |
| `affine-array-contraction` | 默认 | 将只保留有限后向依赖、最终仅输出少数切片的任意维仿射数组收缩为环形平面与输出快照 | 闭世界对象用途、规范循环域、唯一当前点写、无未来读/调用；无法完整证明则拒绝 |
| `lexicographic-wavefront` | 默认 | 在 affine sweep 已完成未来读转发和环形存储收缩后，按前两维坐标和构造 row wavefront | 只并行不同 row，最内层顺序不变；依赖距离、ring 生命周期和 snapshot 完成点均须证明 |
| `interval-dp-wavefront` | 默认 | 将按左端点递减、右端点递增求值的区间 DP 改为分块副对角线 wavefront | 每个目标写必须唯一，所有同表读取必须是当前单元或被当前区间包含的严格子区间；tile 内保留原序，frontier 间 barrier，证明失败保留串行循环 |
| `triangular-frontier` | 实验 | 把三角域改写为 frontier 推进并并行同一前沿 | 证明正确但同步成本过高，默认关闭 |
| `loop-unroll` | 默认 | 对小常量或成本合适的规范循环完整/定长展开 | 控制逃逸、代码膨胀和寄存器压力受限 |
| `partial-unroll` | 默认 | 对一般规范循环生成定长展开主体和余数循环 | 动态 trip count 保留精确 remainder 路径 |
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
| `vectorize-muladd` | 默认 | 连续数组 `dst += lhs * rhs` 或相应模式向量化 | stride、类型、别名和 wrapping/float 语义匹配 |
| `vectorize-axpy` | 默认 | 连续 `y = a*x + y` 范式向量化 | 标量系数不变，输入输出关系可证明 |
| `vectorize-dot-reduction` | 默认 | 连续整数点积使用多 lane NEON 归约 | 整数 wrapping 归并；浮点顺序敏感时不使用 |
| `vectorize-stencil` | 默认 | 固定有限邻域、零边界二维 stencil 分离 interior/boundary | kernel 只读、输入输出 noalias、边界语义精确 |
| `vectorize-divadd` | 默认 | 连续元素除法后加/归约的向量或批处理 lowering | 除数范围和 signed 修正规则必须证明 |
| `vectorize-fill` | 默认 | 连续常量、iota 或周期值填充转为 NEON/批量清零 | 保留尾部和最终归纳变量值 |
| `vectorize-affine` | 实验 | 一般连续仿射 map 的向量化 | guard 和代码膨胀在默认工作负载收益不稳 |
| `vector-noalias-propagation` | 默认 | 把已证明分区/noalias contract 传播到生成的向量 worker | metadata 只有在 producer ownership 与地址证明成立时可信 |
| `axis-swap-conditional-dot` | 默认 | 对条件选择轴的连续 dot 建立运行时版本，选择 cache 连续方向 | 两个版本均有完整范围和 alias guard |
| `symmetric-contraction` | 默认 | 证明双线性/条件点积在交换两个行索引后不变，只计算上三角并镜像写回 | 方阵、相同循环域、完整语义角色、同基址对称输入和 i32 回绕归约均须证明 |
| `axis-swap-conditional-row` | 实验 | 对条件选择轴的行更新建立双布局版本 | shadow/guard 成本不稳定，默认关闭 |

矩阵相关 pass 允许识别工程中常见的 row update、dot、AXPY、stencil 和 blocked matrix
kernel，但它们不比较函数名、参数个数或公开样例尺寸。匹配条件是循环层级、地址仿射式、
stride、读写角色、alias、escape 和完整效果覆盖；插入透明块或重命名不会改变结果，加入一个
真实未知副作用则会安全拒绝。这种“按计算范式选择内核”与编译器识别 memcpy、dot product
或 GEMM micro-kernel 属于同一类通用优化。

### 7.5 自动并行化

| Pass | 状态 | 识别与变换 | 正确性边界 |
| --- | --- | --- | --- |
| `parallel-mark` | 默认 | 对 canonical loop 做 affine dependence、private scalar、reduction、call effect 和 alias 分析，只写候选 metadata | 任何未知 loop-carried dependence 都拒绝 |
| `parallel-modular-versioning` | 默认 | 为可结合的模归约建立范围守卫 fast path | 正模、非负贡献、宽累加和 fallback |
| `parallel-ordered-map` | 默认 | 并行计算独立纯 `f(i)`，暂存结果后由主线程按源顺序更新状态 | map 无副作用、存储不冲突；有序合并保持 signed `%` 等顺序语义 |
| `parallel-cyclic-schedule` | 默认 | 对依赖允许的循环选择 cyclic 静态分配改善负载均衡 | 依赖证明与 trip-count 阈值控制 |
| `parallel-outline` | 默认 | 把已证明循环体提取为 compiler-owned worker，并生成串行/并行版本 | worker metadata 由 producer 结构证明，保留顺序 fallback |
| `partitioned-row-update` | 默认 | 将已分区 worker 内连续行更新降为向量 row kernel | partition/noalias 和完整语义角色证明 |
| `persistent-parallel-fusion` | 默认 | 将连续并行区域复用到持久 pthread worker pool，减少创建成本 | acquire/release 同步和任务 generation 隔离 |
| `partitioned-parallel-fusion` | 默认 | 融合同一分区和对象集合上的连续 parallel loops | 中间可观察点、alias 或 barrier 需求会阻止融合 |
| `parallel-worker-unroll` | 实验 | 展开 compiler-owned worker 内循环 | A53 上寄存器压力/代码增长可能抵消收益，默认关闭 |
| `parallel-reduction-unroll` | 默认 | 对已证明唯一 reduction 的 worker 使用双累加器 | 保留整数语义，尾部顺序明确 |
| `vectorize-pure-map-reduction` | 默认 | 将 ordered-map worker 的纯 map 与内部 `i64` 归约向量化 | 仅消费 compiler-owned proof metadata，溢出和尾部精确 |
| `parallel-row-interchange` | 默认 | 在并行外层不变时交换 worker 内矩阵循环以连续访存 | 分区间写集合不交，交换维度无依赖 |
| `partitioned-row-recurrence-block` | 默认 | 为分区行递推生成 A53 NEON/register tile block | 常见矩阵 kernel，入口由 stride、noalias、范围和 mode 证明 |

运行时使用 libc pthread。主线程参与计算，最多四路静态分块，线程数由
`src/common/parallel_config.h` 集中配置。小循环和不满足 guard 的输入执行顺序版本。持久
worker 通过 generation 和 acquire/release 原子同步复用；有序 map 每参与线程可使用的贡献
缓冲预算为可调常量，当前为 128 MiB。

## 8. 为什么高层模式识别不属于样例特判

若高层优化只匹配函数名、固定输入、固定五条语句或固定数组尺寸，它确实会构成不合规的
样例指纹。本项目当前实现采用以下约束：

1. **不读取测试身份**：优化器不读取 `cases/` 路径、`.sy` 文件名、公开 benchmark 名称
   或输入文件内容。
2. **不以源命名触发**：除 SysY ABI 和 `__macrohard_*` compiler runtime 外，不比较源函数
   名或变量名；参数数量也不是算法类别判断条件。
3. **按语义角色而非 raw child 位置**：`collectTransparentStatements()` 忽略 `Nop` 并
   展平透明 `Block`，matcher 通过 def-use、地址和效果找 kernel、latch、guard、reduction。
   所有真实语义语句必须被角色集合完整消费。
4. **证明可观察性**：只删除最终输出、返回、I/O、未知调用和逃逸对象无法观察的工作。
5. **版本化和回退**：依赖输入域、范围、alias 或布局的 fast path 都有运行时 guard；失败
   执行原程序。
6. **不利用未定义行为**：signed `/` 与 `%` 按向零截断处理，负余数不擅自改成非负；
   `i32` wrapping、浮点归约顺序和别名均单独建模。

几个容易被质疑的具体例子：

### 8.1 Fixed-point loop collapse

它不是检查“循环体恰好五条”后直接删循环。静态路径要求每轮完整覆盖持久状态且不读取本轮
之前尚未覆盖的旧状态，才执行一次。动态路径先执行两轮，保存第一轮后的所有标量和一维
数组状态，比较第二轮后是否相同；相同说明当前状态已是 `F(s)=s`，以后迭代不可改变状态，
否则从已执行两轮后的归纳变量继续原循环。调用必须是可分析的用户函数，I/O、未知调用、
escaping control、live-out 归纳变量和过大快照都会拒绝。

### 8.2 Arithmetic recurrence

早期专用 modular multiply matcher 已退役并成为兼容别名。当前框架提取状态向量、转移式、
guard、单位元、结合关系和终止度量，可用于 gcd reduction、powmod、checksum、polynomial
rolling hash 与循环/递归 mulmod。比如“插入一个无关局部声明”不会失配；改变一条状态写
使代数证明不成立则不会优化。

### 8.3 可见性驱动数组消除

`demand-driven-affine-replay`、`affine-aggregate-propagation` 和
`representative-aggregate-forwarding` 不根据最终输出的具体数值返回答案。它们从一般的
return/I/O/未知调用和逃逸内存反向追踪需求，保留能到达这些观察点的 transfer。例如一个
临时数组只被后续求和读取，可以传递“总和变化量”；一旦任一元素地址逃逸或被单独输出，
就保留数组。

### 8.4 矩阵与 stencil

矩阵计算是工程中高频范式，允许像成熟编译器和数值库一样选择 loop interchange、shadow
layout、NEON row block。项目通过 affine access 和 dependence proof 识别，而不是匹配某个
函数名或 `N=700`。运行时维度、stride、别名或边界不满足时走通用版本。

### 8.5 `1cd62b6` 后的增量合规审计

本轮审计覆盖 `1cd62b690b61f4b6b8e91ece9f39355d2d751d17..75a2eb1`。逐提交
核对触发条件、证明消费者、fallback 和代码生成，并对受影响 optimizer 源码扫描样例路径、
benchmark 名称、输入模式、固定大维度、源函数名比较和 raw statement-count 指纹。结论如下：

| 类别 | 提交 | 审计结论 |
| --- | --- | --- |
| MemorySSA、map-reduce 与展开成本 | `0b91e92`, `3d003e9`, `1619f4a` | 依据别名、地址不变、IR 成本和精确 tail；通过 |
| ABI copy coalescing | `22563bf` | 依据 liveness、interference、AArch64 ABI 和 move/spill 成本；通过 |
| 私有全局局部化 | `6011ffd` | 依据唯一 owner、地址不逃逸、入口至多一次或支配初始化；通过 |
| 数组/缓存收缩 | `3641909`, `dfe272a`, `3b3d690` | 依据闭世界观察、仿射距离、上游证书和单槽幂等编码；通过 |
| 矩阵对称收缩 | `d13ed61` | 依据方阵同域和交换索引后逐项不变；完整镜像输出；通过 |
| 仿射/区间 wavefront | `a7f845c`, `7487323`, `75a2eb1` | 依据依赖距离、严格子区间、tile 内原序和 frontier barrier；通过 |

`b90cf3e`、`5674866`、`d6972ee` 只涉及审计文档、测试输入传输缓存和性能结果归档，不改变
编译输出。扫描命中的名称比较仅包括语言入口 `main`、SysY I/O ABI `putarray`、Apple
可变参数 ABI `putf`、pass 名和 compiler runtime 符号；这些名称均不用于判断测试身份。

几项高收益变换虽然要求语义角色完整覆盖，但不要求原始 block 恰好有固定 child 数量。
透明 `Block`/`Nop` 会被展平；真实额外副作用、别名写或可观察读取导致拒绝，是等价性证明的
必要边界，不是样例轮廓指纹。矩阵收缩允许针对工程常见范式识别，但维度、变量名和输入均不
参与匹配。

## 9. SSA CFG 优化

MacroIR 降为 SSA 后，`CfgOptimizationPipeline` 运行以下通用优化：

1. **模块级常量与内联**：传播只初始化一次的标量全局；受成本模型限制地内联热叶函数和
   常量实参调用点。
2. **SCCP**：每个 SSA 值使用 `unknown -> constant -> overdefined` lattice，同时传播可达
   CFG 边；收敛后替换常量、删除不可达块并修复 phi。
3. **标量 fixed point**：平凡 phi、代数化简、常数乘除强度削减、余数测试简化、局部
   CSE、单前驱 CSE、load/store forwarding、小 diamond if-conversion 和 DCE。
4. **纯度与全局本地化**：调用图 fixed point 证明无写函数；将安全函数内频繁全局标量
   提升为 SSA 局部值，在可观察边界写回。
5. **自然循环与 LICM**：基于 dominator 和 backedge 构造自然循环，只外提纯且内存安全的
   指令。
6. **归纳变量强度削减**：把 `base+i*stride` 转为派生 phi 的逐轮加法；GEP 转为指针 phi，
   减少循环中的乘法和地址物化。

不变量有符号除法的 reciprocal+correction 实现仍保留，但 A53 默认关闭，因为目标实测中
`sdiv` 对当前循环比展开序列更便宜。这是成本模型选择，不是语义证明缺失。

## 10. 指令选择、phi 消除与寄存器分配

### 10.1 指令选择

`FunctionSelector` 延迟物化地址，先保存 `{base, offset, index, shift}`：常量下标折入
load/store offset，`i32` 动态下标优先使用 `sxtw #2`，2 的幂 stride 使用 shifted add，
其他常量 stride 使用乘加。这样 `a[i+3]` 通常不会单独计算指针。

选择器还识别：

- compare + branch 融合；
- 纯整数 `select` 到 `csel`；
- `a*b+c` 和 `c-a*b` 到 `madd`/`msub`；
- 小栈数组直接 `str`/`ZeroMemoryRange` 清零，避免 `bl memset`；
- 立即数、移位操作数、寄存器偏移和连续地址模式。

### 10.2 Phi 消除

每条进入 phi 块的边建立 edge block，并把同一边上的 incoming 当作并行复制求解。无环 copy
先发射；`a<-b, b<-a` 一类环用临时虚拟寄存器断开；恒等 copy 删除。因此 phi 不进入最终
MachineIR，交换语义也不会被错误的顺序 move 破坏。

### 10.3 Liveness、图着色与 spill

寄存器分配明确使用 CFG 数据流活跃性：

```text
liveOut[B] = union(liveIn[S])
liveIn[B]  = use[B] union (liveOut[B] - def[B])
```

收敛后逆序扫描指令建立干涉图，GPR/FPR 分 bank 图着色。copy 产生合并 preference；参数、
调用实参和返回值还产生 ABI 物理颜色偏好。偏好只有在无干涉且不违反 live-across-call
颜色约束时才采用。循环深度和使用频率提高 spill cost；调用处依据 live-across-call 决定
caller/callee-saved 倾向。最终未合并的 ABI 参数按并行复制求解，自复制删除，置换环只用一个
保留 scratch 打断。
着色失败的虚拟值分配栈槽，选择器/发射器在合法 scratch 寄存器中插入 reload/store。

Pre-RA 还会：

- 简化 Machine CFG；
- 把纯计算后移到首次使用附近，缩短 live range；
- 对高压力循环做 live-through splitting；
- 在压力模型允许时调度虚拟指令；
- 只在成本有利时展开循环内常数除法。

## 11. Cortex-A53 后端

Cortex-A53 是顺序执行、可双发射的核心。没有硬件乱序执行替编译器隐藏所有依赖，因此
Post-RA 调度以 16 条左右的小窗口建立 DAG，覆盖 RAW、WAR、WAW、flags、call、branch、
spill、栈指针和保守内存顺序。选择 ready 指令时综合：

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

`ldp/stp` 合并并非假设两条普通 load 会自动双发射，而是 emitter 确实生成成对访存指令。
A53 调度的正确性优先于启发式分数：所有 barrier 和物理寄存器依赖先形成硬边，性能权重
只能在 ready 集合内选择。

## 12. 实验性方案与失败原因

这些方向曾实现或测量，但当前不作为 O1 默认能力：

| 方案 | 当前状态 | 结果与取舍 |
| --- | --- | --- |
| 完整数组 `lexicographic-wavefront` | 已取代 | 依赖证明正确，但约 864 MiB 工作集和频繁 barrier 在真实 A53 上负收益；当前默认版本先做存储收缩，只保留有限环形平面 |
| `triangular-frontier` | opt-in | 三角域同步密度和任务粒度不适合 A53 默认工作负载 |
| `stage-recurrence-cache` | opt-in | table 填充、容量 guard 和 cache 流量抵消递推节省 |
| `partitionable-recurrence` | opt-in | 证明 metadata 保留，但缺少稳定获利的默认 consumer |
| `vectorize-affine` | opt-in | 一般 affine guard 与代码增长使全套几何均值不稳定 |
| `axis-swap-conditional-row` | opt-in | 双布局维护和版本 guard 可能大于连续访存收益 |
| `parallel-worker-unroll` | opt-in | worker 内寄存器压力、代码尺寸和 spill 风险偏高 |
| A53 reciprocal division | 后端默认关闭 | 对当前循环，流水化 `sdiv` 比乘法、修正和选择序列更便宜 |
| FFT 每 stage 并行 | 关闭 | 2/4 路、低/高阈值均测过，递归 stage 的 dispatch/barrier 成本超过 butterfly 收益 |
| FFT root table cache | 关闭 | 额外内存和 cache 流量未击败寄存器中的 root recurrence |
| affine cache 已知-miss 特化 | 未采用 | 试图让冷 resolver 跳过包装器已经完成的空槽查询，但额外参数令 A53 栈帧从 2048 增至 2064 字节并引入 callee-save，三组几何均值反而下降 |
| 高频同步 frontier | 移出 O1 | 曾使 `h-5`、`sl` 在官方和真实 A53 上显著退化；当前默认采用无高频 barrier 路径 |
| 替换为另一排序算法 | 未采用 | 仅凭 radix-sort 轮廓改换算法难以建立通用成本和合规证明 |

“证明正确”与“适合默认开启”是两件事。实验 pass 保留便于答辩、消融和后续成本模型研究，
O1 只选择当前目标机器上收益较稳定的组合。

## 13. 测试、验证与可追溯性

### 13.1 回归标准

当前全量标准是：

- `functional`、`h_functional` 用 O0，默认 4 路并发；
- `performance` 用 O1，串行逐例计时，单例上限 30 秒；
- performance 首例前冷却 5 秒，样例间冷却 1 秒；
- O1 functional 只在高风险优化和阶段验收时全量运行，日常使用合规正反例和相关定向用例；
- XML 输出由 pugixml 重新 parse；
- Linux A53 与 Apple 汇编分别验证，目标性能只看真实 A53；
- optimizer compliance 同时有静态扫描、正例和必须拒绝的反例。

Apple 汇编测试使用 SQLite 持久缓存。缓存 key 包括完整 `.s`、输入、期望输出、runtime、
Clang/宿主指纹和超时配置；仅历史成功结果可复用。性能消融不使用缓存，以免复用旧计时。

最近一次通用性重构后的验证结果：

| 验证项 | 结果 |
| --- | --- |
| CMake clean build | 通过 |
| 静态 optimizer compliance | 通过 |
| O1 compliance 定向用例 | 91/91 |
| O0 functional + h_functional | 140/140 |
| O1 functional + h_functional | 140/140 |
| O1 performance 输出正确性 | 60/60 |
| 泛化前后 performance 汇编逐字节比较 | 60/60 完全一致 |

逐样例 SHA-256 记录在
`docs/performance/local/audit_bb9c8cc_generalization_assembly_identity.csv`。这证明最近将固定 raw
child 位置改成语义角色匹配没有造成性能退步，也没有偷偷改变代码生成。

### 13.2 当前性能结果分析

最新归档的官方全量结果是 `docs/performance/official_run_28_4463b4b_2026-08-01.csv`：

- 60/60 AC；
- 23 个样例达到或并列该次榜单最优；
- 对双方时间都大于零的 40 个样例，Macrohard 时间/各项领先时间的几何平均约为 2.347；
- 已领先或持平的主要族包括 `01_mm`、`conv2d-1`、CRC、knapsack、调度样例和 transpose。

该提交的主要剩余差距如下。比值大于 1 表示 Macrohard 更慢：

| 样例族 | 官方几何时间比 | 分析 |
| --- | ---: | --- |
| `many_mat_cal` | 1.150 | 已接近领先值，连续行、分区、NEON 和并行开销基本受控 |
| `shuffle` | 1.282 | aggregate forwarding 已显著降低复杂度，剩余为常数因子 |
| `crypto` | 1.409 | 模 2^32 仿射规范化和标量指令质量仍有空间 |
| `matmul` | 2.017 | row block 已工作，但 tiling、cache reuse 和线程成本仍落后 |
| `h-8` | 2.060 | 该官方提交尚未包含当前的分块区间 wavefront；当前真实 A53 已从约 4.15 秒降至约 2.13 秒 |
| `h-1` | 2.127 | affine state cache 有效，递推摘要命中率和状态转移成本仍是瓶颈 |
| `fft` | 2.200 | 模乘/模加已优化，stage 内同步不划算，串行 butterfly 常数仍偏高 |
| `h-4` | 2.911 | 有序 signed 模归约限制直接并行合并，纯 map 计算与有序消费仍占成本 |
| `sort` | 4.302 | 当前保持原算法语义；没有采用高嫌疑的整算法替换 |
| `sl` | 7.664 | 该官方提交仍包含高同步实验造成的退化 |
| `h-5` | 21.065 | 该官方提交仍包含 frontier/barrier 负优化，不代表当前默认 O1 |

官方文件对应 `4463b4b`，而当前代码随后已在 `84cbef0` 将当时直接作用于完整数组的旧
`lexicographic-wavefront` 和 `triangular-frontier` 等高同步变换移出默认 O1。真实 A53 的该次
默认配置定向记录 `round_154_default_no_sync_frontiers_a53.csv` 中，`h-5-01/02/03` 分别约
3.177/3.193/3.152 秒，`sl2/sl3` 约 2.087/0.939 秒，均 3 次取样且输出一致。这些数据来自
不同运行环境，不能直接替换官方时间，但足以确认旧榜单中的同步退化已被定位并移除。

当前本地恢复检查点进一步启用了 `loop-invariant-cell-promote` 和
`affine-array-contraction`。后者在真实 A53 的配对测试中使 `sl2` 从约 2.080 秒降至
1.527 秒、`sl3` 从约 0.965 秒降至 0.624 秒，两项时间倒数的几何平均提升约
`1.451x`；原本因约 864 MiB 工作数组而无法在受限 OpenWrt 环境完成的 `sl1` 收缩后以
约 4.570 秒通过。Apple 全量回归为 O0 functional 140/140、O1 performance 60/60，
优化合规用例为 87/87。原始数据见
`docs/performance/local/round_193_affine_storage_a53.csv`。

当前 `lexicographic-wavefront` 已重新建立为分阶段的通用变换。第一次运行只证明候选并写入
依赖距离；`lexicographic-sweep-forward` 消除由支配常量填充决定的未来读；
`affine-array-contraction` 按依赖跨度和 wavefront 生命周期共同选择 2 的幂环大小；第二次
运行才物化按 `tile_i+tile_j` 分层的并行 tile task。每个 tile 内仍按原 `i/j/k` 顺序执行，
因此不破坏同一 tile 内的 Gauss-Seidel 依赖；输出 snapshot 只在对应 row 完成后复制。
ring 复用距离必须严格大于 `tileWidth * maximumFrontierDistance`，防止 aliased producer 与
最后一个 consumer 落入同一并行 frontier。真实 A53 上，`sl1/2/3` 从
`4.563122/1.518162/0.627778` 秒降到 `1.982937/0.671497/0.311298` 秒，家族几何平均
速度提升 `2.189201x`。完整数组旧方案中
`sl1` 超过 30 秒，`sl2/3` 也分别退化到 `2.707064/1.276726` 秒，说明收益来自证明、
存储收缩、tiling 和并行顺序的组合，而非单纯增加线程。tile=8 虽把 barrier 再减半，家族
几何速度只有 tile=4 的 `0.953397x`，故默认选择 4。全量结果和原始记录见
`round_210_sl_default_a53.csv` 至 `round_215_sl_tile8_a53.csv`。

随后加入的 `symmetric-contraction` 不依赖矩阵名称、固定维度或最终消费者，只从方阵
输出、交换两个行索引后完全相同的 mask/product 地址以及完整条件点积归约证明
`C[i][j] == C[j][i]`。它把矩形计算域缩为上三角，立即镜像写回下三角，并采用 cyclic
外层分配平衡逐行递减的工作量。真实 A53 配对测试中，`matmul1/2/3` 分别提升
`1.964x/2.540x/1.997x`，家族几何均值为 `2.152x`；三项折算到当前 28 个主要长样例约
贡献 `1.086x` 的整体几何提升。完整记录见
`docs/performance/local/round_205_symmetric_contraction_checkpoint.md`。

`affine-state-cache` 的槽位随后从 acquire/release 改为普通对齐 i32 load/store。该改动并非
放松任意共享内存：证明要求槽位本身就是完整摘要、没有辅助 payload，递归不变量在所有调用
前稳定，并且同一 state 的所有竞争写都生成完全相同的确定编码。与此同时，非负 `mod+`
并行归约将每个 `[0,M)` worker 结果用一次条件减法合并，只有 signed 或范围失败 fallback
保留 `%`。真实 A53 上 `h-1-01/02/03` 分别提升 `1.075x/1.116x/1.099x`，家族几何均值
`1.096x`；记录见 `docs/performance/local/round_209_h1_relaxed_cache_mod_checkpoint.md`。

区间 DP 随后由 `interval-dp-wavefront` 处理。pass 不按矩阵维度、函数名或固定语句轮廓
匹配，而是证明目标二维对象只有当前区间写，所有读取都被当前区间包含，且区间秩
`right-left` 严格小于当前秩；形如 `[left][split]` 与 `[split+1][right]` 的 split loop 还要由
`left < split < right` 的 canonical loop 域逐项证明。变换按 16x16 tile 的距离组成
frontier，同一 frontier 的 tile 四路执行，tile 内仍按原来的 left 递减、right 递增及
split 递增顺序求值，frontier 末尾通过持久线程池 barrier 保证短区间先完成。逐元素
副对角线版本虽正确，但约 1400 次 barrier 限制收益；tile=8/16/32 的真实 A53 消融选择
了 16。三组 h-8 从 `4.162340/4.130191/4.154213` 秒降至
`2.136656/2.125887/2.128888` 秒，几何加速 `1.9474x`，且 3 次运行输出均一致。原始记录见
`round_217_h8_pre_interval_wavefront_a53.csv` 至
`round_225_h8_interval_tile8_a53.csv`。将证明进一步收紧为“被包含的严格子区间”后，真实
A53 复测仍为 `2.116860/2.145895/2.128041` 秒且全部 AC。最终检查点通过静态合规审计、
O1 optimizer compliance 91/91、O0 functional 140/140 和 O1 performance 60/60；全量报告为
`round_228_interval_wavefront_contained_full.csv`。

每个性能变更均保留独立 Git 提交和 CSV 基线。脚本
`scripts/rebuild_historical_assembly.py` 可在临时 worktree 中按提交重建指定 `.sy` 的
Apple/A53 汇编；恢复验证已确认重建 `b0ecb32` 的 `h-8-02.s` 与当时归档 SHA-256 完全
一致。因此后续若发现负优化，可以按样例定位首次汇编变化，禁用单个 pass 或恢复对应
提交，而不依赖当前工作区中易被覆盖的 `artifacts/`。

因此当前性能结论是：编译器已经在若干范式上达到领先水平；剩余差距主要来自 cache tiling、
递推/DP 依赖、模运算常数、线程同步成本和后端标量质量，而不是前端或基本 SSA 能力。下一步
应继续以真实 A53 的配对消融选择默认项，避免为单个公开样例引入无法泛化的算法替换。

## 14. AI 辅助开发披露

本项目使用 **OpenAI Codex** 作为人工智能辅助开发工具。为满足代码可追溯性和竞赛合规
要求，生成范围和人工修改情况说明如下。

### 14.1 AI 生成或辅助范围

Codex 参与了以下工作的初稿生成、代码补全、重构建议或自动化执行：

- CMake 工程骨架和源文件模块拆分建议；
- 手写 lexer/parser、AST/XML、语义分析的部分实现；
- Structured MacroIR 类模型、XML writer 和 pass manager 的部分实现；
- 部分 MacroIR、SSA CFG、MachineIR、寄存器分配、AArch64 emitter 和并行 runtime 代码；
- 本地 SysY 运行库、回归/消融/A53 测试脚本、SQLite 测试缓存；
- 架构、优化、审计、性能记录和本报告的文档初稿。

“AI 辅助”不表示使用 AI 或 LLVM 参与比赛程序运行。提交的编译器是确定性的 C++17 程序，
最终 AArch64 汇编由仓库内手写后端产生。

### 14.2 人工设计、修改与确认

团队对 AI 输出进行了持续人工修改和验证，主要包括：

- 确定 SysY 到 AST、MacroIR、SSA CFG、MachineIR、AArch64 的总体架构和比赛约束；
- 逐项审阅代码、拆分过大编译单元并修复跨平台 C++17 头文件和 ABI 问题；
- 修正 signed `%` 负余数、数组 alias、phi parallel copy、spill、线程同步和运行时回退错误；
- 将固定语句数、raw child 下标和过窄 whole-algorithm matcher 改为数据流、效果、范围、
  地址和依赖证明；
- 根据 Apple 全量回归、官方结果和真实 Cortex-A53 消融调整 Pass 顺序、线程数、阈值和
  默认启用状态；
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

MacrohardCompiler 的主要特点不是单个 peephole，而是完整、可验证的分层编译系统：结构化
MacroIR 承担高层语义和依赖证明，sealed-block SSA 承担 lattice 与标量优化，MachineIR
承担活跃区间和寄存器压力，手写 AArch64 后端承担 Cortex-A53 指令质量。项目同时保留
XML、LLVM 对照输出、Apple 回归和真实 A53 消融四种观察手段。

当前 O1 已能把递归摘要、可观察性裁剪、矩阵布局、NEON 和 pthread 并行组合起来，并以
guard/fallback 保持一般输入正确。高同步或高代码膨胀实验即使证明正确，也不会在实测负收益
时强行进入默认流水线。这样的设计让性能提升、正确性和竞赛合规都能由源码与测试记录追溯。
