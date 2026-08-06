# MacroIR 之后的优化与 AArch64 后端实现

本文只说明 MacroIR **之后**的编译阶段。MacroIR pass 的完整说明见
[`optimization_reference.md`](optimization_reference.md)、
[`macroir_o1_passes_since_7350954.md`](macroir_o1_passes_since_7350954.md) 和
[`macroir_passes_since_bb9c8cc.md`](macroir_passes_since_bb9c8cc.md)。

本文描述当前 `main` 的真实实现。O0 仍要完成 CFG 构造、指令选择、phi 消除、寄存器
分配和汇编发射；O1 在这些必需阶段之间增加 CFG、MachineIR 和 A53 调度优化。
本文已复核 `1cd62b690b61f4b6b8e91ece9f39355d2d751d17..75a2eb1` 中所有
MacroIR 之后的改动；该范围的后端决策只依赖 SSA/MachineIR、liveness、目标 ABI、证明
metadata 和统一成本模型，没有样例名、输入或固定维度触发。

## 1. 后半段总体架构

```mermaid
flowchart LR
  MIR["Structured MacroIR"] --> CFG["CFG lowering"]
  CFG --> SSA["sealed-block SSA"]
  SSA --> CFGOPT["CFG O1 fixed point"]
  CFGOPT --> ISEL["AArch64 instruction selection"]
  ISEL --> PRE["pre-RA MachineIR optimization"]
  PRE --> RA["liveness / interference / coloring / spill"]
  RA --> POST["post-RA A53 scheduling"]
  POST --> EMIT["Linux or Apple AArch64 assembly"]
```

主调度代码位于 `src/main.cpp`：

1. `lowerStructuredMirToCfg()` 将结构化控制流变成基本块并直接构建 SSA。
2. `CfgOptimizationPipeline::run()` 在 O1 下优化 SSA CFG。
3. `verifyCfg()` 在进入后端前检查边、终结指令和 phi 完整性。
4. `selectAArch64Instructions()` 生成仍使用虚拟寄存器的 MachineIR。
5. `optimizeAArch64Machine()` 在寄存器分配前调整循环代码和 live range。
6. `allocateAArch64Registers()` 做 liveness、图着色、合并和 spill。
7. `scheduleAArch64Machine()` 在物理寄存器确定后针对 Cortex-A53 调度。
8. `writeAArch64Assembly()` 发射 Linux Cortex-A53 或 Apple Silicon 汇编。

## 2. CFG 构造与 SSA

### 2.1 结构化控制流降级

实现位于 `src/cfg/cfg_lowering_*.cpp`。`if`、`while`、短路逻辑和条件表达式分别建立
基本块、分支和合流边；`break`、`continue` 使用循环上下文定位目标块。数组地址保留对象
类型、维度和 GEP 下标，供后续地址选择使用。

局部标量不先落到栈上再做 mem2reg。`FunctionLowerer::readVariable()` 和
`writeVariable()` 直接维护“变量在基本块出口处的 SSA 值”：

- 未封口的块首次读取变量时，`addPhi(..., incomplete=true)` 建立不完整 phi。
- `sealBlock()` 在所有前驱已知后补齐 incoming。
- 单前驱块直接沿前驱读取，不制造多余 phi。
- 多前驱块递归读取每条入边，并在当前块建立 phi。

这种 sealed-block SSA 算法在构造期完成标量 SSA 化，不需要额外支配边界 mem2reg pass。
逻辑 `&&`/`||` 和条件表达式也显式建立值 phi，保留短路语义。

### 2.2 CFG 校验

`src/cfg/cfg_format.cpp` 的 `verifyCfg()` 检查：

- 所有基本块已经 seal；
- predecessor/successor 双向一致；
- 每个块有合法终结指令；
- phi 的 incoming 数等于前驱数，并且每条前驱恰好出现一次；
- SSA 定义和使用的类型一致。

该校验在 CFG lowering 后和 O1 CFG pass 后执行，使错误变换不会静默流入汇编。

## 3. SSA CFG O1 管线

入口是 `src/cfg/cfg_optimizations.cpp` 的 `CfgOptimizationPipeline::run()`。O0 立即返回；
O1 按以下顺序运行。

### 3.1 模块级常量与内联

#### `propagateConstantScalarGlobals`

