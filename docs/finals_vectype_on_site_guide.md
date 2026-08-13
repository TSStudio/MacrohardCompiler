# 决赛 VecType 现场适配保姆级教程

## 0. 先记住这一句话

正式文法公布后，先把官方的向量类型写法转换成 `Type::fixedVector(element, lanes)`。只要这个转换正确，AST 后面的 MacroIR、SSA CFG、寄存器分配和 AArch64 NEON 后端都不应因 `VecType` 的拼写而修改。

类型语法的总开关只有两个文件：

- `src/frontend/source_type_syntax.h`
- `src/frontend/source_type_syntax.cpp`

表达式语法的入口主要是：

- `src/frontend/parser_expr.cpp`
- `src/frontend/semantic_expr.cpp`

不要把 `VecType`、`Vec4`、`int4` 等源码字符串带入 MIR pass 或后端。这既容易出错，也会让现场修改扩散到整个编译器。

## 1. 已经准备好的完整管线

```text
source tokens
  |
  | matchSourceType()
  v
AST type encoding: @fixed-vector:i32:4
  |
  | decodeAstType() + semantic checks
  v
Type { scalar = Int, vectorLanes = 4 }
  |
  | IRBuilder
  v
MacroIR VectorConstruct / VectorSplat / VectorExtract / VectorInsert
  |       plus ordinary Load / Store / Unary / Binary / Call / Return
  |
  | CFG lowering
  v
LLVM-shaped SSA: <4 x i32>, insertelement, extractelement, add, phi
  |
  | instruction selection
  v
MachineIR: Vec64 / Vec128 + vector opcodes
  |
  | liveness, interference coloring, spill, ABI copies
  v
AArch64: d/q registers, NEON arithmetic, umov/mov lane, ldr/str
```

已经实现的关键落点：

| 层级 | 文件 | 作用 |
| --- | --- | --- |
| 表面语法 | `src/frontend/source_type_syntax.cpp` | 识别候选 EBNF，统一生成 `Type` |
| AST | `src/frontend/parser.cpp` | `parseBType`、`parseFuncType` 使用同一适配器 |
| 表达式 AST | `src/frontend/parser_expr.cpp` | 临时构造、splat、extract、insert 入口 |
| 语义 | `src/frontend/semantic_expr.cpp` | 类型、lane 数和常量下标检查 |
| 类型 | `src/common/type.h` | `scalar + vectorLanes + dims` |
| MacroIR | `src/mir/ir.h`, `ir_builder.cpp` | 保留第一类向量值和 lane 操作 |
| SSA CFG | `src/cfg/cfg_lowering_expr.cpp` | 生成规范定长向量和 element 指令 |
| 指令选择 | `src/machine/instruction_selector_ops.cpp` | 映射到向量 MachineOpcode |
| 寄存器分配 | `src/machine/register_allocation.cpp` | SIMD register bank、liveness、spill |
| AArch64 | `src/backend/aarch64/aarch64_emit_fixed_vector.cpp` | NEON、lane extract/insert、load/store |
| ABI | `src/backend/aarch64/aarch64_emit_call.cpp` | `v0-v7` 参数、`v0` 返回和并行复制 |

## 2. 规格公布后的十分钟检查表

拿到正式 PDF 后，先在纸上填完以下项目，不要立刻写代码：

| 问题 | 正式答案 |
| --- | --- |
| 类型完整 EBNF 是什么？ |  |
| `VecType` 是保留关键字还是普通标识符形状？ |  |
| 元素允许 `int`、`float`，还是更多类型？ |  |
| lane 数写在哪里？ |  |
| lane 数固定还是可选？合法集合是什么？ |  |
| 向量构造语法是什么？ |  |
| splat 是否有独立语法？ |  |
| lane 读取和写入语法是什么？ |  |
| 下标必须是编译期常量吗？ |  |
| 标量与向量混合运算是否广播？ |  |
| 比较返回什么类型？true lane 是 `1` 还是全一位？ |  |
| 函数参数、返回、数组元素的对齐与 ABI 是否另有规定？ |  |
| ARM 允许哪些 SIMD 指令？ |  |

然后按这个顺序动手：

