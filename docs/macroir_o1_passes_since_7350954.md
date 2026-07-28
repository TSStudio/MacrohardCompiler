# `7350954` 之后新增的 O1 MacroIR Pass 详解

本文是截至提交 `3afcafe` 的阶段性架构快照，解释基线提交
`735095455756ad37a2b4c0a583281106428b8437` 之后新增、并且在该快照版本中由
`-O1` 默认启用的 MacroIR pass。后续 round 95/96 新增的
`vectorize-dot-reduction`、`affine-aggregate-propagation` 和
`vectorize-stencil` 等 pass 不属于本快照，分别记录在对应提交与性能报告中。

这里的“新增”按 pass 名称做集合差分，而不是按实现文件的修改时间判断：

1. 读取基线提交的 `passRegistry()` 与 `optimizedPassSchedule()`。
2. 读取当前版本的同名函数。
3. 只保留“基线没有、当前已经注册、当前 O1 schedule 实际包含”的 pass。

最终得到九项：

| 顺序 | Pass | 主要类别 | 当前 O1 中的位置 |
|---:|---|---|---|
| 1 | `affine-state-cache` | 递归状态摘要与缓存 | 管线开头 |
| 2 | `representative-aggregate-forwarding` | 闭世界容器去森林化 | 管线开头 |
| 3 | `closed-container-repartition` | 闭世界散列表重分区 | 管线开头 |
| 4 | `dead-global-store` | 全模块不可观察写删除 | 标量清理之后 |
| 5 | `local-array-init` | 局部数组初始化消除/下沉 | `loop-canon` 之后 |
| 6 | `demand-driven-affine-replay` | 稀疏需求驱动计算 | `local-array-init` 之后 |
| 7 | `axis-swapped-shadow` | 二维数组转置影子布局 | `row-update-interchange` 之后 |
| 8 | `partitioned-parallel-fusion` | partition-closed 并行区域融合 | `parallel-outline` 之后 |
| 9 | `partitioned-row-recurrence-block` | 分区内原地行递推分块 | O1 管线末尾 |

`persistent-parallel-fusion` 虽然也是基线之后新增并已注册，但当前不在
`optimizedPassSchedule()` 中，只能显式开启，因此不属于本文集合。

O0 不构造上述默认优化管线。九项都可以通过统一的 pass 选项显式禁用；“O1 默认启用”
并不表示 matcher 一定命中，而是表示 O1 会运行其证明与匹配过程。

## 1. `affine-state-cache`

实现：
[`mir_pass_affine_summary.cpp`](../src/mir/mir_pass_affine_summary.cpp)

测试：
[`affine_state_cache_generalized.sy`](../cases/optimizer_compliance/affine_state_cache_generalized.sy)、
[`affine_state_cache_reject.sy`](../cases/optimizer_compliance/affine_state_cache_reject.sy)

### 1.1 解决的问题

目标是一类纯整数尾递归状态机：

```text
F(accumulator, state, invariant...) =
    terminal_value
    或 F(accumulator + delta, next_state, invariant...)
```

不同调用可能沿着相同的 `state` 后缀反复递归。普通 memoization 若把
`accumulator` 也放入 key，会因 accumulator 经常变化而失去复用。该 pass 证明结果对
accumulator 是仿射的，缓存：

```text
F(acc, state) = 常量 C
```

或：

```text
F(acc, state) = acc + delta(state)
```

因此 key 只需要状态和已证明稳定的配置。

### 1.2 如何识别

入口 `proveAffineSummary()` 以整个函数为单位建立 `AffineSummaryProof`，但判断依据是类型、
数据流和副作用，不使用函数名。

函数层面要求：

- 返回值为标量 `i32`；
- 参数都是标量 `i32`，至少有两个；
- 函数不写全局对象；
- 不接受数组参数、未知内存效果或不能证明为纯的表达式；
- 函数中存在自己的尾调用。

语句递归检查接受：

- 无副作用的标量局部变量；
- 不写候选 accumulator 的普通标量 store；
- 纯表达式 `Eval`；
- 结构化 `Block`；
- 条件本身为纯表达式、且不读取 accumulator 的 `If`；
- 终止 `Return`；
- 尾位置的自递归 `Return Call`。

对于递归返回，参数必须满足：

- 只有一个非 accumulator 参数发生变化，这个参数成为 `state`；
- accumulator 实参必须能规范成 `acc`、`acc + pure`、`pure + acc` 或
  `acc - pure`；
- 其余实参不能读取 accumulator，并且在递归边上保持为纯表达式；
- 所有外部调用点必须给非状态、非 accumulator 参数传相同常量，才能把它们归类为
  invariant configuration。

