# SysY2022/SysY2026 初赛语言标准整理

本文根据仓库中给定的竞赛材料整理，作为本项目后续前端、语义分析、IR 生成和优化实现的工作版规范。初赛阶段 SysY2026 沿用 SysY2022；决赛可能引入额外语言或平台变化，届时应在本文基础上增补。

## 1. 语言概览

SysY 是 C 语言子集扩展。源文件通常使用 `.sy` 或评测系统给出的等价扩展名。

一个 SysY 程序由单个编译单元组成：

- 全局变量声明、全局常量声明和函数定义可以混合出现。
- 必须存在且仅存在一个 `int main()`，无参数。
- 支持 `int`、`float`、`void` 函数返回类型。
- 支持 `int` 和 `float` 标量，以及元素为 `int` 或 `float` 的多维数组。
- `int` 为 32 位有符号整数，`float` 为 32 位单精度浮点数。
- 支持 `int` 与 `float` 的隐式转换，不支持显式类型转换语法。
- I/O、计时等能力由运行时库函数提供，SysY 源程序不需要包含头文件。

## 2. 词法规则

### 2.1 标识符

标识符规则与 C 语言风格一致：

```ebnf
Ident ::= ( "_" | letter ) { "_" | letter | digit }
```

标识符区分大小写。变量名可以与函数名相同，但同一作用域内不可重复定义同名变量或常量；顶层声明和函数定义不可重复使用同名标识符。

### 2.2 关键字

```text
const int float void if else while break continue return
```

### 2.3 注释与空白

空白字符用于分隔记号，语义上忽略。支持两种注释：

- `//` 单行注释，到行尾结束。
- `/* ... */` 多行注释，到第一次出现 `*/` 结束。

### 2.4 整型常量

整型常量支持十进制、八进制和十六进制，不带后缀：

```ebnf
IntConst ::= DecimalConst | OctalConst | HexConst
DecimalConst ::= nonzero-digit { digit }
OctalConst ::= "0" { octal-digit }
HexConst ::= ( "0x" | "0X" ) hex-digit { hex-digit }
```

### 2.5 浮点常量

浮点常量参考 C 语言浮点常量，不带后缀。需要支持公开用例中的形式：

```text
5.5
03.141592653589793
1e-6
-.33E+5
2.
.0
0x1.921fb6p+1
0x.AP-3
```

注意：前导 `+`、`-` 是一元运算符，不属于数值 token 本身。

### 2.6 字符串常量

SysY 语法主体没有字符串类型，但运行时库 `putf` 的第一个参数可以是格式字符串。因此前端应能词法识别 C 风格字符串字面量，并在函数实参中保留它。

## 3. 语法

以下 EBNF 使用 `[]` 表示可选，`{}` 表示重复 0 次或多次。

### 3.1 编译单元与声明

```ebnf
CompUnit ::= { Decl | FuncDef }

Decl ::= ConstDecl | VarDecl

ConstDecl ::= "const" BType ConstDef { "," ConstDef } ";"
BType ::= "int" | "float"
ConstDef ::= Ident { "[" ConstExp "]" } "=" ConstInitVal
ConstInitVal ::= ConstExp
               | "{" [ ConstInitVal { "," ConstInitVal } ] "}"

VarDecl ::= BType VarDef { "," VarDef } ";"
VarDef ::= Ident { "[" ConstExp "]" }
         | Ident { "[" ConstExp "]" } "=" InitVal
InitVal ::= Exp
          | "{" [ InitVal { "," InitVal } ] "}"
```

### 3.2 函数

```ebnf
FuncDef ::= FuncType Ident "(" [ FuncFParams ] ")" Block
FuncType ::= "void" | "int" | "float"

FuncFParams ::= FuncFParam { "," FuncFParam }
FuncFParam ::= BType Ident [ "[" "]" { "[" Exp "]" } ]
```

数组形参的第一维长度省略，后续维度需要显式给出。

### 3.3 语句块与语句

```ebnf
Block ::= "{" { BlockItem } "}"
BlockItem ::= Decl | Stmt

Stmt ::= LVal "=" Exp ";"
       | [ Exp ] ";"
       | Block
       | "if" "(" Cond ")" Stmt [ "else" Stmt ]
       | "while" "(" Cond ")" Stmt
       | "break" ";"
       | "continue" ";"
       | "return" [ Exp ] ";"
```

`else` 与最近的尚未匹配的 `if` 结合。

### 3.4 表达式

