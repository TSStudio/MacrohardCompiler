# 702a8ca 之后优化的严格合规审计

审计对象为 `702a8ca92977fde468a0ea218bcb23ab2603844c` 起至
`133311f` 的优化相关变更，以及审计产生的整改提交。结论针对当前比赛版本源码，而不是
对已从仓库删除的历史实现作背书。

## 判定标准

允许优化读取 IR 语义、闭世界调用图、target features、静态类型/维度和统一成本参数。
不允许读取测试名、路径、输入、历史结果或用常量组合推测测试身份。更严格地说，一个
高层 idiom matcher 还应满足：

- 触发条件是等价变换真正需要的 dataflow、control-flow、effect、alias 和 range 事实；
- 容忍标识符改名、透明语句、独立语句重排、额外 invariant 参数和等价 canonical form；
- 不以固定 statement 数量、固定函数参数数量或完整多阶段程序顺序代替语义证明；
- 改写依赖的 metadata 必须由受信 producer 产生，consumer 不能仅凭任意字符串绕过验证；
- 数组形参默认可能别名，除非所有闭世界调用点都证明实参来自不同存储对象。

矩阵乘、转置、stencil、tiling、packing、layout conversion 和 reduction 是常见工程范式，
允许专门优化。它们仍必须按 affine access、dependence、alias、reduction 和 target cost
识别；“这是矩阵程序”本身不是充分证明。

## 已删除

以下 pass 没有使用测试名或硬编码结果，但实现依赖过窄的完整算法轮廓，已从源码、CMake、
pass registry 和命令行 opt-in 入口彻底删除：

| Pass | 删除原因 |
| --- | --- |
| `affine-recurrence-summary` | 固定两个整数参数，effect summary 未覆盖可变全局数组，调用前写入证明不等价于 dominance。 |
| `append-only-aggregate` | splice、代表节点和 aggregate 的 MemorySSA、路径条件及 must-not-alias 证明不完整。 |
| `closed-hash-range-widen` | 未完整证明 key 非负、bucket/link 身份不可观察及初始化支配全部调用。 |
| `sparse-affine-array-demand` | 依赖单次调用和 initializer-transfer-consumer 的固定整程序阶段。 |
| `observable-storage-contract` | 固定三维、固定 sweep 边界和 `putarray` 观察协议。 |
| `terminal-matrix-aggregate` | 固定 conditional dot、row minimum broadcast、axis negation、sum 四阶段顺序。 |

旧 compliance `.sy` 文件仍可作为普通语言正确性用例运行，但不再被当作泛化性证明。
`scripts/check_optimizer_compliance.sh` 会拒绝重新引入这些 pass 名称。

## 已修复或泛化

### 数组别名

`memory-cell-promote` 不再把不同 MIR 名称自动视为不同对象。只有明确的全局数组和函数内
局部数组对象可按对象身份区分；形参与其他地址保守地可能别名。

partition-preserving worker proof 现在接收
`computeDistinctArrayParameterPairs` 的闭世界调用点结论。若被写数组形参与另一个被访问
数组形参可能指向同一对象，拒绝 partitioned parallel fusion。

### 矩阵行分块

`partitioned-row-recurrence-block` 保留，因为它是常见整数 row recurrence/dot-product 的
A53 四行分块。matcher 已移除以下源码轮廓条件：

- callee body、worker body、branch body 和 loop body 的固定 statement 数量；
- 固定四个函数参数/调用实参；
- 固定 top-level statement 位置。

当前实现按 producer metadata、induction、唯一 row-kernel call、unit latch、地址角色和
callee parameter substitution 寻找结构，允许 Nop、return 位置变化、额外参数和额外捕获。
四行块宽是 A53 寄存器与 NEON kernel 的 target cost 选择。outer lower 为零的事实由
persistent fusion producer 证明并通过内部 metadata 传递，consumer 同时验证对应 induction
的 reaching definition 未被改写。

### Pure-call effect

删除了 `stable-read-atomic-cache` 字符串 metadata 对纯度分析的直接豁免。所有函数都必须
通过结构化 body/call-graph effect fixed point。

## 保留

下列本范围新增或修改的优化以通用语义/目标条件触发，未发现测试身份或固定整算法轮廓：

- `dead-global-store`：闭世界对象 use/escape 和副作用审计；
- `local-array-init`：完整覆盖、先写后读、escape 和 terminating guard 证明；
- `pure-call-cse`：结构等价、read set 和跨过程 scalar write effect；
- `axis-swapped-shadow`：二维 concrete object 的闭世界 alias/escape、affine axis-swap 和
  profitability；
- persistent/partitioned parallel fusion：canonical induction、capture、worker write-set、
  partition/alias proof 和运行时 fallback；
- AArch64 immediate、constant multiply、pair load/store、address mode、register allocation
  和 scheduling：只读取 MachineIR、liveness、ISA legality 与 Cortex-A53 cost；
- pthread runtime、A53 timeout helper 和测试缓存：不参与优化选择。

## 验证

审计后的当前版本完成：

- CMake 全量构建；
- optimizer static compliance audit；
- optimizer compliance：`54/54`；
- Apple AArch64 O0 functional + h_functional，4 线程：`140/140`；
- Apple AArch64 O1 functional + h_functional，4 线程：`140/140`；
- Apple AArch64 O1 performance，单线程、30 秒上限：`60/60`，无 timeout。

performance 报告位于构建目录
`build/compliance-audit-performance.csv`。它用于正确性覆盖，不作为删除高风险 pass 后的
性能基线。

## 当前结论

不能对整改前的 `133311f` 声称“所有新增优化均严格泛化”。对当前源码可以确认：

1. 审计发现的整算法模板已经不可构建、不可注册、不可显式启用；
2. 两处数组形参别名错编译风险和一处 metadata effect 后门已修复；
3. 保留的矩阵特化以常见计算范式和语义角色为依据，最窄的 row-block matcher 已泛化；
4. 自动审计能阻止已退役 matcher 名称、测试身份、源码路径和高层固定 statement 轮廓回流。

以后新增高层 pass 必须同时提交正例、alias/escape 反例和至少两种变形正例；仅把性能样例
改名或缩小不能作为泛化测试。