对于非递归返回：

- 若不读取 accumulator，则是常量摘要；
- 若读取 accumulator，则必须能证明为 `acc + pure_delta` 形式。

函数允许读取可变标量全局，但会额外做模块级稳定性证明：

- 该 global 只有唯一写入者；
- 只有一个直接顶层 store；
- 该 store 支配所有候选调用；
- 候选调用之间没有第二次改写。

这些 global 构成缓存的配置约束，而不是根据特定值选择优化。

### 1.3 如何优化

pass 为候选函数生成：

- 一个 `i32[1 << 24]` 的直接状态表；
- 两个长度为 256 的局部路径数组，分别记录 state 与进入该 state 时的 accumulator；
- 一个迭代 resolver，取代机器栈上的尾递归；
- acquire load / release store 的摘要发布，允许并行调用共享缓存。

对每个状态：

1. 若 `state` 在缓存范围内，原子读取摘要。
2. 命中常量摘要时直接返回缓存常量。
3. 命中仿射摘要时返回 `current_accumulator + cached_delta`。
4. 未命中时执行原函数的纯控制流，记录路径并前进到 next state。
5. 到达终点后反向遍历路径，为经过的状态发布常量或仿射 delta。

路径超过 256 或状态超出直接表范围时不会猜测结果；生成代码继续按原状态转移迭代求值，
只是放弃该段路径的缓存。

### 1.4 具体识别例子

```c
int ceiling;

int follow_state(int scale, int accumulated, int bias, int state) {
    if (state > ceiling) return scale;
    if (state == 0) return scale;
    if (state == 1) return accumulated + bias;
    return follow_state(scale, accumulated + 1, bias, state / 2);
}
```

证明结果：

- accumulator：`accumulated`；
- state：`state`；
- invariant parameters：`scale`、`bias`；
- stable configuration global：`ceiling`；
- 递归转移：`acc' = acc + 1`、`state' = state / 2`；
- 终点分别是常量 `scale` 或仿射结果 `acc + bias`。

若主函数先把 `ceiling` 写为 50，然后执行所有调用，稳定性证明成立。

### 1.5 优化前后例子

优化前，对 `follow_state(3, 0, 2, 16)`：

```text
16 -> 8 -> 4 -> 2 -> 1
```

需要五层状态求值。优化后第一次调用仍求出完整结果，但会反向记录：

```text
cache[1]  = acc + 2
cache[2]  = acc + 3
cache[4]  = acc + 4
cache[8]  = acc + 5
cache[16] = acc + 6
```

后续从这些状态开始的调用可一次表查找完成。

拒绝例：

```c
changing_configuration = 4;
print(f(0, 3));
changing_configuration = 9;
print(f(0, 3));
```

同一 state 的结果依赖两代配置，唯一支配写证明失败，因此不缓存。

## 2. `representative-aggregate-forwarding`

实现：
[`mir_pass_aggregate_deforest.cpp`](../src/mir/mir_pass_aggregate_deforest.cpp)

测试：
[`representative_aggregate_generalized.sy`](../cases/optimizer_compliance/representative_aggregate_generalized.sy)、
[`representative_aggregate_reject.sy`](../cases/optimizer_compliance/representative_aggregate_reject.sy)

### 2.1 解决的问题

某些程序用链式节点保存一组只会在最后被结合归约的数据：

```text
root -> payload node 1 -> payload node 2 -> ...
```

如果中间链结构从不被观察，逐节点分配、写 link、再遍历求和是没有必要的。该 pass 将 payload
直接合并到代表节点，属于基于逃逸和用途证明的容器去森林化。

### 2.2 如何识别

pass 对两个一维可变 `i32` 数组建立角色：

- `link[fresh]` / `link[root]`：链结构；
- `value[fresh]` / `value[root]`：payload。

它在普通结构化 block 中寻找 append 三元组：

```c
link[fresh] = link[root];   // forward
link[root] = fresh;         // splice
value[fresh] = payload;     // payload store
```

三条语句不要求紧邻，中间可以有无关语句；但 `root`、`fresh`、`payload` 所读取的标量在
关键语句之间不能被改写，也不能经过未知 call。

同时寻找 fold：

```c
while (cursor != 0) {
    total = total + value[cursor];
    cursor = link[cursor];
}
```

循环体只允许归约、链前进和透明 `Nop`。还识别 singleton 初始化：

```c
link[index] = 0;
value[index] = initial_payload;
```

最重要的是模块级 `validatePolicy()`：

