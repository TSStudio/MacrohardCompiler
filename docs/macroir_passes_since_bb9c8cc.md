# `bb9c8cc` 之后的 MacroIR Pass 与既有 Pass 演进

本文以提交 `bb9c8cc594a0162966b4db3a78467796de1871a6` 为基线，说明此后新增的
MacroIR pass，以及基线时已经存在、但后来发生了实质修改的 pass。它是
[`macroir_o1_passes_since_7350954.md`](macroir_o1_passes_since_7350954.md) 的续篇。

本文描述当前 `main` 的真实实现，而不是某次历史实验。判断 pass 是否默认启用，以
`src/mir/mir_pass_registry.cpp` 的 `optimizedPassSchedule()` 和 `presetPasses()` 为准。
本文已增量审计 `1cd62b690b61f4b6b8e91ece9f39355d2d751d17..75a2eb1`：该范围内
所有优化均只读取 IR、证明 metadata、目标 ABI 和统一成本常量，不读取样例名、源码路径、
测试输入、历史成绩或固定矩阵尺寸。

## 1. 当前增量概览

### 1.1 新增 pass

| Pass | O1 默认 | 主要能力 | 实现文件 |
| --- | --- | --- | --- |
| `affine-state-cache` | 是 | 对纯仿射状态递推做跨调用路径压缩 | `mir_pass_affine_summary.cpp` |
| `representative-aggregate-forwarding` | 是 | 将链式容器的可观察聚合量前推到代表节点 | `mir_pass_aggregate_deforest.cpp` |
| `closed-container-repartition` | 是 | 在封闭整数容器上扩大桶域并移除冲突链 | `mir_pass_hash_widen.cpp` |
| `demand-driven-affine-replay` | 是 | 只重放最终可观察下标所需的仿射更新 | `mir_pass_sparse_array_*.cpp` |
| `affine-aggregate-propagation` | 是 | 跨纯函数传播“和的仿射变化量”摘要 | `mir_pass_affine_aggregate.cpp` |
| `integer-range-prop` | 是 | 在统一整数区间格上传播 i1/i32/i64、路径和跨过程事实 | `mir_range_analysis.cpp`、`integer_range.cpp` |
| `nonnegative-range-prop` | 否，兼容别名 | 调用完整 `integer-range-prop`，兼容旧 CLI | `mir_pass_nonnegative_range.cpp` |
| `array-region-range-prop` | 是 | 从一般数组区域变换产生显式切片值域 proof | `mir_pass_recursive_modular_range.cpp` |
| `divide-conquer-modular-domain` | 否，兼容别名 | 调用 `array-region-range-prop`，兼容旧 CLI | `mir_pass_recursive_modular_range.cpp` |
| `bounded-remainder-reduce` | 是 | 消费模域 proof，将有界 signed `% M` 化为条件修正 | `mir_pass_modular_domain.cpp` |
| `recursive-modular-range` | 否，兼容别名 | 顺序执行上述 producer 和 consumer | `mir_pass_recursive_modular_range.cpp` |
| `stage-recurrence-cache` | 否 | 缓存按阶段重复使用的标量递推流 | `mir_pass_stage_recurrence_cache.cpp` |
| `partitionable-recurrence` | 否 | 标注可按乘法幺半群合并的递推 | `mir_pass_stage_recurrence_cache.cpp` |
| `lexicographic-wavefront` | 是 | 为任意秩 affine 依赖合成加权 frontier 并行调度 | `mir_pass_lexicographic_sweep.cpp`、`mir_affine_wavefront_schedule.cpp` |
| `lexicographic-sweep-forward` | 是 | 转发连续 sweep 间可复用的边界状态 | `mir_pass_lexicographic_sweep.cpp` |
| `triangular-frontier` | 否 | 将三角依赖域改写为 frontier 形式 | `mir_pass_triangular_frontier.cpp` |
| `vectorize-copy` | 是 | 向量化连续 `i32` 前向复制 | `mir_pass_vector_copy.cpp` |
| `vectorize-dot-reduction` | 是 | 向量化连续整数点积归约 | `mir_pass_vector_basic.cpp` |
| `vectorize-stencil` | 是 | 向量化带零边界的二维整数 stencil | `mir_pass_stencil.cpp` |
| `parallel-ordered-map` | 是 | 并行纯 map，随后按原顺序合并有序状态 | `mir_pass_parallel_ordered.cpp` |
| `vectorize-pure-map-reduction` | 是 | 向量化纯 map 到宽整数归约 | `mir_pass_vector_map_reduce.cpp` |
| `parallel-reduction-unroll` | 是 | 对已证明的并行归约 worker 做双路累加 | `mir_pass_parallel_worker.cpp` |
| `partitioned-row-update` | 是 | 向量化分区 worker 内的连续行更新 | `mir_pass_partitioned_row_update.cpp` |
| `localize-entry-globals` | 是 | 将单一函数私有的标量全局降为局部标量 | `mir_pass_dead_global_store.cpp` |
| `loop-invariant-cell-promote` | 是 | 将循环反复访问的同一逻辑内存单元提升为标量 | `mir_pass_memory.cpp` |
| `affine-array-contraction` | 是 | 将有限后向依赖数组收缩为环形平面和可观察快照 | `mir_pass_affine_storage*.cpp` |
| `affine-cache-fastpath` | 是 | 为已证明的 affine state cache 建立命中包装器 | `mir_pass_affine_cache_fastpath.cpp` |
| `symmetric-contraction` | 是 | 只计算可证明对称的矩阵收缩上三角并镜像写回 | `mir_pass_symmetric_contraction.cpp` |
| `interval-dp-wavefront` | 是 | 将严格子区间依赖的二维 DP 改为分块副对角线 wavefront | `mir_pass_interval_wavefront*.cpp` |
| `piecewise-affine-floor-sum` | 是 | 对等差序列上的一般分段仿射 signed-mod 归约及普通 affine floor-sum 构造精确闭式 | `mir_piecewise_affine.cpp`、`mir_pass_affine_floor_sum.cpp` |