实现：`src/cfg/cfg_opt_globals.cpp`。

识别只初始化一次、没有可变写入的标量全局，将 load 替换为常量。未知调用或可观察写入
会阻止传播。这样可以让 SCCP 看到跨函数的常量条件。

#### `runHotLeafInlining`

实现：`src/cfg/cfg_opt_inline.cpp`。

识别小型叶函数和热循环调用点，克隆 callee 基本块、重命名 SSA 值，并用 continuation
phi 合并多个返回。成本模型限制代码膨胀；递归、过大函数和不满足调用约束的函数拒绝。

#### `runHotConstantArgumentInlining`

同一实现文件。它针对带常量实参的热调用点内联，使分支和循环边界在调用点成为常量。
第一次早于标量清理运行；清理后再运行一次，以消费新暴露的机会。

### 3.2 早期标量 fixed point

`runEarlyScalarCleanup()` 最多运行三轮：

1. `eliminateTrivialPhis`
2. `runSccp`
3. `runIntegerRangePropagation`
4. `runAlgebraicSimplify`
5. `runStrengthReduction`
6. `runRemainderTestSimplify`
7. `runLocalCse`
8. `runLocalMemoryForwarding`
9. `runSinglePredecessorCse`
10. `runSmallDiamondIfConversion`
11. `runDce`

每轮只有发生改变才继续，避免固定次数造成不必要编译开销。

#### SCCP

实现：`src/cfg/cfg_opt_sccp.cpp`。

每个 SSA 值使用 `unknown -> constant -> overdefined` lattice。算法同时传播值状态和可达
边：常量条件只标记实际分支可达，phi 只合并可达 incoming。收敛后替换常量、删除不可达
块，再修复 CFG 和 phi。

例如：

```text
%x = phi [4, left], [4, right]
%c = icmp eq %x, 4
br %c, yes, no
```

会得到 `%x = 4`，只保留 `yes` 边。

#### SSA 整数区间传播

实现：`src/cfg/cfg_opt_range.cpp`，格运算复用 `src/common/integer_range.*`。

分析为每个 SSA 值传播 i1/i32/i64 的 `Empty / Bounded / Top`，与 MacroIR 共用同一组格运算，
避免两层对有符号溢出、除余和位运算采用不同语义。常量、算术、比较、cast 和 phi 都有转移
函数；phi/backedge 从 `Empty` 求最小 fixed point，并在增长时 widening。当前消费者只执行局部
等价改写：删除已证明 dividend 落在余数域内的 `srem`，把非负 2 次幂 `srem` 改为掩码，
把小于正除数的非负 `sdiv` 改为零，并删除覆盖完整已知范围的掩码。

本分析不根据普通区间结果删除 CFG 分支，也不把任意“推得常量”的 SSA 指令统一替换；控制
流可达性和 phi incoming 的常量化仍由 SCCP 完成。这样避免把循环迭代入口事实误当成退出边
永不可达，同时保留数值约简收益。

#### 代数化简、强度削减与余数测试

实现主要位于 `src/cfg/cfg_opt_scalar.cpp`。

- 消除 `x + 0`、`x * 1`、双重转换等恒等式。
- 将常量 2 的幂乘除转换为移位，但有符号除法保留向零截断修正。
- 将可证明等价的余数零测试改为掩码或更便宜的比较。
- 不利用有符号溢出未定义行为；SysY `i32` 路径按项目既定 wrapping 语义处理。

#### CSE 与内存转发

实现：`src/cfg/cfg_opt_memory.cpp` 及相关 common/graph 文件。

- `runLocalCse` 在同一块内合并相同纯表达式。
- `runSinglePredecessorCse` 沿唯一前驱转发表达式，不跨不安全控制流合流。
- `runLocalMemoryForwarding` 按根对象和地址关系做 store-to-load forwarding；未知别名 store、
  调用和内存屏障清空事实。
- DCE 删除无使用的纯 SSA 定义，不删除 store、未知 call 或其他可观察操作。

#### 小菱形 if-conversion

`runSmallDiamondIfConversion()` 将满足严格条件的短分支合流改成 `select`。两个分支必须
无副作用，合流值由 phi 表示。后端可把整数选择降为 `csel`，减少 A53 分支代价。

### 3.3 纯函数分析与全局标量本地化

