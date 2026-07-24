# Macrohard Compiler 优化与性能设计完整说明

本文档描述当前代码库中已经实现的全部优化，以及正常编译流程里为了生成高性能代码而采用的设计。内容以当前源码为准，不把实验计划、仅有分析结论的想法或已经拒绝的实现写成现有能力。

相关实现主要位于：

- `src/mir_passes.cpp`：Structured MacroIR 优化。
- `src/cfg_optimizations.cpp`：SSA CFG 优化。
- `src/instruction_selection.cpp`：AArch64 指令选择与模式融合。
- `src/machine_optimizations.cpp`：MachineIR 控制流、活跃区间和 A53 调度。
- `src/register_allocation.cpp`：活跃性分析、图着色、合并和 spill。
- `src/aarch64_emitter.cpp`：AArch64 汇编编码、常数除法、成对访存和栈帧。
- `src/cfg_ir.cpp`：Structured MIR 到 SSA CFG 的 lowering。
- `src/main.cpp`：完整管线与优化级别控制。

## 1. 总体管线

当前编译路径是：

```text
SysY source
  -> Lexer / Parser
  -> AST
  -> Semantic Analysis
  -> in-memory Structured MacroIR
  -> MacroIR Pass Pipeline
  -> SSA CFG
  -> CFG Optimization Pipeline
  -> LLVM IR text (.ll, 调试与验证输出)
  -> AArch64 MachineIR
  -> MachineIR pre-RA optimization
  -> liveness + register allocation + spill/frame layout
  -> MachineIR post-RA optimization and Cortex-A53 scheduling
  -> handwritten AArch64 assembly (.s)
```

XML 只作为 AST、MacroIR 和 CFG 的调试输出格式。正常编译过程不把 XML 当作优化数据结构，也不反复序列化和解析 IR。这既保留了可读的调试产物，又避免 XML DOM、字符串转换和类型信息恢复进入主编译路径。

### 1.1 优化级别

当前只有两个优化级别：

| 级别 | 行为 |
|---|---|
| `-O0` | 不运行 MacroIR 和 CFG 优化，也不运行 O1 MachineIR 优化及 A53 调度；仍执行正确代码生成所必需的 SSA 构造、指令选择、寄存器分配、spill 和 ABI lowering。|
| `-O1` | 开启当前生产环境中的全部语义优化、循环优化、SSA 优化、MachineIR 优化和 A53 调度。|

MIR Pass 可以用下面的选项单独控制：

```sh
build/compiler --emit-mir input.sy -O1 \
  --mir-opt=pass-a,pass-b \
  --mir-disable=pass-c \
  -o input.mir.xml
```

选择规则是：先取优化级别的预设，再加入 `--mir-opt`，最后应用 `--mir-disable`；禁用
一个 pass 会移除它在默认序列中的全部 invocation。默认 O1 使用分阶段的固定顺序，
其中标量清理、LICM 和循环规范化会有界重复。

需要精确实验顺序或重复次数时使用：

```sh
build/compiler --emit-mir input.sy -O0 \
  --mir-pipeline=const-fold,const-prop,const-fold,dce \
  -o input.mir.xml
```

`--mir-pipeline` 完全替换默认 MIR 序列，列表顺序即执行顺序，允许同名 pass 多次出现；
它不能与 `--mir-opt` 同时使用，但仍可用 `--mir-disable` 删除某个名称的全部出现。
`--list-mir-pipeline -O1` 可打印默认序列，包括重复项。

## 2. 前端和 IR 构造中的性能设计

这些部分不是独立优化 Pass，但会直接影响后续优化质量或编译器本身的开销。

### 2.1 语义期常量求值

语义分析会计算声明维度、const 标量和全局初始化器中的常量表达式。这样做可以：

- 在进入 MIR 前确定数组形状和静态对象大小；
- 让全局初始化直接进入 `.data` 或零初始化区域；
- 避免为本可静态决定的初始化生成运行时代码；
- 给 MIR 常量传播和 CFG SCCP 提供更明确的初值。

语义期求值同时承担合法性检查，因此不会为了折叠表达式而跳过除零、类型或数组维度诊断。

**识别示例：** `const int N=2*4; int a[N]={1,2};` 在语义期确定 `N=8`、数组大小和静态 initializer，不生成运行期乘法或逐项初始化代码。

### 2.2 MacroIR 使用结构化内存对象

MacroIR 使用 `MirModule`、`MirFunction`、`MirStmt`、`MirExpr` 等 C++ 对象表达程序，而不是操作 XML 节点。节点保留类型、源码位置和 metadata。优化可以移动或克隆语义节点，同时避免：

- 从 XML 字符串重新解析类型和整数；
- 依赖 XML 子节点顺序猜测语义；
- 在每个 Pass 间进行序列化；
- 把调试格式偶然变成编译器内部 ABI。

**识别示例：** Pass 移动 `MirLocal{name="x", type=i32}` 时直接保留类型和源码位置；只有 `--emit-mir` 才把最终对象树序列化为 XML。

### 2.3 标量直接进入 SSA

CFG lowering 将普通标量局部变量建模为 SSA 变量，而不是先生成 `alloca/load/store` 再依赖 mem2reg。数组和确实需要地址的对象才进入内存。

SSA 构造使用 sealed-block 方法：

- 单前驱块直接继承当前定义；
- 多前驱块按需生成 phi；
- 未封闭块暂存 incomplete phi；
- 封闭后补齐 incoming，并移除 trivial phi。

这样可以减少早期内存流量、缩短 IR，并让 SCCP、CSE、LICM 和归纳变量分析直接工作在 SSA 值上。

**识别示例：** `int x=1; if(c) x=2; return x;` 直接在 merge 块建立 `phi [1,left],[2,right]`，不生成 `alloca x` 及两侧 store。

### 2.4 短路逻辑和结构化 CFG

`&&`、`||`、`if` 和 `while` lowering 直接建立基本块和 terminator，不先把所有条件物化为整数。后续可以：

- 删除不可达分支；
- 将比较和分支融合；
- 在小 diamond 上生成 `select/csel`；
- 保持循环 header、latch、preheader 的结构可分析。

**识别示例：** `a!=0 && b/a>2` 先以 `a!=0` 分支决定是否进入右操作数块，既保留短路语义，也让右侧除法只存在于可执行路径。

### 2.5 静态数据与批量清零

未显式初始化的全局数组输出到 BSS/zero-initializer，不生成启动期逐元素 store。局部数组需要清零时，CFG 使用 `llvm.memset` 语义节点，后端转为 libc `memset` 调用，而不是手写标量循环。

**识别示例：** `int global[1000000];` 只占 BSS；函数内 `int local[4096]={0};` 生成一次 `memset`，而非 4096 次显式 store。

## 3. Structured MacroIR Pass

当前可枚举的 MIR Pass 共 49 个。`-O1` 启用通过正确性证明和本地消融门槛的子集；
`parallel-worker-unroll`、`vectorize-affine`、
`parallel-modular-versioning`、`inline-modular-multiply-fastpath` 和
`axis-swap-conditional-row` 保留为显式可选实验，
默认关闭。命令行可逐项启用、禁用或使用 `--mir-pipeline` 重排并重复执行。
本节按理论上更理想的处理顺序介绍各项优化；当前代码中的真实顺序单独列在 10.1，
二者不要混淆。

### 3.1 `memoize-pure-recursion`

**目的：** 将具有重叠子问题的指数级纯递归改为有界记忆化计算。

**识别条件：**

- 返回值和 1 到 3 个参数都是标量 `i32`；
- 至少有两个 self-call，不调用其他函数；
- 没有循环、数组局部变量、外部写、索引 store、`break/continue`；
- 所有递归调用都有一个共同参数按正常数严格递减；
- 其余参数保持不变或形如“自身减纯表达式”；
- 整个模块只有一个外部调用点，且该调用位于 `main` 的非循环区域。

**变换：** 为函数生成 BSS 中的 `valid/value/key` 哈希表。每次调用先查询缓存，miss 时预留槽位并执行原函数，return 前提交结果。表大小为 8192，每次最多探测 16 个槽位；探测失败时执行原递归。

**正确性边界：** 不读取相邻 `.in`，不按函数名或测试名匹配。有限探测和缓存满回退保证容量判断不会改变结果；严格的调用点和副作用限制避免跨动态调用复用陈旧缓存。

**收益：** `knapsack_naive` 从指数递归降到近似 `O(NW)` 个状态，本地计时进入微秒级。

**识别示例：**

```c
int solve(int i, int cap) {
  if (i == 0) return 0;
  return max(solve(i - 1, cap),
             solve(i - 1, cap - weight[i - 1]) + value[i - 1]);
}
```

这里 `(i, cap)` 会在不同递归路径中反复出现；Pass 为这些纯函数状态建立缓存，而不是匹配 `solve` 这个名字。

### 3.2 `repeat-reduction`

**目的：** 消除“循环体与迭代变量无关，只重复做同一份标量累加”的大循环。

**识别条件：** 归纳变量从 0 开始、条件为 `iv < upper`、步长为 1；循环体无 call、数组 store、提前退出，且只有一个外部 accumulator 以 `acc = acc + invariant` 的形式更新。循环上界读取的值不能被循环体改写。

**变换：** 执行一次循环体以算出单次增量，然后生成 `acc += increment * upper`，并把归纳变量更新到上界。对 `upper <= 0` 保留原来的零次执行语义。

**收益：** 把 `O(n)` 重复工作化为 `O(1)`，是 many-matrix 类用例的主要优化之一。

**识别示例：**

```c
i = 0;
while (i < n) {
  acc = acc + (a * b + c);  // a、b、c 在循环中不变
i = i + 1;
}
// => acc += (a * b + c) * n
```

### 3.2a `repeat-modular-add`

**目的：** 把 `x = (x + C) % M` 的重复 stepping 循环从 `O(count)` 精确摘要为 `O(1)`。

**识别条件：** 归纳变量从 0 开始、步长 1、严格上界在循环内不变；循环体只包含加正常数、
对正常数取模和归纳更新。要求 `0 < C < M <= INT32_MAX/2`。

**变换：** 在 `count > 0 && x <= INT32_MAX-C` 的 guard 下计算
`(x % M + (count*C) % M) % M`，其中乘法在 i64 中完成；guard 不成立时执行原循环。
首步通过 guard 排除溢出，首轮取模后所有后续 `x+C` 都由模数上界证明不会溢出。

