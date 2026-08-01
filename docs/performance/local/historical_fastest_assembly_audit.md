# Macrohard 历史最快官方成绩与 A53 汇编审计

## 1. 审计范围

本审计读取 `docs/performance/official_run_*.csv` 中 29 份原始官方报告，排除
`*_vs_*` 派生表，共处理 1740 条记录和 60 个 performance 样例。目标是回答三个问题：

1. 每个样例的本队历史最快官方时间出现在哪一次运行、对应哪个提交；
2. 当时的 O1 MacroIR profile 和当前 profile 是否不同，生成的 Cortex-A53 汇编是否相同；
3. 最新官方 run 29 中哪些回退是真实代码变化，哪些更像计时粒度、热状态或运行时变化。

逐样例原始数据、代表 revision 和 SHA-256 位于
[`historical_fastest_official.csv`](historical_fastest_official.csv)。本文件只总结具有决策价值的结论。

## 2. 口径与限制

- “最新官方”指 `official_run_29_4aea26a_2026-08-01.csv`，对应 `4aea26a`。
- `0.00` 是官方计时精度下的零值，不能与正时间计算有限倍数。CSV 将其标为 `zero`，同时保留该样例历史最快正时间。
- 同一最快时间出现多次时，审计选择最新且 revision 可追溯的一次作为汇编代表，所有并列次数保留在 `positive_best_tie_count`。
- run 14、16、17 的 revision 来自同目录分析文档；run 18 之后来自文件名或 CSV 的 `revision` 列。更早未记录 revision 的结果不反向猜测。
- 历史提交通过 `git archive` 解包到 `/tmp/mc-historical-audit`，使用各自 CMake 工程独立构建。所有 `.s` 都以当前公开 `.sy`、`-O1` 和默认 Linux AArch64 目标重新生成。
- 汇编 SHA 比较的是重新生成结果，并不是评测服务器留存的原始提交文件。已知 revision、源码和构建链固定时，它是目前最可靠的可复现近似。
- 审计开始时工作树有未提交的 `src/mir/mir_pass_memory.cpp` 修改。审计将当时内容冻结到独立目录，与 `4aea26a` 分开构建，不能把它当作 run 29 的编译器。审计结束前工作树又并发出现 `mir_pass_internal.h`、`mir_pass_registry.cpp` 等修改；它们不在该冻结快照内。

## 3. 总览

run 29 相比本队历史最快正时间慢超过 5% 的样例共有 17 个：

| 样例 | 历史最快 | run 29 | 时间比 | 代表 revision | 汇编相同 |
| --- | ---: | ---: | ---: | --- | --- |
| `h-10-03` | 0.04 | 0.05 | 1.250x | `4463b4b` | 否 |
| `h-4-02` | 7.78 | 12.33 | 1.585x | `4463b4b` | 否 |
| `h-4-03` | 24.06 | 39.19 | 1.629x | `da26d00` | 否 |
| `h-8-01` | 3.94 | 5.17 | 1.312x | `b0ecb32` | 否 |
| `h-8-02` | 3.95 | 5.50 | 1.392x | `b0ecb32` | 否 |
| `h-8-03` | 3.95 | 4.59 | 1.162x | `b0ecb32` | 否 |
| `many_mat_cal-1` | 0.97 | 1.40 | 1.443x | `da26d00` | 否 |
| `many_mat_cal-2` | 1.04 | 1.17 | 1.125x | `da26d00` | 否 |
| `many_mat_cal-3` | 1.25 | 1.41 | 1.128x | `c6fb05b` | 否 |
| `matmul1` | 2.18 | 2.49 | 1.142x | `da26d00` | 否 |
| `matmul2` | 2.16 | 2.73 | 1.264x | `da26d00` | 否 |
| `matmul3` | 2.41 | 3.12 | 1.295x | `da26d00` | 否 |
| `shuffle0` | 0.03 | 0.04 | 1.333x | `2eea504` | 否 |
| `shuffle1` | 0.46 | 0.49 | 1.065x | `2eea504` | 否 |
| `shuffle2` | 0.10 | 0.11 | 1.100x | `2eea504` | 否 |
| `sl2` | 1.80 | 2.28 | 1.267x | `2eea504` | 否 |
| `sl3` | 0.68 | 0.78 | 1.147x | `2eea504` | 否 |

`h-10-03`、`shuffle0` 和 `shuffle2` 的绝对差只有 0.01 秒，属于官方计时粒度敏感项。
长样例中最值得继续追踪的是 `h-4`、`h-8`、`many_mat_cal`、`matmul` 和 `sl`。

从几何平均看：

- 44 个 run 29 正时间样例相对本队逐样例历史最快正时间的几何时间比为 **1.0968x**；
- 对 run 29 时间大于 0.1 秒且排除 sort 的 27 个样例，该比值为 **1.1407x**；
- 对其中回退超过 5% 的 15 个长样例，该比值为 **1.2598x**。