`lexicographic-wavefront` 现已默认启用：它先分析任意秩规范仿射 sweep，并自动选择调度轴
及正整数权重。可由首两轴调度的常见情形在 `affine-array-contraction` 生成有限环形存储后
第二次运行，消费其生命周期证明并物化 tiled row wavefront；其他合法轴组合直接使用保留
完整存储的 schedule-driven wavefront。`triangular-frontier`、`stage-recurrence-cache` 和
`partitionable-recurrence` 仍保留为显式启用的实验 pass；它们的同步、缓存或组合成本没有
通过默认工作负载消融，因此不进入 O1 预设。

### 1.2 新 pass 在 O1 中的位置

当前管线不是简单地把新增 pass 放在末尾：

1. 仿射状态、代表节点聚合和封闭容器重分区在早期运行，先改变算法复杂度。
2. 标量清理和 `loop-canon` 建立规范循环与值域事实。
3. `affine-aggregate-propagation`、`vectorize-stencil` 和 LICM 消除跨函数及循环冗余。
4. `integer-range-prop`、数组区域效果和 sweep 分析建立数值或依赖证明。
5. `lexicographic-wavefront -> lexicographic-sweep-forward -> affine-array-contraction ->
   lexicographic-wavefront` 先确定依赖，再压缩存储，最后消费环形生命周期证明。
6. `interval-dp-wavefront`、对称收缩、copy、dot、AXPY 等变换消费规范循环和对象证明。
7. `piecewise-affine-floor-sum` 在 `parallel-mark` 前尝试消除可闭式计算的顺序归约；运行时
   guard 失败的原循环仍可继续接受普通并行分析。
8. `parallel-mark` 完成一般依赖证明后，有序 map、outline、归约展开和行更新才运行。
9. `affine-cache-fastpath` 最后运行，避免后续 outline 或 inline 再复制 resolver 热路径。

`fixed-point-loop-collapse` 仍在 O1 默认管线中，位置在
`loop-guard-clamp` 之后、第二轮 `loop-canon` 之前。

## 2. 共同的识别原则

这些 pass 不读取源文件路径、测试输入、函数名或变量名。匹配依据分成五类：

1. **值关系**：常量、仿射式、模域、非负区间、归纳变量。
2. **内存对象关系**：对象身份、下标仿射式、逃逸、读写集合、运行时别名守卫。
3. **控制流关系**：规范循环、支配顺序、终止 guard、递归基例。
4. **效果关系**：纯调用、未知调用屏障、可观察输出、写后是否仍被读取。
5. **代数关系**：结合律、单位元、仿射转移、可按顺序组合的状态转移。

透明 `Block` 和 `Nop` 由 `collectTransparentStatements()` 展平。向量 copy、dot、
AXPY/mul-add、循环 guard 和阶段递推不再依赖 `body->statements[0]` 之类的原始 child
位置。语义角色仍必须完整覆盖：多出一个有副作用语句就拒绝，而多出空语句不会拒绝。

## 3. 新增 pass 详解

### 3.1 `affine-state-cache`

**识别。** Pass 寻找纯递归或迭代状态转移，其中返回值可写成
`base + a * depth + b`，递归参数沿可证明终止的单调路径变化。它收集函数读写、递归调用
参数、基例和可观察返回值，不要求函数名、参数个数或固定语句数量。

**变换。** 为状态值建立 invocation-scoped 缓存。缓存条目保存与深度无关的摘要，回溯时
进行路径压缩；不同最外层调用使用不同 generation，避免跨调用复用可变环境。

```c
int walk(int x, int depth) {
  if (x <= 1) return depth;
  return walk(next(x), depth + 1);
}
```

可摘要为 `walk(x, depth) = depth + steps(x)`。如果 `next` 写全局变量、基例依赖可变
内存或递归参数不能证明下降，pass 拒绝。

### 3.2 `representative-aggregate-forwarding`

**识别。** 对不逃逸的链式或并查集式容器，证明结构修改只影响代表关系，而后续消费者
只读取每个代表的交换、结合聚合量，例如整数和。MemorySSA 风格的用途扫描保证元素值
本身不再被观察。

**变换。** 将 `value[node]` 沿代表边合并到 `aggregate[root]`，消费者直接读取代表节点
聚合，不再重复遍历成员链。

```c
parent[b] = a;
value[b] = value[b] + delta;
// 后续只输出每个根的总和
```

若后续输出 `value[b]`、遍历顺序可见、聚合操作不满足证明的代数性质，pass 拒绝。

### 3.3 `closed-container-repartition`

**识别。** 证明整数 key 的产生、插入、查询和最终消费全部位于当前模块内；key 的范围可
静态界定，容器地址不逃逸，未知调用不能访问容器，冲突链的节点身份不可观察。

**变换。** 选择覆盖证明范围的直接桶域或低冲突桶域，重写插入和查询；保留原实现作为
范围证明不足时的路径。该变换针对通用封闭整数 map/set，而不是某个 hash 函数名字。

正例是局部构建、局部查询、最终只输出查找结果的整数集合。若把桶数组传给未知函数或
输出冲突链长度，则拒绝。

### 3.4 `demand-driven-affine-replay`

**识别。** 建立数组 transfer 摘要：写下标是循环归纳变量的仿射式，写值是旧值和循环
不变量的纯仿射变换。然后从最终可观察 load 反向求其依赖闭包。

**变换。** 删除不会到达可观察下标的数组更新；对少量被观察元素，以标量形式重放必要
transfer。若需求集合增长过大，则保持原循环。

```c
for (i = 0; i < n; ++i) a[i + 1] = a[i] + c;
putint(a[n]);
```

可改为只维护当前标量。若循环中存在未知别名写、调用或输出中间数组元素，pass 拒绝。

### 3.5 `affine-aggregate-propagation`

