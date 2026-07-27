# 优化通用性与竞赛合规说明

本文记录优化器的触发依据、正确性边界和自动审计规则。目标是保证每个优化都对一类
满足可证明语义条件的程序成立，而不是根据公开测试的身份、输入或环境猜测程序行为。

## 1. 强制原则

优化决策只能读取当前编译单元的 IR、目标架构、优化级别和显式 pass 配置。

- 不读取源码路径、用例目录、`.in/.out`、运行时输入或历史运行结果。
- 不用函数名、变量名、字符串内容、参数个数或常量组合推测测试用例身份。
- 不硬编码测试结果，不在编译期执行依赖未知输入的程序。
- 不利用有符号溢出、越界、除零等未定义行为证明等价性。
- 投机转换必须有运行时 guard；guard 不成立时执行未经替换的原程序。
- 固定阈值只能表达代码尺寸、寄存器压力、缓存预算或 ISA 限制，并且对所有程序一致。

允许的名称使用只有两类：

1. 当前函数名用于识别自递归边，这是调用图语义，不与字符串字面量比较。
2. `main` 和 `_sysy_starttime/_sysy_stoptime` 等精确名字用于语言入口与 SysY ABI。
   它们不用于识别测试类型。内部临时符号包含原函数名仅为避免符号冲突。

## 2. 已泛化的高风险优化

### 2.1 二进制按位重构

`bitwise-loop-idiom` 不按函数名、参数数量、局部变量顺序、语句总数或固定 AST 条件
写法触发。它先建立独立的 `BitwiseLoopProof`，通过 def-use 和唯一写入关系识别两个
输入的 `% 2` 取位、对应 `/ 2` 更新、位权翻倍、结果累加和计数递减，支持任意额外参数、
局部声明重排、透明 block/Nop 以及 1 到 32 位的 `and/or/xor` 重构。

循环谓词不是由某几个运算符模板猜测。取位在非负 guard 下被证明只可能为 0 或 1 后，
证明器对两个位的四种组合完整求值；真值表必须精确等于 AND、OR 或 XOR。循环计数器
还必须从 `[1,32]` 常量开始、每轮唯一减一且无跳出，才能证明固定迭代次数。

快速路径只在两个输入均非负时启用；少于 32 位时显式加低位 mask。循环中出现任何
未识别副作用、重复/额外写入、错误数据依赖顺序、其他真值表或额外控制流都会拒绝转换。
`bitwise_truth_table.sy` 验证不同等价语法仍可证明，
`bitwise_reject.sy` 验证非目标真值表和错误位权顺序不会获得 proof metadata。

### 2.2 通用算术递推证明

`arithmetic-recurrence` 先建立与具体变换解耦的 `ArithmeticRecurrenceProof`。证书包含
递推种类、状态角色、状态转移、递减量、不变量、副作用闭包、运行时 guard 策略和额外
事实。证明器不检查 statement 总数、固定下标、标识符名字或声明时初始化的语法形状；
共享语义扫描器忽略 Nop 和透明 block，以 opcode、scalar def-use、控制流、顺序和唯一
写入建立证明。

当前框架支持五类递推：

- **Euclidean GCD reduction：** 证明 `(a,b) -> (b,a%b)`，除数由 loop guard 保证非零，
  余数临时量必须是 loop 内 private scalar，其他可执行语句均拒绝。
- **binary modular exponentiation：** 证明 identity accumulator、奇数位乘入、base
  平方和 exponent 除二的完整状态转移与顺序。当前只写证明 metadata；任何变换消费者
  还必须证明 exponent 非负并保持源语言溢出语义。
- **checksum reduction：** 证明单一 accumulator 以 `+` 或 `^` 合并无副作用贡献，
  induction 独立推进，贡献内存在循环中只读。它保持有序 reduction，不擅自使用浮点
  结合律。
- **polynomial rolling hash：** 证明 `h = h*base + contribution` 的有序 affine
  recurrence，可选 source-level modulus；base、modulus 和 contribution 均不读取或
  写入 accumulator。
- **binary modular multiply：** 证明下列递归和循环 double-and-add 形式，并且是目前
  唯一消费证书执行语义改写的子类。

模乘证明包括以下两类等价实现：

