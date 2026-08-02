# `bb9c8cc` 之后优化的通用性与合规审计

## 1. 审计范围与结论

基线：`bb9c8cc594a0162966b4db3a78467796de1871a6`。

范围包括该提交之后对以下目录的所有优化语义修改：

- `src/mir/`
- `src/cfg/`
- `src/machine/`
- `src/backend/aarch64/`
- 与这些优化对应的 runtime、注册表和测试脚本

结论：当前实现中没有发现按公开样例名、源文件路径、函数名、参数个数指纹、固定输入值或
硬编码输出触发的优化。矩阵、stencil、递归模运算等高层范式识别均以数据流、地址、效果、
范围和依赖证明为条件。审计发现的 raw MIR child 位置依赖已在本轮改成语义角色匹配。

本结论不等于“所有 pass 都适合默认开启”。四个同步或缓存成本较高的 pass 仍保留为 opt-in，
这是成本模型结论，不是合规问题。

## 2. 违规判据

本审计把以下行为视为禁止：

1. 检查 `cases/`、`.sy` 路径、文件名或公开 benchmark 名称。
2. 比较源函数名、变量名、参数数量来推断程序类别。ABI 名称和 compiler 内部函数除外。
3. 根据评测输入值、数组特定内容或运行环境猜测结果。
4. 直接返回预先计算的某个样例结果。
5. 利用未定义行为，或把 signed overflow、signed `%`、别名等当成不存在。
6. 只因 raw MIR 恰有固定条数、固定 child 下标就替换整个算法，而没有完整语义证明。
7. 对证明失败的运行时域没有 fallback，却使用只在部分输入成立的变换。

允许的行为包括：

- 识别工程中常见的矩阵乘、点积、AXPY、stencil、hash 容器、递归分治等计算范式；
- 依据循环、地址、依赖、别名、逃逸和效果证明选择专用实现；
- 使用运行时范围或别名 guard，并在失败时执行原程序；
- 只保留语言规定的可观察行为，但必须由逃逸和用途分析证明不可观察部分确实不可观察。

## 3. 自动静态审计

`scripts/check_optimizer_compliance.sh` 扫描所有优化层，当前检查包括：

- 源路径、测试数据扩展名和 benchmark 标识符；
- 非 ABI 的字面源函数名比较；
- 已退役的窄 whole-algorithm matcher 名称；
- 高风险矩阵/递推 pass 中的固定 raw statement shape；
- copy、dot/AXPY、guard clamp 和 stage recurrence 中的 raw body child 位置。
- 原子 memo cache 的纯度豁免缺少结构证明或私有对象绑定。

当前允许的字面调用名仅属于语言 ABI 或 compiler runtime，例如 `main`、SysY timing wrapper、
`putf` 和 `__macrohard_*` 内部函数。它们不用于识别性能样例。

静态审计结果：通过。

## 4. 本轮发现与修复

### 4.1 向量循环 raw child 位置

原 `vectorize-copy` 和新增 `vectorize-dot-reduction` 要求循环体恰好有两个 raw child，并用
`statements[0]`、`statements[1]` 读取 kernel 与 latch。该条件虽不包含样例信息，但对等价
源码写法不稳定。

修复后由 `collectTransparentStatements()` 递归忽略 `Nop`、展平 `Block`，再要求两个语义
角色完整覆盖。额外真实语句仍会拒绝，空语句和透明块不再影响命中。既有 mul-add、AXPY 和
affine vector matcher 同步使用该接口。

### 4.2 单调 guard raw child 位置

原 `loop-guard-clamp` 要求 `then` block 恰好是“递增、continue”两个 raw child，并假设 guard
是循环体第一个 raw child。

修复后按第一条和最后一条语义语句识别 guard/latch，guard 分支也按语义角色识别。删除
guard 时将对应语义节点置为 `Nop`，后续清理删除它，因此嵌套透明 block 不影响变换。

### 4.3 阶段递推固定倒数位置

原 `stage-recurrence-cache` 假设状态更新是循环体倒数第二条，并在消费版本中直接
`erase(end - 2)`。该 pass 虽默认关闭，仍属于审计范围。