1. 只让 lexer/parser 接受官方类型 EBNF。
2. 跑 `--parse`，确认 AST 类型规范化正确。
3. 按官方规则补表达式 AST 和语义。
4. 跑 `--emit-mir` 和 `--emit-cfg`。
5. 只有正式语义要求新操作时，才新增 MachineIR opcode 和 emitter。
6. 跑本文第 11 节的完整测试。

## 3. 四种最可能的类型写法

当前适配器同时接受下列全部写法。若正式文法正好是其中之一，后端无需修改。

### 3.1 `VecType<int><4>`

可能的 EBNF：

```ebnf
VecType ::= 'VecType' '<' ('int' | 'float') '>' '<' Integer '>'
```

当前代码中的对应分支是 `source_type_syntax.cpp` 的 `Candidate D`。token 序列是：

```text
Identifier("VecType") Less KwInt Greater Less IntLiteral("4") Greater
```

如果官方把 `VecType` 视为普通标识符形状，零修改即可。测试写法：

```c
VecType<int><4> add(VecType<int><4> a, VecType<int><4> b) {
    return a + b;
}
```

如果官方要求 lexer 产生独立的 `KwVecType`：

1. 在 `src/frontend/token.h` 的 `TokenKind` 增加 `KwVecType`。
2. 在 `src/frontend/token.cpp::tokenKindName` 增加显示名。
3. 在 `src/frontend/lexer.cpp::keywordKind` 把 `"VecType"` 映射到 `KwVecType`。
4. 在 `matchSourceType` 中把 `first.kind == TokenKind::KwVecType` 也视为 `vecTypeMarker`。

不需要改 `Parser::parseBType`，因为它已经只调用 `matchSourceType`。

### 3.2 `Vec4<int>`

可能的 EBNF：

```ebnf
VecType ::= 'Vec' Integer '<' ('int' | 'float') '>'
```

当前对应 `Candidate B`。`Vec4` 会被 lexer 作为单个 `Identifier`，适配器从名字后缀解析 lane 数。

```c
Vec4<int> twice(Vec4<int> value) {
    return value + value;
}
```

正式文档若只允许 `Vec2` 和 `Vec4`，在解析 lane 后增加集合检查：

```cpp
if (*lanes != 2 && *lanes != 4) {
    return malformed(0, "VecN only permits N=2 or N=4");
}
```

不要在 lexer 中为 `Vec2`、`Vec4` 各建一个 token。lane 是类型数据，不是语法类别。

### 3.3 `int4` / `float4`

可能的 EBNF：

```ebnf
VecType ::= 'int2' | 'int4' | 'float2' | 'float4'
```

当前对应 `Candidate A`，由 `compactVectorName()` 处理：

```c
int4 add(int4 a, int4 b) {
    return a + b;
}
```

如果官方只允许固定清单，最稳妥的现场修改是把通用数字后缀改成白名单，而不是增加四个后端类型：

```cpp
if (name == "int4") return {{ScalarKind::Int, 4}};
if (name == "float4") return {{ScalarKind::Float, 4}};
return std::nullopt;
```

规范化以后，它们仍是 `Type::fixedVector(Int, 4)` 和 `Type::fixedVector(Float, 4)`。

### 3.4 `VecType<int>`，固定四 lane

可能的 EBNF：

```ebnf
VecType ::= 'VecType' '<' ('int' | 'float') '>'
```

当前对应 `Candidate E`，临时默认 `lanes = 4`：

```c
VecType<int> add(VecType<int> a, VecType<int> b) {
    return a + b;
}
```

如果正式文档明确所有向量固定 128 位，这个默认非常自然：`int` 和 `float` 都是 32 位，所以都是四 lane。若官方固定为其他 lane 数，只改这一行：

```cpp
return preparedVector(*element, OFFICIAL_LANES, 4, 0);
```

建议把 `OFFICIAL_LANES` 定义为 `constexpr std::size_t`，避免文法适配层出现多个数字常量。

### 3.5 额外已准备的 `VecType<int, 4>`

这是另一种常见模板式写法，对应 `Candidate C`：

```ebnf
VecType ::= 'VecType' '<' ('int' | 'float') ',' Integer '>'
```

它已经可用。正式规格若采用 `vector<int, 4>` 等不同标记，只需修改：