- `link` 和 `value` 必须是不同、同形状的一维数组；
- 所有对二者的 load/store 都必须能归入 append、fold 或 singleton 角色；
- 不能取得数组地址并逃逸；
- 不能额外观察新节点 payload、链长度、插入顺序或中间 link；
- 未知复合内存操作直接拒绝。

因此语法匹配只用于找候选，闭世界访问白名单才是语义成立的关键。

### 2.3 如何优化

对 append 操作，生成 `root != fresh` 的正常聚合路径和 `root == fresh` 的保守回退：

```c
if (root != fresh) {
    value[root] = value[root] + payload;
} else {
    link[fresh] = link[root];
    link[root] = fresh;
    value[fresh] = payload;
}
```

实际实现把三条原语句分别改为带 metadata 的 guarded 片段：

- forward store 在非别名正常路径中不再执行；
- splice store 只保留 must-alias fallback；
- payload store 在非别名路径改为对代表节点做 wrapping i32 加法。

fold 的语义不变，但链不再随着 payload 数量增长；通常只访问代表节点。

### 2.4 具体识别例子

```c
if (labels[cursor] == label) {
    used = used + 1;
    value_successor[used] = value_successor[cursor];
    value_successor[cursor] = used;
    payloads[used] = payload;
    return 1;
}
```

以及：

```c
int total = 0;
int value_cursor = cursor;
while (value_cursor != 0) {
    total = total + payloads[value_cursor];
    value_cursor = value_successor[value_cursor];
}
```

分别提供 append 与 fold 证明。

### 2.5 优化前后例子

连续执行：

```c
attach_value(17, 4);
attach_value(17, 6);
```

优化前：

```text
representative(17, payload=4) -> node(payload=6)
fold = 4 + 6
```

优化后：

```text
representative(17, payload=10)
fold = 10
```

若随后还有 `payloads[used]` 这样的中间节点观察，结果会从 6 变成其他值；拒绝用例正是通过
这种额外读取让闭世界证明失败。

## 3. `closed-container-repartition`

实现：
[`mir_pass_hash_widen.cpp`](../src/mir/mir_pass_hash_widen.cpp)

测试：
[`closed_container_repartition_generalized.sy`](../cases/optimizer_compliance/closed_container_repartition_generalized.sy)、
[`closed_container_repartition_reject.sy`](../cases/optimizer_compliance/closed_container_repartition_reject.sy)

### 3.1 解决的问题

程序可能为一个很大的 bucket 数组只使用很小的运行时模数：

```c
bucket = key % partition_count;
```

当 bucket 数组仅作为封闭哈希容器的内部实现时，具体分桶编号不可观察；只要插入和查询使用
同一映射，就可以换成容量更大的低冲突分区。

### 3.2 如何识别

首先识别纯 hash 函数：

```c
int partition(int key) {
    return key % modulus;
}
```

其中 key 必须来自一个标量参数，modulus 为纯表达式。若 modulus 是可变 global，要求唯一、
支配所有客户调用的稳定写。

随后收集所有直接调用，至少需要两个客户调用，并证明每个返回值：

- 直接存入局部 hash scalar；
- 该 scalar 只作为同一个 bucket 数组的下标；
- 不能参与输出、算术、另一个对象的下标或其他可观察计算。

对每个客户函数继续证明：

- `cursor` 从 `bucket[hash]` 初始化；
- 存在 `while (cursor != 0)`；
- 循环中用 `key_array[cursor] == key_parameter` 比较 key；
- 用 `cursor = link_array[cursor]` 前进；
- bucket 的所有访问都使用已证明的 hash local。

容器还必须具有至少一个有序头插：

```c
link[new_node] = bucket[hash];
bucket[hash] = new_node;
```

最后执行闭世界检查：

- bucket 是未显式初始化、容量至少 1024 的一维可变 `i32` global；
- key、link、bucket 三个对象互不相同；
- key/link 也是一维可变整数数组；
- 三者地址都不逃逸；
- 非客户函数不得读写 bucket；
- 所有客户都必须通过同一 key/link 关系访问容器。

### 3.3 如何优化

取不超过 bucket 实际容量的最大 2 的幂 `count`，把 hash 返回改为：

```c
return key >= 0
    ? (key & (count - 1))
    : (key % original_modulus);
```

非负 key 走无除法、低冲突的 power-of-two 分区；负 key 保留原始 C/SysY 有符号余数语义。

假设 `roots[2048]`，则 `count=2048`，非负路径为：

```c
key & 2047
```

### 3.4 具体识别和优化例子

优化前：

```c
int bucket = partition(label);  // label % partition_count
int cursor = roots[bucket];
while (cursor != 0) {
    if (labels[cursor] == label) return payloads[cursor];
    cursor = successor[cursor];
}
```