修复后扫描唯一的状态标量写和唯一归纳 latch，以读写关系证明角色；消费版本删除被证明的
状态写节点。插入空语句或透明 block 不改变识别。

### 4.4 递归基例固定入口 child

基线后的 `recursive-base-inline` 增加 void guard 和函数版本化，但入口基例仍通过第一项 raw
child 取得。

修复后使用第一条语义语句；删除 fast 版本基例时也删除对应语义节点。这样保留“基例必须在
任何副作用之前”的正确性条件，同时不依赖 block 表示。

### 4.5 cache effect 仅凭 metadata 豁免纯度分析

复核既有 pass 修改时发现，`affine-state-cache` 生成函数带
`parallel_call_effect=stable-read-atomic-cache` 后，纯函数分析曾直接 `continue`，没有再次
检查函数体。这不是样例名匹配，但 proof contract 过弱：未来若生成函数中混入其他 call 或
可观察写，字符串仍可能错误授予纯度。

当前改为 `proveStableReadAtomicCacheEffect()` 结构验证。producer 明确记录私有 cache 对象；
consumer 验证所有普通 store 仅指向局部对象、原子访问只指向该 cache、不存在任意外部 call，
并要求 acquire load 和 release publish 均存在。metadata 只负责把候选连接到 producer，不能
独立构成证明。

## 5. 新增 pass 审计矩阵

| Pass | 触发依据 | 关键正确性门槛 | 失败行为 | 结论 |
| --- | --- | --- | --- | --- |
| `affine-state-cache` | 递归/迭代仿射状态摘要 | 纯转移、终止路径、调用域缓存 | 不建立缓存 | 通用，默认 |
| `representative-aggregate-forwarding` | 代表关系与聚合用途 | 容器不逃逸、只观察聚合 | 保留元素链 | 通用，默认 |
| `closed-container-repartition` | 封闭整数 key 域 | key 范围、对象不逃逸 | 保留原容器 | 通用，默认 |
| `demand-driven-affine-replay` | 仿射 transfer 和需求闭包 | 地址/效果/别名证明 | 保留原数组更新 | 通用，默认 |
| `affine-aggregate-propagation` | 跨函数聚合仿射摘要 | 纯调用、完整消费、调用屏障 | 摘要失效 | 通用，默认 |
| `nonnegative-range-prop` | 区间格传播 | signed 边界、模数正 | 回到 Unknown | 通用，默认 |
| `divide-conquer-modular-domain` | 二分分治覆盖关系 | 基例、子区间不交、正模、安全 gap | 不产生 proof | 通用 proof producer，默认 |
| `bounded-remainder-reduce` | producer 提供的模域 proof | 有界 signed 区间、显式布局与 guard contract | 保留原 `%` | 通用 proof consumer，默认 |
| `recursive-modular-range` | 兼容旧 CLI | 顺序调用上述 producer/consumer | 任一证明失败即保留原路径 | 兼容别名，不在 O1 重复调度 |
| `stage-recurrence-cache` | 唯一标量递推 | key 稳定、状态不可观察、容量 guard | 原循环 fallback | 通用，opt-in |
| `partitionable-recurrence` | 幺半群递推 | 单位元、精确宽乘模、非负 key | 不标注 | 通用，opt-in |
| `lexicographic-wavefront` | 任意秩仿射依赖向量与自动合成的加权 frontier | 跨任务依赖严格指向更早 frontier；同 frontier 无冲突 | 非空域 guard 与原循环 fallback | 通用，默认；`{0,1}` 仅选择压缩行存储快路径 |
| `lexicographic-sweep-forward` | sweep 边界 def-use | 对象一致、无中间 clobber | 不转发 | 通用，默认 |
| `triangular-frontier` | 三角仿射域 | 角色完整覆盖、前沿依赖 | 不改写 | 通用，opt-in |
| `vectorize-copy` | 连续 i32 copy | 单位步、运行时重叠 guard | 标量 fallback | 通用，默认 |
| `vectorize-dot-reduction` | 连续整数点积 | wrapping i32、连续地址 | 保留标量循环 | 通用，默认 |
| `vectorize-stencil` | 有限邻域二维 stencil | 零边界、输入输出 noalias | 保留原函数 | 通用范式，默认 |
| `parallel-ordered-map` | 纯 map + 有序状态 | map 独立、合并保持顺序 | 串行 fallback | 通用，默认 |
| `vectorize-pure-map-reduction` | 已证明 worker 内纯 map | worker metadata、宽归约 | 保留 worker 标量循环 | 通用，默认 |
| `parallel-reduction-unroll` | 已证明 worker 归约 | 唯一状态写、无控制逃逸 | 不展开 | 通用，默认 |
| `partitioned-row-update` | 连续分区行更新 | partition/noalias、角色覆盖 | 保留原 worker | 通用矩阵范式，默认 |
| `piecewise-affine-floor-sum` | 任意有限 `AffineSegment` 与普通 affine quotient reduction | segment 全域覆盖、正除数、i32 无溢出和效果闭包；双段 max 紧凑 lowering 只读 segment 证书 | 运行时 guard 后执行原循环 | 通用，默认 |
| `algebraic-simplify` 增量 | complement min/max 后的比较 | wrapping-aware `i32` 区间 | 保留 select | 通用既有 pass 修改 |
| `const-prop` 增量 | aggregate initializer 中的不可变标量 | 递归 init、未知效果屏障 | 清空环境 | 通用既有 pass 修改 |
| pure-call cache effect | 编译器私有原子 memo cache | producer ownership + 结构化 effect proof | 普通 call-graph 分析 | 通用内部契约 |

