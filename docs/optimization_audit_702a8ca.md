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

以下 pass 没有使用测试名或硬编码结果，但旧实现依赖过窄的完整算法轮廓，已从源码、
CMake、pass registry 和命令行 opt-in 入口退役。退役的是旧 matcher，不是优化方向：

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

高收益能力按以下顺序重建，但在新的语义证明完成前不恢复旧实现：

1. 用 call-graph effect、dominance 和 affine state transition 重建跨调用 recurrence
   summary，覆盖一般的 `result(state, depth) = affine(depth, summary(state))`；
2. 用 MemorySSA、escape、must-alias/must-not-alias 和用途闭包重建 append-only
   aggregate forwarding；
3. 用 affine access set、demand propagation 和 layout cost model 重建稀疏数组需求与
   转置/影子布局；
4. 用 observable slice、reduction tree 和 affine loop nest 重建终值矩阵聚合。

这些新分析应能被多个 consumer 复用；不会复活固定函数参数、固定阶段数量或整函数替换。

## 已修复或泛化

### 数组别名

`memory-cell-promote` 不再把不同 MIR 名称自动视为不同对象。只有明确的全局数组和函数内
局部数组对象可按对象身份区分；形参与其他地址保守地可能别名。

partition-preserving worker proof 现在接收
`computeDistinctArrayParameterPairs` 的闭世界调用点结论。若被写数组形参与另一个被访问
数组形参或直接访问的全局数组可能指向同一对象，拒绝 partitioned parallel fusion。
形参和全局对象的分离同样要求每个闭世界调用点都把该形参绑定到另一个明确的全局/局部
数组对象；未知调用实参、传入该全局自身或间接地址都会删除 distinct fact。
目标函数中被形参遮蔽的同名全局不可见，因此不进入形参-全局候选集合；否则裸名称 pair
会与两个形参之间的 pair 冲突，反而错误删除一个有效的闭世界 no-alias 结论。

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

### Persistent fusion reaching definition

旧实现只检查外层循环紧邻的前一条非 Nop statement 是否为零初始化 Store。该条件不是
等价变换的必要条件，插入独立语句会不必要地失配。当前实现改为在同一结构化 block 内
反向寻找 induction 的最近到达定义，接受零初始化的 `Local` 或 `Store`，并在遇到任何
其他可能写 induction 的 statement 时拒绝。初始化与循环之间的其他 statement 保持原位，
不参与身份识别。

`persistent_parallel_fusion_separated.sy` 在初始化和循环之间保留两次可观察输出调用，
仍须产生 partitioned fusion 和 row-block proof；这保证测试不会被 DCE 化回旧轮廓。

### 常见矩阵 matcher

补充复核发现，`parallel-row-interchange`、`row-update-interchange` 和
`axis-swap-conditional-dot` 虽然属于常见工程矩阵范式，但旧实现仍分别依赖 worker/body
的 `2/5/2` 和三层 `3/5/2` statement 轮廓。当前保留这些高收益优化，并完成语义化改造：

- 递归展开透明 Block、忽略 Nop；
- 按 canonical induction、reaching initialization、unit latch、accumulation、output
  store 和 affine address role 唯一认领 statement；
- 验证角色间必须保持的源顺序，所有未消费的可观察 statement 均导致拒绝；
- 不再用数字 statement 下标、固定 body 数量或 `back()` 推测返回语句；
- row/column/reduction/accumulator 若是可被未知调用改写的全局标量则拒绝。

`loop-canon` 同时改为递归寻找透明 Block 内的尾部 latch，并可在透明 predecessor Block
中寻找初始化，否则下游 matcher 即使泛化也拿不到 canonical 证明。

`row_update_interchange_transparent_blocks.sy` 和
`transpose_conditional_dot_transparent_blocks.sy` 改变了每层 MIR Block 嵌套，仍必须产生
对应 proof metadata。静态审计现在覆盖上述三个矩阵文件。

## Subagent 报告闭环