**识别示例：** PRNG stepping、环形计数和模状态机中反复执行常量增量取模的循环；不读取
函数名、调用实参值或测试输入。

### 3.3 `bitwise-loop-idiom`

**目的：** 识别通过逐位 `%2`、`/2` 和权值累加实现的 AND/OR/XOR。

**识别条件：** 函数结构、32 次循环、两个输入位、结果和 power 的更新必须完整匹配；只为两个输入均非负的情况启用快速路径。

**变换：** 在原函数前插入 guarded fast path，直接返回原生 `&`、`|` 或 `^`；负数等未证明范围继续执行原循环。

**收益：** 将固定 32 次、含整数除法的循环缩成单条逻辑运算，对 Huffman 类程序收益显著。

**识别示例：**

```c
while (i < 32) {
  result = result + ((a % 2) * (b % 2)) * power;
  a = a / 2; b = b / 2; power = power * 2; i = i + 1;
}
// 对已证明非负的输入生成 a & b
```

### 3.4 `modular-multiply-idiom`

**目的：** 识别通过递归 doubling 实现的 `(a*b)%m`。

**识别条件：** 基例、`b/2` 递归、double-and-mod、奇偶分支都必须匹配；快速路径要求参数非负、模数为安全正值并满足中间加法范围约束。

**变换：** 插入 guarded `WideMulMod`，lowering 为 i64 乘法和 i64 取模，再截断回 i32；不满足 guard 时保留原递归。

**收益：** 将 `O(log b)` 的递归、分支和多次模运算替换为短直线序列。

**识别示例：**

```c
int mulmod(int a, int b, int m) {
  if (b == 0) return 0;
  int half = mulmod(a, b / 2, m);
  return b % 2 ? (half + half + a) % m : (half + half) % m;
}
// => 在 guard 成立时使用 ((long)a * b) % m
```

### 3.5 `inline-tail-recursive`

**目的：** 在调用者中展开小型、纯控制流形式的尾递归 helper，使后续尾递归消除和标量优化跨越调用边界。

**识别条件：** i32 返回、无数组参数、函数完全终止、语句数不超过 40；不允许 local/store/eval/while、复杂副作用或非尾位置 self-call。

**变换：** 在调用点建立参数临时值和内联控制流，同时避免函数对自身进行无限内联。

**边界：** 这是针对小型尾递归 helper 的受限内联，不是通用任意函数内联器。

**识别示例：**

```c
int gcd_step(int a, int b) {
  if (b == 0) return a;
  return gcd_step(b, a % b);
}
int f(int x, int y) { return gcd_step(x, y); }
```

Pass 先把小型纯控制流 helper 展进 `f`，使后续 `tail-recursion` 能直接处理其中的 self-call。

### 3.6 `recursive-base-inline`

**目的：** 避免为了明显成立的递归基例真正进入被调函数。

**识别条件：** 被调函数开头存在无副作用的单分支 base guard，then 分支直接返回无副作用表达式。

**变换：** 将普通递归调用包装成 `select(base_condition, base_result, call)`。return 中的 call 暂不改写，以免妨碍后续 `tail-recursion` 形成回边。

**收益：** 消除最深层递归的 call/return、栈帧和参数传递。

**识别示例：**

```c
int fib_like(int n) {
  if (n == 0) return 1;
  return fib_like(n - 1) + fib_like(n - 2);
}
// fib_like(x) => x == 0 ? 1 : fib_like(x)
```

### 3.7 `nonzero-prop`

**目的：** 从提前返回 guard 的反面推导参数非零事实。

例如：

```c
if (a == 0 || b == 0) return ...;
// 此后可知 a != 0 且 b != 0
```

**变换：** 将后续 `a == 0`/`a != 0` 折叠为常量。参数被写入或经过不能安全合并事实的控制流后，相关事实失效。

**识别示例：** 上述 guard 后的 `if (a != 0) use(a);` 可直接变为 `use(a)`；若中途有 `a = read()`，则不再折叠。

### 3.8 `tail-recursion`

**目的：** 将 self tail-call 消成循环，避免递归栈和 call 开销。

**识别条件：** 参数不能是数组；self-call 必须是函数自身、位于 return 且不在已有循环内部。

**变换：** 先将所有新参数求值到临时变量，再统一写回参数并 `continue`；函数体外包一层 `while(1)`。

**正确性：** 临时变量保证参数求值仍然是并行赋值语义，不会因逐个覆盖参数改变后续实参。

**识别示例：**

```c
int fact(int n, int acc) {
  if (n == 0) return acc;
  return fact(n - 1, acc * n);
}
// => while (1) { if (n == 0) return acc; (n, acc) = (n-1, acc*n); }
```

### 3.9 `inline-simple`

**目的：** 内联只有单个纯 return 表达式的小函数。

**识别条件：** 参数和实参类型完全一致，实参无副作用。Pass 最多迭代 4 轮，表达式递归深度上限 96。

**变换：** 以克隆后的实参替换形参，直接用 return 表达式替换 call。

**收益：** 消除 call，并让常量折叠、代数化简和地址计算看到完整表达式。

**识别示例：** `int add1(int x) { return x + 1; }` 的 `add1(4)` 先替换为 `4 + 1`，随后可折叠为 `5`。

### 3.10 `const-fold`

递归折叠常量 unary、binary、比较、逻辑运算和常量 `select`，同时处理数组下标与初始化器。整数运算遵循目标 i32 语义；不能安全求值的表达式保持不变。

**识别示例：** `x = (2 + 3) * 4; if (7 < 9) ...` 分别化为 `x = 20` 和常量真条件。

### 3.11 `algebraic-simplify`

实现包括：

- `x+0`、`0+x`、`x-0`；
- `x*1`、`1*x`、`x/1`；
- `x*0`、`0*x`；
- 逻辑恒等式和 `!!x`。

删除某个 operand 前检查其副作用。例如只有在 `x` 无副作用时，`x*0` 才能直接变为 0。

**识别示例：** `y = (x * 1) + 0;` 化为 `y = x`；`getint() * 0` 不会被错误删成 `0`。

### 3.12 `const-prop`

**目的：** 在结构化块内传播标量常量，并传播未被任何函数写入的全局标量常量。

**保守失效规则：**

- call 清空环境；
- 非简单 store 杀死相关绑定；
- if 的两条路径不做激进 meet，离开分支时清空；
- loop 先收集写集合，杀死 loop 内改写的常量；
- 正确处理块作用域和同名 shadowing。

**识别示例：** `int a = 4; int b = a + 1;` 化为 `b = 5`；若两句之间出现未知 call，则停止传播 `a`。

### 3.13 `cf-simplify`

执行常量 `if` 分支选择、删除 `while(0)`、移除 Nop 和空块，并删除 return/break/continue 之后的不可达语句。它保持 Structured MIR，不建立通用 CFG。

**识别示例：** `if (0) putint(1); else putint(2); while (0) work();` 只保留 `putint(2)`。

### 3.14 `dce`

删除：

- 无副作用的 `Eval`；
- 从未读写、且 initializer 无副作用的局部变量；
- terminator 后不可达语句。

call、未知内存行为和带副作用 initializer 不会被删除。

**识别示例：** `int unused = 2 + 3; 1 + 2;` 可全部删除；`int unused = getint();` 必须保留输入副作用。

### 3.15 `copy-store-back`

**目的：** 消除 transpose/copy 代码中的冗余 load-store-back。

**识别示例：**

```c
tmp = A[idx];
B[idx2] = A[idx];
A[idx] = tmp;
```

当源地址结构相同且下标无副作用时，将中间 copy 改为 `B[idx2] = tmp`，并删除恢复 store。这样减少一次 load 和一次 store，也给后续 forwarding 更清楚的数据流。

### 3.16 `loop-canon`

**目的：** 为结构化 while 识别归纳变量信息，是其他循环 Pass 的基础设施。

它从循环前最近的标量初始化、循环条件和循环体末尾更新中提取：

- `induction`；
- `lower`、`upper`；
- `bound_op`；
- `step`。

该 Pass 主要写 metadata，不直接改变循环语义。完整展开、guard clamp、向量化、部分展开和并行候选分析都依赖它。

**识别示例：** `i=0; while (i<n) { body; i=i+1; }` 被标注为 `lower=0, upper=n, step=1, bound_op=<`。

### 3.17 `loop-guard-clamp`

**目的：** 删除循环开头因单调上界导致的空迭代。

**识别示例：**

```c
while (i < bound) {
  if (i > inclusive_upper) { i = i + 1; continue; }
  body;
  i = i + 1;
}
```

**变换：** 在循环前计算 `min(bound, inclusive_upper+1)`，替换循环上界并删除循环内 guard。上界表达式必须无副作用，循环必须是规范的从小到大步长 1 形式。

**收益：** 避免大量只执行比较、递增和 continue 的迭代，特别适合三角区域遍历。

### 3.17.1 `fixed-point-loop-collapse`

**目的：** 当长计数循环反复计算同一个确定性状态变换时，在证明状态已经达到固定点后
跳过剩余迭代。

Pass 首先要求 canonical loop 具有静态 trip count，归纳变量除 latch update 外不参与
循环体计算，并且循环后不再读取归纳变量。随后在闭世界调用图上递归汇总持久标量和数组
写集合。存在外部调用、递归调用、数组形参、未知内存效果或 escaping loop control 时
拒绝变换。

对于仅含顺序标量覆盖的循环，若每个旧状态读取都被本轮支配写覆盖，可以静态缩成一轮。
对于包含内部循环和用户函数调用的复杂状态，生成精确版本化：

1. 执行第一轮并保存所有可能被修改的持久标量和一维整数数组；
2. 执行第二轮，逐标量和逐数组元素比较完整状态；
3. 状态完全相同表示确定性变换满足 `F(S) = S`，直接跳过剩余轮次；
4. 任一状态不同则从第二轮后的原始状态继续执行原循环。

比较不使用哈希，因此不存在碰撞；不检查函数名、源码字符串或输入特征。快照总元素数有
固定上限，且只有静态长循环、传递调用中含循环、并实际写数组时才启用动态版本化。
编译器生成的复制和比较循环明确禁止自动并行化，避免为一次性检查启动线程池。