**识别。** 对纯函数计算参数数组的聚合摘要，证明函数对“元素总和”等聚合量的影响是
仿射的，例如 `S' = S + count * c` 或 `S' = a * S + b`。摘要基于参数身份、读写效果和
表达式数据流；调用是屏障时立即失效。

**变换。** 调用者若只消费聚合值，不再物化生产者的整个临时数组，而直接组合摘要。

```c
for (i = 0; i < n; ++i) tmp[i] = src[i] + c;
for (i = 0; i < n; ++i) sum += tmp[i];
```

变成 `sum += sum(src) + n * c`。若临时数组逃逸、被非聚合消费者读取或中间有未知调用，
则拒绝。

### 3.6 `integer-range-prop`

**格与类型。** `src/common/integer_range.*` 定义 `Empty / Bounded[l,u] / Top` 三类元素，
统一支持内部 `i1/i32/i64`。转移函数覆盖加减乘、向零除法和余数、移位、位运算、比较、
交与并；若有符号中间值不能在相应位宽内证明，结果回到 `Top`，不会依赖宿主机溢出。

**结构化分析。** `src/mir/mir_range_analysis.cpp` 对 `if` 的真假路径分别收窄，对 `select`
分别求值再合流，对 `while` 计算有界 fixed point 并在增长时 widening。内部函数返回摘要从
`Empty` 开始求最小不动点，使递归基例能够逐轮扩张；未知外部调用才回到 `Top`，并杀死可变
全局的事实。调用图先汇总各调用点实参，再迭代返回值摘要。若 callee 的通用模乘证明给出
正模数 `M`，且两个实例化实参都非负，调用表达式直接得到 `[0,M-1]`。分析结果写为
`range_lower/range_upper/range_bits`，并兼容生成 `proven_nonnegative/proven_nonzero`。

**消费。** `algebraic-simplify` 每轮先建立新快照，再证明比较、`select`、冗余 `%`、小范围
除法和掩码；模乘内联、模域、并行访问和 stage recurrence 读取同一 API。查询模式会把当前
数据流结果与同一节点上仍然有效的区域 metadata 求交，因此调用摘要、循环状态和数组切片
事实可以组合，而不是互相覆盖。任何改写型 pass 之后，pass manager 清除旧区间 metadata。
循环 guard 的根比较不由区间直接替成常量：循环头事实描述“进入迭代时”的状态，不能删除
负责退出的条件；常量 `while(0)` 仍由常量折叠处理。

例如已证明 `0 <= x < 11` 时，`x % 11` 直接成为 `x`；若 `x` 可能为负，仍保留 C 的 signed
余数语义。`nonnegative-range-prop` 只是旧命令名的兼容别名，不再维护第二套推断器。

### 3.7 `array-region-range-prop` 与 `bounded-remainder-reduce`

旧的 `recursive-modular-range` 已拆成 producer/consumer；`divide-conquer-modular-domain` 和
`recursive-modular-range` 仅保留 CLI 兼容映射，O1 使用规范名 `array-region-range-prop`。

**Producer 识别。** `array-region-range-prop` 从任意函数中发现“两个连续子区域逐元素读出、
按统一正模数计算、写入覆盖区域”的 `RegionEffect`。证明只依赖根数组、仿射 offset/extent、
区域不重叠、写覆盖和调用间无 clobber；函数可以递归、迭代，或由普通 staged caller 连续
调用。调用点把 callee 的区域效果实例化到实参地址，再按相邻区域组合 proof。本 pass 不
替换 `%`，也不要求单位基例、固定调用数或函数自递归。

**Consumer 变换。** `bounded-remainder-reduce` 不检查函数是否递归，也不读取调用图；它只
消费完整 proof，用局部区间传播分别建立 signed `(-M,M)` 与 canonical `[0,M)` 路径，按
dividend 的上下界生成精确次数的条件加减。guard 不成立时保留原始 signed `%` fallback。
proof 协议显式携带布局和 guard，后续迭代 stage、入口 range guard 等 producer 可以复用同一
consumer，而不需要复制余数 lowering。

**合规性。** producer 不读取函数名、源码位置、参数个数、递归身份或固定常数；consumer
只依赖显式 proof。区域重叠、模数非正、未知写、无法建立 signed range 或未知 contract 均
拒绝。合规用例同时包含递归 producer、非递归 staged producer 和写屏障反例。

### 3.8 `stage-recurrence-cache`（显式启用）

**识别。** 规范单位步循环中恰有一个标量状态写，更新式只读取旧状态、一个循环不变量 key
和只读常量；状态在循环后不可观察。trip count 必须在运行时证明为正的二次幂并落入容量。

**变换。** 按 `(stage, key)` 缓存状态流。命中时消费者从缓存读取；未命中时先填充缓存。
非二次幂、超容量和证明失败都执行原循环。

当前实现通过唯一状态写和唯一 latch 识别，不再要求状态更新位于 raw MIR 的倒数第二项。
该 pass 因缓存成本在 A53 消融中不稳定，默认关闭。

### 3.9 `partitionable-recurrence`（显式启用）

**识别。** 在阶段递推证明之上，要求初值为乘法单位元、更新为精确宽乘模、key 非负、模数
为正且可表示为 `i32`。

**变换。** 只标注 `partition_recurrence` metadata，使后续并行器可把各分块乘积按原顺序
组合。它不直接改变程序，未进入当前默认 schedule。

### 3.10 `lexicographic-wavefront`（O1 默认）

**识别。** 对任意层数的规范完美循环巢建立完整仿射依赖向量。调度证明器枚举轴对并精确求解
正整数权重；若不存在二维投影，则构造全秩字典序支配权重。候选
`phi(x)=sum(w[d]*x[d])` 必须使所有跨任务依赖严格流向更早 frontier，同一 frontier 的不同
任务写集合互不相交。最内层 `-1` 读取仅是可选的标量 carry 优化，不是 wavefront 成立条件。