CFG 管线通过调用图 fixed point 标记纯函数：函数不能写内存；load 只能读取 const 全局；
所有 callee 也必须已证明纯。未知外部函数默认不纯。

`runGlobalScalarLocalization()` 位于 `src/cfg/cfg_opt_globals.cpp`。对调用自由或已证明安全的
函数，把频繁访问的标量全局提升为 SSA 局部值，在必要出口写回。它使用支配边界插入 phi，
并在可能观察全局状态的调用前保持保守。

### 3.4 循环 fixed point

每个函数最多运行四轮标量清理，并在中间加入：

- `analyzeLoopsAndLicm`
- `runPointerInductionStrengthReduction`
- `runInductionStrengthReduction`

#### 自然循环与 LICM

实现：`src/cfg/cfg_opt_loop_analysis.cpp`。

通过支配关系识别回边和自然循环，找出 header、preheader、latch、归纳 phi 和循环块集合。
LICM 只外提纯且操作数在循环外定义的指令；load 必须证明不受循环 store/call 影响。

#### 标量归纳变量强度削减

实现：`src/cfg/cfg_opt_loop_strength.cpp`。

若循环内反复计算 `base + i * stride`，在 preheader 计算初值，在 header 建立派生 phi，
latch 只执行 `derived += step * stride`。乘法从每次迭代移到循环初始化和加法更新。

#### 指针归纳变量强度削减

同一实现文件。规范 GEP 地址改为指针 phi：循环前形成首地址，每轮按字节 stride 递增。
这既减少乘法，也使指令选择能直接使用带偏移或 post-index 风格的访存。

#### 循环内不变量除法

代码保留了 reciprocal + exact correction 形式的有符号不变量除法变换，但当前 A53 O1
不默认启用。实测 A53 的流水化 `sdiv` 对当前循环更便宜；这是目标成本选择，不是证明失败。

## 4. AArch64 指令选择与 phi 消除

实现位于 `src/machine/instruction_selector_*.cpp`。

### 4.1 地址延迟物化

`FunctionSelector` 用 `AddressAlias {base, offset, index, shift}` 保存尚未物化的地址。
`selectGep()`：

- 把常量下标折入字节 offset；
- 单个 `i32` 动态下标且 stride 为 4 时保留为 `base + index sxtw #2`；
- 2 的幂 stride 选择 shifted add；
- 其他常量 stride 选择 multiply-add immediate MachineIR；
- 只有地址真的作为普通指针使用时才调用 `materializeAddress()`。

因此 `a[i + 3]` 通常可直接成为带基址、索引或常量偏移的 `ldr/str`，不必先生成独立指针。

### 4.2 标量组合指令

选择器按 SSA use 关系识别并生成：

- compare + branch 融合；
- 纯 `select` 到 `Select32`，最终发射 `csel`；
- `a * b + c` 到 `MulAdd32`；
- `c - a * b` 到 `MulSub32`；
- 立即数、移位操作数和寄存器偏移访存。

匹配依据 opcode 和 def-use，不依据源表达式文本。

### 4.3 小数组清零

CFG `memset` 若目标是已知栈对象、大小不超过 128 字节且按 4 字节对齐，选择器避免函数
调用：小于 64 字节展开为 `str`，64--128 字节使用 `ZeroMemoryRange`。其他情况保留
`memset` 调用，避免大范围代码膨胀。

### 4.4 phi 消除

`src/machine/instruction_selector_phi.cpp` 为每条进入 phi 块的边创建 edge block，并将同一
边上的 phi incoming 作为**并行复制**求解：

- 先发射目标不再被其他 copy 读取的无环复制；
- 遇到 `a <- b, b <- a` 一类环时建立临时虚拟寄存器断环；
- 恒等 copy 直接删除。

所以 SSA phi 不会进入最终 MachineIR，但交换语义不会被顺序 copy 破坏。

### 4.5 向量和并行 pseudo-op

MacroIR 已证明的 vector/parallel 节点在 CFG 中保留专用 opcode，指令选择映射为
`VectorDotI32`、`VectorCopyI32`、`VectorStencil2DI32`、`ParallelFor` 等 MachineIR
pseudo-op。指令选择不重新猜测数组算法；证明 metadata 和运行时 guard 一并传给 emitter。

