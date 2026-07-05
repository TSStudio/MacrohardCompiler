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
```

说明：

- SysY `int` 对应 `i32`。
- SysY `float` 对应 `f32`。
- 条件值规范化为 `i1`，需要返回 SysY 逻辑表达式结果时转为 `i32`。
- 全局和局部定长数组在语义层有 `array<T, dims>`。
- 数组形参和数组切片在 IR 中使用 `memref<T, rank>`，携带 base、shape、stride 和别名属性。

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
{
  ...
}
```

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

## 9. XML 调试格式

AST、MacroIR 都应能输出 XML。通用要求：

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

## 10. 阶段性实现计划

1. `--parse`：lexer、parser、AST XML。
2. `--check`：符号表、类型检查、常量表达式、内置运行时函数。
3. `--emit-mir`：语义 AST 到 Structured MacroIR。
4. MacroIR canonicalization：数组初始化展开、短路表达式 lowering、while 规范化。
5. CFG + SSA：基本块、phi、支配树、基础优化。
6. 自动并行化分析：循环依赖、reduction、private/shared 分类。
7. LLVM IR lowering。
8. ARMv8-A 汇编生成或 LLVM IR 到 AArch64 assembly 后端衔接。