**变换。** 按合成的 `phi` 重编号，在每个 frontier 内并行，frontier 间同步。以依赖距离
`(-1,+1)` 和 `(-1,0)` 为例，证明器会选择 `phi=2*i+j`，而不是固定使用 `i+j`；四层循环也
可选择 `{0,2}` 等非相邻调度轴，其余维保持原字典序。非空域使用运行时版本守卫，原循环是
fallback。`{0,1}` 调度可在数组收缩后使用 ring/row-snapshot 快路径；其他合法调度保留完整
存储并由通用 schedule-driven 物化器生成。这个分流是存储实现能力，不是 matcher 限制。
高频 frontier 标记 cooperative wait，后端只在短暂自旋仍未完成时调用 `sched_yield`。

### 3.11 `lexicographic-sweep-forward`

**识别。** 在连续两个或多个 sweep 中，前一 sweep 生成的边界值恰好是后一 sweep 的初始
状态；下标关系为仿射、对象一致，中间没有可能改写该状态的调用或别名写。

**变换。** 将边界状态直接转发，删除重复初始化或重复读取。它不引入同步，因此保留在 O1。

### 3.12 `triangular-frontier`（显式启用）

**识别。** 展平透明块后，按角色寻找上下界初始化、三角单元更新、归约和 latch；所有语义
语句必须被角色集合消费。地址必须是二维仿射地址，前沿外的行互不冲突。

**变换。** 将上下三角两阶段计算改为逐 frontier 推进，并在 frontier 内并行独立行。
由于同步密度导致 A53 退化，当前默认关闭。

### 3.13 `vectorize-copy`

**识别。** `i=0; i<count; ++i` 的规范循环，唯一有效语句为
`dst[db+i] = src[sb+i]`，元素为 `i32`，base 对循环不变。固定小 trip count 小于阈值时拒绝。

**变换。** 生成 `VectorMulAdd(mode=copy-forward-i32)`。后端做运行时区间重叠判断：无重叠时
使用 NEON，可能前向覆盖时保留标量语义。最终显式恢复归纳变量退出值。

### 3.14 `vectorize-dot-reduction`

**识别。** 规范单位步循环中的唯一归约写为
`sum = sum +/- lhs[i] * rhs[i]`，两个地址连续，累加器和归纳变量不同，循环无额外效果。

**变换。** 生成 `VectorMulAdd(mode=dot-reduction-i32)`，后端用多 lane NEON 累加并按
`i32` wrapping 语义归并。stride 不为 1、浮点归约或存在别名写时拒绝。

### 3.15 `vectorize-stencil`

**识别。** 识别常见二维整数 stencil 范式：固定有限邻域、常数或只读 kernel、输出对象与
输入对象可证明不同、越界值为零、循环域和地址均为仿射式。它不检查函数名或固定维度。

**变换。** 版本化为 `stencil2d-zero-pad-i32` 节点。后端按 interior 和 boundary 分离，
interior 使用 NEON，边界保留精确零填充标量路径。输入输出可能别名时拒绝。

### 3.16 `parallel-ordered-map`

**识别。** 循环体可分为无副作用、互不写冲突的 per-element map，以及一个必须保持原顺序
的标量状态更新。map 读取的对象在循环中不被未知写破坏。

**变换。** worker 并行计算 map 结果到临时区，主线程按原迭代顺序合并状态，从而保持
有符号 `%`、输出或非结合状态转移的顺序语义。小规模通过阈值回退串行。

### 3.17 `vectorize-pure-map-reduction`

**识别。** 仅作用于带 `parallel_worker`、`parallel_reduction_op` 等内部证明 metadata 的
生成 worker。map 表达式必须纯，最终是可证明的整数加法或带正模的宽归约。

**变换。** 使用四 lane `i32 -> i64` 累加，尾部按原有 signed modular contract 合并。
普通源函数即使长得相似，也不会越过 `parallel-mark` 的依赖证明直接命中。

### 3.18 `parallel-reduction-unroll`

**识别。** 同样只消费 compiler 生成的 parallel worker。要求一个 `i64` 归约状态、唯一
状态写、正步长 guard、无调用和无 break/continue，并限制循环体成本。

**变换。** 建立两个独立累加 lane，主循环双路执行，尾循环处理剩余元素，最终按原顺序
合并 lane。它降低 A53 上的长依赖链，而不改变归约域。

### 3.19 `partitioned-row-update`

**识别。** 在分区 worker 内，展平透明块后按角色匹配连续 column 循环、源行 load、系数、
目标行与可选 shadow store；角色必须覆盖全部语义语句。分区和 noalias metadata 必须来自
前面的依赖证明。

**变换。** 生成 coefficient-major 连续行向量更新，NEON 同时更新主布局和转置 shadow。
任一对象别名、地址非连续或出现未消费语句都拒绝。

### 3.20 新增 pass 的具体 before/after 索引

下表补充每个新增 pass 的最小识别例和结果形态。`summary`、`vector_*`、`parallel_*`
表示 MacroIR 内部节点或 metadata，不是源语言扩展。