并行模加归约在 CFG lowering 时区分两种证明契约。若 MacroIR 已证明每个 partial 都在
`[0,M)`，两个 partial 的和只可能落在 `[0,2M)`，则生成 `add + compare + select(sub)`；
signed 或范围未知的归约继续生成 `srem`。该选择来自 reduction metadata 和正模范围，不按
调用者或常量值的身份特判。

### 4.6 分段仿射 floor-sum lowering

`piecewise-affine-floor-sum` 产生的 `ArithmeticRecurrence` 不直接进入 MachineIR，也不调用
运行库。MIR 用 `[lower, upper, slope, intercept]` 编码任意数量的 `AffineSegment`；
`cfg_lowering_affine_floor_sum.cpp` 先把等差迭代域与每段求交，再展开为普通内部 `i64` SSA
CFG。signed-mod 形式二分寻找 wrapping/商/符号分界，以 Euclidean floor-sum 计算每段总和，
再用 `srem` 按原段顺序组合 C signed remainder；普通 `affine-floor-sum` 直接计算
`sum floor((a*i+b)/m)`。无符号 floor-sum 的迭代次数是参数位数级，不随源循环 trip count 线性
增长。

lowering 还会从 segment 描述本身识别两段 `max(i,C-i)`：下降段为 `C-i`、上升段为 `i`，
交点由两段边界证明。该常见 piecewise 形态复用原有紧凑 CFG，避免通用逐段求交增加寄存器压力；
资格判断只读取已经证明的 slope/intercept/domain，不回看源码结构。一般 segment 仍走统一路径。

MacroIR 入口已经生成完整运行时守卫和原循环 fallback，因此 CFG 只负责实现证书指定的
精确状态转移。`cfg_format.cpp` 的 `zext` 输出同时改为读取真实源/目标类型，使 `i1 -> i64`
和既有 `i1 -> i32` 都生成合法 LLVM IR；这是一项通用类型修复，不改变优化资格。

## 5. 寄存器分配前的 MachineIR 优化

入口为 `src/machine/machine_optimizations.cpp::optimizeAArch64Machine()`。

### 5.1 CFG 简化与纯计算下沉

`simplifyMachineControlFlow()` 穿透空跳转块、合并可安全合并的块并更新 successor。
`sinkPureComputations()` 在块内把昂贵纯计算推近其首次使用，缩短 live range；它不跨块、
不跨副作用或内存屏障。

### 5.2 flow、liveness 与自然循环

`analyzeFlow()` 计算前驱、支配、块级 live-in/live-out；`findNaturalLoops()` 从回边构造循环。
这些结果服务于调度、spill 权重和 live-range splitting，而不是只按线性指令位置估算。

### 5.3 常量除法展开

`expandLoopConstantDivision()` 位于 `src/machine/machine_opt_division.cpp`。它只在循环成本
模型认为值得时，把常数有符号除法/取模展开为移位或 magic multiplier 序列，并保留负数
向零截断和余数符号。展开改变 def-use 后会重新计算 flow 和循环。

### 5.4 虚拟寄存器调度

`scheduleVirtualLoopBlocks()` 只处理无调用叶函数中 20--512 条、包含多个慢整数操作且没有
内存访问的循环块。它建立虚拟 def-use DAG，按 critical path 调度，并用
`acceptableVirtualPressure()` 模拟新顺序的峰值 GPR/FPR 活跃数。预计压力超过 20 个 GPR
或 14 个 FPR 时放弃变换，避免“隐藏延迟却制造 spill”。

### 5.5 循环 spill 权重与 live-range splitting

`applyLoopAwareWeights()` 根据循环嵌套和使用频率提高热值 spill cost。
`splitHighPressureLiveThroughValues()` 找到跨高压循环但在循环内不需要原始定义的长 live
range，在受支配出口建立新虚拟值并改写后续使用。该操作缩短循环内活跃区间，不增加语义
计算；无法证明支配关系时不拆分。

## 6. Liveness、图着色、合并与 spill

实现：`src/machine/register_allocation.cpp`。

### 6.1 数据流 liveness

分配器先为每块建立 `use/def`，然后逆序迭代：

```text
liveOut[B] = union(liveIn[S]) for S in successors(B)
liveIn[B]  = use[B] union (liveOut[B] - def[B])
```