```ebnf
Exp ::= AddExp
Cond ::= LOrExp

LVal ::= Ident { "[" Exp "]" }

PrimaryExp ::= "(" Exp ")" | LVal | Number
Number ::= IntConst | FloatConst

UnaryExp ::= PrimaryExp
           | Ident "(" [ FuncRParams ] ")"
           | UnaryOp UnaryExp
UnaryOp ::= "+" | "-" | "!"

FuncRParams ::= Exp { "," Exp }

MulExp ::= UnaryExp | MulExp ( "*" | "/" | "%" ) UnaryExp
AddExp ::= MulExp | AddExp ( "+" | "-" ) MulExp
RelExp ::= AddExp | RelExp ( "<" | ">" | "<=" | ">=" ) AddExp
EqExp ::= RelExp | EqExp ( "==" | "!=" ) RelExp
LAndExp ::= EqExp | LAndExp "&&" EqExp
LOrExp ::= LAndExp | LOrExp "||" LAndExp

ConstExp ::= AddExp
```

实现时可使用等价的非左递归或 Pratt/precedence parser。运算符优先级从高到低：

1. 函数调用、数组下标、括号、字面量、左值
2. 一元 `+`、`-`、`!`
3. `*`、`/`、`%`
4. `+`、`-`
5. `<`、`>`、`<=`、`>=`
6. `==`、`!=`
7. `&&`
8. `||`

## 4. 语义约束

### 4.1 编译单元与作用域

- 程序必须有且仅有一个 `int main()`。
- 顶层变量、常量、函数的名字不可重复。
- 顶层声明的作用域从声明处到文件末尾。
- 语句块创建新作用域；内层声明可以隐藏外层同名变量或常量。
- 同一局部作用域中变量或常量不可重复定义。

### 4.2 常量与变量

- 所有标识符必须先定义再使用。
- `const` 定义必须初始化。
- 数组各维长度必须显式给出，且为可在编译期求值的非负整数。
- 全局变量初始化表达式必须是常量表达式。
- 未显式初始化的全局变量或数组元素为 `0` 或 `0.0`。
- 未显式初始化的局部变量值未定义。
- 数组初始化遵循 C 风格聚合初始化：
  - `{}` 表示全零初始化。
  - 花括号可以完全嵌套，也可以平铺。
  - 列表不足时剩余元素补零。
  - 初始化元素数量不能超过数组总元素数。
  - `int` 数组初始化不能出现浮点元素；`float` 数组可以使用整型常量。

### 4.3 函数

- `int` 或 `float` 返回函数中，未返回值分支的返回结果未定义；实现可在语义阶段给警告或错误策略。
- `void` 函数只能使用不带表达式的 `return`。
- 标量形参按值传递。
- 数组形参实际接收数组起始地址。
- 多维数组可以把某一维切片作为实参数组传递。
- 函数调用的实参与形参个数、类型需要匹配。

### 4.4 左值与赋值

- `LVal` 可以表示变量或数组元素。
- 对数组变量取元素时，下标数量必须最终定位到合法对象。作为数组实参时可以保留部分维度。
- 赋值左侧必须是变量或变量数组元素，不能是常量。

### 4.5 表达式与条件

- `Exp` 代表 `int` 或 `float` 表达式。
- `Cond` 代表条件表达式，非 0 为真，0 为假。
- 关系和逻辑表达式结果为 `int`，真为 `1`，假为 `0`。
- `&&` 和 `||` 必须具有短路语义。
- 规范说明 `!` 只应出现在条件表达式中；parser 可以接受，语义阶段再检查上下文。

### 4.6 隐式类型转换

- `float` 转 `int` 时截断小数部分；若整数部分超出范围，行为未定义。
- `int` 转 `float` 时数值保持不变。
- 赋值、初始化、返回值、函数传参、二元表达式等位置都可能触发隐式转换。

## 5. 运行时库函数

SysY 程序可以直接调用运行时库函数，无需声明。前端或语义阶段应内置这些符号。

### 5.1 输入函数

```c
int getint();
int getch();
float getfloat();
int getarray(int[]);
int getfarray(float[]);
```

### 5.2 输出函数

```c
void putint(int);
void putch(int);
void putfloat(float);
void putarray(int, int[]);
void putfarray(int, float[]);
void putf(string_format, ...);
```

`putf` 的格式字符串仅包含普通字符以及 `%d`、`%c`、`%f` 三类格式说明。

### 5.3 计时函数

材料中以 `starttime()` 和 `stoptime()` 描述计时接口。实际运行时通常通过宏展开为带行号参数的底层调用，后续语义/IR 降低阶段需要保留调用源代码行号：

```c
void starttime();
void stoptime();
```

## 6. 评测与目标平台约束

初赛 ARM 赛道要求最终编译器：