| Pass | 识别前 | 优化后 |
| --- | --- | --- |
| `affine-state-cache` | `return walk(next(x), depth + 1)` 被外层循环反复调用 | 缓存 `steps(x)`，调用点计算 `depth + steps(x)` |
| `representative-aggregate-forwarding` | 合并链后逐节点遍历并求根节点总和 | 合并时更新 `aggregate[root]`，消费者直接读取代表聚合 |
| `closed-container-repartition` | 封闭整数 key 经链式桶插入、查询 | 按已证明 key range 使用直接/宽桶，范围外走 fallback |
| `demand-driven-affine-replay` | 更新整个 `a[0..n]`，最终只读 `a[n]` | 标量重放到 `n` 所需的 transfer，删除不被观察的数组写 |
| `affine-aggregate-propagation` | 先生成 `tmp[i]=src[i]+c`，再完整遍历 `sum(tmp)` | 组合为 `sum(src) + n*c`，不物化 `tmp` |
| `integer-range-prop` | `% M`、比较、调用摘要和循环状态的范围互不关联 | 统一格传播 i1/i32/i64；消费者删除已证明冗余的算术，循环退出 guard 保留 |
| `array-region-range-prop` + `bounded-remainder-reduce` | 区域合并执行一般 signed `% M` | producer 建立可组合切片 proof；consumer 在 guard 成功时走条件加减，失败仍执行原版本 |
| `stage-recurrence-cache` | 每个 stage 从单位元重新生成同一状态流 | 以 `(stage,key)` 查询/填充 recurrence cache |
| `partitionable-recurrence` | `state = wide_mul_mod(state, factor, M)` 顺序执行 | 标注可分区乘法幺半群，供后续分块和有序组合 |
| `lexicographic-wavefront` | 任意秩 `cell[x...]` 依赖固定仿射邻居而串行推进 | 自动选择轴和权重并重编号为 frontier，frontier 内独立任务并行 |
| `lexicographic-sweep-forward` | sweep 结束写边界，下一 sweep 再从内存读同一边界 | 直接把前 sweep 的 SSA/标量边界转发到后一 sweep |
| `triangular-frontier` | 上/下三角域按完整行顺序推进 | 改为 frontier 序，frontier 内运行不相交的行任务 |
| `vectorize-copy` | `dst[db+i] = src[sb+i]` 标量单位步循环 | `vector_copy_i32`，重叠时执行标量 fallback |
| `vectorize-dot-reduction` | `sum += lhs[i] * rhs[i]` 标量依赖链 | `vector_dot_i32` 多 lane wrapping 累加和标量尾循环 |
| `vectorize-stencil` | 每个输出点逐邻居乘加并检查零边界 | interior NEON stencil，boundary 保留精确标量零填充 |
| `parallel-ordered-map` | `state = transition(state, pure_map(i))` 全部串行 | worker 并行产生 map 值，主线程按 `i` 顺序执行 transition |
| `vectorize-pure-map-reduction` | 已证明 worker 逐项计算纯 map 并累加 | 四 lane `i32 -> i64` map-reduce 和有序尾部合并 |
| `parallel-reduction-unroll` | worker 内单个 `i64` 累加器形成长依赖链 | 两个独立累加 lane，每轮处理两项，退出时合并 |
| `partitioned-row-update` | worker 按列标量执行 `dst[j] += c*src[j]` | 连续列 NEON row block，并同步可证明的 shadow layout |
| `localize-entry-globals` | 私有标量全局阻挡 SSA 和寄存器分配 | 在唯一 owner 入口建立局部标量，删除全局对象 |
| `loop-invariant-cell-promote` | 循环每轮 load/store 同一逻辑数组单元 | 循环前 load 一次，循环内更新标量，退出后逐副本写回 |
| `affine-array-contraction` | 完整多维数组仅保留有限后向依赖和少数输出切片 | 以 2 的幂环形平面计算，并在生命周期结束前保存输出切片 |
| `affine-cache-fastpath` | 每次都进入状态解析器后才检查缓存 | 入口先做范围检查和单槽 load；未命中才调用原 resolver |
| `symmetric-contraction` | 方阵的 `(i,j)` 与 `(j,i)` 执行同一双线性归约 | 只计算上三角并镜像 store，完整物化原输出矩阵 |
| `interval-dp-wavefront` | 按左端点递减、右端点递增串行计算区间 DP | 按区间长度 tile 建 barrier frontier，tile 内保持原字典序 |
| `piecewise-affine-floor-sum` | signed-mod 映射或 `acc += floor((a*i+b)/m)` 在等差 `i` 上逐项执行 | 合成 `AffineSegment`，按 segment/wrapping/商/符号分段，以 floor-sum 精确合并 |

这些例子中的对象名、函数名和常量都不是 matcher 条件。插入透明 block/空语句后仍应命中；
插入未知 call、别名写或额外可观察读取后应拒绝或进入原始 fallback。

### 3.21 `localize-entry-globals`

**识别。** 只考虑无副作用初始化的可变标量全局。闭世界扫描要求地址不逃逸、无数组下标、
所有直接读写只属于一个函数，并排除局部/参数同名。调用图证明该 owner 从语言入口最多执行
一次；或者证明函数体顶层存在一条不读取旧值、且支配其后全部使用的无条件初始化。递归函数
只有第一种证明也不成立时才拒绝，不能把一次调用的局部状态错误复用于下一次调用。

**变换。** 在 owner 入口插入局部声明，将所有已分类 load/store 重命名到该局部并删除全局。
无显式初始化而又已证明最多执行一次时按语言规则初始化为零。`main` 仅通过前端
`entryPoint` 标记参与调用次数证明，不用于识别测试类型。

### 3.22 `loop-invariant-cell-promote`

**识别。** 对 canonical loop 收集被重复 load/store 的具体内存单元。下标读取的每个标量
都必须在循环外定义且循环内不写；循环不得含 call、嵌套循环或 escaping control。随后复用
`memory-cell-promote` 的 MemorySSA/范围/独立对象校验，并逐一验证由 shadow pass 证明的
逻辑副本。任意未知别名或中途可观察副本都会拒绝。

**变换。** 用入口条件 guard 包住 `load -> 原循环的标量版本 -> flush`。guard 保证零次循环
不会凭空产生 load/store；多份同步副本在退出时写入同一最终值。该 pass 选择访问次数最多的
合法单元，是统一的内存收益模型，不读取数组名称或样例维度。

### 3.23 `affine-array-contraction`

**识别。** 证明一个静态整数数组先被 canonical 多维循环完整常量填充，随后由相容循环域对
每个当前点唯一写入。对同一对象的每个读取必须是单位系数仿射下标且在字典序上不指向未来；
最大外层后向距离决定所需平面数。闭世界用途检查拒绝其他函数访问、地址逃逸、未知 call、
额外写入和中间可观察读取。更新之后只允许 SysY 输出 ABI `putarray` 观察完整末维切片。