收敛后逆序扫描每条指令，定义与当时所有同 register bank 的 live 值产生 interference。
因此分配明确考虑 CFG liveness，而不是把函数中出现过的所有虚拟寄存器互相冲突。

### 6.2 copy preference 与着色

`Copy` 的源和目标建立 preference 边；构造 interference 时排除安全的 copy source。着色
先简化低度节点，压力过高时按 `spillWeight / degree` 选择候选。弹栈着色时优先使用已分配
preference partner 的物理寄存器，实现保守 copy coalescing。

整数和浮点使用独立 register bank。分配器比较两种策略：

- 保守的 callee-saved 集合；
- 叶函数或适合混合分配时扩大的 caller-saved 集合。

它比较 spill 数、加权 spill cost、需要保存的寄存器和可消除 copy，选择更低成本方案；
跨 call 活跃值不会错误分到被调用者可破坏的寄存器。

当前分配图还记录 AArch64 ABI 颜色偏好：入口参数偏好其 `x0..x7`/`v0..v7` 来向，调用
实参偏好对应传参颜色，返回值偏好颜色 0。偏好只在候选颜色不与任何 live 值干涉且符合
live-across-call 限制时采用；同一值收到冲突 ABI 偏好时取消偏好。分配器比较 caller-saved
和 callee-saved 方案时，把无法合并的 ABI move 数作为 spill 成本相同后的次级指标，因此
不会为了少一条 move 制造额外 spill。

### 6.3 spill 与栈帧

未着色值获得按类型大小和对齐分配的 spill slot。stack object、spill slot、callee-saved
保存区和 frame record 共同布局，最终 frame size 对齐到 AArch64 ABI 的 16 字节边界。
emitter 在读 spilled operand 时装入 scratch，定义后写回；包含 spilled operand 的指令被
post-RA scheduler 视为 barrier，防止隐藏的装卸被错误重排。

### 6.4 调用实参的并行复制

调用点不能把 `x0 <- x1, x1 <- x0` 顺序发射成两条普通 move。emitter 先收集所有寄存器
实参复制，删除源目标相同项，再发射其目标不再被其他复制读取的无环项；遇到置换环时选取
未参与复制的 ABI scratch 保存一个源并断环。栈实参在寄存器复制前保存需要的源值，避免
后续 move 覆盖。该算法只实现 ABI 并行复制语义，与函数身份无关。

## 7. Cortex-A53 post-RA 调度

入口：`scheduleAArch64Machine()`；核心：`src/machine/machine_opt_scheduler.cpp`。

### 7.1 调度前清理

1. `foldPostAllocationSelectDiamonds()` 把满足条件的分支菱形折为 select。
2. `retargetPostAllocationCopyDefinitions()` 将定义直接写入 copy 目标物理寄存器。
3. `removeCoalescedCopies()` 删除源目标已同寄存器的 copy。
4. 再次简化机器 CFG。

### 7.2 依赖图正确性

每个循环块按最多 16 条指令分窗。边只从原序列前方向后方建立，因此天然是 DAG。依赖包括：

- RAW：前指令定义与后指令使用同一物理寄存器；
- WAR：后指令定义与前指令使用冲突；
- WAW：两定义落在同一物理寄存器；
- 可能别名的内存顺序：两内存操作中至少一个是 store；
- call、branch、flags、atomic、栈修改等 `isMemoryBarrier()` 覆盖的屏障；
- 带 spill operand 的指令。

无定义指令的 `definition == -1` 在冲突函数入口显式返回 false，绝不会索引
`allocation[-1]`。flags、调用破坏和多寄存器特殊指令由 opcode barrier/专用发射契约处理。

### 7.3 A53 优先级

Cortex-A53 是双发射、顺序执行核心。scheduler 使用词典式优先级，而不是容易互相压倒的
魔法加权总分：

1. 最小预计 stall penalty；
2. 最大 critical path；
3. 更好的 issue-class 互补；
4. 更小原顺序位移；
5. 可供后续 `ldp/stp` 合并的相邻访存；
6. 原始索引。

若上一条是 load，下一条优先选择与它独立的非 load filler。load-use 间隔用指令距离作为
保守周期代理；注释明确它不是精确双发射周期模型。两个相邻 load 只有不能形成 pair 时才
轻微降级，避免破坏 `ldp` 机会。

