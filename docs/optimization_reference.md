# Macrohard Compiler 优化与性能设计完整说明

本文档描述当前代码库中已经实现的全部优化，以及正常编译流程里为了生成高性能代码而采用的设计。内容以当前源码为准，不把实验计划、仅有分析结论的想法或已经拒绝的实现写成现有能力。

相关实现主要位于：

- `src/mir_passes.cpp`：Structured MacroIR 优化。
- `src/cfg_optimizations.cpp`：SSA CFG 优化。
- `src/instruction_selection.cpp`：AArch64 指令选择与模式融合。
- `src/machine_optimizations.cpp`：MachineIR 控制流、活跃区间和 A53 调度。
- `src/register_allocation.cpp`：活跃性分析、图着色、合并和 spill。
- `src/aarch64_emitter.cpp`：AArch64 汇编编码、常数除法、成对访存和栈帧。
- `src/cfg_ir.cpp`：Structured MIR 到 SSA CFG 的 lowering。
- `src/main.cpp`：完整管线与优化级别控制。

## 1. 总体管线

当前编译路径是：

```text
SysY source
  -> Lexer / Parser
  -> AST
  -> Semantic Analysis
  -> in-memory Structured MacroIR
  -> MacroIR Pass Pipeline
  -> SSA CFG
  -> CFG Optimization Pipeline
  -> LLVM IR text (.ll, 调试与验证输出)
  -> AArch64 MachineIR
  -> MachineIR pre-RA optimization
  -> liveness + register allocation + spill/frame layout
  -> MachineIR post-RA optimization and Cortex-A53 scheduling
  -> handwritten AArch64 assembly (.s)
```

XML 只作为 AST、MacroIR 和 CFG 的调试输出格式。正常编译过程不把 XML 当作优化数据结构，也不反复序列化和解析 IR。这既保留了可读的调试产物，又避免 XML DOM、字符串转换和类型信息恢复进入主编译路径。

### 1.1 优化级别

当前只有两个优化级别：

| 级别 | 行为 |
|---|---|
| `-O0` | 不运行 MacroIR 和 CFG 优化，也不运行 O1 MachineIR 优化及 A53 调度；仍执行正确代码生成所必需的 SSA 构造、指令选择、寄存器分配、spill 和 ABI lowering。|
| `-O1` | 开启当前生产环境中的全部语义优化、循环优化、SSA 优化、MachineIR 优化和 A53 调度。|

MIR Pass 可以用下面的选项单独控制：

```sh
build/compiler --emit-mir input.sy -O1 \
  --mir-opt=pass-a,pass-b \
  --mir-disable=pass-c \
  -o input.mir.xml
```

选择规则是：先取优化级别的预设，再加入 `--mir-opt`，最后应用 `--mir-disable`。执行顺序始终由编译器固定，用户给出的列表顺序不会破坏 Pass 依赖。

## 2. 前端和 IR 构造中的性能设计

这些部分不是独立优化 Pass，但会直接影响后续优化质量或编译器本身的开销。

### 2.1 语义期常量求值

语义分析会计算声明维度、const 标量和全局初始化器中的常量表达式。这样做可以：

- 在进入 MIR 前确定数组形状和静态对象大小；
- 让全局初始化直接进入 `.data` 或零初始化区域；
- 避免为本可静态决定的初始化生成运行时代码；
- 给 MIR 常量传播和 CFG SCCP 提供更明确的初值。

语义期求值同时承担合法性检查，因此不会为了折叠表达式而跳过除零、类型或数组维度诊断。

### 2.2 MacroIR 使用结构化内存对象

MacroIR 使用 `MirModule`、`MirFunction`、`MirStmt`、`MirExpr` 等 C++ 对象表达程序，而不是操作 XML 节点。节点保留类型、源码位置和 metadata。优化可以移动或克隆语义节点，同时避免：

- 从 XML 字符串重新解析类型和整数；
- 依赖 XML 子节点顺序猜测语义；
- 在每个 Pass 间进行序列化；
- 把调试格式偶然变成编译器内部 ABI。

### 2.3 标量直接进入 SSA

CFG lowering 将普通标量局部变量建模为 SSA 变量，而不是先生成 `alloca/load/store` 再依赖 mem2reg。数组和确实需要地址的对象才进入内存。

SSA 构造使用 sealed-block 方法：

- 单前驱块直接继承当前定义；
- 多前驱块按需生成 phi；
- 未封闭块暂存 incomplete phi；
- 封闭后补齐 incoming，并移除 trivial phi。

这样可以减少早期内存流量、缩短 IR，并让 SCCP、CSE、LICM 和归纳变量分析直接工作在 SSA 值上。

### 2.4 短路逻辑和结构化 CFG

`&&`、`||`、`if` 和 `while` lowering 直接建立基本块和 terminator，不先把所有条件物化为整数。后续可以：

- 删除不可达分支；
- 将比较和分支融合；
- 在小 diamond 上生成 `select/csel`；
- 保持循环 header、latch、preheader 的结构可分析。

### 2.5 静态数据与批量清零

未显式初始化的全局数组输出到 BSS/zero-initializer，不生成启动期逐元素 store。局部数组需要清零时，CFG 使用 `llvm.memset` 语义节点，后端转为 libc `memset` 调用，而不是手写标量循环。

## 3. Structured MacroIR Pass

当前可枚举的 MIR Pass 共 25 个。除 `parallel-mark` 外，其余 24 个均在当前 `-O1` 预设中启用。`parallel-mark` 只产生分析 metadata，默认关闭。

### 3.1 `memoize-pure-recursion`

**目的：** 将具有重叠子问题的指数级纯递归改为有界记忆化计算。

**识别条件：**

- 返回值和 1 到 3 个参数都是标量 `i32`；
- 至少有两个 self-call，不调用其他函数；
- 没有循环、数组局部变量、外部写、索引 store、`break/continue`；
- 所有递归调用都有一个共同参数按正常数严格递减；
- 其余参数保持不变或形如“自身减纯表达式”；
- 整个模块只有一个外部调用点，且该调用位于 `main` 的非循环区域。

**变换：** 为函数生成 BSS 中的 `valid/value/key` 哈希表。每次调用先查询缓存，miss 时预留槽位并执行原函数，return 前提交结果。表大小为 8192，每次最多探测 16 个槽位；探测失败时执行原递归。

**正确性边界：** 不读取相邻 `.in`，不按函数名或测试名匹配。有限探测和缓存满回退保证容量判断不会改变结果；严格的调用点和副作用限制避免跨动态调用复用陈旧缓存。