```cpp
const bool vecTypeMarker = first.lexeme == "vector";
```

后续层不变。

## 4. 其他类型 EBNF 的最小改法

### 4.1 `VecType<int>[4]`

在 `matchSourceType` 中识别：

```text
VecType < int > [ 4 ]
```

返回 `preparedVector(element, lanes, 7, 5)`。注意这里的 `[4]` 是类型 lane 数，不应交给普通数组维度 parser，否则会把“一个四 lane 向量”误解成“长度为四的标量数组”。

### 4.2 `vector<4, int>`

交换 `Candidate C` 中 element 与 lane token 的读取顺序即可。不要改变 AST encoding。

### 4.3 `vec int 4`

让 lexer 把 `vec` 保持为 Identifier 或增加 keyword，然后在适配器消费三个 token并返回规范类型。

### 4.4 只有 `VecType`，元素和宽度都固定

若 `VecType` 本身就代表四个 `int`：

```cpp
if (first.lexeme == "VecType") {
    return preparedVector(ScalarKind::Int, 4, 1, 0);
}
```

### 4.5 lane 数来自常量表达式

当前适配器只接受整数 token，因为类型解析发生在普通常量表达式 AST 之前。若官方允许 `VecType<int, 1 << 2>`：

1. 不要在 `matchSourceType` 中手写表达式求值。
2. 让 parser 建立专门的 `VectorType` AST 节点，子节点保存 `ConstExp`。
3. 在语义分析完成常量求值后构造 `Type::fixedVector`。
4. 这会让函数定义 lookahead 变复杂，建议改为轻量 tentative parse，而不是仅返回固定 `tokenCount`。

只有正式 EBNF 明确允许常量表达式时才做这一改造。

## 5. 为什么 AST 要保存规范编码

`Parser::parseBType` 和 `parseFuncType` 当前返回：

```text
int                       -> "int"
VecType<int><4>           -> "@fixed-vector:i32:4"
Vec4<int>                 -> "@fixed-vector:i32:4"
int4                      -> "@fixed-vector:i32:4"
VecType<int>              -> "@fixed-vector:i32:4"
```

语义层通过 `decodeAstType()` 恢复 `Type`。这样有三个好处：

1. 后续层看不到候选拼写，避免四套判断。
2. AST XML 能稳定比较，文法改变不会让优化层测试全部失效。
3. 决赛现场若改错，只需检查 AST 的 `type` 属性即可定位。

第一步调试命令：

```sh
build/compiler --parse tests/provisional_vector_frontend.sy -o /tmp/vector.ast.xml
rg "fixed-vector" /tmp/vector.ast.xml
```

如果 AST 中没有 `@fixed-vector`，问题一定还在 lexer、`matchSourceType` 或 parser，不要查后端。

## 6. 正式表达式语法如何接入

类型拼写已经准备好，表达式 EBNF 仍未知。当前测试使用四个临时入口：

```c
__macrohard_vector(1, 2, 3, 4)       // construct
__macrohard_splat(5, 4)              // splat value 5 to 4 lanes
__macrohard_extract(v, 1)            // read lane 1
__macrohard_insert(v, 1, value)      // functional lane update
```

`parser_expr.cpp::parseProvisionalVectorExpr` 会生成：

- `VectorConstructExpr`
- `VectorSplatExpr`
- `VectorExtractExpr`
- `VectorInsertExpr`

只要正式 parser 最终也生成这四种 AST kind，语义层及后端无需修改。

### 6.1 官方采用函数式 intrinsic

例如：

```c
vec4(1, 2, 3, 4)
splat4(5)
extract(v, 1)
insert(v, 1, x)
```

只改 `classifyProvisionalVectorExpr()` 的名字映射，必要时让 `splat4` 在 AST 中自动补 lane 常量 4。

### 6.2 官方采用花括号字面量

例如：

```c
int4 v = {1, 2, 3, 4};
```

要先确认这是普通 initializer list，还是可以出现在任意表达式位置：

- 若只允许初始化，修改 `parseInitVal`，生成现有 `VectorConstructExpr` 或专门 initializer，再由语义层按目标类型确定 lane。
- 若允许表达式字面量，在 `parsePrimaryExp` 增加 `{ Exp {, Exp} }` 分支并生成 `VectorConstructExpr`。