- 编译器可执行文件命名为 `compiler`。
- 在 Ubuntu 24.04 x86_64 评测服务器上构建。
- 允许使用 C、C++、Java 或 Rust 实现。
- C++ 使用 C++17。
- 生成 ARMv8-A 64 位汇编。
- 目标硬件为 Cortex-A53，支持 NEON 和单/双精度浮点。
- 评测命令形式：

```sh
compiler testcase.sy -S -o testcase.s
compiler testcase.sy -S -o testcase.s -O1
```

本项目规划的调试命令：

```sh
compiler --parse testcase.sy -o testcase.ast.xml
```

## 7. 前端实现备注

首版 parser 只负责 `Code -> AST`：

- 词法阶段保留 token 的行、列、文件偏移。
- AST 节点保留源码位置，方便 XML 调试和错误定位。
- parser 不执行常量求值、类型检查、作用域检查和初始化展开。
- parser 允许函数实参中出现字符串字面量，以支持运行时 `putf`。
- `starttime()`、`stoptime()` 作为普通函数调用进入 AST，后续语义阶段再特殊处理行号。

## 8. 决赛候选固定向量扩展

本节描述正式 EBNF 公布前的**预留实现**，不属于 SysY2022。构建时只接受一种向量类型
拼写和一种点积拼写；正式提交应选择官方文法对应的配置，并关闭其他候选形式。

向量类型拼写由 `MACROHARD_FINALS_VECTOR_TYPE_SYNTAX` 选择。当前候选包括
`int4`/`float2`、`Vec4<int>`、`VecType<int, 4>`、`VecType<int><4>`、
`VecType<int>[4]` 等，均只影响 parser，之后统一表示为“元素类型 + lane 数”的第一类值。

向量隐式类型转换由独立开关选择，以便现场按正式语义启用或关闭：

```sh
# 默认：同 lane 数的 int/float 向量按元素做隐式转换
cmake -S . -B build \
  -DMACROHARD_FINALS_VECTOR_IMPLICIT_CONVERSIONS=ON

# 正式文法若要求向量元素类型严格相同
cmake -S . -B build \
  -DMACROHARD_FINALS_VECTOR_IMPLICIT_CONVERSIONS=OFF
```

开启时，初始化、赋值、函数实参、返回值和二元算术采用与标量相同的规则：`int` lane
可提升为 `float` lane，`float` lane 转 `int` 时向零截断；超出 `int` 可表示范围的行为与标量
转换相同。两个向量必须具有相同 lane 数。该开关不推导标量到向量的隐式广播，广播仍需使用
正式文法提供的构造/splat 写法。

点积语法由独立的 CMake 选项选择：

```sh
# dot(a, b)，当前默认
cmake -S . -B build \
  -DMACROHARD_FINALS_VECTOR_DOT_SYNTAX=function

# a ^ b
cmake -S . -B build \
  -DMACROHARD_FINALS_VECTOR_DOT_SYNTAX=caret

# 不提供点积表面语法
cmake -S . -B build \
  -DMACROHARD_FINALS_VECTOR_DOT_SYNTAX=none
```

`function` 与 `caret` 互斥。SysY 本身没有位运算表达式；在 `caret` 配置中，`^` 是专用的
`VectorDotExpr` token，**不表示整数异或**，也不会生成普通 `BinaryExpr`。在 `function`
配置中 lexer 不接受 `^`。两个操作数必须是 lane 数相同、元素类型兼容的向量；开启向量
隐式转换时使用公共元素类型，关闭时要求元素类型完全相同。结果为公共向量的元素标量类型。
例如：

```c
int4 a = vec(1, 2, 3, 4);
int4 b = vec(5, 6, 7, 8);
int x = dot(a, b);  // function 配置：70
// int x = a ^ b;   // caret 配置：70，不是 XOR
```

点积支持 `int` 和 `float` lane。逐元素 `+`、`-`、`*`、浮点 `/` 以及整数向量 `/` 已贯通
后端。整数向量除法允许“整数向量 / 整数标量”和两个 lane 数相同的整数向量；结果仍为原
向量类型。编译期已知的非零标量除数，以及所有 lane 相同且编译期已知的广播/构造向量除数，
使用精确的带符号 magic-number 高半乘法与移位序列。未知、为零或 lane 不一致的除数按 lane
提取，执行标量 `sdiv` 后写回向量。两条路径都采用整数向零截断语义，绝不借用不等价的浮点
`fdiv`。

第一类向量转换在 CFG 中使用标准 LLVM 向量 `sitofp/fptosi`，AArch64 后端分别发射
`scvtf vN.4s, vM.4s` 与 `fcvtzs vN.4s, vM.4s`，不会展开成四次标量转换。