**收益：** `knapsack_naive` 从指数递归降到近似 `O(NW)` 个状态，本地计时进入微秒级。

### 3.2 `repeat-reduction`

**目的：** 消除“循环体与迭代变量无关，只重复做同一份标量累加”的大循环。

**识别条件：** 归纳变量从 0 开始、条件为 `iv < upper`、步长为 1；循环体无 call、数组 store、提前退出，且只有一个外部 accumulator 以 `acc = acc + invariant` 的形式更新。循环上界读取的值不能被循环体改写。

**变换：** 执行一次循环体以算出单次增量，然后生成 `acc += increment * upper`，并把归纳变量更新到上界。对 `upper <= 0` 保留原来的零次执行语义。

**收益：** 把 `O(n)` 重复工作化为 `O(1)`，是 many-matrix 类用例的主要优化之一。

### 3.3 `bitwise-loop-idiom`

**目的：** 识别通过逐位 `%2`、`/2` 和权值累加实现的 AND/OR/XOR。

**识别条件：** 函数结构、32 次循环、两个输入位、结果和 power 的更新必须完整匹配；只为两个输入均非负的情况启用快速路径。

**变换：** 在原函数前插入 guarded fast path，直接返回原生 `&`、`|` 或 `^`；负数等未证明范围继续执行原循环。

**收益：** 将固定 32 次、含整数除法的循环缩成单条逻辑运算，对 Huffman 类程序收益显著。

### 3.4 `modular-multiply-idiom`

**目的：** 识别通过递归 doubling 实现的 `(a*b)%m`。

**识别条件：** 基例、`b/2` 递归、double-and-mod、奇偶分支都必须匹配；快速路径要求参数非负、模数为安全正值并满足中间加法范围约束。

**变换：** 插入 guarded `WideMulMod`，lowering 为 i64 乘法和 i64 取模，再截断回 i32；不满足 guard 时保留原递归。

**收益：** 将 `O(log b)` 的递归、分支和多次模运算替换为短直线序列。

### 3.5 `inline-tail-recursive`

**目的：** 在调用者中展开小型、纯控制流形式的尾递归 helper，使后续尾递归消除和标量优化跨越调用边界。

**识别条件：** i32 返回、无数组参数、函数完全终止、语句数不超过 40；不允许 local/store/eval/while、复杂副作用或非尾位置 self-call。

**变换：** 在调用点建立参数临时值和内联控制流，同时避免函数对自身进行无限内联。

**边界：** 这是针对小型尾递归 helper 的受限内联，不是通用任意函数内联器。

### 3.6 `recursive-base-inline`

**目的：** 避免为了明显成立的递归基例真正进入被调函数。

**识别条件：** 被调函数开头存在无副作用的单分支 base guard，then 分支直接返回无副作用表达式。

**变换：** 将普通递归调用包装成 `select(base_condition, base_result, call)`。return 中的 call 暂不改写，以免妨碍后续 `tail-recursion` 形成回边。

**收益：** 消除最深层递归的 call/return、栈帧和参数传递。

### 3.7 `nonzero-prop`

**目的：** 从提前返回 guard 的反面推导参数非零事实。

例如：

```c
if (a == 0 || b == 0) return ...;
// 此后可知 a != 0 且 b != 0
```

**变换：** 将后续 `a == 0`/`a != 0` 折叠为常量。参数被写入或经过不能安全合并事实的控制流后，相关事实失效。

### 3.8 `tail-recursion`

**目的：** 将 self tail-call 消成循环，避免递归栈和 call 开销。

**识别条件：** 参数不能是数组；self-call 必须是函数自身、位于 return 且不在已有循环内部。

**变换：** 先将所有新参数求值到临时变量，再统一写回参数并 `continue`；函数体外包一层 `while(1)`。

**正确性：** 临时变量保证参数求值仍然是并行赋值语义，不会因逐个覆盖参数改变后续实参。

### 3.9 `inline-simple`

**目的：** 内联只有单个纯 return 表达式的小函数。

**识别条件：** 参数和实参类型完全一致，实参无副作用。Pass 最多迭代 4 轮，表达式递归深度上限 96。

**变换：** 以克隆后的实参替换形参，直接用 return 表达式替换 call。

**收益：** 消除 call，并让常量折叠、代数化简和地址计算看到完整表达式。

### 3.10 `const-fold`

递归折叠常量 unary、binary、比较、逻辑运算和常量 `select`，同时处理数组下标与初始化器。整数运算遵循目标 i32 语义；不能安全求值的表达式保持不变。

### 3.11 `algebraic-simplify`

实现包括：

- `x+0`、`0+x`、`x-0`；
- `x*1`、`1*x`、`x/1`；
- `x*0`、`0*x`；
- 逻辑恒等式和 `!!x`。

删除某个 operand 前检查其副作用。例如只有在 `x` 无副作用时，`x*0` 才能直接变为 0。

### 3.12 `const-prop`

**目的：** 在结构化块内传播标量常量，并传播未被任何函数写入的全局标量常量。

**保守失效规则：**

- call 清空环境；
- 非简单 store 杀死相关绑定；
- if 的两条路径不做激进 meet，离开分支时清空；
- loop 先收集写集合，杀死 loop 内改写的常量；
- 正确处理块作用域和同名 shadowing。

### 3.13 `cf-simplify`

执行常量 `if` 分支选择、删除 `while(0)`、移除 Nop 和空块，并删除 return/break/continue 之后的不可达语句。它保持 Structured MIR，不建立通用 CFG。

### 3.14 `dce`

删除：

- 无副作用的 `Eval`；
- 从未读写、且 initializer 无副作用的局部变量；
- terminator 后不可达语句。

call、未知内存行为和带副作用 initializer 不会被删除。

### 3.15 `copy-store-back`

**目的：** 消除 transpose/copy 代码中的冗余 load-store-back。

识别：

```c
tmp = A[idx];
B[idx2] = A[idx];
A[idx] = tmp;
```

当源地址结构相同且下标无副作用时，将中间 copy 改为 `B[idx2] = tmp`，并删除恢复 store。这样减少一次 load 和一次 store，也给后续 forwarding 更清楚的数据流。

### 3.16 `loop-canon`

**目的：** 为结构化 while 识别归纳变量信息，是其他循环 Pass 的基础设施。

它从循环前最近的标量初始化、循环条件和循环体末尾更新中提取：

- `induction`；
- `lower`、`upper`；
- `bound_op`；
- `step`。

