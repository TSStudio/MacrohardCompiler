# MacrohardCompiler 架构与自定义 IR 设计

本文描述项目的目标编译管线、AST 边界、自定义 IR 设计，以及为了后续自动并行化预留的分析信息。当前实现阶段只要求 `Code -> AST`，但前端接口按完整编译器演进设计。

## 1. 总体管线

```text
SysY Code
  -> Lexer
  -> Parser
  -> AST
  -> Semantic AST
  -> MacroIR
  -> MacroIR Optimize
  -> LLVM IR
  -> ARMv8-A Assembly
```

调试输出优先使用 XML：

```text
--parse        Code -> AST XML
--emit-mir     Code -> MacroIR XML/text
--emit-llvm    Code -> LLVM IR
-S             Code -> ARM .s
```

首版只实现：

```sh
compiler --parse input.sy -o input.ast.xml
```

## 2. AST 设计边界

AST 是语法树，不承担复杂语义分析：

- 保留源码结构，包括声明列表、函数、块、语句、表达式、初始化器。
- 保留节点源码位置：起始行列、结束行列、文件偏移。
- 保留原始字面量拼写，例如 `0x1.921fb6p+1`、`03.14`。
- 不做常量折叠、类型推断、作用域解析、数组初始化展开。
- 允许 `putf` 实参中的字符串字面量进入 AST。

AST 后的语义阶段再补充：

- 符号绑定和作用域检查。
- 类型检查与隐式转换插入。
- 常量表达式求值。
- 数组维度和初始化器展开。
- `starttime()`、`stoptime()` 的行号宏语义处理。

## 3. MacroIR 目标

MacroIR 是本项目自定义中间表示。它不是 LLVM IR 的拷贝，而是服务于 SysY、优化和自动并行化的中层 IR。

MacroIR 的核心目标：

- 便于从语义 AST 生成。
- 显式表达类型、控制流、内存对象和数组访问。
- 标量计算使用 SSA，便于常量传播、GVN、LICM、SCCP 等优化。
- 内存访问保留对象、形状、下标表达式和别名信息，便于数组依赖分析。
- 循环结构在进入完全扁平 CFG 前可保留，便于自动并行化、循环变换和 OpenMP 式 lowering。
- 能机械降到 LLVM IR。

## 4. MacroIR 分层

MacroIR 分为两个层次，使用同一套类型和值系统：

### 4.1 Structured MacroIR

结构化 IR 保留高级控制结构：

```text
mir.module
mir.func
mir.scope
mir.if
mir.while
mir.loop
mir.break
mir.continue
```

它适合语义 AST 初次 lowering、循环规范化、数组初始化展开和自动并行化前分析。

### 4.2 CFG MacroIR

CFG IR 使用基本块和 terminator：

```text
block ^entry:
  ...
  br ^loop.header

block ^loop.header:
  ...
  condbr %cond, ^loop.body, ^loop.exit
```

它适合 SSA 构造、数据流优化、寄存器友好优化和降到 LLVM IR。

## 5. 类型系统

基础类型：

```text
void
i1
i32
f32
ptr<T>
array<T, dims>
memref<T, rank>
vector<T, lanes>
```

说明：

- SysY `int` 对应 `i32`。
- SysY `float` 对应 `f32`。
- 条件值规范化为 `i1`，需要返回 SysY 逻辑表达式结果时转为 `i32`。
- 全局和局部定长数组在语义层有 `array<T, dims>`。
- 数组形参和数组切片在 IR 中使用 `memref<T, rank>`，携带 base、shape、stride 和别名属性。
- 固定向量由元素类型和 lane 数共同描述；数组维度与向量 lane 独立，因此可以表示向量数组。
- 决赛 `VecType` 的正式源码拼写和语义尚未公布；前端候选拼写统一经过临时适配器，内部及后端准备情况见 `finals_vector_type_readiness.md`，现场替换方法见 `finals_vectype_on_site_guide.md`。

示例：

```text
@A : global array<i32, [1024]>
%a : memref<i32, 1>        ; int a[]
%m : memref<f32, 2>        ; float m[][N]
```

## 6. 值与内存模型

### 6.1 SSA 值

标量计算产生 SSA 值：

```text
%3 = add.i32 %1, %2
%4 = cmp.lt.i32 %3, 100
%5 = sitofp.i32.f32 %3
```

### 6.2 内存对象

所有可寻址对象有稳定的 memory object id：

```text
%x.addr = alloc i32                 {obj: local:x}
%a.addr = alloc array<i32, [10,20]> {obj: local:a}
@g      = global i32                {obj: global:g}
```

