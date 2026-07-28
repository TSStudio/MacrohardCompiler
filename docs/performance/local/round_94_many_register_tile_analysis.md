# Round 94: many_mat_cal 可见性与寄存器驻留内核

## 结论

`many_mat_cal` 的最终可观察值是所有最终 `A[i][j]` 的平方和，且原地行递推在计算
后续行时读取所有已经发布的前序行。因此反向需求传播会覆盖每个最终矩阵单元：
这里不存在类似 transpose 终端聚合那样可安全删除的大块矩阵结果。

可删除的工作只有两类：

- `repeat-reduction` 已把 `R` 次完全相同的矩阵范数扫描化为一次扫描后乘 `R`；
- 最终范数理论上可在行发布时顺带累计，但只能省去 `O(T^2)` 扫描，不能减少主导时间
  的 `O(T^3)` 递推，并会把 reduction 生命周期耦合进并行 row worker。

因此本轮选择降低已证明 row-block pseudo 的内存流量，不增加新的源码模式识别。

## 热点

旧 AArch64 lowering 为每个线程动态分配四个 accumulator 行和四个 delta 行。每个
`k` 迭代都从线程栈加载四个向量累加器、执行四行乘加、再写回四个向量。对
`T=1024`，这些临时行流量位于三次循环内部，远大于线程 dispatch 和末尾范数扫描。

新版以 16 列为 tile：

1. 四行乘四个向量 accumulator 使用 `v0-v7/v16-v23`；
2. `v24-v27` 保存四个连续 source 向量，`v28-v31` 保存四行系数；
3. accumulator 跨完整 `k` 循环驻留寄存器；
4. 行发布后在相同寄存器中计算 delta，并完成后续行的三角修正；
5. 避开 callee-saved `v8-v15`，整个 pseudo 不再调整栈。

列 chunk 必须是四元素倍数，否则返回零并执行原标量 fallback；16 列之后的余数由
4 列 NEON tail 处理。变换仍由
`partition-closed-inplace-linear-row-recurrence-v1` 证明控制。

## A53 配对结果

两版汇编在同一 Cortex-A53 上分别运行三次，每次性能运行前按约定冷却；三组输出均
与标准答案一致。

| Case | 旧栈内核 (s) | 寄存器内核 (s) | Speedup |
|---|---:|---:|---:|
| `many_mat_cal-1` | 1.291090 | 1.180046 | 1.0941x |
| `many_mat_cal-2` | 1.267959 | 1.173676 | 1.0803x |
| `many_mat_cal-3` | 1.257827 | 1.175374 | 1.0702x |

几何平均加速为 **1.081483x**。原始数据：

- `round_94_many_row_stack_baseline_a53.csv`
- `round_94_many_row_register_tile_a53.csv`

## 并行成本判断

该递推已使用持久线程池、主线程参与和四路静态列分区。partition dependence proof
允许每个线程在自己的列块上完成全部 outer rows，所以整个热区只 dispatch 一次，
没有逐行 barrier。进一步减少 pthread 成本预期只能得到亚百分比收益。

若还要继续压榨，优先级应是：

1. 在不使用 `v8-v15` 或不增加 spill 的前提下评估更高 row blocking；
2. 为 A53 建模 `ldr/mla` 发射间隔，对 tile 内 load 和独立 MLA 做静态穿插；
3. 最后才考虑把终端范数融合进行发布，因为它只消除 `O(T^2)` 工作。

## 回归

- optimizer compliance static audit: passed
- O1 optimizer compliance: `65/65`
- O0 functional + h_functional: `140/140`
- O1 functional + h_functional: `140/140`
- O1 performance: `60/60`