优化后所有 attach/query 客户仍使用同一 `partition()`，但非负 label 被分散到 2048 个 bucket，
而不是集中到较小的 `partition_count` 中。

拒绝例：

```c
int observe_partition(int index) {
    return roots[index];
}
```

这使 bucket 的物理布局可观察。即使 query 结果仍相同，`roots[index]` 也可能变化，所以 pass
拒绝。

## 4. `dead-global-store`

实现：
[`mir_pass_dead_global_store.cpp`](../src/mir/mir_pass_dead_global_store.cpp)

测试：
[`dead_global_store.sy`](../cases/optimizer_compliance/dead_global_store.sy)、
[`dead_global_store_reject.sy`](../cases/optimizer_compliance/dead_global_store_reject.sy)

### 4.1 解决的问题

删除整个模块中从未被观察的 global array 及其写入。它比普通局部 DCE 更全局：写可能分布在
多个函数中，而对象的“完全无读取”需要模块级证明。

### 4.2 如何识别

候选只包括：

- 非 `const`；
- 数组类型；
- 模块 global。

`analyzeStmt()` 和 `analyzeExpr()` 对所有函数递归扫描：

- 任意 `Load` 标记对象 observed；
- 任意 `Address` 标记 observed，因为地址可能逃逸；
- 复合内存 pseudo 的 address/source/coefficient 保守标记 observed；
- parallel capture 中出现对象也标记 observed；
- Store 记录次数，并继续分析下标和值。

即使对象从未被读，以下 store 也不能删除：

- 地址计算有副作用；
- store value 有副作用，例如调用会输出的函数。

对象只有在“至少一次写、从未 observed、所有写都安全”时成为 dead object。

### 4.3 如何优化

- 把目标对象的每个 `Store` 替换成 `Nop`；
- 从 `module.globals` 删除该声明；
- 后续 `cf-simplify`/`dce` 清除空 block、无用归纳变量和可能变空的循环。

### 4.4 具体识别和优化例子

```c
int discarded[128];
int visible[128];

while (i < 128) {
    discarded[i] = i * i;
    visible[i] = i;
    i = i + 1;
}
putint(visible[17]);
```

`visible` 有 load，保留；`discarded` 只有纯 store，删除。

若改成：

```c
discarded[i] = function_with_output();
```

数组本身虽不可观察，函数输出仍可观察，store value 的副作用检查会阻止删除整条语句。

## 5. `local-array-init`

实现：
[`mir_pass_local_init.cpp`](../src/mir/mir_pass_local_init.cpp)

测试：
[`local_array_init.sy`](../cases/optimizer_compliance/local_array_init.sy)

### 5.1 解决的问题

SysY 局部数组的 `{}` 初始化通常会降低成整段清零。如果函数随后完整覆盖数组，或者很早就
return，清零成本可能完全无用。该 pass 包含两个互补变换：

1. 把零初始化下沉到 early-exit guard 之后；
2. 证明完整写覆盖后，彻底删除零初始化。

### 5.2 识别一：跨 early exit 下沉

在 block 中寻找一个或多个连续的零初始化局部数组，紧接着：

```c
if (condition) {
    terminating_statement;
}
```

要求：

- `if` 没有 else；
- then 分支确定终止；
- condition 不读这些数组；
- then 分支不读、写或取得这些数组地址。

满足后将局部数组声明移动到 guard 后面。局部对象只在未终止路径上创建和初始化。

### 5.3 识别二：完整覆盖

目前处理静态长度的一维局部数组和递归全零 initializer。分析维护
`coveredPrefix`，表示 `[0, coveredPrefix)` 已经确定写过。

覆盖可以由两种形式扩展：

- 依次出现的常量下标 store，例如 `a[0]`、`a[1]`；
- canonical 单位步循环，范围为静态 `[lower, upper)`，每轮恰好写一次 `a[iv]`。

循环中的读必须满足：

- 只读先前已经覆盖的元素；
- 或在本轮写后读取当前 `a[iv]`；
- 不允许未来元素、未知下标、地址逃逸或不能分析的控制流。

当覆盖达到完整对象长度，原 initializer 被移除。

### 5.4 如何优化

优化前：

```c
int values[4] = {};
if (n < 0) return n;
for (int i = 0; i < 4; ++i) values[i] = n + i;
return values[3];
```

第一步：

```c
if (n < 0) return n;
int values[4] = {};
for (...) values[i] = n + i;
```

第二步：

```c
if (n < 0) return n;
int values[4];                  // 无清零
for (...) values[i] = n + i;
```

若 early return 改成 `return values[0]`，数组在 guard 中可观察，既不能下沉，也不能删除
initializer。