数组访问不立即退化成裸指针算术，而是保留 affine-like access：

```text
%p = elem %a, [%i, %j] : memref<i32, 2> -> ptr<i32>
%v = load %p
store %new, %p
```

`elem` 附带：

- base object
- rank
- shape
- row-major stride
- index expressions
- source span

这些信息是后续依赖分析和自动并行化的入口。

## 7. 指令集草案

### 7.1 模块与符号

```text
module @main
global @name : type = init
func @name(params...) -> ret { ... }
extern @putint(i32) -> void
```

### 7.2 常量与转换

```text
const.i32
const.f32
undef
zext
trunc
sitofp
fptosi
bitcast
ptrcast
```

### 7.3 算术与逻辑

```text
add.i32 sub.i32 mul.i32 sdiv.i32 srem.i32
add.f32 sub.f32 mul.f32 div.f32
neg.i32 neg.f32
not.i1
and.i1 or.i1
cmp.eq cmp.ne cmp.lt cmp.le cmp.gt cmp.ge
```

比较指令按操作数类型选择 signed int 或 ordered float 语义。

### 7.4 内存

```text
alloc
global
load
store
elem
memref.cast
memref.subview
memset.zero
```

### 7.5 控制流

结构化形式：

```text
if %cond { ... } else { ... }
while %cond { ... }
loop %iv from %lb to %ub step %step { ... }
```

CFG 形式：

```text
br ^target
condbr %cond, ^then, ^else
return
unreachable
phi
```

### 7.6 函数调用

```text
%r = call @foo(%a, %b) : (i32, f32) -> i32
call @putint(%x) : (i32) -> void
```

函数调用携带 effect summary：

```text
effects(reads: unknown, writes: unknown)
effects(reads: [], writes: [@stdout])
```

运行时 I/O 默认视为有副作用，阻止跨调用重排。

## 8. 自动并行化支持

SysY 没有 OpenMP 语法，因此自动并行化来自 IR 分析。MacroIR 需要为以下流程保留信息：

### 8.1 循环规范化

将常见 `while` 归一化为 canonical loop：

```text
loop %i from %lb to %ub step %step {
  ...
}
```

可识别模式：

- 归纳变量在循环前初始化。
- 条件为 `%i < bound`、`%i <= bound` 等可归一化形式。
- 循环尾部单调更新 `%i = %i + step`。
- `break`、`continue` 通过分析判断是否可规范化。

### 8.2 依赖分析输入

数组访问表达式保留为：

```text
access base=@A indices=[%i, %j + 1] kind=read
access base=@B indices=[%i, %j]     kind=write
```

分析可判断：

- loop-carried dependence
- reduction
- privatizable scalar
- read-only array
- disjoint write
- unknown alias

### 8.3 并行候选标注

循环 metadata：

```text
loop.attrs {
  canonical = true
  parallel_candidate = true
  induction = %i
  trip_count = %n
  dependencies = none
  reductions = [%sum: add.i32]
  private = [%tmp, %j]
  shared = [@A, @B]
}
```

### 8.4 并行 IR 表达

并行化成功后，Structured MacroIR 可以表达：

```text
parallel.for %i from %lb to %ub step %step
  schedule(static)
  private(%tmp)
  shared(%A, %B)
  reduction(add: %sum)
  reduction(mod_add: %hash, modulus: 1000000007)
{
  ...
}
```

`mod_add` 不是无条件关联化。它携带正模数 metadata，要求编译器证明或运行时检查初值和
每次纯贡献位于 `[0, modulus)`，并要求 `modulus <= INT32_MAX/2`。检查失败时必须从
并行前的 reduction/induction 快照恢复并执行原始顺序循环。

后续 lowering 策略：

- 若运行时支持线程库：生成轻量并行 runtime 调用。
- 若目标评测环境限制线程：退化为串行 `loop`，保持语义不变。
- 可把 metadata 降到 LLVM loop metadata，辅助后端优化。

### 8.5 Cortex-A53 性能方向

自动并行化之外，MacroIR 还应支持：

- 循环不变代码外提。
- strength reduction。
- scalar replacement。
- array access linearization。
- loop interchange/tiling。
- reduction 识别。
- NEON 向量化候选标注。
- cache-friendly blocked lowering。

## 9. CFG、SSA 与 LLVM IR Lowering

当前后端入口为：

```text
Structured MacroIR
  -> CFG construction
  -> sealed-block SSA construction
  -> CFG verification
  -> LLVM IR writer
```

CFG 内存模型定义在 `src/cfg/cfg_ir.h`：