该 Pass 主要写 metadata，不直接改变循环语义。完整展开、guard clamp、向量化、部分展开和并行候选分析都依赖它。

### 3.17 `loop-guard-clamp`

**目的：** 删除循环开头因单调上界导致的空迭代。

识别形如：

```c
while (i < bound) {
  if (i > inclusive_upper) { i = i + 1; continue; }
  body;
  i = i + 1;
}
```

**变换：** 在循环前计算 `min(bound, inclusive_upper+1)`，替换循环上界并删除循环内 guard。上界表达式必须无副作用，循环必须是规范的从小到大步长 1 形式。

**收益：** 避免大量只执行比较、递增和 continue 的迭代，特别适合三角区域遍历。

### 3.18 `repeat-div-rem-pow2`

**目的：** 折叠“连续除以同一个 2 的幂，最后再取模”的完整 helper 函数。

**识别条件：** 规范循环从 0 到运行期 count、步长 1；每轮仅执行 `value /= 2^k`，最终返回 `value % 2^k`；value 是参数，count 只读取参数。

**变换：** 生成 `RepeatedDivRemPow2(value,count)` 专用 MIR 节点。后端用符号正确的移位/掩码直线代码替代循环和反复除法。

### 3.19 `loop-unroll`

**目的：** 完全展开小常量次数循环。

**限制：**

- trip count 必须可由 canonical metadata 精确计算，且不超过 8；
- body cost 不超过 48；
- 每函数代码增长预算 512；
- 无 call、break、continue；
- 归纳变量只能有一次 store；
- 不重复展开已展开 body。

**变换：** 按 trip count 克隆循环体，保留每次迭代 metadata，删除循环控制。

### 3.20 `licm-lite`

**目的：** 将循环内纯标量 local initializer 外提到循环前。

**限制：** 整个循环体不能含 call；initializer 无副作用；读取的名字不能被循环写；局部名不能与父块冲突，且该 local 不在循环中被重新 store。

这是一版结构化、局部而保守的 LICM。SSA 层还会运行更一般的自然循环 LICM。

### 3.21 `memory-cell-promote`

**目的：** 把循环中频繁访问的同一数组单元提升到标量临时变量，近似局部 MemorySSA scalar promotion。

**候选：** 同一 cell 至少有 2 次 store 和 3 次 load，并优先选择访问总数最多者。地址相等和不别名由 affine/range facts 保守验证；索引变量写入后不再允许访问该 cell。

**变换：** 循环体开始 load 一次，中间访问改为标量，最后 store 一次。遇到 call、未知别名、控制流或范围证明不足时拒绝。

**收益：** 减少 DP cell 的重复 load/store，让条件更新进入寄存器并有机会降为 `csel`。

### 3.22 `vectorize-muladd`

**目的：** 将连续 i32 数组上的乘加循环替换为专用 NEON 操作。

**识别条件：** canonical `i=0; i<n; i++`，body 只有一条连续 store 和归纳变量更新；表达式匹配 destination load、循环不变 coefficient 和连续 source load 的乘加形式。

**变换：** 生成 `VectorMulAdd`，记录三个基址、count、vector width=4 和 runtime alias guard。AArch64 后端生成 NEON 主循环与标量尾部。

### 3.23 `vectorize-fill`

支持两类模式：

1. 同一循环中对两个连续 i32 数组填充两个常量；
2. 周期为 2 到 256 的 2 的幂、形如 `a[i]=i; if (i%period==0) a[i]=constant` 的 periodic iota fill。

第一类生成 width=4 的双数组 NEON fill，并保留运行期 alias guard；第二类生成 width=8 的专用周期 iota 向量序列。两者都要求从 0 开始、步长 1、连续最后一维访问和无副作用上界。

### 3.24 `partial-unroll`

**目的：** 对 A53 上整数除法占主导的循环做 guarded factor-4 展开。

**限制：** canonical、无嵌套循环、无 call、无 break/continue、body cost 不超过 96，且包含整数除法并只有一次归纳变量更新。

**变换：** 克隆四份 body，在第 2、3、4 份前插入循环条件 guard，保证非 4 倍 trip count 的语义正确。

**取舍：** 增加约 25% 的相关函数代码体积，换取减少约四分之三的循环回边和更大的调度窗口。当前 factor-4 是在新后端上重新测量后启用的版本。

### 3.25 `parallel-mark`

**状态：默认关闭，仅分析。**

它对 canonical loop 收集标量写和数组访问，要求：

- 无 call、break、continue 和自定义向量节点；
- 除归纳变量和循环局部变量外，不存在 loop-carried scalar 写；
- 每个数组写都由归纳变量唯一分区；
- 同一数组的其他访问在同一维度使用相同归纳变量，其他维度不依赖归纳变量。

结果写入 `parallel_candidate` 和 `parallel_reason` metadata。当前不会生成线程、OpenMP 或 libc 并行运行库调用，因此它不是运行时并行化实现。

## 4. SSA CFG 优化

CFG 优化在 `-O1` 下运行。Pass 不是独立 CLI 开关，而是在每个函数上最多迭代 4 轮直到稳定。模块级 hot leaf inline、纯函数分析和全局标量局部化先运行一次。

每轮函数级优化的固定顺序是：trivial phi elimination、SCCP、SSA 代数化简、常数乘法强度削减、remainder-test simplify、局部 CSE、局部内存 forwarding、单前驱跨块 CSE/forwarding、小 diamond if-conversion、循环分析与 LICM、指针归纳变量强度削减、标量归纳变量强度削减、DCE。后一个优化因此可以消费前一个优化暴露出的模式，下一轮再清理新产生的机会。

### 4.1 受限 hot leaf inlining

先收集无递归、可安全复制的小型叶函数，再只在循环热点调用点内联。当前策略包括：

- 限制 callee 大小和总内联代码预算，单 caller 最多增长约 240 条 CFG 指令；
- 拒绝不适合复制的控制流、递归和复杂内存行为；
- 对曾导致 transpose 回归的 pointer-parameter 场景保持保守；
- 每次内联重命名 SSA value 和 block，修复返回值与 CFG edge。

它在 global scalar localization 之前运行，使被内联 helper 对全局标量的访问也能进入 caller SSA。

### 4.2 跨函数纯度分析

模块先假设源函数纯，然后迭代删除以下函数的纯属性：

- 有 store、memset 或自定义向量写；
- load 非 const global；
- 调用未知或非纯函数。

收敛后给 call 标记 `pureCall`。DCE、CSE 和调度只能删除或跨越被证明为纯的调用；runtime I/O、计时函数和未知调用仍是副作用边界。