## 6. `demand-driven-affine-replay`

实现分为：

- 数据结构：[`mir_pass_sparse_array.h`](../src/mir/mir_pass_sparse_array.h)
- 证明：[`mir_pass_sparse_array_proof.cpp`](../src/mir/mir_pass_sparse_array_proof.cpp)
- 重写：[`mir_pass_sparse_array_transform.cpp`](../src/mir/mir_pass_sparse_array_transform.cpp)

测试：
[`sparse_affine_array_demand_generalized.sy`](../cases/optimizer_compliance/sparse_affine_array_demand_generalized.sy)、
[`sparse_affine_array_demand_reject.sy`](../cases/optimizer_compliance/sparse_affine_array_demand_reject.sy)

### 6.1 解决的问题

程序可能：

1. 初始化一个大数组；
2. 多轮执行确定性的 affine copy/permutation；
3. 最后只读取极少几个元素。

完整物化每一轮是 `O(array_size * rounds)`；需求驱动方案从最终下标反向追踪其来源，只计算
真正被读取的值，约为 `O(demands * rounds)`。

### 6.2 如何识别 transfer

`proveAffineCopyTransfer()` 识别一个带数组参数的函数：

- 其他参数是标量；
- 前导代码只计算纯标量；
- 主体是两个从 0 开始、单位步长的 canonical loop；
- 可含一个规范化的 continue guard，转换成 active condition；
- 核心只有一次对数组自身的 copy store；
- source/destination 下标是由两个归纳变量组成的 mixed-radix affine linearization。

例如：

```c
height = extent / width;
for (row = 0; row < height; ++row) {
    for (column = 0; column < width; ++column) {
        if (column > row) continue;
        values[column * height + row] =
            values[row * width + column];
    }
}
```

证明记录 destination 的坐标域、active condition 和 source index。

### 6.3 如何识别 caller

`findSparseArrayDemandProof()` 在调用者中寻找：

- 对具体一维 global array 的 pointwise 初始化循环；
- 随后的 canonical 调用循环，多轮调用同一 transfer；
- 再后的 consumer loop，其 load 下标是纯 demand expression。

对象闭包要求：

- 优化数组在这三段之外没有额外读写；
- 地址不逃逸；
- 调用使用同一目标数组和可重放的纯标量参数；
- consumer 对数组的读取都能替换。

同一个 transfer 函数可以被用于其他独立数组；例如先对 `scratch` 调用一次不会使
`buffer` 的证明失败，因为闭包按对象而不是按函数名建立。

### 6.4 如何优化

pass 生成一个 inverse resolver。输入是某一轮 transfer 的标量参数和一个最终扁平下标，
resolver：

1. 按 mixed-radix 关系解码目标坐标；
2. 检查坐标是否落在循环域和 active condition 内；
3. 检查该 store 在原顺序程序中是否已经发生；
4. 若发生，返回对应 source index；否则保持原 index；
5. 对可能的链式覆盖继续追踪，直到得到该轮之前的来源。

随后构造运行时版本：

```text
if (bounds_valid && calls * demands <= initializer_trip / 8) {
    保留必要的标量参数求值和合法性预检查
    对每个最终 demand:
        index = demand_index
        按调用轮次逆序: index = resolver(round_args, index)
        value = original_initializer_expression(index)
        用 value 替换 consumer 中的 array load
} else {
    执行原 initializer + transfer calls + consumer
}
```

guard 还要求 call count 和 demand count 非负且不超过 4096。resolver 用 `-1` 验证路径，
若发现 mixed-radix 溢出或非法映射，关闭优化路径。

### 6.5 具体优化例子

```c
for (position = 0; position < 128; ++position)
    buffer[position] = initializer(position);

for (round = 0; round < 3; ++round)
    redistribute(128, widths[round], buffer);

for (demand = 0; demand < 3; ++demand)
    checksum += (demand + 1) * buffer[demand];
```

优化前最多写入 `128 + 3 * transfer_work` 个元素。优化后只对三个 demand 各逆放三轮，
然后直接计算它们对应的 initializer 值。

若 consumer 前额外执行：

```c
putint(buffer[127]);
```

这个 load 不属于已证明的 consumer demand 区域，对象闭包失败，保留原程序。

## 7. `axis-swapped-shadow`

实现：
[`mir_pass_shadow_layout.cpp`](../src/mir/mir_pass_shadow_layout.cpp)

测试：
[`axis_swapped_shadow_deep.sy`](../cases/optimizer_compliance/axis_swapped_shadow_deep.sy)

### 7.1 解决的问题

对 row-major 二维数组：

```text
A[row][iv]     连续
A[iv][column]  跨行、stride 很大
```