不要把向量 initializer 当数组 initializer 直接 flatten；向量是第一类值，应最终形成一个 MIR expression。

候选实现已经以默认关闭的开关写入源码：

- `MC_FINAL_VEC_BRACE_INITIALIZER`：复用 `InitList`，语义层按目标向量类型检查 lane，IR builder 生成一个 `VectorConstruct` 表达式。
- `MC_FINAL_VEC_BRACE_EXPRESSION`：允许花括号出现在任意表达式位置，parser 直接生成 `VectorConstructExpr`。

开关集中在 `src/frontend/finals_vector_syntax.h`，默认值均为 `0`。不要同时打开两种花括号规则，除非正式文法确实同时允许初始化列表和表达式字面量。

### 6.3 官方采用 `v[index]`

现有 `LVal` 的 `[]` 表示内存数组下标，不能直接复用为向量 lane。正确做法：

1. parser 仍可先生成 `LVal` 加 Index。
2. 语义层查到 base symbol 是向量而不是数组时，把它解释为 lane extract。
3. 若 AST 不允许语义阶段改 kind，则在 parser 建统一 `IndexExpr`，由语义层区分 array 和 vector。
4. lane 赋值 `v[i] = x` 应 lower 成 `v = VectorInsert(v, i, x)`。

当前后端只准备了常量 lane，因为 AArch64 `UMOV`/lane `MOV` 的 lane 号是立即数。若官方允许动态下标，最简单且正确的 lowering 是把向量 spill 到 16 字节对齐临时栈槽，再按标量动态索引 load/store；之后再考虑 shuffle/table 指令优化。

候选实现对应 `MC_FINAL_VEC_SUBSCRIPT` 与 `MC_FINAL_VEC_DYNAMIC_LANE`。常量 lane 继续生成 `UMOV`/lane `MOV`；动态 lane 在 CFG lowering 中建立向量宽度的临时栈槽，以元素类型 `getelementptr` 后做标量 load/store，再重新装回向量。数组向量 `values[row][lane]` 也由语义元数据记录“数组维数”和“lane 维数”，不会把二者混淆。

### 6.4 官方采用 `.x/.y/.z/.w`

在 lexer 增加 Dot token，在 postfix expression parser 中把成员名映射成 lane `0/1/2/3`，最终仍生成 `VectorExtractExpr` 或 `VectorInsertExpr`。

候选实现对应 `MC_FINAL_VEC_SWIZZLE`。普通可写 LVal 的成员被规范化成带 `vectorMember` 属性的 `Index`；函数返回值或括号表达式后的成员直接生成 `VectorExtractExpr`。因此 `v.x` 与 `v[0]` 共用语义检查和后端，而 `v.x = value` 共用 functional insert 写回。

`MC_FINAL_VEC_SWIZZLE` 和 `MC_FINAL_VEC_DYNAMIC_LANE` 都依赖 `MC_FINAL_VEC_SUBSCRIPT`；头文件会在依赖开关遗漏时直接产生编译错误，避免现场得到一条只通过 parser、却无法进入语义层的半成品路径。

可在独立构建目录一次性编译并运行所有候选路径：

```sh
cmake -S . -B build-vector-surface \
  -DMACROHARD_ENABLE_FINALS_VECTOR_SYNTAX_TEMPLATES=ON
cmake --build build-vector-surface -j4
ctest --test-dir build-vector-surface --output-on-failure \
  -R finals_vector_surface_syntax
```

这个 CMake 选项只供准备阶段验证；正式比赛应在确认 EBNF 后，仅打开实际采用的单项开关。

### 6.5 官方采用标量自动广播

若 `v + 1` 合法，语义层在确认目标 lane 数后显式插入 `VectorSplatExpr(1)`，然后继续走“两个同类型向量”的普通二元运算。不要让 CFG 或 emitter 临时猜测广播。

## 7. 语义规则现场修改点

集中位置是 `src/frontend/semantic_expr.cpp`：