### 4.3 全局标量局部化

对直接访问某个全局标量、且调用不会破坏该值的函数：

- entry load 一次；
- 通过 dominance frontier 插入 phi；
- 将 load/store 改成 SSA 定义；
- 在必要出口或调用边界写回。

它减少 call-free 大函数中反复访问全局变量的内存流量。存在未知指针别名、外部 clobber 或不受支持的直接访问时拒绝。

### 4.4 trivial phi elimination

若 phi 除自身引用外只有一个唯一 incoming 值，则用该值替换 phi，并递归清理因此产生的新 trivial phi。它减少 phi elimination 阶段的 copy 和寄存器压力。

### 4.5 SCCP：稀疏条件常量传播

使用三值 lattice：

```text
Unknown -> Constant -> Overdefined
```

算法同时传播 SSA 值和 executable edge：

- 常量折叠整数、浮点、转换和比较；
- phi 只合并可执行前驱；
- 常量条件只标记实际分支可执行；
- 删除不可达块和被常量替换的纯指令；
- 将常量条件分支变为无条件分支并重建边。

除零、`INT_MIN/-1` 和不能安全计算的浮点转换不会折叠。

### 4.6 SSA 代数化简

处理常见整数恒等式，并额外消除 `zext i1` 后再与 0 比较的布尔往返。替换完成后统一重写 operands、phi 和 terminator。

### 4.7 常数乘法强度削减

将 i32 乘以正 2 的幂替换为 `shl`。更复杂的 3/5/9 倍模式留给 AArch64 emitter 用 shifted-add 选择，避免在 SSA 层过早扩张指令数。

### 4.8 remainder-test simplify

识别只用于零/非零测试的 remainder，特别是 2 的幂除数，将 `%` 计算改为 bit mask 测试。它要求 use count 和比较语义可证明等价，不改变需要实际余数值的表达式。

### 4.9 局部 CSE

在单基本块内以 opcode、类型、predicate 和 operands 构造表达式 key，复用已出现的纯表达式。store/call 等副作用不会被错误合并。

### 4.10 局部 load forwarding 与 store forwarding

在一个基本块内跟踪已知内存值：

- 相同地址的后续 load 可复用前值；
- store 更新该地址的当前值；
- 可能别名的 store、call、memset 和向量写使相关事实失效。

别名判断以 pointer root 为基础；无法证明独立时按可能别名处理。

### 4.11 单前驱跨块 CSE/load forwarding

将 CSE 和只读 load forwarding 延伸到唯一前驱块。为了避免错误跨越循环迭代，不从 backedge 前驱继承表达式和内存事实。该优化能清理结构化 lowering 产生的短跳板块，同时不需要完整全局 MemorySSA。

### 4.12 小 diamond if-conversion

识别两个分支都很小、无 call/内存写/异常控制，且 merge phi 为纯标量值的 diamond：

```text
      cond
     /    \
  valueA valueB
     \    /
      phi
```

改为 SSA `select`，后端进一步生成 AArch64 `csel`。这样消除难预测短分支，但不会把大型分支或带副作用路径改成无条件执行。

### 4.13 自然循环、支配关系与 SSA LICM

通过 dominator 找 backedge，构造 natural loop、preheader、exit 和 `CfgLoopInfo`。LICM 只外提：

- operands 在循环外定义；
- 无副作用、不会 trap 或改变内存顺序；
- 对 load 有足够 alias/clobber 证明；
- 外提位置支配所有使用。

该层比 `licm-lite` 能处理更一般的 SSA 表达式和 CFG 循环。

### 4.14 标量归纳变量强度削减

识别 canonical phi、初值、常量 step 和 latch update。对循环内由归纳变量构成的乘法/加法派生量建立新的递归 SSA 值：在 preheader 计算初值，每轮只加固定增量，避免热循环内重复乘法。

### 4.15 指针归纳变量强度削减

将每轮重复 GEP 的地址计算转换为 pointer induction：

- preheader 计算初始地址；
- header phi 选择初始/下一地址；
- latch 按固定字节步长更新；
- 循环内访问复用当前指针。

当前实现带 profitability 和活跃区间限制：零基、非零基和 affine index 只有在预计减少地址计算且不会明显扩大跨块寄存器压力时才转换。单位步长、可直接使用 AArch64 indexed addressing 的情况可能保留原 GEP。

### 4.16 SSA DCE

统计 SSA use，反复删除结果无使用的纯指令和无使用的 phi。带副作用 call、store、memset 和未知内存操作始终保留。

## 5. 指令选择中的性能设计

这些模式随 AArch64 lowering 始终可用，不是单独的 O1 Pass；但许多模式需要 O1 提供更干净的 CFG 才能命中。

### 5.1 延迟地址物化和 GEP folding

指令选择器维护 `AddressAlias {base, constant_offset, index, shift}`，而不是每见一个 GEP 就立即生成指针寄存器。

- 所有常量下标折叠为字节 offset；
- 单个 i32 动态下标、stride=4 时保留为 `[base, windex, sxtw #2]`；
- 小 2 的幂 stride 使用 `add base,index,lsl #shift`；
- 其他 stride 使用 multiply-add 地址模式；
- load/store 最终尽量直接消费 base+offset 或 base+scaled-index。

这减少热循环中的 `sxtw/add/mul`，也缩短临时指针 live range。

### 5.2 全局基址复用

函数中使用到的全局符号基址集中在 entry 物化一次，后续地址以该虚拟寄存器为 base。避免在循环或每次访问前重复 `adrp/add`。

### 5.3 比较与条件分支融合

若 `icmp/fcmp` 结果只被紧随的 branch 使用，则不物化布尔寄存器，MachineIR terminator 直接携带比较 operands 和 predicate，输出 `cmp/fcmp + b.cond`。

普通布尔条件选择 `cbz/cbnz`；`(x & power_of_two)==0/!=0` 且 mask 只有一个 use 时融合为 `tbz/tbnz`，同时删除独立的 `and` 和比较。

### 5.4 `select` 与比较融合

SSA `select` 若条件来自单 use 的整数比较，MachineIR `Select32` 直接携带比较 operands 和 predicate，输出 `cmp + csel`，不生成中间 i1 值。

### 5.5 multiply-add/subtract 融合

同块相邻、use count 安全的：

- `a*b + c` -> `madd`；
- `c - a*b` -> `msub`。

被融合 multiply 不再单独发射。对 3、5、9 倍再加小立即数的模式，emitter 可能选择 shifted-add 加立即数，避免加载乘数。

### 5.6 phi edge blocks 与并行 copy