- **递归 double-and-add：** `b == 0` 的零基例、唯一的 `b / 2` 自递归、递归结果
  double-and-mod，以及由 `b % 2` 控制的可选加数。`b == 1` 基例是可选的；`b / 2`
  可以直接作为实参，也可以先写入唯一临时量；self-call 可以出现在 local initializer
  或后续 scalar store。其他递归参数必须逐项原样传递。
- **循环 double-and-add：** result 从零开始，`while (b != 0)` 每轮按奇偶可选执行
  `result = (result + a) % m`，随后唯一执行 `a = (a + a) % m` 和 `b = b / 2`，
  最后返回 result。累加必须发生在翻倍和除二之前；交换成“先翻倍再累加”会被拒绝。

MacroIR 层将 `%2`/`&1`、`/2`/算术 `>>1`、`x+x`/`x*2` 视为候选规范形；它们只有在
非负 guard 和无溢出范围证明同时成立时才参与等价改写。

两种形式都要求所有可执行 statement 被某个语义角色消费；call、数组写入、额外状态
更新、重复定义和错误顺序均拒绝。参数顺序和数量、声明顺序、加法操作数顺序、奇偶
分支方向均不固定，识别不读取函数名、变量名、文件路径或测试输入。

快速路径使用 64 位乘积后取模，并保留原函数/循环作为 fallback。共同 guard 要求被乘数
和乘数非负、模数在 `(0, 2^30]`。递归形式另要求
`被乘数 + 模数 - 1 <= INT32_MAX`，因为递归只 double 已归约的 partial；循环形式直接
double 初始被乘数，因此使用更严格的 `被乘数 <= INT32_MAX/2`。guard 分开表达真实
中间值范围，不利用有符号溢出。

`modular-multiply-idiom` 仍可作为旧命令行名称使用，但只是
`arithmetic-recurrence` 的兼容别名；O1 默认 pipeline 使用通用名称，禁用旧名称也会
禁用整个通用证明 pass。

### 2.3 纯递归记忆化

`memoize-pure-recursion` 只接受无循环、无外部调用、无可见内存写入、至少含两个自递归
调用，且存在共同严格递减状态分量的整数纯函数。参数个数不再作为测试特征限制；哈希
表大小由统一的 256 KiB 缓存预算模型计算。

缓存按动态最外层调用划分 generation。递归层共享当前 generation；每次新的外层调用
都会获得逻辑空缓存，因此同一函数可被任意调用点、循环或多次顶层调用安全使用，全局
只读状态在两次调用间变化也不会复用旧结果。generation 达到 `INT32_MAX` 时先清 tag
表再回到 1，避免利用整数溢出。开放寻址探测有统一上限，冲突时回退到原计算。

## 3. Structured MacroIR 审计

### 3.1 转置关系驱动的条件点积

`axis-swap-conditional-dot` 是结构化循环优化，不识别测试名称。它只在 MIR 同时证明以下
条件时触发：

- 两个从零开始、单位步长的完整循环，将一个全局矩阵逐元素赋值为另一个不同全局矩阵
  的转置，且静态维度相容；
- 完整转置与候选归约之间不存在 call，也不存在对任一矩阵的写入；
- 归约循环具有相同静态范围，四个输入地址均可直接或经已证明转置关系变成连续行；
- guard 精确为 `(x * y) % 2 == 0`，更新为写入从零初始化的私有整数标量的乘加；
- 乘法与加法继续采用语言的 32 位回绕语义。回绕乘积的最低位等于两个操作数最低位
  的与，因此 NEON 奇偶 mask 与原有符号余数判断等价。

转换后的 MIR 带有
`axis_swap_relation="proven_complete_no_intervening_write"`。动态输入且与函数名无关的
回归用例位于 `cases/optimizer_compliance/transpose_conditional_dot.sy`。