所以“恢复历史能力”本身已经接近后续整体 15% 的目标。但 1.1407x 是从多个 revision
逐样例取最优得到的包络，不是任何单一历史提交的成绩；必须用通用成本模型解决 pass 之间的冲突，不能按样例选择 profile。

## 4. 历史代表 revision

在并列最快时选取最新已知 revision 后，只需要恢复六个历史编译器：

| Revision | 代表样例 | O1 profile 相对当前 |
| --- | --- | --- |
| `2eea504` | `shuffle*`、`sl2/3` | 旧的可观察存储、稀疏需求和容器证明管线；缺少当前 20 余个后续 pass |
| `c6fb05b` | `many_mat_cal-3` | 缺少后续 range、FFT、copy/stencil 和并行融合 pass |
| `b0ecb32` | `h-1-02/03`、`h-8*` | 已有 dot/stencil/aggregate，缺少后续 range、ordered map 和并行融合 pass |
| `da26d00` | `h-4-03`、`many_mat_cal-1/2`、`matmul*`、`crc*` | 已有 modular range、ordered map 和 copy vectorization；缺少六个后续并行/归约 pass |
| `4463b4b` | `fft0/1`、`h-10-03`、`h-4-02` | 比当前多 `triangular-frontier`；其余 pass 计数与当前一致 |
| `4aea26a` | 其余当前最优项 | 与当前已提交 O1 profile 完全一致 |

各 profile 的精确差异如下。这里“当前新增”只表示 profile 中多了一次 invocation，不代表它一定命中对应样例。

| 历史 profile | 历史独有 | 当前新增的主要 pass |
| --- | --- | --- |
| `2eea504` | `affine-recurrence-summary`、`append-only-aggregate`、`closed-hash-range-widen`、`sparse-affine-array-demand`、`observable-storage-contract` | 新版 affine/container pass、range、modular fast path、stencil/copy/dot、ordered map、map reduction、partition/fusion |
| `c6fb05b` | 无 | range/modular、aggregate/stencil/copy/dot、ordered map、map reduction、partition/fusion |
| `b0ecb32` | 无 | range/modular、sweep/copy、ordered map、map reduction、partition/fusion |
| `da26d00` | 无 | `lexicographic-sweep-forward`、`parallel-modular-versioning`、`vectorize-pure-map-reduction`、`partitioned-row-update`、`persistent-parallel-fusion`、`parallel-reduction-unroll` |
| `4463b4b` | `triangular-frontier` | 无 |

## 5. 汇编差异与最可能原因

### 5.1 `h-4-02`、`h-10-03` 和 `matmul*`

这些样例的历史与 run 29 汇编主体几乎相同。`h-4-02` 只有 5 行新增、2 行删除；
`matmul*` 只有 8 行新增、6 行删除。可见差异集中在并行 dispatch ABI：

```asm
mov w2, #4
bl __macrohard_parallel_dispatch
...
str w24, [x20, #64]
```

线程池对象因此由 64 字节增至 72 字节。worker 热循环、NEON 指令和内存访问模式没有改变。
单次 dispatch 多一个参数传递和一次 store，无法单独解释 `h-4-02` 的 1.585x 或
`matmul3` 的 1.295x 回退。因此这些官方差值不能直接归因于某个 MacroIR pass。
应在真实 A53 上用两份现成 `.s` 做交错配对测量，先确认是否是热状态、频率或线程调度差异。

### 5.2 `h-4-03`

`da26d00` 生成 ordered-map worker：各线程只计算纯 `f(x)` 并保存结果，主线程按源程序顺序合并有符号余数。
当前汇编改成 parallel vector map-reduction worker。静态差异如下：

| 指标 | `da26d00` | `4aea26a` |
| --- | ---: | ---: |
| 指令行 | 504 | 576 |
| NEON 算术 | 0 | 29 |
| `sdiv` | 4 | 7 |

当前版本虽然使用 NEON，但增加了边界、向量尾部、宽归约和取余路径。在 A53 顺序执行核心上，这些控制与除法开销可能超过 SIMD 收益。最可疑变化是
`vectorize-pure-map-reduction` 覆盖了原来的 `parallel-ordered-map` 形态，而不是单纯缺少向量化。
后续应做这两个 pass 的顺序和禁用消融，并要求变换成本模型比较“有序 map + 串行 fold”与“宽向量归约”。

### 5.3 `h-8*`

当前 worker 的静态代码反而更紧凑：栈帧由 64 字节降到 16 字节，保存寄存器减少，load/store 数量略降。
主要新增仍是四路 active-worker 参数及线程池字段。三份输入共享同一份汇编，因此官方
`1.162x` 到 `1.392x` 的变化不是输入驱动的编译器选路。

这组结果目前更支持“并行运行时或 A53 调度回退”，不支持“worker 算术代码退化”。应优先用
`b0ecb32` 与 `4aea26a` 汇编在同一 A53 会话中交错运行；如果回退稳定，再单独恢复旧 dispatch 协议，而不是回退更好的寄存器分配。