- `CfgModule`：全局定义、外部声明、字符串常量和函数。
- `CfgFunction`：参数、entry prologue 和基本块列表。
- `CfgBlock`：前驱、后继、phi、普通指令和唯一 terminator。
- `CfgPhi`：SSA result 以及按前驱块记录的 incoming value。
- `CfgTerminator`：`br`、`condbr`、`return`、`unreachable`。

### 9.1 SSA 构造

局部标量和标量形参直接进入 SSA，不先生成 `alloca/load/store` 再依赖 LLVM 的
`mem2reg`。lowering 使用 sealed-block 算法：

1. 每个块记录变量在该块中的最新 SSA 定义。
2. 从未封闭块读取未定义变量时，先建立 incomplete phi。
3. `if` 合流块收齐前驱后封闭；循环头在回边生成后封闭。
4. 封闭块时为 incomplete phi 补齐每个前驱的 incoming value。
5. CFG verifier 检查 terminator、前驱/后继对称性和 phi incoming 完整性。

全局标量、局部/全局数组和数组形参保留内存形式。数组访问按照 row-major
布局生成 `getelementptr`，局部数组在 entry block 分配。

`&&` 和 `||` 在表达式内部也会建立短路 CFG，并在合流块用 phi 产生 SysY 所需的
`i32` 逻辑结果。

### 9.2 Phi 消除边界

`--emit-llvm` 输出的是合法 LLVM SSA，因此保留 phi。此处提前消除 phi 会重新产生
多次定义的虚拟寄存器，不能直接作为 LLVM IR 输出。

ARM 后端在 Machine IR 层离开 SSA：拆分需要独立插入拷贝的边，把每个 phi 转换为
前驱边上的 parallel copy，处理 copy cycle 后进入寄存器分配。这个阶段已经实现，
属于后端 lowering，不视为优化。

### 9.3 Clang 的验证边界

开发期间可调用系统 Clang 读取 `.ll`，用于验证文本语法、类型一致性、phi incoming
和 CFG 是否满足 LLVM IR 约束。它只是测试 oracle，不是编译器组件。

比赛的正式路径必须完全由本项目实现：

```text
LLVM-like SSA CFG
  -> ARM Machine IR
  -> critical-edge splitting
  -> phi elimination / parallel copy
  -> AArch64 instruction selection
  -> register allocation
  -> stack-frame and ABI lowering
  -> ARMv8-A assembly writer
```

禁止把 `.ll` 交给 Clang/LLVM 生成 `.s` 作为 `compiler -S` 的实现。

本地功能回归允许将 `.ll`、`runtime/sylib.cpp` 编译为宿主机程序，并使用公开
`.in/.out` 做输入输出比较。`HOST_OPT_LEVEL` 只用于缩短宿主机性能用例的验证时间，
不进入编译器实现。正式 ARM 程序应使用组委会提供的目标平台运行库。

### 9.4 优化级别与 SSA 优化

编译器只提供两个优化级别：默认 `-O0` 关闭所有优化，`-O1` 使用生产优化预设；
未默认启用的注册 pass 仍可通过 `--mir-opt` 显式加入。
`--emit-mir`、`--emit-cfg`、`--emit-llvm` 和 `-S` 使用一致的优化级别语义。

Structured MacroIR 的 O1 pass 包括常量折叠、代数化简、保守常量传播、控制流清理、
DCE、简单函数内联、循环规范化、小常量 trip count 完整展开、轻量 LICM 和并行候选
标注。完整展开受循环体成本和全函数增长预算约束，且不递归放大已展开的嵌套循环。
词法块不会被扁平化；跨 call 的内存读取不会外提。

所有优化必须遵守 [优化通用性与竞赛合规说明](optimization_compliance.md)：优化决策
不读取源码路径、测试输入或 benchmark 名称；idiom pass 以 def-use/控制流证明匹配，
投机快速路径带运行时 guard，并保留原始路径作为 fallback。

SSA CFG 的 O1 管线包括：

- 三值 lattice（unknown/constant/overdefined）的 SCCP 和常量分支折叠。
- 代数化简、局部 CSE、迭代 DCE。
- 常量乘法到 shift 的强度削减。
- dominator、backedge 和 natural loop 分析。
- 基本归纳变量、preheader、latch、exit 识别及 CFG XML metadata。
- 不含 load/call/除法/余数的保守 LICM。
- `iv * C` 到派生归纳 PHI 与 latch `add` 的循环强度削减。

以下转换属于语义 lowering，在 O0 也会执行：