phi 在 predecessor-successor edge 上 lowering 为 copy。必要时创建专用 edge block，避免在一条 predecessor 到多个 successor 的路径上无条件执行错误 copy。寄存器分配用 copy preference 尽量把 phi 两端分到同一物理寄存器，post-RA 再删除已合并 copy。

### 5.7 专用向量和循环 idiom MachineOpcode

`VectorMulAddI32`、`VectorFill2I32`、`VectorIotaFillI32` 和 `RepeatDivRemPow2` 保持为高层 MachineOpcode，直到 emitter 才展开。这样避免通用 RA/调度错误拆散专门设计的 NEON 循环，并把它们当作调度 barrier。

## 6. MachineIR 优化与活跃区间管理

### 6.1 Machine CFG 简化

pre-RA 和 post-RA 都会运行控制流清理：

- 穿透只含无条件跳转的空块；
- 当 successor 只有一个 predecessor 时直接合并块；
- 删除不可达块并重编号；
- 更新 branch target 和 successor。

这减少跳转、phi-copy trampoline，并扩大基本块内调度空间。

### 6.2 纯计算下沉

对无内存副作用的地址和整数计算，若定义很早、唯一或主要使用很晚，则在不跨越依赖和 barrier 的前提下向 use 靠近。目标是缩短 live range，避免：

```c
x = calculate();
do_a(); do_b(); do_c();
use(x);
```

中的 `x` 长时间占用寄存器。call、计时调用、内存 barrier 和控制流边界限制移动。

### 6.3 Machine 级自然循环与热度权重

MachineIR 重新分析 predecessor、dominator、live-in/live-out 和 natural loop。处于循环内的 use/definition 获得更高 spill weight，嵌套深度越高权重越大。图着色选择 spill candidate 时使用 `weight/degree`，优先保留热循环值。

### 6.4 高压力 live-through splitting

当 loop header 的 live-in 超过 GPR 18 或 FPR 14 时，寻找“穿过循环但循环内完全不使用、只在 loop exit 后继续使用”的低权重值：

- preheader store 到专用 stack object；
- loop exit reload 成新虚拟寄存器；
- 重写 exit 支配区域的使用。

它用循环外两次内存操作换取整个热循环少占一个寄存器。只处理有唯一安全 exit 形态的循环，避免引入复杂补偿代码。

## 7. 活跃性分析、寄存器分配与 spill

### 7.1 数据流活跃性分析

寄存器分配器按基本块计算 use/def，再迭代求解：

```text
liveOut[B] = union(liveIn[S]) for S in successors(B)
liveIn[B]  = use[B] union (liveOut[B] - def[B])
```

随后逆序扫描每个块建立 interference graph。call 处活跃值被标记为 live-across-call，定义和当时 live set 建立冲突边。

### 7.2 分寄存器 bank 图着色

GPR32/GPR64 共用 GPR bank，FPR32/FPR64 共用 FPR bank。简化阶段优先移除 degree 小于可用颜色数的节点；必须猜 spill 时选择 `spillWeight/degree` 最低者。回填颜色时考虑所有已着色冲突邻居。

### 7.3 copy coalescing preference

对同 bank 的 `Copy`，在不违反 interference 的前提下记录双向颜色偏好。着色时先尝试 partner 的颜色，从而合并 phi copy、参数 copy 和普通 move。post-RA 再删除源/目标物理寄存器相同的 copy。

### 7.4 自适应 caller-saved / mixed allocation

每个无 stack 参数函数会比较两套分配：

1. 传统 callee-saved 主导方案；
2. 扩大 caller-saved 可用范围的 mixed/leaf 方案。

比较顺序是加权 spill cost、spill 数、未合并 copy 数。只有第二方案更好或等价且 copy 不更多时才采用。live-across-call 值仍被限制到调用后可保持的颜色集合。

这让 call-free 大函数和叶函数能使用更多便宜寄存器，同时避免对有调用函数盲目扩大保存成本。

### 7.5 spill 与栈布局

无法着色的虚拟寄存器获得 8 字节对齐 spill slot。frame 依次布局：

- outgoing call argument 区；
- local stack objects；
- spill slots；
- 实际使用的 callee-saved GPR/FPR 保存区。

最终 frame 按 16 字节 ABI 对齐。emitter 在读取 spilled operand 时插入 load，在提交 spilled definition 时插入 store，并使用保留 scratch register，确保 spill 后仍能编码复杂指令。

## 8. Post-RA 优化与 Cortex-A53 调度

### 8.1 post-RA scalar diamond folding

寄存器分配后再次检查简单 select diamond。此时可以依据实际物理寄存器判断 copy 是否真的可消除，并折叠为 `Select32/csel`，随后清理块和跳转。

### 8.2 A53 调度模型

Cortex-A53 是双发射、顺序执行核心。调度器仅在 O1、仅对循环块、仅在单基本块内工作，窗口最多 16 条指令。

它建立以下依赖：

- RAW：读依赖；
- WAR：反依赖；
- WAW：输出依赖；
- 保守内存顺序依赖；
- 已分配物理寄存器依赖。

barrier 包括 call、参数 setup、自定义向量操作、计时边界和任何涉及 spilled virtual register 的指令。调度不跨块，不改变 instruction、move、spill 或 frame 数量。

### 8.3 双发射启发式

指令被分类为 load/store、普通整数、乘除、浮点等 issue class。选择 ready 指令时倾向：

- 与上一条无直接数据依赖；
- issue class 互补；
- 拉开 load 与第一次 use；
- 避免连续堆积普通 load；
- 保留可合并为 `ldp/stp` 的相邻内存访问；
- 不增加寄存器压力和代码条数。

Apple Silicon 本地时间不用于决定该调度器是否启用，因为 Apple 核心是强乱序执行，不能代表 A53 的 load-use 和双发射行为。

## 9. AArch64 emitter 中的性能实现

### 9.1 合法立即数和地址偏移

emitter 优先使用 AArch64 指令可编码的立即数和 scaled/unscaled offset。偏移不合法时才用 scratch register 计算完整地址。这样使常量 GEP folding 真正减少指令，而不是把 offset 再物化回来。

### 9.2 相邻访存合并为 `ldp/stp`

发射时检查相邻、同类型、同 base、连续 offset 的两个 load 或两个 store。寄存器和地址均满足编码限制时输出 `ldp/stp`。callee-saved 保存恢复也成对使用 `stp/ldp`。

该合并减少指令数和地址生成开销，并适合 A53 的 load/store pipeline。潜在别名顺序在更早调度阶段已被保守保持。