| 规则 | 当前行为 | 正式规格可能要求 |
| --- | --- | --- |
| 构造 | 2/4 lane，元素做普通数值公共类型 | 由目标类型决定、禁止混型或允许转换 |
| splat | value + 常量 lane 数 | lane 从目标类型推导 |
| extract/insert | lane 必须编译期常量且范围合法 | 动态 lane |
| 向量赋值 | 元素类型和 lane 数必须相同 | 允许显式/隐式转换 |
| 整数算术 | `+ - * & | ^` | 可能增加移位、min/max |
| 浮点算术 | `+ - * /` 和负号 | 可能增加 fast-math 规则 |
| 比较 | 暂时拒绝 | 需要 mask 类型和 lowering |
| 标量混合 | 暂时拒绝 | 可能自动 splat |

无论规则如何变化，都应先在 AST/semantic 层把隐式行为变成显式节点。这样 MIR pass 不需要根据上下文猜测。

## 8. 宽度、元素类型与后端边界

当前可执行后端支持：

```text
<2 x i32>   64 bit   -> d register
<2 x float> 64 bit   -> d register
<4 x i32>   128 bit  -> q register
<4 x float> 128 bit  -> q register
```

检查在 `isPreparedVectorType()` 和 `instruction_selector_utils.cpp::valueClass()`。

### 8.1 正式规格固定四 lane

这是最省事的情况。保留 128 位路径即可，二 lane 支持可以继续作为内部能力。

### 8.2 正式规格允许二 lane和四 lane

当前已经支持，无需修改。

### 8.3 正式规格出现八个 32 位 lane

一个值有 256 位，不能映射到单个 AArch64 NEON 寄存器。需要明确选择：

1. 类型合法但 ABI 按内存传递；
2. MachineIR 把值拆成两个 `Vec128`；
3. 若正式文档允许，给出 unsupported 诊断。

不要把 `<8 x i32>` 错分成 `Vec128`，否则高四 lane 会静默丢失。

### 8.4 正式规格加入 8/16/64 位元素

必须新增元素位宽信息。当前 `Type` 的 `ScalarKind::Int` 固定为 32 位，不能只改 NEON suffix。至少要同步：

- `ScalarKind` 或单独的 element width；
- `llvmValueType`；
- `valueSize` 与 lane 数检查；
- load/store 对齐；
- emitter 的 `.8b/.16b/.4h/.8h/.2d` 选择；
- ABI 和 spill size。

## 9. ABI 与寄存器分配检查

当前遵循 AAPCS64 的基本 SIMD 调用规则：

- 前八个 SIMD/浮点实参使用 `v0-v7`；
- 向量返回使用 `v0`；
- 调用点用并行复制解决 `v0 <- v1, v1 <- v0` 之类环；
- 128 位跨 call 活跃值保守 spill；
- 128 位 spill 16 字节对齐。

正式规则若另给 SysY VecType ABI，以正式规则为准。重点检查：

```sh
build/compiler -S tests/provisional_vector_frontend.sy -O0 \
  --target=apple-silicon -o /tmp/vector.s
sed -n '/vector_roundtrip:/,/ret/p' /tmp/vector.s
sed -n '/_main:/,/ret/p' /tmp/vector.s
```

函数 `vector_roundtrip(a,b)` 应从 `v0/v1` 读取，返回值位于 `v0`。构造多个参数时不能出现一个参数覆盖另一个参数的现象。

## 10. 新操作需要改哪些后端文件

若正式文档只改变类型拼写，不要动本节。只有新增语义操作时才按以下链路扩展：

```text
AST kind
  -> MirExprKind in src/mir/ir.h
  -> builder in src/mir/ir_builder.cpp
  -> CFG opcode in src/cfg/cfg_lowering_expr.cpp
  -> MachineOpcode in src/machine/machine_ir.h
  -> selection in src/machine/instruction_selector_ops.cpp
  -> emitter in src/backend/aarch64/aarch64_emit_fixed_vector.cpp
  -> scheduler classification in src/machine/machine_opt_common.cpp
```

每加一个 opcode，同时回答：

1. 它定义几个值、使用几个值？
2. 是否隐式读写 NZCV、内存或 SP？
3. liveness 能否看到所有 use/def？
4. 源和目标物理寄存器重叠时是否正确？
5. spilled source/definition 是否正确？
6. Linux 与 Apple emitter 是否共享同一语义？

## 11. 现场测试命令

### 11.1 最快烟雾测试

