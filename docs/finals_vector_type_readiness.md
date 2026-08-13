# 决赛 VecType 与固定向量后端准备

## 1. 当前结论

决赛预告只确认 `VecType` 会出现在 `BType` 和 `FuncType`，具体 EBNF 尚未公布。仓库因此把“源码如何拼写向量类型”与“编译器内部如何表示向量”彻底分开：

```text
候选源码拼写
  -> source_type_syntax.cpp
  -> Type(element, lanes)
  -> AST / Semantic / MacroIR
  -> SSA CFG: <N x i32> / <N x float>
  -> MachineIR: Vec64 / Vec128
  -> liveness + register allocation + spill
  -> handwritten AArch64 NEON assembly
```

目前的临时语法适配器已同时接受：

- `VecType<int><4>`
- `Vec4<int>`
- `int4` / `float4`
- `VecType<int>`，临时约定为固定四 lane
- `VecType<int, 4>`，作为常见的额外候选
- `__macrohard_vec<int, 4>`，只供仓库端到端测试使用

这些写法进入 AST 后都被编码为同一个规范类型，例如 `@fixed-vector:i32:4`。后续各层不检查 `VecType`、`Vec4` 或 `int4` 字符串，所以正式 EBNF 到来后原则上只改前端适配器。

现场操作详见 [finals_vectype_on_site_guide.md](finals_vectype_on_site_guide.md)。

## 2. 当前支持范围

内部类型 `Type` 使用 `scalar + vectorLanes + dims`：

- `scalar` 是 `Int` 或 `Float`；
- `vectorLanes > 1` 表示第一类定长向量值；
- `dims` 独立表示数组，因此“向量”和“向量数组”不混淆。

当前准备好的向量是 64 位或 128 位的 `i32` / `f32` 向量，即二 lane 或四 lane。已有路径覆盖：

- 变量、数组元素、函数参数和函数返回值；
- 相同元素类型、相同 lane 数的赋值与 phi；
- 整数向量 `+ - * & | ^`；
- 浮点向量 `+ - * /` 和一元负号；
- 构造、splat、常量 lane extract/insert；
- 64/128 位 load、store、copy、spill；
- AAPCS64 SIMD 参数/返回寄存器与调用点并行复制；
- Linux Cortex-A53 与 Apple Silicon NEON 发射。

临时测试表达式为：

```c
__macrohard_vector(1, 2, 3, 4)
__macrohard_splat(5, 4)
__macrohard_extract(v, 1)
__macrohard_insert(v, 1, x)
```

这些名字不是对正式语法的猜测，只是让 AST 到 AArch64 的全链路在规格公布前可执行、可回归。

## 3. 暂不猜测的语义

下列内容必须依据正式文档补齐：

- 构造器、向量字面量、splat、extract、insert、shuffle 和 reduction 的源码 EBNF；
- lane 下标是否必须为常量；
- 比较结果是标量、mask，还是整型向量，以及 true lane 的位模式；
- 标量和向量是否允许广播或隐式转换；
- `int` / `float` 向量之间是否允许转换；
- lane 数是否固定为四，或允许二、四及其他宽度；
- 超过 128 位的值是拆成多个寄存器、按内存传递，还是禁止；
- ARM 决赛允许使用的准确 SIMD 指令集合；
- 显式向量是否可作为并行 worker capture，以及对应 runtime 布局。

当前实现对未知规则采取保守策略：不做隐式向量广播，不支持向量比较，不支持整数向量除法/取余，遇到未准备的宽度会给出明确诊断。

## 4. 回归状态

`provisional_vector_frontend` 从候选源码语法出发，覆盖语义、MIR、CFG、LLVM IR、O0/O1 Linux 汇编和 Apple 汇编。使用 Clang 构建本项目时，CTest 还会：

- 用 LLVM parser 编译生成的 `.ll`；
- 汇编 Linux/AArch64 O0 和 O1 `.s`；
- 在 Apple 主机汇编、链接并实际执行测试程序。

`fixed_vector_backend_test` 从手工 CFG 出发，额外覆盖 load/store、数组、phi、调用和寄存器压力 spill。

执行：

```sh
cmake --build build -j4
ctest --test-dir build --output-on-failure -R vector
```

正式语法接入完成的最低标准是：上述两项测试通过，O0 functional 汇编保持不变或运行结果完全一致。