| Pass | 通用触发依据与保守边界 |
| --- | --- |
| `memoize-pure-recursion` | 纯度、调用图、状态单调性和统一缓存预算；缓存按调用隔离。 |
| `repeat-reduction` | 与迭代变量无关的重复块和唯一加法 reduction；拒绝 call、外部写入和控制转移。 |
| `repeat-modular-add` | 常量正增量/模数的完整 stepping 循环；i64 摘要受首步无溢出 guard 保护，否则执行原循环。 |
| `bitwise-loop-idiom` | 第 2.1 节的数据流证明和非负 guard。 |
| `arithmetic-recurrence` | 第 2.2 节的通用 state、transition、measure、invariant、effect-boundary 证书；覆盖 GCD、powmod、checksum、polynomial hash 和两种 modular multiply，不读取 statement 数量。旧名称 `modular-multiply-idiom` 仅为 CLI 别名。 |
| `inline-modular-multiply-fastpath` | 只消费 `arithmetic-recurrence` 中 modular-multiply 证书已证明的参数角色和 const scalar 模数；调用实参无副作用，快速路径由完整范围 guard 保护，失败时调用原函数。当前因稳定收益不足默认关闭。 |
| `inline-tail-recursive` / `tail-recursion` | 自递归尾位置、参数替换和通用代码增长预算；内联复制保留 backedge 语义 metadata。 |
| `guarded-recurrence-batching` | `ArithmeticRecurrenceProof` 的通用 guarded exact-shift consumer。扫描已证明 tail backedge 的并行状态转移，不读取函数名、参数数量或固定位置；接受任意 `2^s` 精确除法/算术右移、`% 2^s` 或等价 low-bit mask guard、零个或多个互相独立的 `state += invariant_delta` / `state -= invariant_delta`，其余状态必须恒等。批次数为 `floor(ctz(value)/s)`；另从 `function_loop`/`tail_call_inline` 入口证明每轮被跳过的路径只含由非零可整除事实决定的 base guard。零值执行原 backedge；guard/divisor 不一致、非二次幂、delta 读取演化状态、入口副作用、未知路径条件或可能在 run 中间成立的退出均拒绝。旧的单一 `/2 + count+1` matcher 与名称已删除，并由静态审计禁止恢复。 |
| `recursive-base-inline` | 可证明的无递归基例表达式；不匹配函数名字面量。 |
| `inline-simple` | 纯表达式/条件返回、调用图无环和表达式成本预算。 |
| `const-fold` / `const-prop` / `nonzero-prop` | IR 常量与结构化控制流事实；call/store 处保守失效。 |
| `exact-divisibility` | 仅在支配路径已证明 `x % 2^k == 0` 且 `x` 尚未改写时，将对应有符号除法标为精确算术右移；正负数均保持向零取整语义。 |
| `algebraic-simplify` | 整数/浮点运算恒等式；删除操作数前检查副作用。 |
| `cf-simplify` / `dce` | 常量控制流、可达性、use 和副作用。 |
| `local-array-init` | 仅处理静态一维局部数组的递归全零初始化。下沉要求声明到终止 guard 间只有同组声明/Nop，且 guard 条件和退出分支都不读取或逃逸对象；删除要求直接 store 或 canonical unit-step loop 在任何读取前连续覆盖全部元素。未知下标、非单位步长、call、复杂控制流、覆盖缺口和先读后写一律拒绝。小型必要清零只在 StackObject、常量字节数且 4 字节整除时改写为零寄存器 store。 |
| `copy-store-back` | 同一标量/地址的数据流与中间无 clobber 证明。 |
| `append-only-aggregate` | 闭世界审计 append-only 链的 link/value 数组：只允许 prepend、按 key 查找和最终加法规约。重复 key 的新节点不再物化，而以语言规定的 i32 回绕加法更新代表节点；任何节点身份、遍历次序或 payload 的额外观察都会拒绝。 |
| `closed-hash-range-widen` | 证明 `% modulus` helper 的 key 参数及全部调用均直接形成 bucket 下标；其他参数必须与返回无关。mutable modulus 还必须恰好一次赋值，并在同一 owner 的所有字典调用前完成。bucket 的模块级所有访问都使用对应 hash 结果，并且 key 比较、链推进和 prepend 保持完整字典语义。只有隐式零初始化的一维 bucket 可改用不超过容量的最大二次幂 mask；不读取函数名、输入值或固定源码形状。 |
| `sparse-affine-array-demand` | 对闭世界一维 i32 数组证明逐点初始化、唯一 mixed-radix 单射 copy transfer 和稀疏只读消费。目标地址由循环域唯一反解，按严格递减词典序追踪 reaching definition，再逆序组合调用；额外数组观察、冲突写、未知调用、非稳定 bound 或副作用表达式均拒绝。快速路径受统一 `calls * demands <= initialization / 8`、4096 上限和逐调用 `inner_extent <= INT_MAX / outer_extent` 无回绕验证保护，并在改变数组前决定是否执行完整顺序 fallback。实现不读取 statement 数量、固定位置、函数/变量名、源码路径或运行时输入模式。 |
| `observable-storage-contract` | 对闭世界三维 i32 全局证明：先由零起点矩形循环写入同一 scalar 常量，随后由正向词典序 sweep 唯一更新，每次更新只读取当前点三个轴上偏移为 `-1/0/+1` 的纯表达式，循环后只通过 `putarray` 观察有限个二维切片。按词典序判断每个读取来自“已更新 ring plane”还是“尚未更新的初始化常量”，把原三维对象收缩为两个平面，并只为实际观察的切片保留快照。动态初始化、额外 load/store、对象逃逸、未知 call、非 canonical loop、越界 affine offset 或 sweep 中副作用均拒绝；不读取标识符、固定维度、statement 数量或测试输入。 |
| `terminal-matrix-aggregate` | 闭世界证明二维 i32 中间矩阵只经历四阶段：条件点积行生产、每行 signed minimum 广播、按源顺序原地轴交换取负、最终 i32 加法规约。由原地写入顺序推出最终标量恒为各行 minimum 之和的相反数；条件点积保持每列原始 reduction 顺序，只把 2D 结果收缩为 1D 行摘要。要求完整轴交换关系、方阵同域、minimum 初值为 `INT_MAX`，且矩阵无任何额外读取、写入、逃逸或未知调用。正例改名并使用 5x5 数据以覆盖 SIMD 标量尾部；反例只增加一个最终矩阵元素观察，证明器必须完全拒绝。 |
| `axis-swapped-shadow` | 对 concrete 二维全局数组做闭世界 escape/alias/call 审计。一般要求热 canonical loop 同时存在行连续流和至少两个轴交换读取流；对至少有两层外循环、两个维度均不小于 256 的深层 reduction，也允许一个轴交换流。函数入口完成一次全量同步，普通 store 同步镜像；若先前 `row-update-interchange` 已把整行更新改成连续 VectorAxpy，则保留该 NEON 更新，并在整行最终完成后以 O(N) 循环同步 shadow，避免在 reduction 内反复镜像。 |
| `memory-cell-promote` synchronized replicas | 仅消费 `axis-swapped-shadow` 已产生的 `mirrored-store` 证明；要求原对象和镜像 store 写入结构相同的值，并分别证明循环内其余物理访问不别名。所有逻辑副本在循环内映射到同一标量，latch 前逐一写回；缺少镜像 metadata、值不一致、未知 call/alias 或中途可观察副本时拒绝。 |
| `affine-recurrence-summary` | 对无副作用、单一递归状态和一个 accumulator 的自递归函数证明每条递归边保持 affine accumulator 更新，终点只能返回 `accumulator + constant` 或与 accumulator 无关的纯常量。所有 mutable scalar 配置必须在唯一 owner 中、所有调用之前恰好写一次。变换生成迭代 resolver 和有界反向路径压缩；单个 i32 原子字同时编码 kind 与可表示的非负摘要，release store 发布、acquire load 查询。不可编码的负值或过大 offset 只跳过缓存，不改变返回值；正例包含负常量回退。状态越界、额外状态、后续配置写、未知 call、依赖 accumulator 的控制流或非 affine 更新均拒绝。固定表和路径容量是统一资源预算，不读取函数名、程序参数值或测试输入。正例 `affine_recurrence_summary.sy` 改名并包含 constant/affine 两种出口；反例 `affine_recurrence_summary_reject.sy` 仅增加调用间配置改写，证明器必须拒绝。 |
| `axis-swap-conditional-dot` | 第 3.1 节的完整转置、无 clobber、连续地址和整数奇偶归约证明。 |
| `loop-canon` | 初始化、条件和 latch update 的归纳变量关系，仅写分析 metadata。 |
| `loop-guard-clamp` | 对 strict increasing unit-step loop，将前置 continue guard 规范成 exclusive lower/upper。只在边界与 loop bound 无副作用、循环内不变，且其余 body 无 call 或 escaping control 时抬高 lower/压低 upper；饱和处理 inclusive `INT_MAX`。upper clamp 后恢复原 induction 退出值，只有全函数扫描证明该值死亡时才省略。 |
| `fixed-point-loop-collapse` | O1 默认启用。只处理静态长 trip-count 且计数器在循环后死亡的确定性循环。闭世界调用图汇总所有持久写入，拒绝外部调用、递归和数组形参别名；复杂状态在运行时逐标量、逐数组元素比较连续两轮的完整状态，只有证明达到固定点才跳过余下迭代，否则从第二轮状态继续原循环。 |
| `licm-lite` | 循环定义集、纯表达式和无未知内存读取。 |
| `pure-call-licm` | 闭世界递归纯度 fixed point、循环定义集和首个必执行表达式；生成零次循环 guard，CFG 层禁止投机移动 call。 |
| `pure-call-cse` | 闭世界递归纯度 fixed point 与完全结构等价。跨 statement 候选只含标量输入，并携带 read set；scalar store 只杀死读取被写名字的缓存。调用图另行汇总可变标量全局写，可证明只修改数组/内存的模块内调用不会杀死纯标量表达式。含数组 load 的参数只允许在同一 statement 的唯一写生效前做 snapshot CSE，绝不跨 statement。正例覆盖跨数组写复用和同 store 数组读取 snapshot，反例覆盖真实 scalar clobber。 |
| `persistent-parallel-fusion` | 仅显式 opt-in。闭世界识别“顺序外层 + 独立并行内层”，构造有序 barrier worker；因 Cortex-A53 官方评测中逐轮 barrier 显著慢于原 dispatcher，已从 O1 默认管线移除，但保留独立合规测试和实验入口。 |
| `ordered-recurrence-unroll` | 仅处理 MemorySSA 已证明可提升的固定数组单元；条件读取旧单元值、分支执行不读取旧值的 replacement store、两个以上归纳相关数组 load，且无 call、内层循环、数组 store 或整数除法。两次迭代严格按源顺序执行并保留原循环作为尾部。 |
| `row-recurrence-interchange` | 不读取 statement 数量/固定位置、函数名、参数数量或标识符拼写。按 def-use 发现两个 constant-lower unit-step canonical loop、初始化/latch、`VectorMulAdd` payload 和可选正向/continue guard；允许 row/reduction 上界不同。要求矩形域、vector count 不随两层 induction 变化、destination 具有非零 affine row partition 且不读 reduction、source 不读 row。destination 与只读根由全局/局部对象身份或所有调用点的 concrete-array noalias fact 分离；source/coefficient 之间允许只读 alias。guard 只能读取只读根或 destination 同一 row slice。变换保留每个元素的 reduction 顺序及 row/reduction/vector induction 退出状态。 |
| `row-update-interchange` | 匹配同一二维 i32 对象上的 `j=row..upper, k=0..row` 标量递推，证明 `k < row <= j` 后交换为 k-outer 连续行更新；系数单元、源行和目标区间互不重叠，每个元素的 k 次序及 `j/k/accumulator` 最终值保持不变。 |
| `annihilator-recurrence-skip` | 只消费已证明的 `row = row * coefficient + source` 行递推和 `coefficient == 1` identity skip；不读取生成块的 statement 数量或固定下标，而是按 reduction metadata、归纳变量、unit latch、guard、vector induction 初始化和唯一 `VectorMulAdd` 发现角色，存在无法分类的额外语句即拒绝。运行时从末尾寻找最后一个 i32 零系数，从该 annihilator 处执行原递推，无零时从原始下界执行。 |
| `vector-noalias-propagation` | 只消费 `row-recurrence-interchange` 的闭世界两两不别名证明，删除后端重复 overlap guard；不自行猜测指针关系。 |
| `arithmetic-recurrence-collapse` | 消费 `ArithmeticRecurrenceProof`，不匹配函数名、参数位置、return 形状或 statement 总数。重复有符号 2 次幂除法要求零起点 unit induction、纯且循环不变的 bound、唯一 scalar transition 和无其他可观察 effect；仅局部替换循环。CFG 用普通 compare/select/shift，先钳制非活动路径的动态 shift 再选择原值/零/商，完整保留向零取整且不产生 shift poison；不存在专用 helper/MachineOpcode。 |
| `loop-unroll` / `partial-unroll` | trip count、循环体成本、全函数增长预算和控制流限制。已经包含 `Vector*`/`ParallelFor` 语义伪指令的循环不做完全展开，避免复制大型后端 kernel 及干扰其内部 trip count。 |
| `memory-cell-promote` | 完整地址等价、range/alias 事实、无 call/冲突访存和 flush 边界。 |
| `wrap-affine` | 仅对无副作用 i32 表达式按模 2^32 收集系数，并且只在运算成本严格下降时重建。 |
| `vectorize-muladd` / `vectorize-fill` / `vectorize-axpy` / `vectorize-divadd` | 连续地址、归纳步长、完整循环体和运行时 alias/overlap guard；浮点保持原来的逐元素运算顺序，不生成融合乘加。 |
| `vectorize-affine` | 匹配两个连续 i32 source 的线性组合，要求系数循环不变且无副作用，并保留完整 overlap guard；当前因本地收益不足默认关闭。 |
| `axis-swap-conditional-row` | 在完整 axis-swap 证明上把逐输出点积改成 32 列行 kernel；语义通用且保留每 lane 的 reduction 次序，但因目标 cache 行为不佳默认关闭。 |
| `unroll-and-jam` | 不读取 statement 数量、位置、函数名或标识符拼写；按 def-use 寻找 canonical unit-step 外/内 induction、唯一 scalar recurrence、初始化、写回和 latch。支持 `iv < bound`/`bound > iv`、`Local`/`Store` 初始化、任意纯 i32 recurrence 和带常量偏移的 affine 输出维。逐维用 `inner+c < inner_bound+d <= outer+d` 等范围事实证明同对象访问分离；不同普通对象根可判 no-alias，但涉及数组形参时保守拒绝。禁止 call、额外写、escaping control 和循环变动 bound，并保留 accumulator、inner、outer 的退出值及 0/1 次 tail。 |
| `parallel-mark` | 规范循环、affine/连续行 slice、闭世界调用点参数 alias、private scalar、整数环绕 reduction，以及带范围版本化的非负模加 reduction 证明；只读 const scalar 的闭世界纯调用可在线程间执行，动态正步长模加必须有静态非负贡献证明。 |
| `parallel-modular-versioning` | 对仅缺少 signed contribution 范围证明的模加归约生成运行时版本；任一 worker 发现范围不满足时恢复快照并顺序重跑。当前因版本化开销默认关闭。 |
| `modular-add-strength-reduce` | 仅在现有非负模加版本 guard 下把 `(acc + contribution) % modulus` 改写成 add、compare 和 conditional subtract；要求两项均在 `[0, modulus)` 且 `modulus <= INT_MAX/2`。 |
| `parallel-outline` | 仅 outline 已证明的循环；按四路静态分块执行，主线程处理第 0 块、三个持久 pthread 处理其余块，短循环和线程创建失败时顺序执行或由主线程补做缺失分块。动态步长使用 64 位 trip count、正步长和 i32 端点 guard；模加贡献越界时恢复并行前快照并重跑原循环。 |
| `persistent-parallel-fusion` | 只消费已由 `parallel-outline` 证明的无归约 inner region。outer 必须是零起点、严格上界、单位 latch 的 canonical loop；body 以 def-use 角色完整分类为 inner induction 初始化、唯一 ParallelFor 和 outer latch，不检查 statement 总数。outer induction 必须恰好占一个 i32 capture，其余边界/capture 无副作用、不读取两层 induction，且 worker write-set 不得使其变化。生成一次 dispatch 和每轮 acquire/release barrier；动态规模小于两行或 64 列执行原循环，pthread 数不足时不进入 barrier，由主线程执行完整顺序 fallback。 |
| `parallel-row-interchange` | 仅匹配已 outline 的列独立 worker和完整点积归约；整数路径要求连续列地址、连续 coefficient、静态行 stride，且 coefficient 不读取目标对象。Apple 使用 8 列寄存器块，A53 使用线程私有临时行与连续 AXPY；浮点路径保留逐元素 reduction 次序。 |

