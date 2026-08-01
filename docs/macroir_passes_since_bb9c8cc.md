# `bb9c8cc` 之后的 MacroIR Pass 与既有 Pass 演进

本文以提交 `bb9c8cc594a0162966b4db3a78467796de1871a6` 为基线，说明此后新增的
MacroIR pass，以及基线时已经存在、但后来发生了实质修改的 pass。它是
[`macroir_o1_passes_since_7350954.md`](macroir_o1_passes_since_7350954.md) 的续篇。

本文描述当前 `main` 的真实实现，而不是某次历史实验。判断 pass 是否默认启用，以
`src/mir/mir_pass_registry.cpp` 的 `optimizedPassSchedule()` 和 `presetPasses()` 为准。

## 1. 当前增量概览

### 1.1 新增 pass

| Pass | O1 默认 | 主要能力 | 实现文件 |
| --- | --- | --- | --- |
| `affine-state-cache` | 是 | 对纯仿射状态递推做跨调用路径压缩 | `mir_pass_affine_summary.cpp` |
| `representative-aggregate-forwarding` | 是 | 将链式容器的可观察聚合量前推到代表节点 | `mir_pass_aggregate_deforest.cpp` |
| `closed-container-repartition` | 是 | 在封闭整数容器上扩大桶域并移除冲突链 | `mir_pass_hash_widen.cpp` |
| `demand-driven-affine-replay` | 是 | 只重放最终可观察下标所需的仿射更新 | `mir_pass_sparse_array_*.cpp` |
| `affine-aggregate-propagation` | 是 | 跨纯函数传播“和的仿射变化量”摘要 | `mir_pass_affine_aggregate.cpp` |
| `nonnegative-range-prop` | 是 | 传播非负和模域区间事实 | `mir_pass_nonnegative_range.cpp` |
| `recursive-modular-range` | 是 | 给递归模运算建立带运行时守卫的范围版本 | `mir_pass_recursive_modular_range.cpp` |
| `stage-recurrence-cache` | 否 | 缓存按阶段重复使用的标量递推流 | `mir_pass_stage_recurrence_cache.cpp` |
| `partitionable-recurrence` | 否 | 标注可按乘法幺半群合并的递推 | `mir_pass_stage_recurrence_cache.cpp` |
| `lexicographic-wavefront` | 否 | 将二维依赖变成波前并行 | `mir_pass_lexicographic_sweep.cpp` |
| `lexicographic-sweep-forward` | 是 | 转发连续 sweep 间可复用的边界状态 | `mir_pass_lexicographic_sweep.cpp` |
| `triangular-frontier` | 否 | 将三角依赖域改写为 frontier 形式 | `mir_pass_triangular_frontier.cpp` |
| `vectorize-copy` | 是 | 向量化连续 `i32` 前向复制 | `mir_pass_vector_copy.cpp` |
| `vectorize-dot-reduction` | 是 | 向量化连续整数点积归约 | `mir_pass_vector_basic.cpp` |
| `vectorize-stencil` | 是 | 向量化带零边界的二维整数 stencil | `mir_pass_stencil.cpp` |
| `parallel-ordered-map` | 是 | 并行纯 map，随后按原顺序合并有序状态 | `mir_pass_parallel_ordered.cpp` |
| `vectorize-pure-map-reduction` | 是 | 向量化纯 map 到宽整数归约 | `mir_pass_vector_map_reduce.cpp` |
| `parallel-reduction-unroll` | 是 | 对已证明的并行归约 worker 做双路累加 | `mir_pass_parallel_worker.cpp` |
| `partitioned-row-update` | 是 | 向量化分区 worker 内的连续行更新 | `mir_pass_partitioned_row_update.cpp` |

`lexicographic-wavefront`、`triangular-frontier`、`stage-recurrence-cache` 和
`partitionable-recurrence` 保留为可显式启用的实验 pass。前两项在 A53 上的同步开销
超过收益，后两项的缓存或组合成本也没有通过默认工作负载消融，因此不进入 O1 预设。