### 3.18 `licm-lite`

**目的：** 将循环内纯标量 local initializer 外提到循环前。

**限制：** 整个循环体不能含 call；initializer 无副作用；读取的名字不能被循环写；局部名不能与父块冲突，且该 local 不在循环中被重新 store。

**识别示例：**

```c
while (i < n) {
  int stride = width * 4;  // width 在循环中不变
  sum = sum + a[i * stride];
  i = i + 1;
}
```

`stride` 的计算被移到循环前。这是一版结构化、局部而保守的 LICM；SSA 层还会运行更一般的自然循环 LICM。

### 3.19 `repeat-div-rem-pow2`

**目的：** 折叠“连续除以同一个 2 的幂，最后再取模”的完整 helper 函数。

**识别条件：** 规范循环从 0 到运行期 count、步长 1；每轮仅执行 `value /= 2^k`，最终返回 `value % 2^k`；value 是参数，count 只读取参数。

**变换：** 生成 `RepeatedDivRemPow2(value,count)` 专用 MIR 节点。后端用符号正确的移位/掩码直线代码替代循环和反复除法。

**识别示例：**

```c
i = 0;
while (i < count) { value = value / 8; i = i + 1; }
return value % 8;
```

### 3.20 `pure-call-licm`

**目的：** 外提循环首个必执行语句中的递归或传递纯函数调用，同时完整保留零次循环语义。

**证明：** 模块内闭世界 fixed point 只把“参数与 local 均为标量、只读 const scalar global、
只写自身 scalar local/参数、且只调用同一纯调用闭包”的函数标记为纯。候选表达式读取的名字
不能在循环中被写；条件和 store 地址不能含 call；条件 Select 只能作为完整表达式整体外提。

**变换：** 不把调用无条件移到 preheader，而是生成：

```c
if (loop_condition) {
  int invariant = pure_call(...);
  while (loop_condition) { use(invariant); }
}
```

因此原循环不执行时不会新增调用；原循环执行时，候选原本就在首条语句中必然求值。CFG LICM
明确不投机移动 call，调用外提只走这条带守卫的结构化路径。

### 3.21 `loop-unroll`

**目的：** 完全展开小常量次数循环。

**限制：**

- trip count 必须可由 canonical metadata 精确计算，且不超过 8；
- body cost 不超过 48；
- 每函数代码增长预算 512；
- 无 call、break、continue；
- 归纳变量只能有一次 store；
- 不重复展开已展开 body。

**变换：** 按 trip count 克隆循环体，保留每次迭代 metadata，删除循环控制。

**识别示例：** `for (i=0; i<4; i++) sum += a[i];` 被克隆为四次 load/add，不再保留循环控制。

### 3.22 `memory-cell-promote`

**目的：** 把循环中频繁访问的同一数组单元提升到标量临时变量，近似局部 MemorySSA scalar promotion。

**候选：** 同一 cell 至少有 2 次 store 和 3 次 load，并优先选择访问总数最多者。地址相等和不别名由 affine/range facts 保守验证；索引变量写入后不再允许访问该 cell。

**变换：** 循环体开始 load 一次，中间访问改为标量，最后 store 一次。遇到 call、未知别名、控制流或范围证明不足时拒绝。

**收益：** 减少 DP cell 的重复 load/store，让条件更新进入寄存器并有机会降为 `csel`。

**识别示例：** 在一次内层迭代中多次读写 `dp[i][j]`，且别名分析证明其他地址不会覆盖它时，转换为 `cell = dp[i][j]`、若干标量更新、`dp[i][j] = cell`。

### 3.23 `vectorize-muladd`

**目的：** 将连续 i32 数组上的乘加循环替换为专用 NEON 操作。

**识别条件：** canonical `i=0; i<n; i++`，body 只有一条连续 store 和归纳变量更新；表达式匹配 destination load、循环不变 coefficient 和连续 source load 的乘加形式。

**变换：** 生成 `VectorMulAdd`，记录三个基址、count、vector width=4 和 runtime alias guard。AArch64 后端生成 NEON 主循环与标量尾部。

**识别示例：** `for (i=0; i<n; i++) dst[i] = dst[i] * coefficient + src[i];` 生成每次处理 4 个 i32 元素的 NEON 主循环。

### 3.24 `row-update-interchange`

**目的：** 把三角矩阵行更新中的短标量归约交换成连续向量更新，改善访存局部性并为 NEON 提供足够长的内层循环。

**识别条件：** 三层 canonical step-1 循环必须分别满足 `row=0..upper`、`column=row..upper`、`reduction=0..row`；递推必须为 `value = value +/- data[row][reduction] * data[reduction][column]`，初值和最终写回均为 `data[row][column]`，所有地址属于同一个二维 i32 对象。

**正确性证明：** 由 `reduction < row <= column` 可知系数单元、源行和目标区间互不重叠。交换后每个目标元素仍按递增的 `reduction` 次序更新，不改变有符号 i32 的逐步环绕结果；同时恢复源程序可观察的 `column`、`reduction` 和 accumulator 最终值。

**变换：** 对每个 `reduction` 生成从 `column=row` 开始的连续 `VectorAxpy`，其操作符保留为加或减，再由 AArch64 后端生成 NEON 主循环和标量尾部。

### 3.25 `vectorize-fill`

支持两类模式：

1. 同一循环中对两个连续 i32 数组填充两个常量；
2. 周期为 2 到 256 的 2 的幂、形如 `a[i]=i; if (i%period==0) a[i]=constant` 的 periodic iota fill。

第一类生成 width=4 的双数组 NEON fill，并保留运行期 alias guard；第二类生成 width=8 的专用周期 iota 向量序列。两者都要求从 0 开始、步长 1、连续最后一维访问和无副作用上界。

**识别示例：** `a[i]=3; b[i]=7;` 的双数组常量填充，或 `a[i]=i; if (i%16==0) a[i]=0;` 的周期 iota 填充。

### 3.25.1 `unroll-and-jam`

**目的：** 将相邻两个外层迭代的同界标量归约合并进一个内层循环，形成两个独立 accumulator，
让 A53 能交错发射 load/multiply/subtract。

**证明：** 内外层必须都是 `<`、step-1 canonical loop；外层体严格由 accumulator 初始化、
内层初始化、唯一内层归约、唯一数组写和 latch update 构成。内层上界等于外层下界；对写入
同一数组对象的每个 load，必须能由 `inner < inner_upper <= outer` 在某一数组维度证明不别名。
相邻 accumulator 的初值还必须读取与最终写回完全相同的地址形式，且写地址有一个维度直接
等于外层 induction。变换保留两个迭代内部及两次最终 store 的源程序顺序。

### 3.24.2 `pure-call-cse`

**目的：** 在结构化基本块内只计算一次完全相同的昂贵纯调用表达式，供后续语句复用。

纯度由闭世界递归 fixed point 证明：函数只能操作标量形参/局部量、读取 const scalar 全局并
调用同样已证明纯的函数。CSE 候选必须只有标量输入且结构、类型、callee 与全部 operand
完全一致；缓存不跨 scalar store、控制流、自定义向量/并行语句或任何不纯/未知 call，含动态
数组读取的实参也不缓存。首次出现被物化为带 `pure_call_cse` proof metadata 的局部量。

**识别示例：** 同一循环迭代的两个输出都使用 `f(x,y)`，且 `f` 闭世界纯、两次之间只写数组
输出时，第二次复用第一次结果；若参数直接读取数组或中间更新了标量，则拒绝。

### 3.24.3 `ordered-recurrence-unroll`

对 MemorySSA 已将固定数组单元提升为标量的条件式 DP recurrence 做 factor-2 顺序展开。
候选必须形如“条件读取旧 DP 单元，成立时以不读取旧值的候选表达式替换”，并至少包含
两个随归纳变量变化的数组 load；call、嵌套循环、数组 store、整数除法和普通局部 reduction
均不进入该 pass。主循环使用 `iv + 1 < upper` 证明两次迭代都存在，两个克隆体仍按源码
次序执行，随后由原循环处理 0/1 个尾迭代，因此不重关联递推。

### 3.24.4 `row-recurrence-interchange`

识别 `k -> i -> vector j` 的行独立整数 recurrence：目标行和 coefficient 按 `i`
分区，addend 行按 `k` 读取，每个输出元素只沿 `k` 形成顺序 recurrence。闭世界调用图
必须证明 destination、coefficient、addend 三个数组形参在所有调用点都绑定到两两不同的
全局或局部 concrete array。变换为 `parallel i -> k -> vector j`，将原来每个 k 的潜在
同步改为每次函数调用一次静态四路分块，同时严格保留每个 `(i,j)` 的 k 更新顺序和原 skip
条件。无法证明 alias、地址维度、完整 latch 或 guard 形态时拒绝。

### 3.25 `partial-unroll`

**目的：** 对 A53 上整数除法占主导的循环做 guarded factor-4 展开。

**限制：** canonical、无嵌套循环、无 call、无 break/continue、body cost 不超过 96，且包含整数除法并只有一次归纳变量更新。

**变换：** 运行时除数使用四份 body 的主循环和原始标量尾循环，减少稳态 guard 并扩大
独立 `sdiv` 调度窗口；短路主条件只在 `iv < upper` 时计算 `upper-iv`，且要求非负初值，
因此差值不会溢出。常量除数已经使用 magic-number lowering，继续采用第 2、3、4 份前
逐次 guard 的旧形态，避免额外尾循环建址成本。

**取舍：** 增加约 25% 的相关函数代码体积，换取减少约四分之三的循环回边和更大的调度窗口。当前 factor-4 是在新后端上重新测量后启用的版本。

**识别示例：** `for (i=0; i<n; i++) sum += a[i] / divisor;` 被 guarded 地展开四份，尾部不足四次时逐份检查条件。

### 3.25.1 `collapse-even-runs`（O1 默认启用）

该 pass 在尾递归消除后识别 `value % 2 == 0` 分支中的
`value = value / 2; count = count + 1; continue`，用 `cttz(value)`、一次算术右移和一次
计数更新折叠连续偶数段。零值走原始 backedge，AArch64 将 `cttz` 降为 `rbit + clz`。