调度后再次重定向定义并删除 copy，因为新顺序可能暴露额外合并。

## 8. AArch64 汇编发射

实现位于 `src/backend/aarch64/`。

### 8.1 标量指令与常量

`aarch64_emit_scalar.cpp` 和 `aarch64_emit_instruction.cpp`：

- 选择 AArch64 可编码立即数、shifted operand 和 `add/sub` 形式；
- 用 `madd/msub` 落实乘加/乘减；
- 用 `csel` 落实纯整数 select；
- 常数整除使用 2 的幂修正或 magic-number 高半乘法；
- 余数使用 `x - quotient * divisor` 的 `msub`；
- `cttz32` 使用 `rbit` + `clz`，输入为零时也得到 AArch64 定义的 32。

`emitLoadInteger()` 用最少的 `movz/movn/movk` 组合装载 32/64 位常量。

### 8.2 地址、访存和 pair

`aarch64_emit_address.cpp` 优先选择 scaled/unscaled offset、寄存器索引或基址形式。相邻且
地址、类型、对齐、寄存器均合法的 load/store 由 `emitLoadStorePair()` 合并成 `ldp/stp`。
该合并减少动态指令数，也利用 A53 连续访存；不满足编码范围或存在危险寄存器重叠时回退。

### 8.3 栈帧与 ABI

`aarch64_emit_control.cpp` 根据实际使用集合保存 callee-saved 寄存器。叶函数且无需 frame
record 时省略 `x29/x30` 框架；大 frame 使用分段 stack adjust。Linux 与 Apple 目标共享
MachineIR，只在符号命名、段声明和 ABI 细节处分流。

### 8.4 NEON kernel

专用 emitter 文件落实 MacroIR 已证明的常见数值范式：

- `aarch64_emit_vector_muladd.cpp`：整数 mul-add、dot、conditional dot；
- `aarch64_emit_vector_elementwise.cpp`：fill、AXPY、affine；
- `aarch64_emit_vector_dot.cpp`：A53 行 dot 和 register block；
- `aarch64_emit_vector_stencil.cpp`：二维 stencil；
- `aarch64_emit_vector_map_reduce.cpp`：纯 map + 宽归约；
- `aarch64_emit_vector_row_block.cpp`：分区行块更新；
- `aarch64_emit_vector_misc.cpp`：copy、iota、浮点 div-add、ctz。

内核通常包含：短长度 scalar fallback、对齐/别名 runtime guard、16 或 32 字节展开主循环、
NEON reduction 和标量 tail。`ldp/stp qN, qM` 用于连续双向量访存。proof 不满足时，
MacroIR 根本不会产生该 pseudo-op；运行时 guard 失败则执行等价 scalar path。

整数向量运算保持 32 位 wrapping；浮点归约只有在允许改变结合顺序的 pass 契约下进入
对应 kernel。

`aarch64_emit_vector_map_reduce.cpp` 对同一条已证明纯 map 表达式建立两套向量寄存器映射，
每轮交错处理两个四元素向量并分别累加到宽 `i64` lane。生成前比较两套表达式指令序列的
结构长度，寄存器预算不足或表达式不支持时拒绝 pseudo-op；奇数向量和标量尾部走单实例
路径。双流展开打断 A53 的 map/reduction 依赖链，不改变元素集合或整数回绕规则。

### 8.5 pthread 并行运行时

`ParallelFor` 由 `aarch64_emit_call.cpp` 生成上下文、顺序 fallback、dispatch 和 reduction
合并代码。Linux 目标链接项目的 pthread runtime：

- 持久 worker 避免每个循环反复创建线程；
- 主线程参与静态分块；
- 默认可使用四路 worker 配置；
- 小 trip count 或 dispatch 不可用时顺序执行；
- reduction 按 MacroIR 记录的结合方式合并；
- acquire/release 原子操作用于任务发布和完成同步。

barrier lowering 保留两种通用 primitive。默认 barrier 只执行 AArch64 `yield` hint 和
acquire load，适合参与线程都有独立核心的短 frontier；带
`parallel_barrier_wait=cooperative` 契约的高频 wavefront 先做 64 次短自旋，仍未完成时
调用 libc `sched_yield`，避免可运行线程数少于参与者时纯自旋者饿死尚未到达 barrier 的
线程。该选择来自 MacroIR transform 类型和同步频率，不读取函数名、输入或数组尺寸。