### 5.4 `many_mat_cal*`

`many_mat_cal-1/2` 在 `da26d00` 中有 5 个 worker、6 个 dispatch；当前有 6 个 worker、7 个 dispatch，
静态 load/store 从 `182/103` 增至 `196/112`，NEON 算术从 126 降至 119。新增的分区/融合变换确实改变了热路径，
最可疑的是 `partitioned-row-update`、`persistent-parallel-fusion` 和 `parallel-reduction-unroll` 的组合与顺序。

`many_mat_cal-3` 的历史最优是 `c6fb05b`，它与前两项不是同一个最优 profile，说明不能简单把整个 family 固定回某一旧版本。
需要建立基于工作量、行宽、连续访问比例和 dispatch 次数的通用成本模型，在已证明 noalias 的多个合法 kernel 中选择，而不是识别样例名或固定维度。

### 5.5 `shuffle*`

`2eea504` 的汇编把已证明的 2 的幂 hash 域直接降低为：

```asm
and w0, w0, #8388607
```

当前版本保留负数 fallback，出现 `cmp`、`sdiv`、`msub`，而且整份汇编从 285 条指令增至 382 条、调用从 7 次增至 25 次。
旧的 `closed-hash-range-widen` 和 `append-only-aggregate` 被退役后，新版
`closed-container-repartition`、`representative-aggregate-forwarding` 没有重新得到同样强的非负范围和代表节点聚合结论。

合规的恢复方式是让通用 nonnegative range 证明跨容器 key、hash 和调用摘要传播，并在证明模数为 2 的幂后选择 mask；
不能匹配函数名、固定数组尺寸或输入值。`shuffle1/2` 的绝对回退较小，但汇编证据表明确有可恢复优化。

### 5.6 `sl2/3`

这是最清晰的算法级回退。`2eea504` 启用了 `sparse-affine-array-demand` 和
`observable-storage-contract`，生成 ring/slice 存储，只维护最终输出可观察的状态闭包；当前恢复为完整全局数组和更大的动态工作集。
旧汇编虽然静态更大、worker 更多，但执行的内存状态更少，因此官方更快。

新版 `demand-driven-affine-replay` 没有完全覆盖旧的周期索引存储压缩。应把这项能力重新实现成通用证明：

1. 从输出和外部调用建立可观察 demand；
2. 证明数组不逃逸，未需求 cell 在被读前必被覆盖；
3. 用 affine index 同余类计算最小 live window；
4. 只有在所有动态访问都落入已证明闭包时才改写为 ring/slice，否则保留原程序。

这种变换由逃逸、读写和仿射索引证明驱动，可适用于 stencil、滑动窗口和时间步模拟，不依赖样例身份。

## 6. 未提交工作树冻结快照

以 `HEAD=1cd62b6` 加审计开始时的未提交 `mir_pass_memory.cpp` 构建的冻结快照中：

- `conv2d-1/2/3` 均无法生成 O1 汇编，错误为
  `unknown MIR load address: __macrohard_pure_cse_0`；
- `h-5-01/02/03` 和 `h-8-01/02/03` 的汇编相对 `4aea26a` 发生变化；
- 其余 51 个成功生成的样例与 `4aea26a` 汇编逐字节相同。

因此该冻结快照中的 loop-invariant cell promotion 尚不能作为性能候选提交。它需要先修复临时标量生命周期问题并完成 O1 functional/performance 回归。
本审计未修改该源码。

CSV 的 `audit_snapshot_*` 列只描述这个冻结快照。审计期间其他任务随后写入的未提交源码和 round 158-160 结果没有被覆盖、回退或纳入哈希比较。

## 7. 审计结论与下一步

按收益、确定性和实现成本排序：

1. **先做 A53 配对复测并行 dispatch ABI。** `h-4-02`、`matmul*` 的 worker 汇编基本相同，先排除运行时/热状态因素，避免误回退 MIR pass。
2. **恢复通用 observable-storage window。** 这是 `sl2/3` 最明确的动态工作量回退，且可以用逃逸与 affine demand 证明泛化。
3. **为 ordered map 与 vector map-reduction 加成本选择。** `h-4-03` 表明 NEON 并不自动优于保存纯 map 结果后有序合并。
4. **对 many-matrix kernel 做结构化消融。** 优先分别禁用 `partitioned-row-update`、`persistent-parallel-fusion`、`parallel-reduction-unroll`，同时记录 worker/dispatch 数、连续 load 比例和 A53 时间。
5. **补全 nonnegative/hash range 传播。** 让新版容器 pass 在有证明时重新得到 `x % 2^k -> x & (2^k-1)`，恢复 shuffle 的通用优化。
6. **修复冻结快照暴露的 correctness 问题后再计时。** `conv2d` 编译失败比任何局部性能收益优先级更高；并发工作树若已修复，应先用同一命令重新确认。

本轮只生成审计数据和文档，没有修改编译器源码，也没有提交任何文件。