变换完全基于递推结构，不读取函数名、输入值或数组规模。tail-call 内联会把 self-call
backedge 的语义 metadata 复制到调用点，使该 pass 同时覆盖保留的函数和真正执行的
内联 worker。修复 metadata 传播后，三组五轮冷热交替配对的几何平均收益为 `2.125813x`，
因此恢复为 O1 默认。

### 3.26 `parallel-mark`

**状态：O1 默认启用，并由后续 `parallel-outline` 消费分析结果。**

它对 canonical loop 收集标量写和数组访问，要求：

- 无未知/不纯 call、逃逸当前候选循环的 break/continue/return 和自定义向量节点；闭世界
  证明只读 const scalar 的纯函数允许调用，嵌套循环内部的 break/continue 不视为逃逸；
- 除归纳变量和循环局部变量外，不存在 loop-carried scalar 写；
- 每个数组写都由归纳变量唯一分区；连续行布局还可证明
  `base[outer*stride+inner]`、`inner in [0,stride)` 的切片互不相交；
- 同一数组的其他访问在同一维度使用相同归纳变量，其他维度不依赖归纳变量。

指针形参默认可能 alias。闭世界中所有调用点若都把一对形参绑定到两个不同的全局或局部
数组对象，则记录该参数对为 distinct；任一调用点来自参数转发、子数组或同一对象时仍按
may-alias 处理。

整数 `+ / & / | / ^` 环绕 reduction 可以直接分块。形如
`acc = (acc + contribution) % M` 的 i32 reduction 还可在 `0 < M <= INT32_MAX/2` 时进入
运行时版本化：初值和每次贡献均落在 `[0, M)` 才使用并行结果，否则从并行前快照恢复并
顺序重跑。结果写入 `parallel_candidate`、`parallel_reason` 和 reduction metadata，随后由
`parallel-outline` 生成 pthread worker。

除单位步长外，还接受 `iv += invariant_stride` 的 `<` 循环。outline 前必须证明 stride
是循环不变标量、归纳变量在循环后不再读取，并在运行时检查 `stride > 0`；trip count 使用
64 位 ceiling division 计算，分块端点超出 i32 时回退顺序路径。动态步长的 `mod+` 仅在
静态范围分析已证明每次贡献位于 `[0, M)` 时并行，避免分块改变 C 有符号余数的代表元。

**识别示例：** `for (i=0; i<n; i++) a[i]=b[i]+1;` 是分区写候选；
`sum += a[i]` 是整数加法 reduction 候选；带未知 call 或跨迭代数组依赖的循环仍拒绝。

## 4. SSA CFG 优化

CFG 优化在 `-O1` 下运行。Pass 不是独立 CLI 开关。模块先运行 hot leaf inline 和第一轮
常量实参区域内联，再做最多 3 轮轻量标量清理、第二轮区域内联、纯函数分析和全局标量
局部化；随后每个函数最多运行 4 轮完整优化直到稳定。本节的描述顺序采用理论上更理想的
排列：先化简并暴露循环，再做循环不变量与归纳变量优化，最后进行 if-conversion 和 DCE。

每轮函数级优化的固定顺序是：trivial phi elimination、SCCP、SSA 代数化简、常数乘法强度削减、remainder-test simplify、局部 CSE、局部内存 forwarding、单前驱跨块 CSE/forwarding、小 diamond if-conversion、循环分析与 LICM、指针归纳变量强度削减、标量归纳变量强度削减、DCE。后一个优化因此可以消费前一个优化暴露出的模式，下一轮再清理新产生的机会。

### 4.1 受限 hot leaf inlining

先收集无递归、可安全复制的小型叶函数，再只在循环热点调用点内联。当前策略包括：

- 限制 callee 大小和总内联代码预算，单 caller 最多增长约 240 条 CFG 指令；
- 拒绝不适合复制的控制流、递归和复杂内存行为；
- 对曾导致 transpose 回归的 pointer-parameter 场景保持保守；
- 每次内联重命名 SSA value 和 block，修复返回值与 CFG edge。

它在 global scalar localization 之前运行，使被内联 helper 对全局标量的访问也能进入 caller SSA。

**识别示例：** `for (...) sum += square(a[i]);` 中，`square` 是短小、无递归的叶函数时，把 `a[i] * a[i]` 直接放进热点循环。

热循环调用若包含编译期常量标量实参，还可进行受预算约束的区域内联。该路径允许 callee
访问内存或继续调用普通函数，但要求调用图无环、无指针参数、无 alloca/并行/向量伪指令，
并限制 CFG block、指令数、每 caller 总增长量和站点数。管线采用
`inline -> bounded SCCP cleanup -> inline -> global localization`，第二轮消费第一轮暴露的
常量 select、dispatch 和新常量调用实参。

同一路径也接受无子调用、无指针参数且不超过 48 条 CFG 指令的封闭小区域。它允许小型
有状态 helper 在热循环内联，但仍受调用图、每 caller 总增长量和站点数限制。

**识别示例：** 热循环反复调用 `consume(3)`，而 `consume(width)` 内按 width 选择不同
状态更新路径时，内联后 SCCP 只保留 `width == 3` 的路径；动态 width 调用不走此路径。

### 4.2 跨函数纯度分析

模块先假设源函数纯，然后迭代删除以下函数的纯属性：

- 有 store、memset 或自定义向量写；
- load 非 const global；
- 调用未知或非纯函数。

收敛后给 call 标记 `pureCall`。DCE、CSE 和调度只能删除或跨越被证明为纯的调用；runtime I/O、计时函数和未知调用仍是副作用边界。

**识别示例：** `int square(int x) { return x*x; }` 可标为纯；包含 `putint(x)` 或 `global=x` 的函数不可标为纯。

### 4.3 全局标量局部化

对直接访问某个全局标量、且调用不会访问该值的函数：

- entry load 一次；
- 通过 dominance frontier 插入 phi；
- 将 load/store 改成 SSA 定义；
- 在必要出口或调用边界写回。

它减少大函数中反复访问全局变量的内存流量。模块为每个函数和每个 scalar global 计算
跨过程 mod/ref 固定点摘要；任意可达 callee 读取或写入目标 global 时都拒绝局部化。
仅检查 callee 不写是不充分的，因为 callee 可能需要观察 caller 在调用前完成的 store。
未知外部调用、指针别名或不受支持的直接访问同样导致拒绝。

**识别示例：** call-free 函数在循环中多次执行 `global_count++` 时，把它变为入口 load、循环内 SSA 更新、出口 store。

### 4.4 trivial phi elimination

若 phi 除自身引用外只有一个唯一 incoming 值，则用该值替换 phi，并递归清理因此产生的新 trivial phi。它减少 phi elimination 阶段的 copy 和寄存器压力。

**识别示例：** `%x = phi [7, %left], [7, %right]` 直接替换为常量 `7`。

### 4.5 SCCP：稀疏条件常量传播

使用三值 lattice：

```text
Unknown -> Constant -> Overdefined
```

算法同时传播 SSA 值和 executable edge：

- 常量折叠整数、浮点、转换和比较；
- phi 只合并可执行前驱；
- 常量条件只标记实际分支可执行；
- 删除不可达块和被常量替换的纯指令；
- 将常量条件分支变为无条件分支并重建边。

除零、`INT_MIN/-1` 和不能安全计算的浮点转换不会折叠。

**识别示例：** `%c = icmp eq 2, 2; br %c, T, F` 只保留到 `T` 的边，并使只来自 `F` 的 SSA 值变为不可达。

### 4.6 SSA 代数化简

处理常见整数恒等式，并额外消除 `select i1 c, 1, 0`、`zext i1` 后再与 0 比较的布尔往返。
`select c, zext d, 0 != 0` 规范为 `c && d`，替换完成后统一重写 operands、phi 和 terminator。

**识别示例：** `%y = add %x, 0` 变为 `%x`；`icmp ne (zext (icmp slt a,b)), 0` 恢复为原始比较结果；嵌套布尔 guard 不再产生连续 `cset/csel/cmp` 往返。

### 4.7 remainder-test simplify

识别只用于零/非零测试的 remainder，特别是 2 的幂除数，将 `%` 计算改为 bit mask 测试。它要求 use count 和比较语义可证明等价，不改变需要实际余数值的表达式。

**识别示例：** `if (x % 8 == 0)` 化为 `if ((x & 7) == 0)`；`y = x % 8` 因需要余数值而不改写。

### 4.8 常数乘法强度削减

将 i32 乘以正 2 的幂替换为 `shl`。更复杂的 3/5/9 倍模式留给 AArch64 emitter 用 shifted-add 选择，避免在 SSA 层过早扩张指令数。

**识别示例：** `%y = mul i32 %x, 8` 化为 `%y = shl i32 %x, 3`；乘以 9 暂留给后端选择 `add wY, wX, wX, lsl #3`。

### 4.9 局部 CSE

在单基本块内以 opcode、类型、predicate 和 operands 构造表达式 key，复用已出现的纯表达式。store/call 等副作用不会被错误合并。

**识别示例：** 同一块中的 `t1=a*b+c; ...; t2=a*b+c;` 在 operands 未改变时让 `t2` 复用 `t1`。

### 4.10 局部 load forwarding 与 store forwarding

在一个基本块内跟踪已知内存值：

- 相同地址的后续 load 可复用前值；
- store 更新该地址的当前值；
- 可能别名的 store、call、memset 和向量写使相关事实失效。

别名判断以 pointer root 为基础；无法证明独立时按可能别名处理。块内地址键会将
`getelementptr` 归一成“根指针 + i32 仿射字节偏移”。加、减以及常数乘法按 i32
环算术规范化，因此可以严格证明 `(i + 1) - 1` 与 `i` 相同，但不会利用范围、输入
分布或潜在未定义行为猜测地址相等。

**识别示例：** `store 7, p; x = load p` 让 `x` 直接取 `7`；展开后的
`store a[i], v; x = load a[(i+1)-1]` 也让 `x` 复用 `v`。中间若有可能写 `p`
的 call 或别名 store，则仍执行 load。

### 4.11 单前驱跨块 CSE/load forwarding

将 CSE 和只读 load forwarding 延伸到唯一前驱块。为了避免错误跨越循环迭代，不从 backedge 前驱继承表达式和内存事实。该优化能清理结构化 lowering 产生的短跳板块，同时不需要完整全局 MemorySSA。