**变换。** 平面数按 `maxBackwardDistance + 1` 向上取 2 的幂，并以 bit mask 形成环形索引。
输出所需切片在对应平面被覆盖前复制到 snapshot；原 fill 只初始化实际环。若前一轮
wavefront 分析请求并行，ring 还按 `dependenceDistance * tileWidth` 扩大，容量不足就缩小 tile
或拒绝。这里的 `putarray` 是语言的可观察输出边界，不是某个测试字符串。

### 3.24 `affine-cache-fastpath`

**识别。** 只消费 `affine-state-cache` 生成的
`iterative-path-compression-v1` 证书，并重新校验 state/accumulator 均为整数标量参数、缓存
对象为证书给出的单一 i32 数组、容量一致，而且原函数已没有残留自递归。不能伪造 metadata
绕过结构校验。

**变换。** 将原函数体移动到冷 resolver；保留原符号作为包装器。包装器先检查 state 在表内，
单次 load 非零槽并解码常量/仿射摘要，零槽或越界完整调用 resolver。该版本化保持所有未命中
行为，也不会按调用参数值猜测输入模式。

### 3.25 `symmetric-contraction`

**识别。** 只消费已证明的 `conditional-dot-i32` 结构核。外层和内层必须是同一上界的零
起点单位步循环；输出、mask 和 product 都是相同静态方阵；交换两个行索引后，两对输入行
分别交换但逐项条件、乘积和 i32 回绕归约完全相同。语义角色必须完整覆盖清零、归约、结果
store 和 latch；透明 block/Nop 可自由插入，其他可观察语句会使完整性证明失败。

**变换。** 内层 lower bound 改为外层索引，计算 `C[i][j]` 后同时写 `C[j][i]`。这仍完整
物化整个矩阵，因而不依赖后续消费者。矩阵范式识别基于循环域、地址交换和归约语义，不依赖
函数名、参数数目、固定尺寸或 raw `statements.size()`。

### 3.26 `interval-dp-wavefront`

**识别。** 找到左端点单位递减、右端点单位递增且写入同一二维表当前单元的区间循环。所有
目标表读取都必须是当前单元或 `[i,j]` 的严格包含子区间；证明器把下标写成归纳变量的整数
仿射式，并以 checked i64 运算证明端点包含及区间长度严格减小。其他数组只能读，目标单元
必须唯一写入；call、地址逃逸、额外数组写、同长度依赖和非包含交叉依赖都拒绝。

**变换。** 以区间长度 tile 作为 wavefront，frontier 间 barrier，同一 tile 内保留原来的
row-descending/column-ascending 顺序以满足 tile 内依赖。短 frontier 仍走顺序路径，线程数和
tile 宽度来自统一并行成本常量。正例、同长度反例和非包含反例均有独立 compliance 用例。

### 3.27 `piecewise-affine-floor-sum`

**识别。** Pass 从 canonical `<` 循环的 def-use 角色寻找唯一归纳更新与唯一标量归约，允许
透明 block 和任意无副作用累加初值。`matchPiecewiseAffine` 先把安全 affine leaf 写成
`a*i+b`，再对 select 表示的 `max` 求交点并产生有序 `vector<AffineSegment>`；每段记录
`[lower,upper)`、slope 和 intercept。于是 `i`、`C-i`、`max(i,C-i)`、`K-f(i)` 以及嵌套
piecewise max 不需要独立 matcher。signed-mod 贡献须可写成
`(u + (u*A/D)*S) % P + bias`，两处 `u` 必须得到相同 segment 证明。另一条 consumer 识别
普通 `acc += (a*i+b)/m`，其中 numerator 可以由常量、`i`、常量乘法和加减法组成，
`m>0`；因此正、负斜率都由同一个仿射证明处理。

**变换。** 公共 guard 证明起点非负、步长为正、循环非空且归纳更新不越过 `INT_MAX`。
signed-mod 路径还验证累加初值位于 `(-M,M)`，按 affine segment、`i32` wrapping bucket、内层
余数商区间和贡献正负区间切段，再按原段顺序组合 C signed remainder。普通 floor-sum 路径
用首末迭代点验证所有 affine 中间项不溢出 i32，并验证最终 numerator 非负；只有此时 C
截断除法等于数学 floor，随后直接调用同一 Euclidean floor-sum CFG 算法。guard 失败完整
执行原循环。

signed-mod 变换不是把 `%` 改成非负数学模：初值和贡献都可以为负，跨零时会拆段，结果与
逐项 C `%` 一致。普通 floor-sum 也不会把负数 C `/` 当作 floor：运行时会检查表达式树
中每个算术中间值在首末迭代点均处于 i32 范围，并证明最终 numerator 在整个区间非负；
证明失败时执行原循环。
实现不引入专用 runtime 或 MachineOpcode，MacroIR 证明节点在 CFG 中展开为普通 `i64` SSA
算术、比较、phi 和分支。合规用例覆盖一段递增、一段递减、两段 max、普通 affine quotient、
负起点 fallback、非仿射 numerator 拒绝和额外可观察 store 拒绝。

CFG lowering 依据 segment 证书识别下降 `C-i` 与上升 `i` 构成的常见双段 max，并复用紧凑
两段 lowering；这只是已证明 piecewise function 的后端特化，不读取原 statement 形状。该路径
使既有双段程序的 A53 汇编与泛化前逐字一致，其余有限 segment 数继续走通用求交算法。

## 4. 基线后修改的既有 pass

### 4.1 结构匹配与矩阵类 pass

| Pass/能力 | 基线后的修改 |
| --- | --- |
| `row-update-interchange` | 从固定 child 数量改为透明块展平、角色分类和完整消费证明 |
| `row-recurrence-interchange` | 用地址仿射关系、归约角色和 noalias 证明代替固定五语句形状 |
| `axis-swap-conditional-dot` | 允许等价嵌套块和空语句，仍要求具体对象身份和完整读写证明 |
| `axis-swapped-shadow` | 深化 shadow 一致性传播，并保留具体对象与原对象的映射 |
| `partitioned-parallel-fusion` | 修复分离初始化和全局别名缺口，只有 partition 封闭时融合 |
| `partitioned-row-recurrence-block` | 后端改为寄存器行块和 NEON delta correction |