### 9.3 常数有符号除法

`x / constant` 不直接使用高延迟 `sdiv`：

- `±1` 使用 move/neg；
- 2 的幂使用带符号修正的 shift；
- 其他常数使用 signed magic multiplier、`smull`/高半结果、修正和算术右移。

`x % constant` 先求优化后的 quotient，再用 `msub` 计算 `x-q*d`。运行期除数仍使用 `sdiv`，余数使用 `sdiv+msub`。

这不是“模意义逆元”替代整数除法；magic-number 变换精确保留有符号截零除法语义。

### 9.4 分支 fallthrough 布局

若 branch target 正好是下一个块，则省略无条件 `b`。条件分支根据 true/false 哪一侧 fallthrough 选择正向或反向 condition，减少一条跳转。大型函数需要长条件跳转时生成安全的 inverted short branch + long `b` 序列。

### 9.5 叶函数 frame record 省略

满足条件的叶函数省略 `x29/x30` frame record 建立和恢复；只保存实际使用的 callee-saved 寄存器。空 frame 的简单叶函数因此可以接近“函数体 + ret”。

### 9.6 NEON 专用内核

三类专用节点由 emitter 展开为手写 NEON 主循环、标量 cleanup 和必要的 alias/长度 guard：

- i32 vector multiply-add；
- 双数组常量 fill；
- periodic iota fill。

实现使用 128-bit Q register、批量 load/store、`madd`/向量算术和成对 Q store。尾部元素继续用标量路径，保证任意 count 正确。

### 9.7 Linux A53 与 Apple Silicon ABI

两个目标共享优化 IR 和大部分 MachineIR，但分别处理：

- 符号命名和 Mach-O/ELF 指令格式；
- 全局地址 `@PAGE/@PAGEOFF` 与 ELF page relocation；
- variadic 参数栈布局；
- stack argument 对齐。

Apple 目标用于本机链接和功能验证；最终比赛目标仍是 Cortex-A53 Linux 手写汇编。

## 10. O1 Pass 顺序评估与理论最优排列

本节回答四个问题：当前顺序是什么、当前顺序是否合理、哪些 Pass 值得重复，以及在不考虑编译时间、只从理论优化机会出发时应如何重新排列。

### 10.1 当前真实执行顺序

#### 10.1.1 Structured MacroIR

当前 O1 的 MIR Pass 每个只由 pipeline 调用一次，固定顺序如下：

```text
 1. memoize-pure-recursion
 2. repeat-reduction
 3. bitwise-loop-idiom
 4. modular-multiply-idiom
 5. inline-tail-recursive
 6. recursive-base-inline
 7. nonzero-prop
 8. tail-recursion
 9. inline-simple
10. const-fold
11. algebraic-simplify
12. const-prop
13. cf-simplify
14. dce
15. copy-store-back
16. loop-canon
17. loop-guard-clamp
18. repeat-div-rem-pow2
19. loop-unroll
20. licm-lite
21. memory-cell-promote
22. vectorize-muladd
23. vectorize-fill
24. partial-unroll
```

显式启用 `parallel-mark` 时，它固定排在第 25 位，即整个 MIR pipeline 的最后。

注意，`inline-simple` 自己最多迭代 4 轮，因此虽然 pipeline 只调用它一次，它内部已经能处理一部分“内联后又出现新的可内联调用”的情况。

#### 10.1.2 SSA CFG

模块级顺序：

```text
hot leaf inlining
-> interprocedural purity fixed point
-> annotate pure calls
-> global scalar localization
```

随后每个函数最多运行 4 轮以下序列，若一轮没有变化则提前停止：

```text
trivial phi elimination
-> SCCP
-> algebraic simplify
-> constant-multiply strength reduction
-> remainder-test simplify
-> local CSE
-> local memory forwarding
-> single-predecessor CSE/load forwarding
-> small-diamond if-conversion
-> loop analysis + LICM
-> pointer induction strength reduction
-> scalar induction strength reduction
-> DCE
```

最后统一重建 CFG edge。

#### 10.1.3 MachineIR 与后端

当前 O1 后端顺序是：

```text
instruction selection
-> Machine CFG simplify
-> pure computation sinking
-> Machine liveness/flow + natural-loop analysis
-> loop-aware spill weights
-> high-pressure live-through splitting
-> register allocation + spill/frame layout
-> post-RA select-diamond folding
-> remove coalesced copies
-> Machine CFG simplify
-> post-RA flow/loop analysis
-> Cortex-A53 loop-block scheduling
-> assembly emission and emitter peepholes
```

### 10.2 当前顺序是否合理

结论是：**整体分层和大方向合理，但 MIR 层不是理论 fixed point，局部顺序仍有优化空间；CFG 和后端顺序相对成熟。**

当前顺序合理的部分：

- `memoize-pure-recursion`、bitwise 和 modular-multiply 等结构 idiom 在最前面。它们依赖清晰的源程序形状，过早内联、尾递归消除或 CFG 化会让模式更难识别。
- `inline-tail-recursive`、`recursive-base-inline` 位于 `tail-recursion` 前，使 base fast path 和 caller 展开有机会先发生，再把剩余 self tail-call 变成 backedge。
- `inline-simple` 位于常量和代数清理之前，内联暴露出的表达式能立即被简化。
- `loop-canon` 位于所有依赖 canonical metadata 的循环变换之前。
- `repeat-div-rem-pow2` 位于 full unroll 之前，否则它要识别的完整循环会被拆散。
- 精确 SIMD idiom 位于通用 `partial-unroll` 前，优先选择数量级更高的 NEON 变换；未向量化的除法循环才走展开 fallback。
- `parallel-mark` 位于最后，只分析最终剩余循环，不让 metadata 因后续改写失效。
- CFG 使用最多 4 轮 fixed point，能够消费 SCCP、LICM、strength reduction、CSE 和 DCE 互相创造的机会。
- pre-RA 先缩短 live range、建热度权重、再分配寄存器；post-RA 才做依赖真实物理寄存器的 copy 清理和 A53 调度，这一顺序是正确的。

当前顺序不理想或可以改进的部分：

