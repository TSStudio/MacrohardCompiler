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

矩阵乘、转置、stencil、分块、packing 和 affine layout conversion 是常见工程计算范式，
可以拥有专门的 profitability model 和 lowering。但识别必须建立在循环域、affine
address、dependence、alias、reaching definition 和 reduction 语义上，并容忍变量改名、
透明语句、独立语句重排、额外 invariant 参数和等价 canonical form。完整复刻某个程序的
多阶段算法顺序，不因其中包含矩阵而成为合规优化。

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

### 3.2 对称双线性收缩

`symmetric-contraction` 只消费已经形成的结构化条件点积 kernel，并重新验证其完整语义：

- 外层、内层均为相同上界的零起点单位步长循环，输出为静态方阵；
- 内层只有归约清零、一个 `conditional-dot-i32`、结果写回和归纳变量 latch；透明 block
  可以任意插入，匹配不依赖 raw child 数量或位置；
- mask 的两条行地址来自同一对象并分别由 `(i,j)` 选择，product 的两条行地址也满足
  同样关系；交换 `i/j` 后条件、乘积和逐项 i32 回绕加法顺序逐项相同；
- 输出对象与两个只读输入对象不同，所有输出写均由变换显式生成。

因此 `C[i][j] == C[j][i]` 对所有输入成立。变换令内层从 `j=i` 开始，并在写
`C[i][j]` 后镜像写 `C[j][i]`，物化结果与原完整矩阵逐元素相同。外层使用 cyclic 静态
分配平衡三角域，不改变任一元素内部的归约顺序。该 pass 不读取函数名、变量名、输入、
固定矩阵尺寸或后续输出方式。正例沿用
`cases/optimizer_compliance/transpose_conditional_dot.sy`；反例
`symmetric_contraction_reject.sy` 在每项贡献中加入只依赖一个行索引的项，交换证明失败，
必须保留完整矩形计算。