**识别示例：** 前驱块算出 `%x=a+b`，唯一后继再次计算 `a+b` 时复用 `%x`；若该边是 loop backedge 则拒绝继承。

### 4.12 自然循环、支配关系与 SSA LICM

通过 dominator 找 backedge，构造 natural loop、preheader、exit 和 `CfgLoopInfo`。LICM 只外提：

- operands 在循环外定义；
- 无副作用、不会 trap 或改变内存顺序；
- 对 load 有足够 alias/clobber 证明；
- 外提位置支配所有使用。

该层比 `licm-lite` 能处理更一般的 SSA 表达式和 CFG 循环。

**识别示例：** 循环内每轮计算 `stride=width*4`，且 `width` 在循环外定义时，把乘法移动到 preheader。

### 4.13 标量归纳变量强度削减

识别 canonical phi、初值、常量 step 和 latch update。对循环内由归纳变量构成的乘法/加法派生量建立新的递归 SSA 值：在 preheader 计算初值，每轮只加固定增量，避免热循环内重复乘法。

**识别示例：** `offset = i * 12` 在 `i++` 循环中变为 `offset_phi`，每轮执行 `offset_next = offset_phi + 12`。

### 4.14 指针归纳变量强度削减

将每轮重复 GEP 的地址计算转换为 pointer induction：

- preheader 计算初始地址；
- header phi 选择初始/下一地址；
- latch 按固定字节步长更新；
- 循环内访问复用当前指针。

当前实现带 profitability 和活跃区间限制：零基、非零基和 affine index 只有在预计减少地址计算且不会明显扩大跨块寄存器压力时才转换。单位步长、可直接使用 AArch64 indexed addressing 的情况可能保留原 GEP。

**识别示例：** `load a[i*3+base]` 的循环可先算 `&a[base]`，随后每轮把当前指针加 12 字节。

### 4.15 小 diamond if-conversion

识别两个分支都很小、无 call/内存写/异常控制，且 merge phi 为纯标量值的 diamond：

```text
      cond
     /    \
  valueA valueB
     \    /
      phi
```

改为 SSA `select`，后端进一步生成 AArch64 `csel`。这样消除难预测短分支，但不会把大型分支或带副作用路径改成无条件执行。

**识别示例：** `x = cond ? a : b` 的两臂都只是纯标量值时，diamond 合并为 `select cond,a,b`，最终成为 `csel`。

### 4.16 SSA DCE

统计 SSA use，反复删除结果无使用的纯指令和无使用的 phi。带副作用 call、store、memset 和未知内存操作始终保留。

**识别示例：** `%tmp = add %a, %b` 若没有任何 use 就删除；无返回值的 `putint` 调用不能删除。

## 5. 指令选择中的性能设计

这些模式随 AArch64 lowering 始终可用，不是单独的 O1 Pass；但许多模式需要 O1 提供更干净的 CFG 才能命中。

### 5.1 延迟地址物化和 GEP folding

指令选择器维护 `AddressAlias {base, constant_offset, index, shift}`，而不是每见一个 GEP 就立即生成指针寄存器。

- 所有常量下标折叠为字节 offset；
- 单个 i32 动态下标、stride=4 时保留为 `[base, windex, sxtw #2]`；
- 小 2 的幂 stride 使用 `add base,index,lsl #shift`；
- 其他 stride 使用 multiply-add 地址模式；
- load/store 最终尽量直接消费 base+offset 或 base+scaled-index。

这减少热循环中的 `sxtw/add/mul`，也缩短临时指针 live range。

**识别示例：** `x = a[i];` 的 i32 下标访问直接选择 `ldr wX, [xBase, wIndex, sxtw #2]`，不先生成独立的扩展和地址加法。

### 5.2 全局基址复用

函数中使用到的全局符号基址集中在 entry 物化一次，后续地址以该虚拟寄存器为 base。避免在循环或每次访问前重复 `adrp/add`。

**识别示例：** 循环中反复访问 `global_a[i]` 和 `global_a[i+1]` 时，只在 entry 生成一次 `global_a` 的页地址和页内偏移。

### 5.3 比较与条件分支融合

若 `icmp/fcmp` 结果只被紧随的 branch 使用，则不物化布尔寄存器，MachineIR terminator 直接携带比较 operands 和 predicate，输出 `cmp/fcmp + b.cond`。

普通布尔条件选择 `cbz/cbnz`；`(x & power_of_two)==0/!=0` 且 mask 只有一个 use 时融合为 `tbz/tbnz`，同时删除独立的 `and` 和比较。

**识别示例：** `if (a < b)` 直接成为 `cmp wA,wB; b.lt target`；`if ((flags&8)==0)` 成为 `tbz wFlags,#3,target`。

### 5.4 `select` 与比较融合

SSA `select` 若条件来自单 use 的整数比较，MachineIR `Select32` 直接携带比较 operands 和 predicate，输出 `cmp + csel`，不生成中间 i1 值。

**识别示例：** `m = a < b ? a : b;` 选择为 `cmp wA,wB; csel wM,wA,wB,lt`。

### 5.5 multiply-add/subtract 融合

同块相邻、use count 安全的：

- `a*b + c` -> `madd`；
- `c - a*b` -> `msub`。

被融合 multiply 不再单独发射。对 3、5、9 倍再加小立即数的模式，emitter 可能选择 shifted-add 加立即数，避免加载乘数。

**识别示例：** `y=a*b+c` 选择为 `madd wY,wA,wB,wC`，`y=c-a*b` 选择为 `msub`。

### 5.6 phi edge blocks 与并行 copy

phi 在 predecessor-successor edge 上 lowering 为 copy。必要时创建专用 edge block，避免在一条 predecessor 到多个 successor 的路径上无条件执行错误 copy。寄存器分配用 copy preference 尽量把 phi 两端分到同一物理寄存器，post-RA 再删除已合并 copy。

**识别示例：** merge 块的 `%x = phi [%a,left], [%b,right]` 在两条入边分别放 `%x=%a` 和 `%x=%b`，两份 copy 可由 coalescing 消掉。

### 5.7 专用向量和循环 idiom MachineOpcode

`VectorMulAddI32`、`VectorFill2I32`、`VectorIotaFillI32` 和 `RepeatDivRemPow2` 保持为高层 MachineOpcode，直到 emitter 才展开。这样避免通用 RA/调度错误拆散专门设计的 NEON 循环，并把它们当作调度 barrier。

**识别示例：** MIR 的 `VectorMulAdd` 不展开成几十条普通 MachineIR，而是选择成一个 `VectorMulAddI32`，最终由 emitter 一次生成完整 guarded NEON loop。

## 6. MachineIR 优化与活跃区间管理

### 6.1 Machine CFG 简化

pre-RA 和 post-RA 都会运行控制流清理：

- 穿透只含无条件跳转的空块；
- 当 successor 只有一个 predecessor 时直接合并块；
- 删除不可达块并重编号；
- 更新 branch target 和 successor。

这减少跳转、phi-copy trampoline，并扩大基本块内调度空间。

**识别示例：** `B1: b B2` 且 `B2` 只有 `B1` 一个前驱时，把 `B2` 指令并入 `B1`；完全不可达的 `B3` 被删除。

### 6.2 纯计算下沉

对无内存副作用的地址和整数计算，若定义很早、唯一或主要使用很晚，则在不跨越依赖和 barrier 的前提下向 use 靠近。目标是缩短 live range，避免：

```c
x = calculate();
do_a(); do_b(); do_c();
use(x);
```

中的 `x` 长时间占用寄存器。call、计时调用、内存 barrier 和控制流边界限制移动。

**识别示例：** 上例的 `calculate()` 若实际是若干无副作用整数或地址指令，可移到 `use(x)` 前；若它是 call 或 load，则不按该规则移动。

### 6.3 Machine 级自然循环与热度权重

MachineIR 重新分析 predecessor、dominator、live-in/live-out 和 natural loop。处于循环内的 use/definition 获得更高 spill weight，嵌套深度越高权重越大。图着色选择 spill candidate 时使用 `weight/degree`，优先保留热循环值。

**识别示例：** 一个值在双重循环内每轮使用，另一个只在冷 exit 使用，即使二者冲突，前者也获得更高权重并优先留在寄存器。

### 6.4 高压力 live-through splitting

当 loop header 的 live-in 超过 GPR 18 或 FPR 14 时，寻找“穿过循环但循环内完全不使用、只在 loop exit 后继续使用”的低权重值：

- preheader store 到专用 stack object；
- loop exit reload 成新虚拟寄存器；
- 重写 exit 支配区域的使用。

它用循环外两次内存操作换取整个热循环少占一个寄存器。只处理有唯一安全 exit 形态的循环，避免引入复杂补偿代码。

**识别示例：** `saved` 在循环前定义、循环体完全不用、退出后才使用时，在 preheader 暂存并于 exit reload，避免它贯穿整个高压力循环。

## 7. 活跃性分析、寄存器分配与 spill

### 7.1 数据流活跃性分析

寄存器分配器按基本块计算 use/def，再迭代求解：

```text
liveOut[B] = union(liveIn[S]) for S in successors(B)
liveIn[B]  = use[B] union (liveOut[B] - def[B])
```

随后逆序扫描每个块建立 interference graph。call 处活跃值被标记为 live-across-call，定义和当时 live set 建立冲突边。

**识别示例：** `a=...; b=...; use(a); use(b);` 中 `a` 与 `b` 的 live range 重叠并产生冲突；若 `use(a)` 在 `b` 定义前，二者可共用寄存器。

### 7.2 分寄存器 bank 图着色

GPR32/GPR64 共用 GPR bank，FPR32/FPR64 共用 FPR bank。简化阶段优先移除 degree 小于可用颜色数的节点；必须猜 spill 时选择 `spillWeight/degree` 最低者。回填颜色时考虑所有已着色冲突邻居。

**识别示例：** 同时活跃的 i32 指针索引和 i64 地址都占用 GPR 颜色；浮点临时值只与 FPR bank 中的活跃值冲突。

### 7.3 copy coalescing preference

对同 bank 的 `Copy`，在不违反 interference 的前提下记录双向颜色偏好。着色时先尝试 partner 的颜色，从而合并 phi copy、参数 copy 和普通 move。post-RA 再删除源/目标物理寄存器相同的 copy。