若热循环同时需要两种方向，一个布局不能让两者都连续。该 pass 建立同步的转置影子
`AT[column][row]`，让轴交换读取也变成 unit-stride。

### 7.2 如何识别具体对象

pass 从某个二维数组形参开始，扫描全模块所有调用点：

- 每个调用点都必须传入同一个具体二维 global；
- global 元素为 i32，两个维度都是正的；
- 同一调用中的其他数组实参不能与该对象相同；
- 目标形参的访问必须都是可分析的二维直接访问；
- 地址不能逃逸，索引不能有副作用；
- 未知 vector/parallel pseudo 直接拒绝；只接受已经带有合法
  `row_update_interchange` metadata 的 `VectorAxpy`。

这把形参访问收敛为一个 closed-world concrete object，排除了未知 alias。

### 7.3 如何识别热流

对每个带 induction metadata 的 while，按该 induction 分析二维 load：

- induction 只在线性系数为 1 的第二维出现：contiguous stream；
- induction 只在线性系数为 1 的第一维出现：axis-swapped stream。

普通盈利条件：

- 同一 loop 至少一个 contiguous stream；
- 至少两个 axis-swapped stream。

深层 reduction 特例仍是一般的循环深度/规模策略：

- 同一 loop 有一个 contiguous 和一个 axis-swapped stream；
- 外面至少还有两层 loop；
- 两个矩阵维度都至少为 256。

总元素数必须在 65536 到 16777216 之间，避免小矩阵复制成本占主导或创建过大的 shadow。
这些数字只影响收益选择，不参与正确性证明。

### 7.4 如何优化

生成一个维度交换的 global：

```text
original: [rows][columns]
shadow:   [columns][rows]
```

函数入口插入完整同步：

```c
for (row = 0; row < rows; ++row)
    for (column = 0; column < columns; ++column)
        shadow[column][row] = original[row][column];
```

每个普通原数组 store：

```c
original[i][j] = expression;
```

改成只求值一次：

```c
tmp = expression;
original[i][j] = tmp;
shadow[j][i] = tmp;
```

热循环中的 axis-swapped load：

```c
original[iv][fixed]
```

改为：

```c
shadow[fixed][iv]
```

如果前置 `row-update-interchange` 已经生成连续整行 `VectorAxpy`，pass 不在每个向量元素中
插镜像写，而是在整行更新完成后用一个连续同步循环刷新对应 shadow 列，保留 NEON 行更新。

### 7.5 具体例子

原始 reduction：

```c
value = value - data[row][reduction] *
                      data[reduction][column];
```

对 `reduction`：

- `data[row][reduction]` 连续；
- `data[reduction][column]` 跨行。

优化后：

```c
value = value - data[row][reduction] *
                      shadow[column][reduction];
```

两条 load 都沿最后一维前进，缓存行利用率和向量化条件显著改善。

## 8. `partitioned-parallel-fusion`

主要实现：

- 融合与 worker 生成：
  [`mir_pass_persistent_parallel.cpp`](../src/mir/mir_pass_persistent_parallel.cpp)
- partition 依赖证明：
  [`mir_pass_partition_proof.cpp`](../src/mir/mir_pass_partition_proof.cpp)

测试：
[`persistent_parallel_fusion.sy`](../cases/optimizer_compliance/persistent_parallel_fusion.sy)、
[`partition_global_alias_reject.sy`](../cases/optimizer_compliance/partition_global_alias_reject.sy)

### 8.1 前置 IR

该 pass 不直接匹配任意源码双循环。它消费：

- `loop-canon` 已标注的 outer loop；
- `parallel-mark` 和 `parallel-outline` 已证明并 outline 的 inner loop；
- `ParallelFor` 上的 worker、capture、lower/upper 和 reduction metadata；
- 闭世界调用点产生的 distinct array parameter pair。

目标 MIR 语义是：

```text
for outer:
    parallel_for inner:
        worker(inner, outer, invariant captures...)
```

### 8.2 如何识别 outer/inner 角色

outer 必须：

- canonical、`step=1`、条件为 `outer < upper`；
- 有支配循环的 `outer=0` 定义；
- upper 纯、且不读取 outer；
- 循环体经透明 block 展平后只包含：
  - 一个从 0 初始化的 inner scalar；
  - 一个已 outline、无 reduction 的 `ParallelFor`；
  - 一个 `outer = outer + 1` latch。

inner `ParallelFor` 必须：