| Pass | 通用触发依据与保守边界 |
| --- | --- |
| `memoize-pure-recursion` | 纯度、调用图、状态单调性和统一缓存预算；缓存按调用隔离。 |
| `affine-state-cache` | 对任意标量整数参数的自递归函数证明一个 accumulator、一个演化 state 和任意多个递归不变量参数；accumulator 更新必须是纯 affine `acc +/- contribution`，其余状态转移不得依赖 accumulator。外部调用点必须给所有不变量参数传相同常量；可变标量配置只允许在唯一 owner 中一次写入且支配全部调用。每个对齐 i32 槽位是无辅助 payload 的完整确定编码，同 state 的竞争写必然相同，故路径压缩可用普通单字 load/store。与完全移除摘要相比仍保留数量级收益，因此 O1 默认启用。 |
| `affine-cache-fastpath` | 只消费 `affine-state-cache` 的通用证明 metadata，不检查函数名、源码位置、固定参数数量或 statement 数量。重新校验 state/accumulator 参数、缓存对象维度和容量、无残留自递归后，将函数版本化为普通对齐 load 的命中包装器与原 resolver；零槽、越界和所有未证明情况完整回退。 |
| `representative-aggregate-forwarding` | 对两个封闭的一维 i32 对象证明 singleton 初始化、代表链接 splice 和沿链接链的 wrapping-add fold。所有对象访问都必须属于已分类角色，地址不得逃逸，独立语句可重排但关键 def-use 顺序必须成立。`fresh == root` 时执行原 store 的运行时 fallback；否则把新节点 payload 直接累加到代表节点。 |
| `closed-container-repartition` | 证明纯 `% modulus` 索引函数、封闭 bucket/key/link 对象、由 bucket 头开始的 key traversal、同一 hash 下有序的 prepend 更新，以及 modulus 在所有 client 调用前稳定。非负 key 使用统一容量模型选择的二次幂 mask，负 key 保留原有 signed `%`；未知调用、地址逃逸、旁路 bucket 访问或不完整链协议均拒绝。 |
| `demand-driven-affine-replay` | 对一维 concrete array 证明 pointwise initializer、任意标量参数化的二维 affine in-place copy transfer、调用循环和最终 demand loop。只逆向重放被观察下标；对象有任何额外读取/逃逸即拒绝。允许同一 transfer 函数服务其他独立数组，不再要求全模块唯一调用点。运行时检查范围、乘法溢出、逆映射有效性和成本，不满足时执行原 initializer/transfer/consumer。 |
| `repeat-reduction` | 与迭代变量无关的重复块和唯一加法 reduction；拒绝 call、外部写入和控制转移。 |
| `repeat-modular-add` | 常量正增量/模数的完整 stepping 循环；i64 摘要受首步无溢出 guard 保护，否则执行原循环。 |
| `bitwise-loop-idiom` | 第 2.1 节的数据流证明和非负 guard。 |
| `arithmetic-recurrence` | 第 2.2 节的通用 state、transition、measure、invariant、effect-boundary 证书；覆盖 GCD、powmod、checksum、polynomial hash 和两种 modular multiply，不读取 statement 数量。旧名称 `modular-multiply-idiom` 仅为 CLI 别名。 |
| `inline-modular-multiply-fastpath` | O1 默认启用。只消费 `arithmetic-recurrence` 中 modular-multiply 证书已证明的参数角色和 const scalar 模数；调用实参无副作用，快速路径由完整范围 guard 保护，失败时调用原函数。fallback 标记为已保护，避免后续 base-case pass 再次展开而造成代码膨胀。 |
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
| `axis-swapped-shadow` | 对 concrete 二维全局数组做闭世界 escape/alias/call 审计。一般要求热 canonical loop 同时存在行连续流和至少两个轴交换读取流；对至少有两层外循环、两个维度均不小于 256 的深层 reduction，也允许一个轴交换流。函数入口完成一次全量同步，普通 store 同步镜像；若先前 `row-update-interchange` 已把整行更新改成连续 VectorAxpy，则保留该 NEON 更新，并在整行最终完成后以 O(N) 循环同步 shadow，避免在 reduction 内反复镜像。 |
| `memory-cell-promote` synchronized replicas | 仅消费 `axis-swapped-shadow` 已产生的 `mirrored-store` 证明；要求原对象和镜像 store 写入结构相同的值，并分别证明循环内其余物理访问不别名。所有逻辑副本在循环内映射到同一标量，latch 前逐一写回；缺少镜像 metadata、值不一致、未知 call/alias 或中途可观察副本时拒绝。 |
| `axis-swap-conditional-dot` | 第 3.1 节的完整转置、无 clobber、连续地址和整数奇偶归约证明。 |
| `symmetric-contraction` | 第 3.2 节的同域方阵、完整条件点积角色和交换索引不变证明；上三角计算后仍镜像物化整个输出，不依赖消费者。 |
| `vectorize-copy` | 只匹配 canonical `i=0; i<count; i++` 中唯一的连续 i32 `dst[base+i]=src[base+i]` 与 latch。基址和 count 必须仅由常量及本循环不写入的标量 load 构成；数组 load、取地址和 call 均拒绝。已知常量长度小于 32 时保留标量循环，避免 overlap guard 大于 NEON 收益。其余情况由后端运行时证明两段内存不重叠才使用 NEON，任何重叠都执行严格的标量前向循环，因此保留 `a[i+1]=a[i]` 的级联语义。 |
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
| `piecewise-affine-floor-sum` | O1 默认启用。按 canonical induction、唯一 scalar reduction 和仿射表达式角色识别，不读取函数名、变量名、输入、源码位置或 statement 数量。`matchPiecewiseAffine` 把安全的 `a*i+b` leaf 与语义正确的 `max` select 合成为覆盖整个非负 i32 域的有序 `vector<AffineSegment>`；因此 `i`、`C-i`、`max(i,C-i)` 和嵌套 piecewise affine 都是同一证明对象。signed-mod consumer 要求两处映射具有完全相同的 segment，并按 wrapping bucket、quotient band 与贡献符号精确组合 C `%`。普通 `sum += (a*i+b)/m` consumer 接受由常量、归纳变量、常量乘法及加减法组成的任意仿射分子和正除数；运行时端点 guard 证明循环非空、步长为正、归纳变量以及表达式树中每个算术中间值均不溢出，且最终分子在整个区间非负，此时 C `/` 才等同数学 floor。任一 guard、效果或形状证明失败均执行原循环。CFG 可从 segment 证书本身识别常见双段 `max(i,C-i)` 并使用紧凑 lowering，不回看源码形状。正例覆盖一段 `i`、一段 `C-i`、两段 max、正斜率和负斜率 floor-sum；非仿射 numerator 与额外可观察 store 反例必须拒绝。 |
| `nonnegative-range-prop` | 只从常量、控制流 guard、已证明模运算和保守区间算术建立事实；合流取交、未知 effect 杀死事实，不按变量名或调用位置猜测非负性。 |
| `divide-conquer-modular-domain` | 只从单位基例、两个不交半区间调用、无 clobber 间隔和统一正模数产生 proof；proof 显式记录 access pattern 与 version guard，本 pass 不改写算术。 |
| `bounded-remainder-reduce` | 不检查递归、函数名或调用图，只消费完整模域 proof；根据 signed interval 计算精确修正次数，guard 失败执行原始有符号 `%` 路径。 |
| `recursive-modular-range` | 仅为旧命令兼容而顺序调用上述二者；不含另一套 matcher，O1 不重复调度该别名。 |
| `stage-recurrence-cache` / `partitionable-recurrence` | 两者均为显式实验且不在 O1。识别依赖 induction、def-use、循环不变 key、唯一 recurrence 写和循环后 liveness；不读取函数名、源码位置或固定 statement 数量。前者物化 table，后者用模幂恢复分块首状态；A53 负收益记录见 `performance/local/round_112_fft_parallel_ablation.md`。 |
| `loop-unroll` / `partial-unroll` | trip count、循环体成本、稳定 upper、唯一 induction update 和控制流限制。`parallel-mark` 先分类；自身或子树含并行候选的循环不做 partial unroll。运行时除法 factor-4、保序 call factor-8、无 indexed memory 的纯标量 factor-4、串行嵌套循环 factor-2 均使用原始 tail，且 metadata 防止重复指数膨胀。已经包含 `Vector*`/`ParallelFor` 语义伪指令的循环不做完全展开，避免复制大型后端 kernel 及干扰其内部 trip count。 |
| `memory-cell-promote` | 完整地址等价、range/alias 事实、无 call/冲突访存和 flush 边界。 |
| `affine-array-contraction` | 不读取函数名、源码路径、输入、固定维数或 statement 数量。要求任意秩规范仿射初始化/更新域、唯一当前点写、无 call、所有目标 load 均为字典序非未来偏移，并由第一维最大后向距离计算环大小。模块级用途必须闭合，更新后仅允许 `putarray` 观察完整末维切片；其他函数访问、未知用途、对象逃逸、未来读或不完整切片均拒绝。变换只收缩存储并维护需求快照，不预计算输出。 |
| `lexicographic-wavefront` | 不读取函数名、源码路径、输入、固定边界、固定循环层数或 statement 数量。要求任意秩规范 affine sweep、支配性常量 fill、唯一当前点写和完整 offset 证明；调度器从所有轴对中合成正整数仿射 frontier `phi(x)=sum(w[d]*x[d])`，必要时退化到全秩字典序权重，并证明每条跨任务依赖严格指向过去。调度轴和权重不固定为 `{0,1}` 与 `{1,1}`；无法建立合法调度即拒绝。轴 `{0,1}` 可复用经未来读转发和 ring contraction 得到的高性能 row-snapshot 物化器，其他合法选轴使用保留完整存储、带非空域 guard 和原循环 fallback 的 schedule-driven 物化器。tile 内保持原顺序；ring 快路径还要求复用距离覆盖 frontier 生命周期，snapshot 只在对应 row 完成后复制。未知 load/call、正向依赖、逃逸、容量不足或无法分类的语句均拒绝。 |
| `interval-dp-wavefront` | 不读取函数名、源码路径、输入、固定维度或 statement 数量。要求左端点递减、右端点递增的 canonical 三角域、唯一 `table[left][right]` 写，并把每个目标读取的 affine 下标证明为当前 cell，或左右端点被当前区间包含且 `right-left` 严格更小的子区间；split loop 另由 `left < split < right` 域证明。包含关系保证跨 tile 的依赖只能来自更早 frontier。未知 call、额外写、可能 alias、同秩/越界读取或控制逃逸均拒绝并保留原循环。 |
| `wrap-affine` | 仅对无副作用 i32 表达式按模 2^32 收集系数，并且只在运算成本严格下降时重建。 |
| `vectorize-muladd` / `vectorize-fill` / `vectorize-axpy` / `vectorize-divadd` | 连续地址、归纳步长、完整循环体和运行时 alias/overlap guard；浮点保持原来的逐元素运算顺序，不生成融合乘加。 |
| `vectorize-affine` | 匹配两个连续 i32 source 的线性组合，要求系数循环不变且无副作用，并保留完整 overlap guard；当前因本地收益不足默认关闭。 |
| `axis-swap-conditional-row` | 在完整 axis-swap 证明上把逐输出点积改成 32 列行 kernel；语义通用且保留每 lane 的 reduction 次序，但因目标 cache 行为不佳默认关闭。 |
| `unroll-and-jam` | 不读取 statement 数量、位置、函数名或标识符拼写；按 def-use 寻找 canonical unit-step 外/内 induction、唯一 scalar recurrence、初始化、写回和 latch。支持 `iv < bound`/`bound > iv`、`Local`/`Store` 初始化、任意纯 i32 recurrence 和带常量偏移的 affine 输出维。逐维用 `inner+c < inner_bound+d <= outer+d` 等范围事实证明同对象访问分离；不同普通对象根可判 no-alias，但涉及数组形参时保守拒绝。禁止 call、额外写、escaping control 和循环变动 bound，并保留 accumulator、inner、outer 的退出值及 0/1 次 tail。 |
| `parallel-mark` | 规范循环、affine/连续行 slice、闭世界调用点参数 alias、private scalar、整数环绕 reduction，以及带范围版本化的非负模加 reduction 证明；只读 const scalar 的闭世界纯调用可在线程间执行，动态正步长模加必须有静态非负贡献证明。 |
| `parallel-modular-versioning` | 对仅缺少 signed contribution 范围证明的模加归约生成运行时版本；任一 worker 发现范围不满足时恢复快照并顺序重跑。当前因版本化开销默认关闭。 |
| `modular-add-strength-reduce` | 在现有非负模加版本 guard 下把 `(acc + contribution) % modulus` 标记为 add、compare 和 conditional subtract；要求两项均在 `[0, modulus)` 且 `modulus <= INT_MAX/2`。该 contract 同样传到 worker 结果归并和初始 accumulator 合并，每次只做一次条件减法。普通 signed `% M` 只有静态区间证明 dividend 位于 `(-2M,2M)` 时才改写为双向单次校正；未知范围和 signed fallback 保留原 `%`。 |
| `parallel-ordered-map` | 只消费 canonical 动态正步长、纯 contribution、单个 signed `mod+` reduction 及精确双向校正证明。worker 仅按原迭代序号写 contribution；主线程严格按序执行原校正，因而保留 C 的负余数语义。stride 非正或初始 accumulator 越界时执行原循环。共享批缓冲按 [`kOrderedMapBytesPerThread`](../src/common/parallel_config.h) 配置，默认 128 MiB/线程。 |
| `parallel-outline` | 仅 outline 已证明的循环；默认按四路静态分块执行，主线程处理第 0 块、三个持久 pthread 处理其余块，也支持证明 pass 为单个 region 指定 1/2/4 路。短循环和线程创建失败时顺序执行或由主线程补做缺失分块。动态步长使用 64 位 trip count、正步长和 i32 端点 guard；模加贡献越界时恢复并行前快照并重跑原循环。FFT 中独立的最终逐元素模乘保留并行，带模乘 recurrence 的 butterfly 经 A53 消融后保持串行。 |
| `persistent-parallel-fusion` | 只消费已由 `parallel-outline` 证明的无归约 inner region。outer 必须是零起点、严格上界、单位 latch 的 canonical loop；body 以 def-use 角色完整分类为 inner induction 初始化、唯一 ParallelFor 和 outer latch，不检查 statement 总数。outer induction 必须恰好占一个 i32 capture，其余边界/capture 无副作用、不读取两层 induction，且 worker write-set 不得使其变化。生成一次 dispatch 和每轮 acquire/release barrier；动态规模小于两行或 64 列执行原循环，pthread 数不足时不进入 barrier，由主线程执行完整顺序 fallback。lexicographic proof 可附带通用 cooperative-wait metadata，使后端在短自旋后调用 `sched_yield`；interval frontier 保留纯自旋。两者只改变等待策略，不改变分区、依赖或内存语义。 |
| `parallel-row-interchange` | 仅匹配已 outline 的列独立 worker和完整点积归约；整数路径要求连续列地址、连续 coefficient、静态行 stride，且 coefficient 不读取目标对象。Apple 使用 8 列寄存器块，A53 使用线程私有临时行与连续 AXPY；浮点路径保留逐元素 reduction 次序。 |