**识别示例：** `%dst = Copy %src` 且两者不干涉时都分到 `w9`，这条 copy 最终不发射。

### 7.4 自适应 caller-saved / mixed allocation

每个无 stack 参数函数会比较两套分配：

1. 传统 callee-saved 主导方案；
2. 扩大 caller-saved 可用范围的 mixed/leaf 方案。

比较顺序是加权 spill cost、spill 数、未合并 copy 数。只有第二方案更好或等价且 copy 不更多时才采用。live-across-call 值仍被限制到调用后可保持的颜色集合。

这让 call-free 大函数和叶函数能使用更多便宜寄存器，同时避免对有调用函数盲目扩大保存成本。

**识别示例：** call-free 的矩阵内核可选择更多 caller-saved 寄存器而不保存恢复；值跨越 `foo()` 调用时仍限制到可保持集合或 spill。

### 7.5 spill 与栈布局

无法着色的虚拟寄存器获得 8 字节对齐 spill slot。frame 依次布局：

- outgoing call argument 区；
- local stack objects；
- spill slots；
- 实际使用的 callee-saved GPR/FPR 保存区。

最终 frame 按 16 字节 ABI 对齐。emitter 在读取 spilled operand 时插入 load，在提交 spilled definition 时插入 store，并使用保留 scratch register，确保 spill 后仍能编码复杂指令。

**识别示例：** 当同一位置活跃值超过可用颜色时，低权重 `%cold` 获得 stack slot；每个 use 前 reload、每个 def 后 store，frame 总大小向上对齐到 16 字节。

## 8. Post-RA 优化与 Cortex-A53 调度

### 8.1 post-RA scalar diamond folding

寄存器分配后再次检查简单 select diamond。此时可以依据实际物理寄存器判断 copy 是否真的可消除，并折叠为 `Select32/csel`，随后清理块和跳转。

**识别示例：** 两臂分别只把 `w1`/`w2` copy 到同一 merge 结果寄存器时，改为一条 `csel` 并删除两个短分支块。

### 8.2 post-RA 单用途定义重定向

完成寄存器分配和块内调度后，若纯算术/地址指令的结果只被紧邻 copy 使用，则让
producer 直接写入 copy 的物理目标寄存器并删除 copy。要求两端类型相同、均未 spill，
中间虚拟寄存器在全函数只有一个定义和该用途，并且 producer 的原物理目标不与任一
输入物理寄存器相同。最后一项排除原指令同时承担破坏性 loop-carried 状态更新的情形；
这类序列必须保留原目标写入和后续 copy。

该变换不在 pre-RA 阶段运行：消融显示过早重定向会扰动着色并增大部分并行 worker；
post-RA 版本不改变寄存器分配、spill 或 frame。调度前后各运行一次，第二次消费调度
刚形成的相邻 producer/copy。

**识别示例：** 原物理形式 `x19 = add x23, 5600; x23 = copy x19` 可变为
`x23 = add x23, 5600`；`w23 = sub w23, w24; w25 = copy w23` 因原目标与输入
重叠而拒绝变换。

### 8.3 A53 调度模型

Cortex-A53 是双发射、顺序执行核心。调度器仅在 O1、仅对循环块、仅在单基本块内工作，窗口最多 16 条指令。

它建立以下依赖：

- RAW：读依赖；
- WAR：反依赖；
- WAW：输出依赖；
- 保守内存顺序依赖；
- 已分配物理寄存器依赖。

barrier 包括 call、参数 setup、自定义向量操作、计时边界和任何涉及 spilled virtual register 的指令。调度不跨块，不改变 instruction、move、spill 或 frame 数量。

**识别示例：** `ldr w0,[x1]; add w2,w0,w3` 之间若有 ready 的独立 `add w4,w5,w6`，调度后把独立 add 放到 load-use 间隙；不会跨越 call 或块边界。

### 8.4 双发射启发式

指令被分类为 load/store、普通整数、乘除、浮点等 issue class。选择 ready 指令时倾向：

- 与上一条无直接数据依赖；
- issue class 互补；
- 拉开 load 与第一次 use；
- 避免连续堆积普通 load；
- 保留可合并为 `ldp/stp` 的相邻内存访问；
- 不增加寄存器压力和代码条数。

Apple Silicon 本地时间不用于决定该调度器是否启用，因为 Apple 核心是强乱序执行，不能代表 A53 的 load-use 和双发射行为。

**识别示例：** ready 集合中同时有普通整数 `add` 和独立 load 时优先交错发射；两个存在 RAW 的 `add` 不会仅为双发射外观而交换。

## 9. AArch64 emitter 中的性能实现

### 9.1 合法立即数和地址偏移

emitter 优先使用 AArch64 指令可编码的立即数和 scaled/unscaled offset。偏移不合法时才用 scratch register 计算完整地址。这样使常量 GEP folding 真正减少指令，而不是把 offset 再物化回来。

**识别示例：** `a[7]` 的 i32 load 直接发射 `ldr w0,[xBase,#28]`；只有超出 load/store offset 编码范围时才先计算地址。

### 9.2 相邻访存合并为 `ldp/stp`

发射时检查相邻、同类型、同 base、连续 offset 的两个 load 或两个 store。寄存器和地址均满足编码限制时输出 `ldp/stp`。callee-saved 保存恢复也成对使用 `stp/ldp`。

该合并减少指令数和地址生成开销，并适合 A53 的 load/store pipeline。潜在别名顺序在更早调度阶段已被保守保持。

**识别示例：** 相邻的 `ldr w0,[x1,#0]` 与 `ldr w2,[x1,#4]` 在约束满足时合并为 `ldp w0,w2,[x1]`。

### 9.3 常数有符号除法

`x / constant` 不直接使用高延迟 `sdiv`：

- `±1` 使用 move/neg；
- 2 的幂使用带符号修正的 shift；
- 其他常数使用 signed magic multiplier、`smull`/高半结果、修正和算术右移。

`x % constant` 通常先求优化后的 quotient，再用 `msub` 计算 `x-q*d`。二次幂常量使用
绝对值、低位 mask 和条件恢复符号；`%2` 进一步缩短为 `cmp + and + cneg`。该序列对
负被除数和 `INT_MIN` 仍保持向零截断余数语义。运行期除数仍使用 `sdiv`，余数使用
`sdiv+msub`。

这不是“模意义逆元”替代整数除法；magic-number 变换精确保留有符号截零除法语义。

**识别示例：** `x/8` 使用符号修正加算术右移；`x/10` 使用 magic multiplier；`x%d` 在 `d` 为运行期值时仍使用 `sdiv+msub`。

### 9.4 分支 fallthrough 布局

若 branch target 正好是下一个块，则省略无条件 `b`。条件分支根据 true/false 哪一侧 fallthrough 选择正向或反向 condition，减少一条跳转。大型函数需要长条件跳转时生成安全的 inverted short branch + long `b` 序列。

**识别示例：** `b.eq then; b else; then:` 若 `then` 紧邻当前块，可反转为 `b.ne else` 并自然 fallthrough 到 `then`。

### 9.5 叶函数 frame record 省略

满足条件的叶函数省略 `x29/x30` frame record 建立和恢复；只保存实际使用的 callee-saved 寄存器。空 frame 的简单叶函数因此可以接近“函数体 + ret”。

**识别示例：** `int add(int a,int b){return a+b;}` 可只发射 `add w0,w0,w1; ret`，不生成 frame record。

### 9.6 NEON 专用内核

三类专用节点由 emitter 展开为手写 NEON 主循环、标量 cleanup 和必要的 alias/长度 guard：

- i32 vector multiply-add；
- 双数组常量 fill；
- periodic iota fill。

实现使用 128-bit Q register、批量 load/store、`madd`/向量算术和成对 Q store。尾部元素继续用标量路径，保证任意 count 正确。

**识别示例：** `dst[i]=dst[i]*c+src[i]` 每轮以 Q 寄存器处理四个 i32，`n&3` 个剩余元素走标量 cleanup。

### 9.7 Linux A53 与 Apple Silicon ABI

两个目标共享优化 IR 和大部分 MachineIR，但分别处理：

- 符号命名和 Mach-O/ELF 指令格式；
- 全局地址 `@PAGE/@PAGEOFF` 与 ELF page relocation；
- variadic 参数栈布局；
- stack argument 对齐。

Apple 目标用于本机链接和功能验证；最终比赛目标仍是 Cortex-A53 Linux 手写汇编。

**识别示例：** 超过 8 个整数参数的调用在 Linux 与 Apple 目标上都按各自 ABI 放置 stack arguments；同一全局 `g` 分别使用 ELF relocation 与 `@PAGE/@PAGEOFF`。

## 10. O1 Pass 顺序与重复策略

本节回答四个问题：当前顺序是什么、当前顺序是否合理、哪些 Pass 值得重复，以及在不考虑编译时间、只从理论优化机会出发时应如何重新排列。

### 10.1 当前真实执行顺序

#### 10.1.1 Structured MacroIR

当前 O1 按 10.4 的七阶段序列执行。以下 pass 会按阶段重复，其余 pass 只运行一次；
默认关闭的实验 pass 即使出现在候选 schedule 中也会被 preset 过滤：

```text
const-fold             10 次
algebraic-simplify     10 次
const-prop              5 次
cf-simplify             6 次
dce                     7 次
licm-lite               3 次
pure-call-licm          2 次
loop-canon              4 次
```

`parallel-mark` 排在最终 `loop-canon` 之后，并紧接 `parallel-outline` 和
`parallel-row-interchange`。`loop-canon` 每次运行都会先
清除旧 canonical 和 parallel metadata，再重新分析剩余循环，因此重复 invocation 不会
沿用已经失效的循环结论。

注意，`inline-simple` 自己最多迭代 4 轮，因此虽然 pipeline 只调用它一次，它内部已经能处理一部分“内联后又出现新的可内联调用”的情况。

#### 10.1.2 SSA CFG

模块级顺序：

```text
hot leaf inlining
-> interprocedural purity fixed point
-> annotate pure calls
-> global scalar localization
```

随后每个函数最多运行 4 轮以下序列，若一轮没有变化则提前停止：