1. **`const-prop` 后没有再次 `const-fold`。** 传播可能把 `x+3` 变成 `2+3`，但 MIR 层不会再折叠成 5。CFG SCCP 最终通常能处理，但位于 CFG 前、依赖 MIR 形状的 `cf-simplify` 和循环 Pass 可能错失机会。
2. **`const-prop` 后没有再次 `algebraic-simplify`。** 传播出来的 0/1 可能新建 `x+0`、`x*1` 或常量逻辑表达式。
3. **`cf-simplify` 和 `dce` 只运行一次且太早。** inlining、guard clamp、unroll、LICM 和 memory promotion 都可能产生新的空块、死 local 或不可达语句。
4. **`loop-unroll` 早于 `licm-lite`。** full unroll 会克隆 body；如果 body 中存在可外提 initializer，当前顺序可能把它复制 2 到 8 份，之后循环已经消失，`licm-lite` 无法补救。
5. **`licm-lite` 单次运行不一定达到传递闭包。** 若 invariant `b` 依赖另一个本轮才外提的 invariant `a`，第一轮可能只能外提 `a`，第二轮才能外提 `b`。
6. **循环改写后不重新 canonicalize。** 当前各 Pass 尽量维护 metadata，但控制流简化、外提和局部改写后重新验证 canonical 属性更稳妥，也能发现首次扫描时尚未暴露的循环。
7. **CFG 中 pointer induction 先于 scalar induction。** 四轮机制意味着第一轮新建 scalar derived induction 后，第二轮 pointer pass 仍可能利用它，所以正确性和最终机会通常不受影响；若只看单轮，先 scalar 再 pointer 更自然。

### 10.3 哪些 Pass 值得重复

不是所有 Pass 都应该重复。可分为三类。

#### A. 适合迭代到 fixed point

- `const-fold`
- `algebraic-simplify`
- `const-prop`
- `cf-simplify`
- `dce`
- `licm-lite`
- `loop-canon`，更准确地说是“重新分析并刷新 metadata”
- CFG trivial phi elimination、SCCP、代数化简、CSE、forwarding、LICM、strength reduction、DCE

这些 Pass 大多单调减少 IR，或把值移向更容易优化的形式。应设置最大轮数和 changed 检查，避免编译时间失控。

若把当前 `loop-canon` 真正改成重复分析 Pass，应在每轮开始时清除或重新验证旧 canonical metadata；仅重复调用现有“只添加标记”的实现不能自动撤销已经失效的标记。

#### B. 可以重复，但应限轮数或限预算

- `inline-simple`：已内部限制 4 轮和表达式深度；继续重复会放大代码。
- hot leaf inline：必须继续受 caller growth budget 控制。
- `memory-cell-promote`：一次只挑最有价值 cell；第二次可能提升另一个 cell，但会增加寄存器压力，应设置每循环 promotion 数量和压力预算。
- `loop-unroll`：只应在新的 constant-trip loop 被暴露时再试，且共享代码增长预算，不能每轮重置预算。
- `copy-store-back`：重复成本低，前一轮删除 restore 后可能让相邻三元组出现，但实际机会有限。
- `small-diamond if-conversion`：重复可折叠级联 diamond，但必须继续保持 body size 和副作用限制。

#### C. 通常只应运行一次

- `memoize-pure-recursion`：重复会尝试再次包装已经生成缓存的函数。
- `repeat-reduction`：属于一次性的复杂度改写。
- `bitwise-loop-idiom`、`modular-multiply-idiom`、`repeat-div-rem-pow2`：命中后源模式已消失。
- `tail-recursion`：命中后函数已经变成循环。
- `vectorize-muladd`、`vectorize-fill`：命中后变成专用节点，再运行没有意义。
- `partial-unroll`：metadata 已防止重复展开；理论上也不应再次扩大。
- `parallel-mark`：只在最终 IR 上运行一次。
- register allocation：当前后端没有 spill rewrite 后重新建图的多轮 allocator；盲目重复不会改善已固定的分配。
- post-RA scheduler：再次调度可能在相同评分下往返或破坏第一次形成的 pair 邻接，不应无条件重复。

### 10.4 理论上更优的 MIR 顺序

下面是一份允许同一 Pass 重复、但仍控制代码增长的建议顺序。它优先保留高层 idiom，随后让标量清理达到小 fixed point，再做循环优化。

```text
Phase A: 一次性高层复杂度和递归 idiom
  memoize-pure-recursion
  repeat-reduction
  bitwise-loop-idiom
  modular-multiply-idiom
  inline-tail-recursive
  recursive-base-inline
  nonzero-prop
  tail-recursion
  inline-simple                     # 内部 bounded fixed point

Phase B: 标量与控制流 fixed point，最多 3 轮
  const-fold
  algebraic-simplify
  const-prop
  const-fold
  algebraic-simplify
  cf-simplify
  dce

Phase C: 内存局部模式清理
  copy-store-back
  const-fold
  algebraic-simplify
  dce

Phase D: 循环规范化和先外提后复制
  loop-canon
  loop-guard-clamp
  licm-lite                        # 运行到 fixed point，最多 3 轮
  const-prop
  const-fold
  algebraic-simplify
  cf-simplify
  dce
  loop-canon                       # 重新分析剩余循环

Phase E: 高收益循环 idiom 与常量循环
  repeat-div-rem-pow2
  loop-unroll                      # 共享每函数 growth budget
  const-prop
  const-fold
  algebraic-simplify
  cf-simplify
  dce
  loop-canon                       # 只分析未被消去的循环

Phase F: 内存提升和 SIMD
  memory-cell-promote              # 每循环建议最多 1~2 个并做压力检查
  vectorize-muladd
  vectorize-fill
  partial-unroll                   # SIMD 未命中的除法循环 fallback

Phase G: 最终清理和分析
  const-fold
  algebraic-simplify
  cf-simplify
  dce
  loop-canon                       # 刷新最终循环 metadata
  parallel-mark                    # 仅显式启用时
```

不存在脱离目标程序分布、编译时间和代码尺寸约束的绝对最优顺序；这里的“理论上更优”指更接近局部 fixed point、较少漏掉可组合机会。与当前顺序相比，最重要的变化不是“多跑所有 Pass”，而是：

- 传播后立即折叠；
- 控制流变化后立即 DCE；
- LICM 在 full unroll 前；
- 每个大型循环改写阶段后重新清理和 canonicalize；
- 具有代码膨胀风险的 inline/unroll/promotion 继续共享全局预算。

### 10.5 理论上更优的 CFG 顺序

当前四轮 CFG pipeline 已接近建议方案。若允许调整，推荐每轮使用：

```text
trivial phi elimination
-> SCCP
-> algebraic simplify
-> remainder-test simplify
-> constant strength reduction
-> local CSE
-> local memory forwarding
-> single-predecessor forwarding/CSE
-> loop analysis + LICM
-> scalar induction strength reduction
-> pointer induction strength reduction
-> small-diamond if-conversion
-> trivial phi elimination
-> SCCP
-> DCE
```