部分 loop/vector idiom 会要求循环体只包含若干语义角色。这是为了证明不存在未处理的
副作用，不是用于识别测试身份。角色按 opcode、def-use、地址和控制流匹配，不按源码
行号、标识符拼写或文件来源匹配。

### 3.1 2026-07 严格复审与重建结论

对 `702a8ca92977fde468a0ea218bcb23ab2603844c` 至
`133311f` 的新增优化进行了逐文件复审。以下旧实现已从 registry、构建和源码中删除：

- `affine-recurrence-summary`
- `append-only-aggregate`
- `closed-hash-range-widen`
- `sparse-affine-array-demand`
- `observable-storage-contract`
- `terminal-matrix-aggregate`

删除原因不是已经发现函数名或输入指纹，而是旧证明依赖固定参数数量、唯一调用、
固定维数、固定阶段顺序或过窄的数据结构协议，无法满足“等价改写后仍由同一语义条件
识别”的严格标准。旧名称仍由静态审计禁止，不能通过 `--mir-opt` 重新启用。

其中四项有广泛工程意义的能力随后按证明属性重新实现，而不是恢复旧 matcher：

- `affine-state-cache` 以参数角色、递归 def-use、全局 effect summary 和调用点常量一致性
  建立证书；不要求固定参数数量、固定语句数量或唯一调用。真实 A53 上对现有工作负载
  相比旧窄实现略慢，但完全移除摘要会产生数量级退化，因此 O1 默认启用。