- lower 为 inner scalar 的 load；
- upper 纯且不读 outer/inner；
- 有恰好一个 capture 动态绑定 outer；
- 其他 capture 都是纯、循环不变表达式；
- worker 不写 outer bound、inner bound 或 invariant capture 所依赖对象；
- 参数数量可由 AArch64 ABI 的 8 个 GPR/8 个 FPR 传递。

### 8.3 partition 封闭证明

`provePartitionPreservingWorker()` 分两遍检查 worker。

第一遍收集共享写：

- scalar 参数和 worker 内局部对象是 private；
- 对每个共享写对象，某一维必须是 partition induction 的直接 load；
- partition 不能同时出现在其他维；
- 同一对象的所有写必须始终把 partition 放在同一维；
- call、嵌套 parallel 和尚未展开的 vector pseudo 直接拒绝。

第二遍检查所有访问：

- 对每个被写共享对象，它的每个 read/write 都必须在同一维使用完全相同的 partition；
- `partition+1`、换维、漏掉 partition 都拒绝；
- 数组形参彼此默认 may-alias；
- 只有全模块调用点证明为 distinct 的参数对才允许当作 noalias。

例如以下按 column 分区：

```c
state[outer][column] =
    state[k][column] * coefficient[outer][k] + ...;
```

所有 state 访问都在第二维使用同一个 `column`，不同线程处理的 cell 集合不相交；outer
递推依赖只发生在每个线程自己的 column 内，不需要跨线程 barrier。

以下则失败：

```c
state[outer][column] = state[k][column + 1];
```

读写跨 partition，线程之间存在依赖。

### 8.4 如何优化

原程序每轮 outer 都 dispatch 一次 inner parallel region：

```text
for outer:
    dispatch(all threads, one inner chunk)
```

优化后只 dispatch 一次：

```text
dispatch(all threads):
    chunk = static_partition(inner_range, thread_id)
    for outer:
        original_worker(chunk.begin, chunk.end, outer, captures...)
```

静态分块公式为 quotient/remainder 均衡分配。当前
`kParallelThreadCount` 为 4，因此主线程和三个 worker 各处理一个连续 chunk。

生成代码带运行时版本：

```c
if (outer_upper > 1 && inner_upper > 63) {
    fused_parallel_region();
    outer = outer_upper;
} else {
    original_outer_loop();
}
```

阈值只决定是否值得支付 dispatch 成本；顺序 else 完整保留。由于 partition proof 已证明
线程间无依赖，融合版本的 outer 轮次之间不插 barrier。

## 9. `partitioned-row-recurrence-block`

实现：
[`mir_pass_partition_rows.cpp`](../src/mir/mir_pass_partition_rows.cpp)

前端测试同样使用：
[`persistent_parallel_fusion.sy`](../cases/optimizer_compliance/persistent_parallel_fusion.sy)

后端实现位于：
[`aarch64_emit_vector_row_block.cpp`](../src/backend/aarch64/aarch64_emit_vector_row_block.cpp)

### 9.1 前置 IR 与目标问题

该 pass 只处理已经由上一 pass 生成、带有
`persistent_parallel_worker="partition-independent-v1"` 的 worker。

worker 的 outer 循环每轮调用一个由 `parallel-row-interchange` 生成的规范
`VectorMulAdd(mode="dot-row-i32")`：

```text
for output_row:
    for column in this_thread_partition:
        state[output_row][column] =
            sum_k coefficient[output_row][k] * state[k][column]
```

这里 destination 和 source 是同一 state。顺序语义是：

- 读取 `k < output_row` 时看到已经更新的新行；
- 读取 `k >= output_row` 时看到尚未更新的旧行。

直接把多行完全并行计算会错，因此需要保留这个原地递推顺序。

### 9.2 如何识别

worker 层面要求：

- metadata 明确来自 partition-independent fusion；
- outer lower 已证明为 0；
- worker 主体中只有版本 `If`、必要 local、Nop 和 Return；
- fast 分支中恰好一个 `persistent_parallel_outer` loop；
- loop 为单位步 `<`，且 induction local 在 loop 前唯一建立；
- loop body 只有一次规范函数调用和一次 induction `+1` latch。

被调用函数必须：

- 主体中只有一个 `VectorMulAdd(mode="dot-row-i32")`、Nop 和纯 Return；
- destination/source 是同一个 i32 root；
- coefficient 是另一个 i32 root；
- 输出行参数在调用点恰好绑定 outer induction；
- state stride 与 coefficient stride 分别从各自类型/operand 获取，不能混用。

这不是从任意五条源码语句猜测矩阵算法，而是消费前置 pass 已规范化并证明过的语义节点。

### 9.3 四行 delta-correction

一次处理四个输出行。设 block 开始时的旧 state 为 `S_old`。