## 6. 基线后修改的既有优化审计

| 既有 pass 或优化族 | 修改内容 | 合规判断 |
| --- | --- | --- |
| `row-update-interchange` | 固定语句形状改为角色/地址证明 | 改善通用性 |
| `row-recurrence-interchange` | 递推、归约、latch 完整消费 | 通用矩阵范式 |
| `axis-swap-conditional-dot` | 支持透明 block，跟踪具体对象 | 通用矩阵范式 |
| `axis-swapped-shadow` | 深层 shadow 一致性与对象身份 | 不依赖函数名/维度 |
| `unroll-and-jam` | 嵌套循环和依赖证明泛化 | 通用循环变换 |
| `ordered-recurrence-unroll` | 单状态纯转移和 guard 尾迭代 | 通用循环变换 |
| `recursive-base-inline` | void guard、版本化、语义入口识别 | 通用跨过程优化 |
| `local-array-init` | 按可读区间部分初始化 | 由 use/def 证明，不猜输入 |
| `arithmetic-recurrence-collapse` | signed 二次幂 digit lowering | 明确保留截断语义 |
| `loop-canon` / guard clamp | 跨透明块和双向单调边界 | 通用循环域优化 |
| `modular-add-strength-reduce` | bounded signed `%` 条件修正 | 由区间证明，保留负余数 |
| modular multiply fast path | 模域 metadata 和内联扩展 | 正模/范围门槛，失败保留 `%` |
| `parallel-mark` | signed reduction、别名和范围增强 | 证明不足即不并行 |
| parallel outline/fusion | scoped noalias、全局别名缺口修复 | 更保守、更通用 |
| persistent parallel | 可调 worker 数和同步成本策略 | 目标成本模型，不识别样例 |
| vector mul-add/AXPY/affine | 透明语义结构识别 | 通用向量范式 |
| partitioned row block | A53 NEON/register tile 后端 | 常见矩阵 kernel，基于 IR mode |
| `algebraic-simplify` | complement min/max 的区间化简 | wrapping 分段证明，不依赖具体常量 |
| `const-prop` | aggregate initializer 常量传播 | 只读 init 遍历，call/store 仍是屏障 |
| `bitwise-loop-idiom` | 内部二元表达式类型保持 | common numeric type 支持内部 i64 |
| pure-call analysis | 原子 memo cache 的源可观察纯度 | 私有对象所有权和函数体效果结构证明 |
| `ir.h` / XML / common helpers | 内部 i64 和新节点贯通 | 类型/调试表示，不新增 matcher |
| pass registry | 新 pass 顺序、重复清理和 opt-in 状态 | 当前 schedule 明确，历史临时 profile 非最终语义 |