理由：

- remainder simplification 放在通用 strength reduction 前后都可，先做可避免某些 `%` 被过早拆成不利模式；
- scalar induction 先产生便宜的递推量，pointer induction 再决定是否建立地址 phi；
- if-conversion 靠后，先让 CSE/LICM 缩小两侧 body，更容易满足“小 diamond”限制；
- 每轮尾部再做一次 phi/SCCP/DCE，立即清掉本轮新产生的死值和常量 edge。

模块级的 `hot leaf inline -> purity -> global scalar localization` 顺序应保留。若先 localize 再 inline，callee 全局状态会被复制回 caller 后重新落入内存，降低局部化效果。

### 10.6 MachineIR 和后端是否需要重复

推荐保持当前大顺序，只做两点理论增强：

1. pre-RA `CFG simplify -> sinking -> liveness/loop weights -> splitting` 后重新计算一次 liveness，再进入 RA。当前 RA 自己会重建 allocation graph，因此事实上已经获得更新后的活跃性；文档层面无需额外 Pass。
2. post-RA `select folding -> copy removal -> CFG simplify` 后再分析并调度是正确的。调度结束后只运行非重排型 emitter peephole，例如 `ldp/stp` 合并和 fallthrough 省略；不要再次做可能改变顺序的 scheduler。

理论“最优”并不意味着应立即替换生产顺序。重复 MIR 清理通常增加编译时间但风险较小；移动 LICM/unroll、改变 pointer/scalar induction 次序、允许多个 memory-cell promotion 则可能改变寄存器压力和 A53 代码形态，仍应经过完整正确性、消融和远程 A53 验证。

## 11. Pass 协同关系

主要依赖链如下：

```text
const/nonzero propagation
  -> control-flow simplify
  -> loop canonicalization
  -> guard clamp / full unroll / partial unroll / vectorization

recursive idiom recognition
  -> base inline / tail recursion elimination
  -> CFG SCCP and DCE

SSA loop analysis
  -> LICM / scalar induction / pointer induction
  -> simpler address aliases in instruction selection
  -> indexed or offset AArch64 memory operands

copy-store-back / memory-cell-promote / load forwarding
  -> fewer memory operations
  -> small diamond if-conversion
  -> compare + csel

Machine CFG simplify / computation sinking / live-range splitting
  -> lower interference
  -> fewer spills and moves
  -> larger post-RA scheduling regions
  -> A53 dual-issue-friendly order
```

因此单个 Pass 的收益不能只看它是否直接改变汇编。某些语义清理 Pass 在当前公开用例上可能生成相同汇编，但它们能为后续循环和 SSA 模式提供前置条件。

## 12. 当前没有实现或默认关闭的方向

为避免误解，以下不属于当前生产能力：

- **自动线程化：** 已取消当前优先级；`parallel-mark` 只做候选标注，不创建线程。
- **通用 OpenMP lowering：** 没有 OpenMP runtime 或 pragma lowering。
- **通用 polyhedral loop interchange/tiling/blocking：** 尚未实现，矩阵 cache blocking 仍是空白。
- **通用 MemorySSA：** 目前只有局部 forwarding、pointer-root alias 和单 cell promotion。
- **通用 SLP/loop vectorizer：** 只有三个精确匹配的 NEON idiom。
- **通用 aggressive inlining：** MIR 和 CFG 都使用严格大小、参数和副作用限制。
- **跨基本块任意指令调度：** A53 调度严格限制在块内。
- **基于 Apple Silicon 时间调参 A53 scheduler：** 明确不这样做。
- **读取固定测试输入做编译期答案特化：** 不实现；memoization 是对任意运行期输入成立的程序变换。

历史实验中被拒绝或暂不采用的实现包括：

- 无压力约束的通用 pointer induction；曾扩大 live range 和 callee-saved 集合；
- 带逐次 guard 的 split reduction accumulator；代码膨胀和分支成本高；
- 旧后端上的某些展开因负优化被关闭，factor-4 division unroll 是在新后端复测后才恢复；
- pointer-parameter hot leaf inline；对 transpose 产生明显回归；
- 线程化；当前收益/复杂度比不如继续改进单线程后端。

## 13. 测试、消融与性能判定

标准全量回归：

```sh
scripts/run_full_tests.sh
```

- `functional` 与 `h_functional`：`-O0`，4 线程并发执行；
- `performance`：`-O1`，单线程执行，每例 30 秒上限；
- 每次全量测试生成 CSV 性能报告；
- Apple Silicon 计时用于发现明显负优化，不作为 A53 pipeline 精确模型；
- Cortex-A53 专用调度通过结构检查、指令数/spill/move 不增加约束和远程成绩验证。

MIR 消融脚本：

```sh
scripts/ablate_mir_passes.sh
scripts/analyze_mir_ablation.sh
```

消融中 `geometric_pass_benefit > 1` 表示关闭该 Pass 后更慢，即该 Pass 总体有益。对于很短用例，应优先使用多次运行的 minimum 并设置最小基线时间阈值，避免启动开销、计时量化和热降频把噪声误判为优化效果。

当前最近一次完整正确性结果：

- O0 functional + h_functional：140/140；
- O1 performance：60/60；
- 手写 Apple AArch64 输出与样例匹配；
- 关键 Cortex-A53 汇编通过 AArch64 assembler 检查。

## 14. 快速索引

| 层 | 优化或性能设计 | O0 | O1 |
|---|---|---:|---:|
| Semantic | const expression/global initializer evaluation | 是 | 是 |
| MIR | 24 个生产 Pass | 否 | 是 |
| MIR | `parallel-mark` | 否 | 默认否，可显式开启 |
| CFG lowering | scalar direct SSA / sealed blocks | 是 | 是 |
| CFG | hot inline、SCCP、CSE、LICM、induction 等 | 否 | 是 |
| ISel | address folding、branch/select/madd fusion | 是 | 是 |
| Machine pre-RA | CFG simplify、sinking、loop weights、range split | 否 | 是 |
| RA | liveness、graph coloring、coalescing、spill | 是 | 是 |
| Machine post-RA | copy/diamond cleanup、A53 loop scheduling | 否 | 是 |
| Emitter | offset addressing、pair memory、constant division、fallthrough | 是 | 是 |
| Emitter | NEON custom kernels | 仅当 IR 中已有节点 | 是，MIR Pass 可生成节点 |

本文档对应源码版本：`d4d2c3f` 及其后的文档补充提交。