| 审计者 | 原报告问题 | 当前处置 |
| --- | --- | --- |
| Ptolemy | partition worker 未证明数组形参跨参数及形参-全局 noalias | `0945900` 先修复形参对；`f653cca` 扩展到形参与直接访问全局对象，未证明即拒绝。 |
| Ptolemy | `memory-cell-promote` 把不同名字当作 noalias | `0945900`：只对明确全局/局部对象使用对象身份；数组形参保守可能别名。 |
| Ptolemy / Linnaeus | partitioned row blocking 固定 callee/worker/branch/loop statement 数量和四个参数 | `78a4af5`：改为 producer metadata、induction、call/latch/address role 和任意参数 substitution。 |
| Ptolemy | persistent fusion 要求初始化紧邻循环 | `bb9c8cc`：改为 reaching-definition 证明，并新增带可观察中间调用的变形正例。 |
| Ptolemy | pure-call 直接信任 effect metadata 字符串 | `5f9ba55`：删除豁免，统一走结构化跨过程 effect fixed point。 |
| Wegener / Linnaeus | terminal matrix、sparse affine、append-only、closed hash、observable storage 是固定整算法轮廓 | `792c02d`：旧实现从源码、构建、registry、CLI 退役；高收益能力按上节语义框架重建。 |
| Wegener / Linnaeus | affine recurrence summary 固定两个参数且 effect/dominance 不完整 | `792c02d`：旧实现退役；后续以通用 affine recurrence summary 重建。 |
| Wegener | 仅使用改名/缩小 benchmark 的正例，测试证明力不足 | 新规则要求透明/独立语句变形、额外参数或等价 canonical form 正例，以及 alias/escape/effect 反例。 |
| Linnaeus | 三组默认 O1 矩阵优化仍使用固定 `2/5/2`、`3/5/2` statement 轮廓 | 保留优化，改为完整语义角色扫描；透明 Block 变形正例和静态防回归均已加入。 |
| Linnaeus | row-block 的 lower-zero 事实为字符串 metadata | producer 和 consumer 均在内部，consumer 仍验证 induction reaching definition；当前不是可伪造后门，后续可改为 typed proof record。 |

这里不把所有 `size()` 检查一概视为违规。`Binary` 的两个 operand、`Select` 的三个
operand、call 实参与 callee 形参数量一致，属于 IR well-formedness/调用契约。静态审计
针对的是高层 semantic matcher 中固定的 statement 数量与数字下标，因为后者容易把完整
源码轮廓当成程序身份。

`bitwise-loop-idiom` 和 modular-multiply recurrence 会要求闭合标量 region 内的全部
可执行 statement 都属于证明角色。这个限制用于保证函数/循环级替换不会丢失 effect，
不是按 statement 数量触发；共享 semantic scanner 已容忍 Nop 和透明 Block。它们仍比
普通局部代数变换更窄，因此保留为持续审计项，不在本文中宣称经过形式化验证。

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
- optimizer compliance：`58/58`；
- Apple AArch64 O0 functional + h_functional，4 线程：`140/140`；
- Apple AArch64 O1 functional + h_functional，4 线程：`140/140`；
- Apple AArch64 O1 performance，单线程、30 秒上限：`60/60`，无 timeout。

最新 performance 报告位于构建目录
`build/compliance-audit-performance-current.csv`。它用于正确性覆盖，不作为退役旧 matcher
后的性能基线。

## 当前结论

不能对整改前的 `133311f` 声称“所有新增优化均严格泛化”。对当前源码可以作如下有边界
的确认：

1. 审计发现的整算法模板已经不可构建、不可注册、不可显式启用；
2. 两处数组形参别名错编译风险和一处 metadata effect 后门已修复；
3. 保留的矩阵特化以常见计算范式和语义角色为依据，最窄的 row-block matcher 已泛化；
4. 自动审计能阻止已退役 matcher 名称、测试身份、源码路径，以及当前列入审计范围的
   高层 pass 重新引入固定 statement 轮廓。

这不是对整个优化器的形式化正确性证明，也不保证未来改动自动合规；它表示三份人工报告
列出的高严重度具体问题在当前版本均有可定位的删除、证明修复或变形测试闭环。启发式
静态脚本不能识别任意换名的新算法 matcher，typed proof metadata 和 bitwise/modular
region 的进一步局部化仍是改进项。旧高收益 matcher 不会以原实现恢复，只有新的通用分析
完成上述证明和反例覆盖后才会重新进入 O1。

以后新增高层 pass 必须同时提交正例、alias/escape 反例和至少两种变形正例；仅把性能样例
改名或缩小不能作为泛化测试。