这些变换针对工程中常见的矩阵行更新、点积和 layout shadow 范式。它们可以识别范式，但不能
依赖矩阵函数的名字、固定参数个数或某个公开测试的维度。

### 4.2 `recursive-base-inline`

新增 void 丢弃调用的基例 guard 内联和函数版本化。若所有调用点都已经证明跳过基例，直接
移除原入口 guard；否则保留原函数并生成 `guard-proven-entry` 版本。参数表达式有副作用时
拒绝，以免 guard 和调用重复求值。当前实现按第一条语义语句识别入口 guard，不依赖 raw
block child 位置。

### 4.3 `local-array-init` 与 `arithmetic-recurrence-collapse`

`local-array-init` 从“完整初始化或完全不做”扩展为按读需求计算区间。高地址区若从未读取，
或读前必被普通 store 完全覆盖，就不生成清零。仍被读取的洞必须清零，遇到未知别名调用则
保守保留。

`arithmetic-recurrence-collapse` 增加有符号除以二次幂的 digit helper 降低：非负区间使用
shift/mask；可能为负时使用符合 C 截断语义的修正，不能把 signed `/` 简单换成算术移位。

### 4.4 `loop-canon` / `loop-guard-clamp`

规范循环初始化可跨透明 block 向前查找。guard clamp 同时支持单调下界和单调上界：

```c
for (i = lo; i < hi; ++i) {
  if (i < boundary) continue;
  body(i);
}
```

可以把有效 lower bound 提升到 `max(lo, boundary)`；对 `i >= boundary` 的空后缀，则收紧
upper bound。边界和原 bound 必须循环不变；若退出后的 `i` 可观察，额外恢复原退出值。

### 4.5 展开类 pass

`ordered-recurrence-unroll` 不再只接受一种状态表达式，而是识别纯、有序、单状态转移流，
通过 guard 保持尾迭代语义。`unroll-and-jam` 和 `partial-unroll` 的嵌套循环识别改用循环元数据、
依赖和成本，不使用函数名或固定样例形状。`partial-unroll` 进一步按表达式、地址、控制流和
子 statement 递归计算复制成本，并按后端代价加权：普通表达式为 1，短直接调用为 4，整数
除余和算术递推为 8，宽模乘为 12。一般预算为 128，运行时整数除法可使用 384；预算约束的是
新增 IR 成本 `bodyCost * (factor - 1)`，不是某个样例的语句数量。这样高成本 FFT 主体不会
因机械展开放大，能被后续内联的短叶调用仍可 8 路展开。所有 main/tail 形式保留精确余数
循环，guarded 形式在每个复制体之间重新检查原条件。

### 4.6 模运算与范围

`modular-add-strength-reduce` 新增有符号 bounded remainder 证明。只有能够证明中间值落在
`(-M, 2M)` 等有限修正区间时，才把 `% M` 改成条件加减；它明确保留 C/C++ 负余数语义。

`inline-modular-multiply-fastpath`、`const-prop` 和模域 producer 传播 `WideMulMod` 的范围
事实，为 `bounded-remainder-reduce` 提供前提。无法证明非负时必须使用 signed 版本或原
`%` fallback；consumer 本身不要求 proof 来自递归。

### 4.7 并行证明、outline 与 worker

基线后的并行修改包括：

1. 参数数组 distinct/noalias 事实跨纯 wrapper 传播，但不能穿过未知别名调用。
2. 全局数组和参数数组可能指向同一对象时，partition 证明拒绝。
3. signed modular reduction 使用内部 `i64` 部分和，按原序精确合并余数。
4. 有序 map 将纯计算并行、状态合并串行，不假设操作满足交换律。
5. 运行时使用最多四路 worker；同步 frontier 类 pass 因 A53 消融默认关闭。
6. worker 上的固定结构匹配只消费 compiler 自己生成并带证明 metadata 的内部 IR，不匹配
   任意源函数。

### 4.8 向量 pass 的结构泛化

`vectorize-muladd`、`vectorize-axpy`、`vectorize-affine`、`vectorize-dot-reduction` 和
`vectorize-copy` 共享透明语义语句收集。它们要求 kernel store 与归纳 latch 是仅有的有效
角色，但允许任意空语句或透明 block。现有程序的生成汇编不变，新增变体只扩大等价写法的
命中范围。

### 4.9 标量清理和效果分析的配套修改

`algebraic-simplify` 增加有符号 `i32` 区间证明。它识别
`select(x < C-x, C-x, x)` 一类 min/max complement 表达式，计算包含 wrapping 分段的
结果区间；若后续比较在该区间上恒真或恒假，就删除多余 select。该证明不是只检查常量
大小，而是同时覆盖 `INT_MIN/INT_MAX` 附近的 32 位回绕，溢出时回退完整范围。

```c
int t1 = max(x, 2147483647 - x);
int t2 = max(t1, 1073741823 - t1);
```

若第一步的通用区间证明蕴含第二个比较恒为同一侧，`t2` 直接替换为对应 operand；换任意
常量后都会重新求区间，证明不成立则保留 select。

`const-prop` 对 aggregate initializer 使用只读常量环境递归传播，不再让 initializer 子树
错误清空外层全局常量事实。未知 call、普通 store 和控制流合流仍按原规则杀死环境。

`bitwise-loop-idiom` 的内部 `makeBinaryExpr()` 改为使用 `commonNumericType()`，使新增内部
`i64` 算术不会被错误降回 `i32`；比较和逻辑结果仍为 `i32`。

纯调用分析对 `affine-state-cache` 不再只凭 `parallel_call_effect` 字符串直接豁免。metadata
现在只声明候选，`proveStableReadIdempotentCacheEffect()` 还要验证：

1. 函数确由仿射状态缓存 pass 生成并使用已登记的私有 cache 对象；
2. 参数均为标量，普通 store 只能写局部对象；
3. cache 只能以单一整数下标做普通标量 load/store，其他可变全局均不可写；
4. 函数中确实存在 cache load 和 publish，且没有 vector/parallel 或任意外部 call。