- 局部标量 SSA 化与必要 phi 插入。
- 条件值规范化为 `i1`，表达式逻辑结果扩展回 `i32`。
- `int`/`float` 隐式转换。
- 数组初始化的零填充和 GEP 展开。
- 未显式初始化或全零的巨大全局数组采用稀疏 zero-initialized 表示，LLVM 输出
  `zeroinitializer`，汇编输出 BSS/zerofill，不构造逐元素零向量。
- `starttime()`/`stoptime()` 到带源码行号 runtime 调用的转换。

## 10. XML 调试格式

AST、MacroIR 和 SSA CFG 都能输出 XML。通用要求：

- 每个节点有 `kind` 或元素名。
- 可选 `line`、`column`、`end_line`、`end_column`。
- 标识符、运算符、类型、字面量使用属性。
- 子结构使用嵌套元素，避免把结构塞进字符串。
- 对 XML 特殊字符做转义。

AST 示例：

```xml
<CompUnit>
  <FuncDef name="main" return="int" line="1" column="1">
    <Params/>
    <Block>
      <ReturnStmt>
        <IntLiteral value="0"/>
      </ReturnStmt>
    </Block>
  </FuncDef>
</CompUnit>
```

MacroIR 示例：

```xml
<Module>
  <Function name="main" return="i32">
    <Block name="entry">
      <Const id="%0" type="i32" value="0"/>
      <Return value="%0"/>
    </Block>
  </Function>
</Module>
```

CFG XML 使用 `--emit-cfg` 输出，包含 block id/name、前驱、phi incoming、普通指令、
terminator 和源码位置。LLVM IR 使用标准 `.ll` 文本，不包装为 XML。

## 11. 阶段性实现计划

1. `--parse`：lexer、parser、AST XML。（已实现）
2. `--check`：符号表、类型检查、常量表达式、内置运行时函数。（已实现）
3. `--emit-mir`：语义 AST 到 in-memory Structured MacroIR，再输出 XML。（已实现）
4. Structured MacroIR pass pipeline：`-O0/-O1`、`--mir-opt`、`--mir-disable`、允许重复
   invocation 的 `--mir-pipeline`。（已实现）
5. CFG + SSA：基本块、terminator、sealed-block phi 构造和 CFG verifier。（已实现）
6. LLVM IR lowering：数值运算、短路逻辑、数组、初始化器和 runtime ABI。（已实现）
7. 自动并行化分析：循环候选标注已实现；完整依赖、reduction、private/shared 分类待深化。
8. MacroIR canonicalization 深化：数组初始化展开、while 规范化增强。
9. ARM Machine IR：phi elimination、指令选择、寄存器分配。（已实现）
10. ARMv8-A 汇编输出：Cortex-A53 Linux 与 Apple Silicon。（已实现）

当前结构化 MIR pass 包括：

- `memoize-pure-recursion`
- `repeat-reduction`
- `bitwise-loop-idiom`
- `arithmetic-recurrence`（GCD、powmod、checksum、polynomial hash、modular multiply
  的通用状态转移证明；旧名 `modular-multiply-idiom` 为兼容别名）
- `inline-modular-multiply-fastpath`（O1 默认启用；完整范围 guard，失败时保留原调用）
- `const-fold`
- `algebraic-simplify`
- `const-prop`
- `cf-simplify`
- `dce`
- `copy-store-back`
- `inline-simple`
- `inline-tail-recursive`
- `recursive-base-inline`
- `nonzero-prop`
- `guarded-recurrence-batching`
- `loop-canon`
- `loop-guard-clamp`
- `fixed-point-loop-collapse`
- `arithmetic-recurrence-collapse`
- `piecewise-affine-floor-sum`（以 `vector<AffineSegment>` 表示等差序列上的一般分段仿射函数，闭式处理普通 `sum floor((a*i+b)/m)` 与 signed 模归约；带运行时守卫和原循环 fallback）
- `loop-unroll`
- `licm-lite`
- `memory-cell-promote`
- `row-update-interchange`
- `vectorize-copy`
- `vectorize-muladd`
- `vectorize-axpy`
- `vectorize-affine`（默认关闭）
- `vectorize-divadd`
- `vectorize-fill`
- `partial-unroll`
- `parallel-mark`
- `parallel-modular-versioning`（默认关闭）
- `modular-add-strength-reduce`
- `parallel-cyclic-schedule`
- `parallel-outline`
- `partitioned-parallel-fusion`
- `partitioned-row-recurrence-block`
- `parallel-worker-unroll`（默认关闭）
- `parallel-row-interchange`
- `vector-noalias-propagation`
- `annihilator-recurrence-skip`
- `axis-swap-conditional-row`（默认关闭）