```text
trivial phi elimination
-> SCCP
-> algebraic simplify
-> constant-multiply strength reduction
-> remainder-test simplify
-> local CSE
-> local memory forwarding
-> single-predecessor CSE/load forwarding
-> small-diamond if-conversion
-> loop analysis + LICM
-> pointer induction strength reduction
-> scalar induction strength reduction
-> DCE
```

最后统一重建 CFG edge。

#### 10.1.3 MachineIR 与后端

当前 O1 后端顺序是：

```text
instruction selection
-> Machine CFG simplify
-> pure computation sinking
-> Machine liveness/flow + natural-loop analysis
-> loop-aware spill weights
-> high-pressure live-through splitting
-> register allocation + spill/frame layout
-> post-RA select-diamond folding
-> remove coalesced copies
-> Machine CFG simplify
-> post-RA flow/loop analysis
-> Cortex-A53 loop-block scheduling
-> assembly emission and emitter peepholes
```

### 10.2 顺序依据

当前顺序采用有界重复而非无条件重复所有 pass。主要约束如下：

- `memoize-pure-recursion`、bitwise 和 modular-multiply 等结构 idiom 在最前面。它们依赖清晰的源程序形状，过早内联、尾递归消除或 CFG 化会让模式更难识别。
- `inline-tail-recursive`、`recursive-base-inline` 位于 `tail-recursion` 前，使 base fast path 和 caller 展开有机会先发生，再把剩余 self tail-call 变成 backedge。
- `inline-simple` 位于常量和代数清理之前，内联暴露出的表达式能立即被简化。
- `loop-canon` 位于所有依赖 canonical metadata 的循环变换之前。
- `repeat-div-rem-pow2` 位于 full unroll 之前，否则它要识别的完整循环会被拆散；
  `licm-lite` 也位于 unroll 之前，避免复制本可外提的计算。
- `pure-call-cse` 紧随递归基例内联，消费内联后暴露出的重复纯表达式，再交给标量清理。
- 精确 SIMD idiom 位于通用 `partial-unroll` 前，优先选择数量级更高的 NEON 变换；未向量化的除法循环才走展开 fallback。
- `unroll-and-jam` 位于普通 partial unroll 前，只合并经二维 affine/range 证明互不依赖的相邻归约。
- `ordered-recurrence-unroll` 位于 MemorySSA promotion 和向量识别之后、普通 partial
  unroll 之前，只展开经固定内存单元提升证明的条件 replacement recurrence。
- `row-recurrence-interchange` 在 vector idiom 形成后交换经闭世界 no-alias 证明的
  row/reduction 维，使后续 `parallel-mark` 能一次性分区完整输出行。
- `parallel-mark` 位于最后，只分析最终剩余循环，不让 metadata 因后续改写失效。
- 每次 `const-prop` 后继续运行 fold/algebraic/control-flow cleanup，及时消费新常量；大型
  循环改写后再次清理和 canonicalize。
- CFG 使用最多 4 轮 fixed point，能够消费 SCCP、LICM、strength reduction、CSE 和 DCE 互相创造的机会。
- pre-RA 先缩短 live range、建热度权重、再分配寄存器；post-RA 才做依赖真实物理寄存器的 copy 清理和 A53 调度，这一顺序是正确的。

具有代码增长或复杂度改写性质的 memoization、inline、unroll、vectorize、partial-unroll
和专用 idiom 不进入通用重复轮次。这样既让单调清理接近局部 fixed point，也避免重复
包装和无界代码膨胀。

### 10.3 哪些 Pass 值得重复

不是所有 Pass 都应该重复。可分为三类。

#### A. 适合迭代到 fixed point

- `const-fold`
- `algebraic-simplify`
- `const-prop`
- `cf-simplify`
- `dce`
- `licm-lite`
- `pure-call-licm`，每轮至多从同一循环提取一个候选，使用有界重复暴露多个不变量
- `loop-canon`，更准确地说是“重新分析并刷新 metadata”
- CFG trivial phi elimination、SCCP、代数化简、CSE、forwarding、LICM、strength reduction、DCE

这些 Pass 大多单调减少 IR，或把值移向更容易优化的形式。应设置最大轮数和 changed 检查，避免编译时间失控。

当前 `loop-canon` 在每轮开始时清除旧 canonical 与 parallel metadata，再重新识别剩余
循环，因此可以安全地用于阶段间分析刷新。

#### B. 可以重复，但应限轮数或限预算

- `inline-simple`：已内部限制 4 轮和表达式深度；继续重复会放大代码。
- hot leaf inline：必须继续受 caller growth budget 控制。
- `memory-cell-promote`：一次只挑最有价值 cell；第二次可能提升另一个 cell，但会增加寄存器压力，应设置每循环 promotion 数量和压力预算。
- `loop-unroll`：只应在新的 constant-trip loop 被暴露时再试，且共享代码增长预算，不能每轮重置预算。
- `copy-store-back`：重复成本低，前一轮删除 restore 后可能让相邻三元组出现，但实际机会有限。
- `small-diamond if-conversion`：重复可折叠级联 diamond，但必须继续保持 body size 和副作用限制。

#### C. 通常只应运行一次

- `memoize-pure-recursion`：重复会尝试再次包装已经生成缓存的函数。
- `fixed-point-loop-collapse`：静态折叠后模式消失；动态 fallback 带有
  `fixed_point_versioned` metadata，禁止再次套版本。
- `repeat-reduction`：属于一次性的复杂度改写。
- `bitwise-loop-idiom`、`modular-multiply-idiom`、`repeat-div-rem-pow2`：命中后源模式已消失。
- `tail-recursion`：命中后函数已经变成循环。
- `vectorize-muladd`、`vectorize-fill`：命中后变成专用节点，再运行没有意义。
- `partial-unroll`：metadata 已防止重复展开；理论上也不应再次扩大。
- `parallel-mark`：只在最终 IR 上运行一次。
- register allocation：当前后端没有 spill rewrite 后重新建图的多轮 allocator；盲目重复不会改善已固定的分配。
- post-RA scheduler：再次调度可能在相同评分下往返或破坏第一次形成的 pair 邻接，不应无条件重复。

### 10.4 当前采用的 MIR 顺序

当前实现采用下面的顺序。它允许同一 Pass 重复，同时继续限制代码增长型变换。

```text
Phase A: 一次性高层复杂度和递归 idiom
  memoize-pure-recursion
  repeat-reduction
  repeat-modular-add
  bitwise-loop-idiom
  modular-multiply-idiom
  inline-modular-multiply-fastpath  # 默认关闭
  inline-tail-recursive
  recursive-base-inline
  nonzero-prop
  tail-recursion
  inline-simple                     # 内部 bounded fixed point

Phase B: 标量与控制流 fixed point，最多 3 轮
  const-fold
  algebraic-simplify
  const-prop
  const-fold
  algebraic-simplify
  cf-simplify
  dce

Phase C: 内存局部模式清理
  copy-store-back
  const-fold
  algebraic-simplify
  dce

Phase D: 循环规范化和先外提后复制
  loop-canon
  loop-guard-clamp
  fixed-point-loop-collapse        # 静态覆盖证明或精确状态 fixed-point versioning
  const-prop
  cf-simplify
  dce
  loop-canon                       # 分析版本化后生成的支持循环
  licm-lite                        # 运行到 fixed point，最多 3 轮
  const-prop
  const-fold
  algebraic-simplify
  cf-simplify
  dce
  loop-canon                       # 重新分析剩余循环

Phase E: 高收益循环 idiom 与常量循环
  repeat-div-rem-pow2
  loop-unroll                      # 共享每函数 growth budget
  const-prop
  const-fold
  algebraic-simplify
  cf-simplify
  dce
  loop-canon                       # 只分析未被消去的循环

Phase F: 内存提升和 SIMD
  memory-cell-promote              # 每循环建议最多 1~2 个并做压力检查
  vectorize-muladd
  row-update-interchange           # 三角行更新交换为连续 k-outer AXPY
  vectorize-axpy
  vectorize-affine                  # 默认关闭
  vectorize-fill
  vectorize-divadd
  row-recurrence-interchange
  annihilator-recurrence-skip
  vector-noalias-propagation
  axis-swap-conditional-row         # 默认关闭
  axis-swap-conditional-dot
  partial-unroll                   # SIMD 未命中的除法循环 fallback

Phase G: 最终清理和分析
  const-fold
  algebraic-simplify
  cf-simplify
  dce
  loop-canon                       # 刷新最终循环 metadata
  parallel-mark
  parallel-modular-versioning      # 默认关闭
  modular-add-strength-reduce
  parallel-cyclic-schedule
  parallel-outline
  parallel-worker-unroll           # 默认关闭
  parallel-row-interchange
```

不存在脱离目标程序分布、编译时间和代码尺寸约束的绝对最优顺序。这里最重要的策略不是“多跑所有 Pass”，而是：

- 传播后立即折叠；
- 控制流变化后立即 DCE；
- LICM 在 full unroll 前；
- 每个大型循环改写阶段后重新清理和 canonicalize；
- 具有代码膨胀风险的 inline/unroll/promotion 继续共享全局预算。

### 10.5 理论上更优的 CFG 顺序

当前四轮 CFG pipeline 已接近建议方案。若允许调整，推荐每轮使用：

```text
trivial phi elimination
-> SCCP
-> algebraic simplify
-> remainder-test simplify
-> constant strength reduction
-> local CSE
-> local memory forwarding
-> single-predecessor forwarding/CSE
-> loop analysis + LICM
-> scalar induction strength reduction
-> pointer induction strength reduction
-> small-diamond if-conversion
-> trivial phi elimination
-> SCCP
-> DCE
```

理由：

- remainder simplification 放在通用 strength reduction 前后都可，先做可避免某些 `%` 被过早拆成不利模式；
- scalar induction 先产生便宜的递推量，pointer induction 再决定是否建立地址 phi；
- if-conversion 靠后，先让 CSE/LICM 缩小两侧 body，更容易满足“小 diamond”限制；
- 每轮尾部再做一次 phi/SCCP/DCE，立即清掉本轮新产生的死值和常量 edge。

模块级的 `hot leaf inline -> purity -> global scalar localization` 顺序应保留。若先 localize 再 inline，callee 全局状态会被复制回 caller 后重新落入内存，降低局部化效果。