并行资格已经在 MacroIR 的 affine dependence、private scalar、alias 和 reduction proof 中
确定。后端只消费契约，不依据函数名或数组尺寸猜测并行性。

对非负模加 reduction，线程局部结果和合并前累计值均由上游证明落在 `[0,M)`；因此每次
合并使用一次条件减法。signed remainder 契约仍保留 `sdiv/msub`，不会把可能为负的 C `%`
错误规范成非负模。affine state cache 使用的普通对齐 i32 load/store 也只来自经过结构验证、
单槽完整且同 state 幂等的 compiler-private cache；pthread 任务发布/完成本身仍使用
acquire/release 原子同步。

## 9. 内部 i64 的贯通

MacroIR、CFG、MachineIR、寄存器分配和 AArch64 emitter 支持内部 `i64` 标量，用于精确
宽归约、乘法中间值、地址和并行有序合并。它不会改变当前 SysY 源语言：parser 和语义层
仍不接受 `long`。未来若扩展语言，只需在前端建立公开类型规则；当前后端能力可以复用。

## 10. 正确性边界与维护准则

1. CFG pass 只能依赖 SSA、CFG、类型、效果和别名事实，不能读取样例身份。
2. signed `/` 和 `%` 必须保留向零截断、余数与被除数同号的语义。
3. load/store 重排必须有对象/地址证明；未知调用和未知别名写入是屏障。
4. post-RA 调度必须追踪物理寄存器 RAW/WAR/WAW、flags、调用和 spill 隐式访存。
5. 向量、矩阵和并行 kernel 可以针对常见计算范式，但入口必须来自 IR proof 和成本模型。
6. A53 特化若只影响性能，Apple 本机难以证明收益时至少要通过全量正确性和汇编审查。
7. 新增后端变换应同时提供 scalar fallback，并在 `verifyCfg` 或 MachineIR 契约处尽早失败。

## 11. 主要源码索引

| 层级 | 入口 | 关键文件 |
| --- | --- | --- |
| CFG lowering/SSA | `lowerStructuredMirToCfg` | `src/cfg/cfg_lowering_*.cpp` |
| CFG 校验 | `verifyCfg` | `src/cfg/cfg_format.cpp` |
| CFG O1 | `CfgOptimizationPipeline::run` | `src/cfg/cfg_opt_*.cpp` |
| 指令选择 | `selectAArch64Instructions` | `src/machine/instruction_selector_*.cpp` |
| pre-RA | `optimizeAArch64Machine` | `src/machine/machine_opt_*.cpp` |
| 寄存器分配 | `allocateAArch64Registers` | `src/machine/register_allocation.cpp` |
| post-RA | `scheduleAArch64Machine` | `src/machine/machine_opt_scheduler.cpp` |
| 汇编发射 | `writeAArch64Assembly` | `src/backend/aarch64/*.cpp` |

## 12. `1cd62b6` 后的后端增量审计

| 提交 | 层级 | 改动与通用触发依据 | 结论 |
| --- | --- | --- | --- |
| `0b91e92` | AArch64 emitter | 纯 map DAG 的双流 NEON 展开；寄存器预算和统一 tail | 通过 |
| `22563bf` | RA / emitter | ABI 颜色偏好、move 成本比较和调用实参并行复制 | 通过 |
| `3b3d690` | CFG / emitter | `[0,M)` 证明下的单次条件减法；signed 情况保留余数路径 | 通过 |
| `a7f845c`, `7487323`, `75a2eb1` | parallel lowering | 只消费 MacroIR dependence/barrier 契约，线程数和 tile 为统一成本常量 | 通过 |

其余范围提交只改 MacroIR、测试或文档，没有新增 post-MacroIR 决策。源码扫描确认该范围后端
只比较语言/目标 ABI 名称（例如 Apple `putf` 可变参数规则）和 compiler 自身 opcode；没有
性能样例名称、路径、运行输入、历史成绩或固定测试尺寸。构建后由 `verifyCfg()`、MachineIR
契约检查、O0 functional 与 O1 performance 回归共同验证代码生成。