```sh
cmake --build build -j4
ctest --test-dir build --output-on-failure -R vector
```

CTest 会覆盖：

- 四种候选类型语法及 `VecType<int,4>`；
- 语义正例和 lane 越界反例；
- MIR XML 中四种向量表达式；
- CFG 和 LLVM IR；
- O0/O1 Linux AArch64 汇编；
- Apple 汇编；
- 使用 Clang 时对 `.ll` 和 `.s` 真正汇编；
- Apple 主机上的链接和实际运行。

### 11.2 分层定位

```sh
build/compiler --parse tests/provisional_vector_frontend.sy -o /tmp/v.ast.xml
build/compiler --check tests/provisional_vector_frontend.sy
build/compiler --emit-mir tests/provisional_vector_frontend.sy -O0 -o /tmp/v.mir.xml
build/compiler --emit-cfg tests/provisional_vector_frontend.sy -O0 -o /tmp/v.cfg.xml
build/compiler --emit-llvm tests/provisional_vector_frontend.sy -O0 -o /tmp/v.ll
build/compiler -S tests/provisional_vector_frontend.sy -O0 -o /tmp/v.s
build/compiler -S tests/provisional_vector_frontend.sy -O1 -o /tmp/v.o1.s
```

### 11.3 当前 SysY 回归

正式接入后至少执行：

```sh
TEST_SUITES="functional h_functional" \
COMPILER_OPT_LEVEL=0 RUN_TIMEOUT=20 RUN_JOBS=4 \
scripts/run_apple_asm_tests.sh
```

如果改了向量与标量公共语义、CFG cast、ABI 或寄存器分配，再跑优化合规和高风险 O1 定向用例。不要在时间紧张时盲跑耗时很长的 O1 functional；先用向量 CTest 和受影响模块的最小用例定位。

## 12. 常见故障对照表

| 现象 | 优先检查 |
| --- | --- |
| 顶层提示 expected declaration | `isFuncDefStart()` 是否通过 `matchSourceType` 得到正确 tokenCount |
| 变量声明能过，函数返回类型不能过 | `parseFuncType()` 是否允许该类型 |
| AST 仍显示 `int` | `encodeAstType()` 的输入是否真是 vector Type |
| semantic 报 unknown type | `decodeAstType()` 与 AST encoding 是否一致 |
| MIR 没有 VectorConstruct | parser 是否生成正确 AST kind，IRBuilder 是否有对应分支 |
| `.ll` 中 element 指令缺 type/lane | `cfg_format.cpp` 是否保留 operands 和 immediate |
| O0 正确、O1 LLVM 失败 | CFG optimizer 是否错误地把 vector constant 当标量解析 |
| 汇编器拒绝 lane 指令 | lane 是否为立即数，寄存器 suffix 是否匹配元素宽度 |
| 多向量参数运行错误 | `aarch64_emit_call.cpp` 的 SIMD 并行复制和 ABI 位置 |
| insert 写了 scratch 但结果没变化 | emitter 是否把 scratch 提交到 definition register |
| 高寄存器压力时才错 | vector spill size/alignment、call clobber 和 liveness |

## 13. 提交前最终检查

```sh
clang-format -i <修改过的.cpp/.h>
clang-format --dry-run --Werror <修改过的.cpp/.h>
cmake --build build -j4
ctest --test-dir build --output-on-failure -R vector
git diff --check
git status --short
```

提交时只包含 VecType 相关源码、测试和文档。不要带入 `build/`、临时 `.s/.ll/.o`、本地 A53 连接信息或未公开规格文件。

## 14. 最保守的现场策略

如果正式规格与任何候选都不同，先保证正确，不要一开始追求所有 SIMD 操作：

1. 接入官方类型 EBNF并规范化成 `Type`。
2. 实现构造、load/store、参数、返回和最基础的 `+/-/*`。
3. 对尚未准备的操作给出清晰诊断，或按官方允许的标量序列 lowering。
4. 保留所有正确的 scalar fallback。
5. 在最小程序上逐层验证，再运行完整样例。

当前代码的价值正在这里：无论最终叫 `VecType<int><4>`、`Vec4<int>`、`int4` 还是固定四 lane 的 `VecType<int>`，都只是一层很薄的源码适配，不再需要临场重写编译器后半段。