- `representative-aggregate-forwarding` 以封闭对象用途和有序 reaching-definition
  证明聚合转发，并为别名代表节点保留运行时原语义 fallback。O1 默认启用。
- `closed-container-repartition` 以容器对象闭包、遍历/插入协议和有符号 key fallback
  证明安全重分桶。O1 默认启用。
- `demand-driven-affine-replay` 以被优化数组的对象闭包、affine copy 逆映射和最终 demand
  slice 建立 versioned replay；同一 transfer 的其他数组调用不影响证明。O1 默认启用。

四项均有改名、额外参数或透明语句的正例，以及 alias、逃逸或协议不完整的拒绝反例；
它们也被纳入固定 statement 轮廓静态扫描。`observable-storage-contract` 和
`terminal-matrix-aggregate` 仍保持退役；若未来重建，仍须拆成可复用的 MemorySSA、
affine dependence、layout 或 effect-summary 分析。

同次复审修正了数组形参别名：不同参数名不再自动视为不同对象。分区并行只接受所有
闭世界调用点均证明互异的数组参数对；memory-cell promotion 只把明确的全局/局部存储
对象视为独立，未证明的形参保守地可能别名。形参遮蔽同名全局时，别名分析按作用域
排除不可见的全局符号，防止形参对与形参-全局对的字符串 key 碰撞；对应正例刻意让
三个数组形参与三个全局数组同名，并仍要求完整闭世界 no-alias 证明。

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
泛化模乘、泛化低位按位重构、全局状态变化
前后对同一个四参数纯递归函数的两次外层调用、常量实参有状态区域内联、有符号二次幂
余数的正负与 `INT_MIN` 边界、重复模加的摘要与溢出 fallback，以及非负模加
并行的成功路径、贡献越界回退和初值越界回退。重建的整程序能力另覆盖参数扩展、
透明语句、独立语句重排、多数组调用点、alias、地址逃逸、负 key 和容器协议缺口。
标准全量回归仍为 O0
functional/h_functional、O1 performance。

新增或修改 pass 时应同步更新本文，并至少提供一个结构变化后的正例和一个 guard/
alias/副作用导致拒绝优化的反例。