### 1.2 新 pass 在 O1 中的位置

当前管线不是简单地把新增 pass 放在末尾：

1. 仿射状态、代表节点聚合和封闭容器重分区在早期运行，先改变算法复杂度。
2. 标量清理和 `loop-canon` 建立规范循环与值域事实。
3. `affine-aggregate-propagation`、`vectorize-stencil` 和 LICM 消除跨函数及循环冗余。
4. `nonnegative-range-prop`、递归模域版本和 sweep 转发建立数值或依赖证明。
5. copy、dot、AXPY 等向量化消费规范循环。
6. `parallel-mark` 完成依赖证明后，有序 map、outline、归约展开和行更新才运行。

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

### 3.6 `nonnegative-range-prop`

**识别。** 用区间格传播 `Unknown`、已知上下界和模域事实。来源包括常量、比较守卫、
规范循环边界、非负 `% M` 结果、已证明的宽乘模节点和选择表达式。

**变换。** 本 pass 主要写 metadata，并消除由区间证明恒真的 `select`/检查。后续模加减、
递归模域和并行归约消费这些事实。

例如 `0 <= x,y < M` 时，`(x + y) % M` 可由后续 pass 变为一次加法和条件减法。若任一
输入可能为负，不能套用非负模语义。

### 3.7 `recursive-modular-range`

**识别。** 寻找递归分治函数中的同一数组区间、纯递归子调用、规范合并循环和正模数。
它证明子区间互不重叠、合并阶段的写集合封闭，并追踪每个元素是否位于 `[0, M)`。

**变换。** 生成范围专用版本。入口若不能静态证明数组元素在模域内，就先执行运行时范围
检查；成功进入条件加减 fast path，否则执行原始 `%` 版本。原函数语义作为 fallback 保留。

该 pass 可覆盖通用 divide-and-conquer modular transform。插入无关纯语句、改变局部名或
交换可交换表达式不会成为样例指纹；若递归区间重叠、模数非正或存在未知写，则拒绝。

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

### 3.10 `lexicographic-wavefront`（显式启用）

**识别。** 对嵌套规范循环建立二维仿射依赖，要求依赖距离可写成固定的字典序向量，且同一
波前任务间写集合不相交。

**变换。** 用 `wave = i + j` 一类 frontier 重编号，在每个 wave 内并行，wave 间同步。
非空域使用运行时版本守卫，原循环是 fallback。A53 上频繁 barrier 代价过高，所以默认关闭。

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
| `nonnegative-range-prop` | `% M` 结果和循环 guard 的范围互不关联 | 节点携带 `[0,M)`/上下界 metadata，恒真检查被删除 |
| `recursive-modular-range` | 每层递归 butterfly 都执行一般 signed `% M` | 域检查成功走条件加减版本，失败仍调用原版本 |
| `stage-recurrence-cache` | 每个 stage 从单位元重新生成同一状态流 | 以 `(stage,key)` 查询/填充 recurrence cache |
| `partitionable-recurrence` | `state = wide_mul_mod(state, factor, M)` 顺序执行 | 标注可分区乘法幺半群，供后续分块和有序组合 |
| `lexicographic-wavefront` | `cell[i][j]` 依赖固定字典序邻居而串行双循环 | 重编号为 frontier，frontier 内独立任务并行 |
| `lexicographic-sweep-forward` | sweep 结束写边界，下一 sweep 再从内存读同一边界 | 直接把前 sweep 的 SSA/标量边界转发到后一 sweep |
| `triangular-frontier` | 上/下三角域按完整行顺序推进 | 改为 frontier 序，frontier 内运行不相交的行任务 |
| `vectorize-copy` | `dst[db+i] = src[sb+i]` 标量单位步循环 | `vector_copy_i32`，重叠时执行标量 fallback |
| `vectorize-dot-reduction` | `sum += lhs[i] * rhs[i]` 标量依赖链 | `vector_dot_i32` 多 lane wrapping 累加和标量尾循环 |
| `vectorize-stencil` | 每个输出点逐邻居乘加并检查零边界 | interior NEON stencil，boundary 保留精确标量零填充 |
| `parallel-ordered-map` | `state = transition(state, pure_map(i))` 全部串行 | worker 并行产生 map 值，主线程按 `i` 顺序执行 transition |
| `vectorize-pure-map-reduction` | 已证明 worker 逐项计算纯 map 并累加 | 四 lane `i32 -> i64` map-reduce 和有序尾部合并 |
| `parallel-reduction-unroll` | worker 内单个 `i64` 累加器形成长依赖链 | 两个独立累加 lane，每轮处理两项，退出时合并 |
| `partitioned-row-update` | worker 按列标量执行 `dst[j] += c*src[j]` | 连续列 NEON row block，并同步可证明的 shadow layout |