部分 loop/vector idiom 会要求循环体只包含若干语义角色。这是为了证明不存在未处理的
副作用，不是用于识别测试身份。角色按 opcode、def-use、地址和控制流匹配，不按源码
行号、标识符拼写或文件来源匹配。

### 3.1 明确拒绝的窄模式

不实现 `RepeatedMulRemPow2` 一类只识别“单标量反复乘以二次幂并与自身有符号余数
相加”的闭式循环摘要。即使可为该表达式建立等价性证明，它与单个已知热点的控制流和
算术形状高度同构，缺少足够广泛的程序类别与稳定收益，容易被理解为测试特征匹配。
本地配对测试还出现一个样本退化，因而不会把它保留为默认关闭或隐藏 pass。

相关性能问题只能由常规优化处理，例如基于归纳变量和控制流事实的循环展开/分裂、
局部聚合量 SROA、SCCP、通用强度削减和目标无关的指令调度。这些转换必须分别满足
统一成本模型和完整的语义合法性证明。

## 4. SSA CFG 与 AArch64 后端审计

SSA CFG 管线只使用 lattice、支配关系、use-def、Memory clobber、自然循环和统一成本
模型，包括 SCCP、代数化简、强度削减、余数测试化简、CSE、load/store forwarding、
小菱形 if-conversion、LICM、归纳变量削减、DCE、全局标量局部化和 hot leaf inlining。
热循环中的区域内联要求调用图无环、无指针参数、callee 规模受预算约束，并拒绝
alloca、并行和向量伪指令。除常量实参区域外，也允许内联统一规模上限内、无子调用的
封闭小区域；该规则允许有状态 leaf，但不读取函数名或参数的运行时取值。内联前后运行
有界 SCCP/CFG 清理，使调用边界消失后再进行全局标量局部化。
布尔清理只规范 `select c,1,0`、`zext i1` 和与零比较的等价 def-use 链；不会根据分支概率、
输入值或源码标识符猜测条件结果。
全局标量若同时被 outlined worker 与其他函数直接访问，则禁止在这些函数中局部化；普通
非并行叶函数仍可各自在入口加载、返回前回写。这样既保留局部化收益，也保证并行调用期间的
跨函数可见性。普通调用使用逐全局量的跨过程 mod/ref 摘要：只要任意可达 callee 读取或
写入该全局量，就禁止 caller 把回写延迟到函数出口；未知外部调用保守视为访问全部标量
全局量。