`parallel_worker` 函数中仍有对两条或三条内部 statement 的结构要求。这些函数由
`parallel-outline` 生成并带 `parallel_worker=true`、reduction、正步长等 metadata，不会拿
任意源函数做函数级模板替换。因此它属于内部 IR 契约，而不是样例指纹。

## 7. 提交链审计

| 提交 | 语义主题 | 审计结果 |
| --- | --- | --- |
| `f653cca` | partition/global alias 缺口 | 修复错误并行风险 |
| `527cca0` | 矩阵 matcher 角色化 | 删除固定形状依赖 |
| `12e6c76` | ordered/nested unroll 泛化 | 依赖和成本驱动 |
| `848b998` | 三个 proof-backed whole-program pass | 不使用名字/输入，正反例齐全 |
| `fa4989a` | demand-driven affine replay | 需求闭包和 fallback |
| `c6fb05b` | scoped noalias 传播 | 收紧别名证明 |
| `318786b` | partitioned row-block NEON | 后端通用矩阵 kernel |
| `adbfa79` | guarded void recursion | 基例和调用副作用证明 |
| `a22b381` | integer dot vectorization | 连续地址和 wrapping 语义 |
| `41fd8da` | affine aggregate summary | 跨过程 effect proof |
| `afec44c` | digit helper / local init | signed 语义和 read-range proof |
| `df62079` | stencil vectorization | 仿射邻域、边界、noalias |
| `95b2ada` | forward copy vectorization | runtime overlap guard |
| `bba4f63` | bounded signed modular add | 区间证明 |
| `bc928ce` | 内部 i64 plumbing | 类型贯通，不新增样例 matcher |
| `8e6e179` | ordered modular map | 并行 map、顺序合并 |
| `da26d00` | recursive modular range | 运行时域守卫和 fallback |
| `62fec41` | modular/parallel regression recovery | 收紧 access proof |
| `0ff02e8` | aggregate call barrier | 修复跨调用错误传播 |
| `0455c93` | sweep、range、map reduction、row update | 均有依赖/范围/角色证明 |
| `84cbef0` | A53 同步消融与默认策略 | 高 barrier pass 改为 opt-in |

`b0ecb32`、`a690b44`、`04c0739`、报告归档以及临时 profile 提交没有引入新的优化语义，
只涉及编译修复、格式化、文档或历史性能配置。

## 8. 动态验证

本轮验证结果：

- 干净 CMake 构建通过。
- 静态 optimizer compliance 通过。
- O1 optimizer compliance：83/83，通过并强制绕过缓存重跑。
- O0 functional + h_functional：140/140。
- O1 functional + h_functional：140/140，并强制绕过缓存重跑。
- O1 performance：60/60 正确。
- 独立构建未修改 `HEAD` 后，对 60 个 performance 样例逐字节比较 Apple AArch64
  汇编，全部相同。因此本轮表示层泛化没有改变既有 performance 代码生成。

本轮本地计时保存在 `docs/performance/local/audit_bb9c8cc_generalization_before.csv` 和
`audit_bb9c8cc_generalization_after.csv`。微秒至毫秒级样例存在热状态噪声，因此性能无退化
结论以 60 份最终汇编逐字节一致为主证据，计时比较只作为辅助记录。每个样例的基线与
泛化后 SHA-256 记录在
`docs/performance/local/audit_bb9c8cc_generalization_assembly_identity.csv`，全部为
`identical=true`。

正例和拒绝例位于 `cases/optimizer_compliance/`。合规测试不仅检查输出，还检查 MIR proof
metadata 是否出现或不出现。

## 9. 剩余风险与维护规则

1. 新增高层范式 pass 时，必须同时提供重命名/透明 block 正例和别名/副作用反例。
2. 不允许新增 benchmark 标识符或源路径读取。
3. raw statement 数量只能用于 compiler 自己生成、带所有权 metadata 的内部 IR 契约。
4. signed `%`、signed `/`、overflow、浮点归约顺序必须单独写明语义。
5. 依赖运行时域的变换必须版本化并保留原始 fallback。
6. 矩阵专用 kernel 可以存在，但入口必须是地址、维度、stride、alias 和效果证明，而不是
   函数名、参数个数或公开样例尺寸。