### 10.6 MachineIR 和后端是否需要重复

推荐保持当前大顺序，只做两点理论增强：

1. pre-RA `CFG simplify -> sinking -> liveness/loop weights -> splitting` 后重新计算一次 liveness，再进入 RA。当前 RA 自己会重建 allocation graph，因此事实上已经获得更新后的活跃性；文档层面无需额外 Pass。
2. post-RA `select folding -> copy removal -> CFG simplify` 后再分析并调度是正确的。调度结束后只运行非重排型 emitter peephole，例如 `ldp/stp` 合并和 fallthrough 省略；不要再次做可能改变顺序的 scheduler。

理论“最优”并不意味着应立即替换生产顺序。重复 MIR 清理通常增加编译时间但风险较小；移动 LICM/unroll、改变 pointer/scalar induction 次序、允许多个 memory-cell promotion 则可能改变寄存器压力和 A53 代码形态，仍应经过完整正确性、消融和远程 A53 验证。

## 11. Pass 协同关系

主要依赖链如下：

```text
const/nonzero propagation
  -> control-flow simplify
  -> loop canonicalization
  -> guard clamp / full unroll / partial unroll / vectorization

recursive idiom recognition
  -> base inline / tail recursion elimination
  -> CFG SCCP and DCE

SSA loop analysis
  -> LICM / scalar induction / pointer induction
  -> simpler address aliases in instruction selection
  -> indexed or offset AArch64 memory operands

copy-store-back / memory-cell-promote / load forwarding
  -> fewer memory operations
  -> small diamond if-conversion
  -> compare + csel

Machine CFG simplify / computation sinking / live-range splitting
  -> lower interference
  -> fewer spills and moves
  -> larger post-RA scheduling regions
  -> A53 dual-issue-friendly order
```

因此单个 Pass 的收益不能只看它是否直接改变汇编。某些语义清理 Pass 在当前公开用例上可能生成相同汇编，但它们能为后续循环和 SSA 模式提供前置条件。

## 12. 当前没有实现或默认关闭的方向

为避免误解，以下不属于当前生产能力：

- **pragma/OpenMP 前端：** 没有 pragma lowering；当前是对结构化 MIR 的自动并行发现。
- **任意 polyhedral tiling/blocking：** 尚未实现；当前只有经过严格点积证明的 private-row `k-j` 交换。
- **通用 MemorySSA：** 目前只有局部 forwarding、pointer-root alias 和单 cell promotion。
- **任意表达式 SLP/loop vectorizer：** 当前支持连续整数 mul-add/fill/AXPY、浮点 AXPY/div-add、iota 以及 private-row kernel；不对浮点 reduction 做非法重排。
- **通用 aggressive inlining：** MIR 和 CFG 都使用严格大小、参数和副作用限制。
- **跨基本块任意指令调度：** A53 调度严格限制在块内。
- **基于 Apple Silicon 时间调参 A53 scheduler：** 明确不这样做。
- **读取固定测试输入做编译期答案特化：** 不实现；memoization 是对任意运行期输入成立的程序变换。

历史实验中被拒绝或暂不采用的实现包括：

- 无压力约束的通用 pointer induction；曾扩大 live range 和 callee-saved 集合；
- 带逐次 guard 的 split reduction accumulator；代码膨胀和分支成本高；
- 旧后端上的某些展开因负优化被关闭，factor-4 division unroll 是在新后端复测后才恢复；
- pointer-parameter hot leaf inline；对 transpose 产生明显回归；
- 早期一次未带完整 dependence/capture 证明的线程化原型；已由 affine/private/reduction 分析和持久 worker runtime 取代。

## 12.1 自动并行与连续行交换

`parallel-mark` 对 canonical loop 收集数组读写、affine induction slice、标量 exposed-use、
private 定义和整数 `+ / & / | / ^ / mod+` reduction。指针形参之间默认可能 alias；闭世界
所有调用点均传入不同的具体数组对象时，才把对应参数对标为 distinct。除普通 affine
维度外，还证明 `outer*stride+inner` 且 `inner in [0,stride)` 的连续行切片。只有所有写入
均分区且不存在未知 call/control transfer 时才标记候选。

`parallel-outline` 将候选循环变为独立 worker。运行时采用四路静态分块，主线程执行 tid 0，
三条 pthread 持久等待 generation；trip count 未达到按循环成本计算的阈值时直接调用完整顺序
worker，线程创建失败时主线程补做缺失分块。整数 reduction 每线程使用 identity 初始化，结束后
按固定 tid 顺序合并。

对 `iv += invariant_stride` 的正动态步长循环，outline 以 64 位 ceiling division 计算迭代数，
再把每个 iteration chunk 映射回与原序列对齐的 i32 边界。stride 非正、端点越界或循环后仍
需要原归纳变量时保留顺序执行；动态步长模加还要求静态证明 contribution 非负且小于模数。

`mod+` 只匹配纯 i32 贡献与编译期正常数模数，并限制 `M <= INT32_MAX/2`，从而在已证明
范围内保证 `acc + contribution` 不发生有符号溢出。worker 每次只计算一次 contribution，
越界时写入粘滞失败标记；主线程发现任意失败后恢复累加器和归纳变量快照，执行未改写的
原循环。合法 partial 在每次相加后使用一次条件减法代替余数指令，四路合并同样不会溢出。

`parallel-cyclic-schedule` 只处理已经通过上述依赖与 reduction 证明、单位步长且包含明确
状态机内层循环的候选，例如尾递归消除产生的循环或规范化的 `while (1)`。四个 worker
分别执行 `lower + tid + 4*k`，以均衡由数据相关迭代次数造成的静态分块偏斜；顺序回退仍以
步长 1 运行原范围。规则 canonical 内层循环不触发该变换。

`parallel-row-interchange` 是通用后续变换：当一个已证明列独立的 worker 完整计算
`out[row][j] = reduction_k(coef[row][k] * src[k][j])` 时生成整数 dot-row 伪指令。
Apple Silicon 后端按 8 列分块，使用两个 NEON 累加器跨完整 `k` 循环驻留；Cortex-A53
后端使用每线程私有临时行，按 `k` 顺序对连续 source row 做四向量 AXPY，最后一次写回。
后者避免在 32 KiB L1D、顺序执行的 A53 上反复进行大 stride 访存；8 个连续 source row
共享一次临时行 load/store，16 列主路径使用四条独立累加链并交错 load/MLA，以拉开
`ldr -> mla` 依赖。8 列、4 列和标量路径处理尾部。若 coefficient 读取目标对象，或 coefficient/source
不是连续的规范地址，变换会拒绝。浮点路径仍使用私有结果行和 NEON AXPY，不改变每个元素的
浮点归约次序。维度未知、表达式不纯、控制流或归约形状不完整时不触发。

## 12.2 Affine 与除法强度削减

`wrap-affine` 在 i32 的模 2^32 语义下扁平化纯 `+/-/常数乘`，合并同一结构表达式的系数，
仅在节点成本下降时替换。它覆盖哈希、PRNG、密码轮函数等广泛 affine 计算，不识别函数名。

SSA CFG 包含一个对循环不变量运行时有符号除数计算 reciprocal 并精确修正的实现，但 Cortex-A53
远程结果显示它稳定慢于硬件 `sdiv`，因此 O1 默认不启用。常量除数继续使用 AArch64
magic-number lowering，2 的幂继续使用带符号偏置的移位序列。该 lowering 同时覆盖 i32
与 i64；i64 通过 `smulh` 求 magic quotient，再以 `msub` 恢复余数。SCCP 按结果位宽执行
模 2^32/2^64 常量算术，避免在 `sext` 后错误地以 32 位折叠扩宽乘法。

只读标量整数全局量在 CFG 优化入口直接替换为初始化常量。该规则只读取 `isConst`、类型和
初始化数据，不读取符号拼写；它使跨函数使用的常量模数、边界和步长继续参与 SCCP 与常量
除法 lowering。数组与非 const 全局量不参与此替换。

## 13. 测试、消融与性能判定

标准全量回归：

```sh
scripts/run_full_tests.sh
```

- `functional` 与 `h_functional`：`-O0`，4 线程并发执行；
- `performance`：`-O1`，单线程执行，每例 30 秒上限；
- 每次全量测试生成 CSV 性能报告；
- Apple Silicon 计时用于发现明显负优化，不作为 A53 pipeline 精确模型；
- Cortex-A53 专用调度通过结构检查、指令数/spill/move 不增加约束和远程成绩验证。

MIR 消融脚本：

```sh
scripts/ablate_mir_passes.sh
scripts/analyze_mir_ablation.sh
```

消融中 `geometric_pass_benefit > 1` 表示关闭该 Pass 后更慢，即该 Pass 总体有益。对于很短用例，应优先使用多次运行的 minimum 并设置最小基线时间阈值，避免启动开销、计时量化和热降频把噪声误判为优化效果。

当前最近一次完整正确性结果：

- O0 functional + h_functional：140/140；
- O1 performance：60/60；
- 手写 Apple AArch64 输出与样例匹配；
- 关键 Cortex-A53 汇编通过 AArch64 assembler 检查。

## 14. 快速索引

| 层 | 优化或性能设计 | O0 | O1 |
|---|---|---:|---:|
| Semantic | const expression/global initializer evaluation | 是 | 是 |
| MIR | structured scalar/vector/parallel Pass pipeline | 否 | 是 |
| MIR | `parallel-mark` / `parallel-outline` / `parallel-row-interchange` | 否 | 是 |
| CFG lowering | scalar direct SSA / sealed blocks | 是 | 是 |
| CFG | hot inline、SCCP、CSE、LICM、induction 等 | 否 | 是 |
| ISel | address folding、branch/select/madd fusion | 是 | 是 |
| Machine pre-RA | CFG simplify、sinking、loop weights、range split | 否 | 是 |
| RA | liveness、graph coloring、coalescing、spill | 是 | 是 |
| Machine post-RA | copy/diamond cleanup、A53 loop scheduling | 否 | 是 |
| Emitter | offset addressing、pair memory、constant division、fallthrough | 是 | 是 |
| Emitter | NEON custom kernels | 仅当 IR 中已有节点 | 是，MIR Pass 可生成节点 |

本文档对应源码版本：`c0ca93b` 及其后的文档补充提交。