后端只使用 ISA 合法性、地址模式、liveness、干涉图、spill cost、循环深度、寄存器
压力和 A53 延迟/双发射模型。`ldp/stp`、select folding、load-use scheduling 和
live-range splitting 均不读取源级名称。计时函数只用精确 SysY ABI 名称识别，不再做
`starttime`/`stoptime` 子串匹配。

常量二次幂的有符号余数 lowering 使用绝对值、低位 mask 和条件恢复符号；`% 2` 使用
等价的 parity 特例。该序列覆盖负被除数和 `INT_MIN`，并保持向零截断余数语义，不把
有符号余数错误替换为无符号 bit mask。

只读标量全局传播仅接受带静态初始化的 `const int` 对象。i64 常量除余使用标准 signed
magic-number 算法和 `smulh/msub`，SCCP 对 i64 使用完整 64 位环绕算术；运行期除数仍保留
硬件除法。自动回归使用无关命名、不同模数和大正数/负数路径验证该组合。

`main` 不作为 leaf-inline 候选，是入口 ABI 和链接可见性约束，不是性能用例判断。

运行时不变量有符号除法使用循环支配关系识别，并在 preheader 计算绝对值和 reciprocal；
循环内仍执行精确余数修正，除数为零时保留硬件 `sdiv` 路径。该变换不读取变量名或输入值。
pthread runtime 使用固定三条持久辅助线程，任务由 release/acquire generation 发布；主线程始终参与，
缺失 worker 的 chunk 由主线程补做。所有激活条件来自 trip count 和静态证明 metadata。

## 5. 自动检查与回归

```sh
scripts/check_optimizer_compliance.sh
scripts/run_optimizer_compliance_tests.sh
scripts/run_full_tests.sh
```

静态检查会拒绝优化器源码中的用例路径、输入输出文件后缀、公开 benchmark 标识符、
未审核的函数字面量比较，以及语义循环 pass 中的固定 statement 形状。定向回归覆盖
改名且交换参数顺序的 sparse affine array demand 正例和带额外可观察读取的拒绝反例、
泛化模乘、泛化低位按位重构、全局状态变化
前后对同一个四参数纯递归函数的两次外层调用、常量实参有状态区域内联、有符号二次幂
余数的正负与 `INT_MIN` 边界、重复模加的摘要与溢出 fallback，以及非负模加
并行的成功路径、贡献越界回退和初值越界回退。标准全量回归仍为 O0
functional/h_functional、O1 performance。

新增或修改 pass 时应同步更新本文，并至少提供一个结构变化后的正例和一个 guard/
alias/副作用导致拒绝优化的反例。