每个 cache slot 是完整的对齐 i32 编码，没有“标志先发布、payload 后发布”的复合状态；稳定
不变量使同一 state 的竞争写入值完全相同。AArch64 上对齐单字 load/store 不会撕裂；读到
零只会造成一次安全的重复计算，读到非零就是完整摘要。该结论只适用于 compiler 自己生成并
经上述结构验证的私有缓存，不能推广到任意源程序共享内存。

结构验证失败时回到普通 call-graph effect fixed point，不会把伪造 metadata 当作纯函数。

### 4.10 IR 类型、XML 和默认管线

`ir.h`、公共 clone/read-write/effect helper 和 `mir_xml.cpp` 贯通内部 `i64` 标量及新增
vector/parallel 节点。XML writer 只序列化类模型，不参与优化判断。

`mir_pass_registry.cpp` 增加上述 pass 的注册、默认顺序和重复清理点。当前最终 O1 保持
`fixed-point-loop-collapse` 和 `lexicographic-wavefront` 默认开启；后者在
`affine-array-contraction` 前后各运行一次。`triangular-frontier` 以及消融不稳定的
stage/partition recurrence 保留为显式 opt-in。历史提交中曾短暂缩减 O1、随后恢复，本文
只描述当前最终 schedule。

## 5. Pass 间的证明传递

以下 metadata 是证明契约，不是性能提示：

| Metadata | 生产者 | 消费者 |
| --- | --- | --- |
| `canonical`, `induction`, `step`, `bound_op` | `loop-canon` | 展开、向量、并行 pass |
| `range_lower/range_upper` / 模域信息 | `integer-range-prop` | 代数化简、模加减、数组区域、递推分区 |
| `parallel_candidate` / reduction 信息 | `parallel-mark` | outline、ordered map、worker pass |
| `parallel_worker` | `parallel-outline` | worker unroll、map reduction、row update |
| noalias / partition metadata | alias 与 partition proof | fusion、row block、shadow 更新 |
| `recursive_base_version` | `recursive-base-inline` | 后续 inline、递归和 CSE |
| `affine_state_cache_*` | `affine-state-cache` | `pure-call-cse` 效果验证、`affine-cache-fastpath` |
| `wavefront_requested`, `wavefront_max_distance` | 首次 `lexicographic-wavefront` | `affine-array-contraction` |
| `affine_array_contraction`, `affine_ring` | `affine-array-contraction` | 第二次 `lexicographic-wavefront` |
| `memoryssa_loop_invariant_cell` | `loop-invariant-cell-promote` | 调试、后续标量清理和展开成本判断 |
| `interval_wavefront` | `interval-dp-wavefront` | parallel outline 与 barrier runtime lowering |

任何会改变地址、循环边界或调用效果的 pass 都必须重新运行清理/`loop-canon`，或者清除旧
metadata。当前管线在主要结构变换后重复运行标量清理和规范化，避免消费失效证明。

## 6. 审阅要点

评委检查这些 pass 时，可以用四个问题快速判断其通用性：

1. 改变量名、函数名或文件名后是否仍命中？应当命中。
2. 插入空语句或透明 block 后是否仍命中？应当命中。
3. 插入一个真实副作用、别名写或额外可观察 load 后是否仍命中？应当拒绝或 fallback。
4. 改变运行时输入后是否仍保持语义？依赖运行时条件的 pass 必须有 guard 和原始 fallback。

对应自动检查位于 `scripts/check_optimizer_compliance.sh` 和
`scripts/run_optimizer_compliance_tests.sh`。

## 7. `1cd62b6` 后增量合规审计

| 提交 | 优化内容 | 合规依据 | 结论 |
| --- | --- | --- | --- |
| `0b91e92` | map-reduce 双流 NEON、MemorySSA 单元提升调优 | opcode/def-use、别名、访问收益和寄存器预算 | 通过 |
| `22563bf` | ABI 颜色偏好、调用实参并行复制 | AArch64 ABI、liveness、interference 和 move 成本 | 通过 |
| `6011ffd` | 私有标量全局局部化 | 闭世界 owner、逃逸、调用次数或支配初始化证明 | 通过 |
| `3d003e9` | partial-unroll 代码增长预算 | 通用 IR 成本、factor 和精确 tail | 通过 |
| `1619f4a` | 循环不变单元提升、除法循环展开恢复 | 地址循环不变、MemorySSA、稳定 bound 和统一成本 | 通过 |
| `3641909` | 仿射数组收缩 | 完整 fill、字典序依赖距离、闭世界观察切片 | 通过 |
| `dfe272a` | affine cache 命中包装器 | 只消费并重新校验上游证书，未命中回退 resolver | 通过 |
| `d13ed61` | 对称矩阵收缩 | 同域方阵和索引交换不变证明，完整镜像输出 | 通过 |
| `3b3d690` | 幂等单字 cache、非负模归约合并 | 确定单槽编码；`[0,M)` 部分和证明后单次条件减 | 通过 |
| `a7f845c` | 收缩仿射 sweep 波前化 | 仿射依赖距离和 ring 生命周期证书 | 通过 |
| `7487323` | tiled affine wavefront | tile 内原序、frontier barrier、按距离扩大的 ring | 通过 |
| `75a2eb1` | contained interval DP wavefront | 严格子区间 affine 证明及同长度/交叉依赖反例 | 通过 |

`b90cf3e`、`5674866` 和 `d6972ee` 分别只修改历史审计文档、测试输入上传缓存和官方结果
归档，不改变编译输出，故不列为优化。审计还对上述范围的 optimizer 源码执行样例关键词、
路径、固定输入、函数名比较、固定大维度和 raw statement-count 扫描；唯一名称判断是语言入口
`main`、SysY 输出 ABI `putarray`、Apple 可变参数 ABI `putf` 以及 pass/runtime 自身名称。