1. 按 `S_old` 同时计算四个 base dot product：

   ```text
   base_b = sum_k coefficient[b][k] * S_old[k]
   ```

2. 发布第 0 行，并记录：

   ```text
   delta_0 = S_new[0] - S_old[0]
   ```

3. 第 1 行补上：

   ```text
   coefficient[1][0] * delta_0
   ```

4. 发布第 1 行并计算 `delta_1`；第 2 行补 `delta_0`、`delta_1`。
5. 以此类推到第 3 行。

恒等式为：

```text
coefficient[b][q] * S_new[q]
= coefficient[b][q] * S_old[q]
  + coefficient[b][q] * (S_new[q] - S_old[q])
```

所以修正后的每一行和原顺序程序逐元素一致。i32 加减乘都在相同的模
`2^32` 环中进行，不依赖有符号溢出的数学重排。

### 9.4 如何优化

MIR 在原 outer loop 前插入一个版本化伪指令：

```text
if (column_count % 4 == 0) {
    VectorMulAdd(mode="partitioned-row-recurrence-block-i32",
                 block_rows=4,
                 rows=round_down_four(outer_upper), ...)
    outer = round_down_four(outer_upper)
}
original_outer_loop_from_current_outer_to_upper
```

因此：

- 满足 guard 的完整四行块走快路径；
- 不是四行倍数的 outer 尾部仍由原 loop 处理；
- column count 不满足后端布局要求时完全跳过快路径。

AArch64 后端为四行维护四个 accumulator 和四个 delta 流，按多个连续 source row 成组
load，并用相互独立的 NEON 累加链降低 A53 顺序双发射核心上的依赖停顿。

### 9.5 具体例子

```c
while (i < rows) {
    int column = 0;
    while (column < 64) {
        int k = 0;
        int sum = 0;
        while (k < rows) {
            sum += state[k][column] * coefficient[i][k];
            k++;
        }
        state[i][column] = sum;
        column++;
    }
    i++;
}
```

前置 passes 先：

1. 把 column loop 证明为可按列分区；
2. outline inner worker；
3. 把 outer recurrence 融入每个线程的持久 chunk；
4. 把 dot product 规范成 `dot-row-i32`。

本 pass 再把每四个 `i` 合为一个 delta-corrected block。若任一步证明失败，本 pass 看不到
所需 metadata/规范节点，因而保持原程序。

## 10. 九项在 O1 中如何协作

当前顺序不是任意排列：

```text
affine-state-cache
representative-aggregate-forwarding
closed-container-repartition
...标量清理...
dead-global-store
loop-canon
local-array-init
demand-driven-affine-replay
...循环/向量变换...
row-update-interchange
axis-swapped-shadow
...并行分析...
parallel-outline
partitioned-parallel-fusion
...worker 规范化...
parallel-row-interchange
partitioned-row-recurrence-block
```

- 三个全程序 pass 放在开头，因为后续 inlining/DCE 会模糊容器与递归的模块级角色。
- `dead-global-store` 在标量清理后运行，能看到更少的伪观察。
- `local-array-init` 依赖 `loop-canon` 提供精确覆盖区间。
- `demand-driven-affine-replay` 依赖 canonical loops 和仍然清晰的初始化/调用/消费区段。
- `axis-swapped-shadow` 放在 `row-update-interchange` 后，可以保留已形成的连续 VectorAxpy，
  并选择按整行最终同步 shadow。
- 两个 partition pass 必须在 `parallel-outline` 后运行，因为它们依赖 outline worker 的
  capture、partition induction 和 noalias 证明。
- row block 必须最后消费 `partitioned-parallel-fusion` 与
  `parallel-row-interchange` 的规范产物。

## 11. 审阅时应抓住的共同原则

九项中有些 matcher 的表面形状较具体，但正确性不建立在函数名、测试输入或 benchmark
常量上，而建立在以下证明上：

- **闭世界对象用途：** aggregate、repartition、dead global、sparse replay、shadow。
- **副作用与逃逸：** 不纯 call、Address 逃逸和未知复合内存操作通常直接拒绝。
- **仿射/规范循环：** local init、sparse replay、shadow、parallel fusion。
- **运行时版本化：** sparse replay、parallel fusion、row block 都保留顺序 fallback。
- **前置 metadata 作为证明证书：** row block 不重复猜测源码，而消费 canonical、
  outlined、partition-independent 和 dot-row 证书。

盈利阈值，例如矩阵最小尺寸、`inner > 63`、`calls * demands <= initialization / 8`，
只用于避免负优化；即使阈值判断不准确，也会选择另一个语义等价版本。真正决定能否改写的
是数据流、alias、依赖、范围和副作用证明。