这些例子中的对象名、函数名和常量都不是 matcher 条件。插入透明 block/空语句后仍应命中；
插入未知 call、别名写或额外可观察读取后应拒绝或进入原始 fallback。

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
依赖和成本，不使用函数名或固定样例形状。

### 4.6 模运算与范围

`modular-add-strength-reduce` 新增有符号 bounded remainder 证明。只有能够证明中间值落在
`(-M, 2M)` 等有限修正区间时，才把 `% M` 改成条件加减；它明确保留 C/C++ 负余数语义。

`inline-modular-multiply-fastpath`、`const-prop` 和递归模运算辅助逻辑开始传播
`WideMulMod` 的模域事实，为 `recursive-modular-range` 提供前提。无法证明非负时必须使用
signed 版本或原 `%` fallback。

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
现在只声明候选，`proveStableReadAtomicCacheEffect()` 还要验证：

1. 函数确由仿射状态缓存 pass 生成并使用已登记的私有 cache 对象；
2. 参数均为标量，普通 store 只能写局部对象；
3. 唯一允许的非纯调用是 cache 上的 acquire load/release store intrinsic；
4. 函数中确实存在 load 和 publish，且没有 vector/parallel 或任意外部 call。

结构验证失败时回到普通 call-graph effect fixed point，不会把伪造 metadata 当作纯函数。

### 4.10 IR 类型、XML 和默认管线

`ir.h`、公共 clone/read-write/effect helper 和 `mir_xml.cpp` 贯通内部 `i64` 标量及新增
vector/parallel 节点。XML writer 只序列化类模型，不参与优化判断。

`mir_pass_registry.cpp` 增加上述 pass 的注册、默认顺序和重复清理点。当前最终 O1 保持
`fixed-point-loop-collapse` 默认开启；高同步的 `lexicographic-wavefront`、
`triangular-frontier` 以及消融不稳定的 stage/partition recurrence 保留为显式 opt-in。
历史提交中曾短暂缩减 O1、随后恢复，本文只描述当前最终 schedule。

## 5. Pass 间的证明传递

以下 metadata 是证明契约，不是性能提示：

| Metadata | 生产者 | 消费者 |
| --- | --- | --- |
| `canonical`, `induction`, `step`, `bound_op` | `loop-canon` | 展开、向量、并行 pass |
| `proven_nonnegative` / 模域信息 | `nonnegative-range-prop` | 模加减、递归模域、递推分区 |
| `parallel_candidate` / reduction 信息 | `parallel-mark` | outline、ordered map、worker pass |
| `parallel_worker` | `parallel-outline` | worker unroll、map reduction、row update |
| noalias / partition metadata | alias 与 partition proof | fusion、row block、shadow 更新 |
| `recursive_base_version` | `recursive-base-inline` | 后续 inline、递归和 CSE |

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
