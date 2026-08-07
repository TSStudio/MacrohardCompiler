# 决赛 VecType 与固定向量后端准备

## 1. 已知信息与推测边界

现有决赛预告只给出了两项可以确认的信息：

- `VecType` 将出现在 `BType` 和 `FuncType` 的语法位置，因此它至少可能用于变量、常量、数组元素、函数参数和函数返回值。
- RISC-V 赛道预告称决赛会按另行发布的文档开放 SIMD 指令。它强烈暗示 `VecType` 与显式数据并行有关，但不能据此确定 ARM 赛道的源码语法或 ABI。

目前不能确认关键字拼写、元素类型、lane 数、构造/抽取语法、比较结果、隐式转换、对齐、函数调用约定或是否要求跨平台统一宽度。本项目因此没有向 lexer、parser 或语义分析加入猜测性的源码规则，也没有给 `VecType` 选择默认宽度。

## 2. 当前实现

仓库已加入与源码拼写无关的固定向量基础设施：

```text
Type(element, lanes)
  -> Structured MacroIR node carrying Type
  -> canonical CFG value such as <4 x i32>
  -> MachineValueClass::Vec64 / Vec128
  -> liveness, interference coloring and aligned spill
  -> AArch64 d/q register ABI and NEON instruction emission
```

`Type` 以元素标量种类和 `vectorLanes` 表示固定向量。数组维度仍由 `dims` 独立表示，所以“向量值”和“向量数组”不会混淆。MacroIR 的 `Load`、`Store`、`Unary`、`Binary`、`Call`、`Return` 与控制流节点本来就携带完整 `Type`，无需建立一套平行 IR。

CFG 使用规范形式 `<N x i32>` / `<N x float>`。向量值与标量一样参与 SSA、phi、函数参数和返回；指令选择把当前可执行的 64/128 位 `i32`/`f32` 向量映射到 `Vec64`/`Vec128`。后端已支持：

- 64/128 位向量 load、store、copy、phi copy；
- `i32` lane 的 add/sub/mul/and/or/xor；
- `f32` lane 的 add/sub/mul/div/neg；
- AArch64 SIMD 参数寄存器和返回寄存器；
- 16 字节对齐的 128 位 spill，以及 SIMD register-bank interference；
- 跨 call 或内部整循环 SIMD pseudo-op 的活跃值保护。

128 位向量跨调用时当前保守 spill。原因是 AAPCS64 的 `v8-v15` 只保证低 64 位由被调用者保存，直接把完整 128 位值长期放入这些寄存器并不正确。

## 3. 与自动向量化的关系

项目已有的自动向量化主要产生“执行完整循环”的 MachineIR pseudo-op，例如点积、AXPY、stencil 和 map-reduce。它们适合携带循环范围、别名证明和标量 fallback，但不是第一类向量值。

新增的 `Vec64`/`Vec128` 路径负责第一类向量值。决赛语法接入后，显式 `VecType` 和未来的通用 loop vectorizer 可以共享同一套 SSA、寄存器分配、spill、ABI 和 NEON emitter；现有整循环 pseudo-op 可以逐步拆成这套普通向量指令，而不需要建立第二个后端。

## 4. 有意保留的空白

以下内容必须等待正式文档后实现：

- lexer/parser 中的 `VecType` 拼写和完整 EBNF；
- lane 数与元素类型集合；
- vector literal、splat、extract、insert、shuffle 和 reduction；
- 整数向量移位、除法/取余以及尚未由正式文档定义的混合标量运算；
- 比较产生 mask 还是整数向量，以及 mask 的真值编码；
- 标量与向量之间是否存在隐式转换；
- 超过 128 位的值是拆分、禁止还是按内存 ABI 传递；
- 向量作为自动并行 worker capture 时的 runtime 布局；
- ARM 决赛允许使用的精确 SIMD 指令集合。

内部类型系统在文档公布前只允许相同元素类型和相同 lane 数直接赋值/运算，不猜测 `int`/`float` 向量之间的隐式提升。后端遇到不支持的向量宽度或元素类型会明确拒绝，而不是静默拆分或产生错误代码。

## 5. 正式规格到来后的接入顺序

1. 按原文加入 token、AST 类型节点和语法正反例。
2. 在语义层实现官方 lane、转换、初始化和运算规则。
3. 将语义类型映射到现有 `Type(element, lanes)`，补齐缺失的 MIR 表达式。
4. 依据官方 ABI 和允许的 ARM SIMD 指令核对参数、返回、对齐和 lowering。
5. 为 extract/insert/shuffle/compare/reduction 增加 MachineIR opcode 与 emitter。
6. 在 Apple 和真实 A53 上同时检查结果、汇编编码和性能。

## 6. 回归保证

`fixed_vector_backend_test` 以手工 CFG 覆盖类型拼写、整数/浮点运算、load/store、phi、调用和寄存器压力 spill。现有 SysY 不会构造向量源类型；实现还使用旧版编译器与当前编译器逐例比较 O0 functional/h_functional 和 O1 performance 汇编，防止准备工作改变当前比赛输出。
