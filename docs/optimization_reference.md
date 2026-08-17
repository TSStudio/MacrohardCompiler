# Macrohard Compiler 优化与性能设计完整说明

本文档描述当前代码库中已经实现的全部优化，以及正常编译流程里为了生成高性能代码而采用的设计。内容以当前源码为准，不把实验计划、仅有分析结论的想法或已经拒绝的实现写成现有能力。

## 0. 答辩用整体架构与源码阅读路线

本节应当先于具体 Pass 阅读。评委询问“这个编译器整体怎么工作”时，可以先给出下面的
三十秒版本：

> MacrohardCompiler 是一个 C++17 编写的 SysY 编译器。前端把源码解析为带源码位置的
> AST，语义分析建立符号和类型信息，随后构造保留结构化控制流的 MacroIR。O1 先在
> MacroIR 上完成递归、循环、内存、向量化和自动并行变换，再用 sealed-block 算法直接
> 构造 SSA CFG，在 CFG 上运行 SCCP、CSE、LICM、归纳变量和强度削减。LLVM `.ll` 是
> 从 SSA CFG 打印出来的验证产物；比赛提交所需的 `.s` 不依赖 clang，而是继续经过
> 自研 AArch64 指令选择、phi 消除、MachineIR、活跃性分析、图着色寄存器分配、spill、
> Cortex-A53 调度和手写汇编发射器生成。

### 0.1 模块所有权

| 层次 | 核心数据 | 代码目录 | 负责什么 | 不负责什么 |
|---|---|---|---|---|
| Driver | `Options` | [`src/main.cpp`](../src/main.cpp#L15) | 解析命令行并串起所有阶段 | 不实现任何优化算法 |
| Lexer/Parser | `Token`、`AstNode` | `src/frontend/` | 词法、递归下降语法分析、AST 构造 | 不做类型推断或代码生成 |
| Semantic | `SemanticResult` | `src/frontend/semantic*.cpp` | 作用域、类型、函数签名、常量表达式、初始化合法性 | 不改写程序控制流 |
| Structured MIR | `MirModule`、`MirStmt`、`MirExpr` | `src/mir/` | 保留源码结构，适合循环和高层语义变换 | 不要求 SSA，也不直接分配寄存器 |
| SSA CFG | `CfgFunction`、`CfgBlock`、`CfgPhi` | `src/cfg/` | 显式基本块、边、phi、SSA 数据流优化 | 不携带目标寄存器和 AArch64 编码 |
| LLVM writer | SSA CFG | `src/llvm/` | 打印 `.ll`，用于检查 IR 语义 | 不是比赛最终后端 |
| MachineIR | `MachineFunction`、`MachineInstruction` | `src/machine/` | AArch64 指令模式、虚拟寄存器、机器 CFG | 尚未决定全部物理寄存器和栈槽 |
| Register allocation | MachineIR + allocation map | [`register_allocation.cpp`](../src/machine/register_allocation.cpp#L117) | liveness、干涉图、着色、spill、frame layout | 不改变源程序语义 |
| AArch64 emitter | 已分配 MachineIR | `src/backend/aarch64/` | ABI、立即数、地址、NEON、`.s` 文本和 pthread runtime | 不调用 LLVM 做代码生成 |

这套分层的关键取舍是“在最有信息的层做对应优化”：循环结构和依赖关系在 MIR 最清楚，
SSA 值关系在 CFG 最清楚，寄存器压力和 A53 latency 在 MachineIR 最清楚，合法立即数、
`ldp/stp` 和 ABI 细节在 emitter 最清楚。

### 0.2 从 `main` 精确追踪一次 `-S -O1`

真实控制流集中在 [`main.cpp:184-308`](../src/main.cpp#L184-L308)，重要行可以按下面顺序
向评委解释：

| 源码行 | 行为 | 为什么放在这里 |
|---|---|---|
| [`249`](../src/main.cpp#L249) | 读取源文件为 `SourceFile` | 所有 token、诊断和 IR 节点都可引用同一源码位置 |
| [`250-253`](../src/main.cpp#L250-L253) | `Lexer::tokenize()` 后调用 `Parser::parseCompUnit()` | `--parse` 到这里已经能输出完整 AST |
| [`255-258`](../src/main.cpp#L255-L258) | `--parse` 提前返回 | parse 模式不会偷偷运行语义分析或优化 |
| [`260-261`](../src/main.cpp#L260-L261) | `SemanticAnalyzer::analyze()` | 后续 MIR builder 依赖已验证的类型、符号和常量 |
| [`263`](../src/main.cpp#L263) / [`273`](../src/main.cpp#L273) | `buildMacroIr()` | AST 只负责语法形状，编译后端统一消费内存中的 MIR |
| [`264-270`](../src/main.cpp#L264-L270) | 组装并执行 `MirPassPipeline` | O0/O1、显式 enable/disable 和自定义 pipeline 在此汇合 |
| [`281`](../src/main.cpp#L281) | `lowerStructuredMirToCfg()` | 在 lowering 过程中直接建立 SSA 和 phi |
| [`282-284`](../src/main.cpp#L282-L284) | 运行 CFG O1 并 `verifyCfg()` | 每个优化阶段结束后检查边和 terminator 等结构不变量 |
| [`288-290`](../src/main.cpp#L288-L290) | 可选打印 LLVM IR | `.ll` 与手写后端共享同一份优化后 SSA CFG |
| [`292`](../src/main.cpp#L292) | AArch64 instruction selection | 从目标无关 CFG 进入目标相关 MachineIR |
| [`293`](../src/main.cpp#L293) | pre-RA MachineIR 优化 | 仍能自由调整虚拟寄存器 live range |
| [`294`](../src/main.cpp#L294) | liveness + register allocation | 为每个虚拟寄存器选择物理寄存器或 spill slot |
| [`295`](../src/main.cpp#L295) | post-RA/A53 schedule | 调度知道最终物理寄存器，因此不会增加 spill 或 move |
| [`296-297`](../src/main.cpp#L296-L297) | 手写发射 `.s` | 最终比赛路径到此结束，不经过 clang |

### 0.3 四种核心 IR 的形状与不变量

#### AST

AST 由 [`Parser::parseCompUnit`](../src/frontend/parser.cpp#L24) 创建，声明、语句和表达式
分别由 `parser_decl.cpp`、`parser_stmt.cpp` 和 `parser_expr.cpp` 处理。AST 保存语法结构和
`SourceLocation`，但类型正确性由
[`SemanticAnalyzer::analyze`](../src/frontend/semantic.cpp#L38) 建立。这样 parser 不需要
提前猜测标识符是变量还是函数，也不会让错误恢复与类型规则耦合。

#### Structured MacroIR

[`ir.h:26-61`](../src/mir/ir.h#L26-L61) 定义表达式、语句和初始化器 kind；
[`ir.h:63-117`](../src/mir/ir.h#L63-L117) 定义地址、表达式、声明和语句对象；
[`ir.h:119-134`](../src/mir/ir.h#L119-L134) 定义函数与模块。

重要不变量：

- 所有拥有关系使用 `std::unique_ptr`，Pass 移动节点时不会出现共享可变子树。
- 每个表达式都有 `Type`，地址单独保存对象名、元素类型和多维 index。
- 标量变量在 MIR 仍是 `Load/Store`，便于按源码结构传播和分析；数组访问保持显式地址。
- `If/While/Block` 仍是树，不需要在每个高层 Pass 中重复恢复自然循环。
- metadata 只保存分析证明或 lowering 提示；程序语义仍由节点本体表达。
- XML writer [`mir_xml.cpp:340`](../src/mir/mir_xml.cpp#L340) 只读这些对象，XML 不是主 IR。

#### SSA CFG

[`cfg_ir.h:14-73`](../src/cfg/cfg_ir.h#L14-L73) 定义 SSA value、instruction、phi、terminator
和 block；[`cfg_ir.h:80-101`](../src/cfg/cfg_ir.h#L80-L101) 保存循环分析结果。

重要不变量：

- 一个 `CfgValue` 的 `%vN` 结果只定义一次。
- 每个 block 恰有一个 terminator；`None` 只允许出现在尚未完成的构造阶段。
- `predecessors` 与 `successors` 双向一致。
- phi 的每个 incoming 都标出 predecessor；封闭 block 后 incoming 集合完整。
- scalar local 尽量直接成为 SSA 值，数组和取地址对象才真正进入内存。
- `llvmText` 是可打印表示，优化依赖的是结构化 `opcode/operands/resultValue` 字段。

#### MachineIR

[`machine_ir.h:19-48`](../src/machine/machine_ir.h#L19-L48) 定义寄存器 bank、operand 和地址；
[`machine_ir.h:50-111`](../src/machine/machine_ir.h#L50-L111) 定义标量、浮点、访存、NEON、
并行和调用 opcode；[`machine_ir.h:168-186`](../src/machine/machine_ir.h#L168-L186) 保存
虚拟寄存器、spill weight、栈对象、allocation 和 frame 信息。

重要不变量：

- 指令选择后 operand 仍可引用 virtual register，物理寄存器只存在 allocation map 中。
- GPR32/GPR64 与 FPR32/FPR64 分 bank 分配，避免非法跨类着色。
- address 是 `base + constant offset`，尽可能延迟物化指针加法。
- phi 已被 edge block 中的并行 copy 消除，MachineIR 本身没有 phi opcode。
- post-RA Pass 不创建新的长期 live virtual value，保证不会使已完成的着色失效。

### 0.4 Pass 管理器是怎样工作的

接口定义在 [`mir_passes.h:11-38`](../src/mir/mir_passes.h#L11-L38)：

```cpp
class MirPass {
 public:
  virtual std::string name() const = 0;
  virtual bool run(MirModule& module) = 0;
};
```

这里 `run()` 返回“是否改写模块”，而不是“是否成功”；失败匹配必须返回 `false` 并保持
IR 不变。工厂宏在 [`mir_pass_support.h:20-21`](../src/mir/mir_pass_support.h#L20-L21)，
名称到实现类的唯一映射在
[`mir_pass_registry.cpp:94-245`](../src/mir/mir_pass_registry.cpp#L94-L245)。

管线构造在 [`mir_passes.cpp:26-54`](../src/mir/mir_passes.cpp#L26-L54)：

1. 第 27-35 行先用 `makePass` 验证所有命令行名称，未知 pass 立即报错。
2. 第 37 行建立 disabled 集合。
3. 第 39-49 行在显式 pipeline 与 O0/O1 preset 之间二选一，再叠加 `--mir-opt`。
4. 第 51-53 行删除被禁用名称的全部 invocation，并按顺序创建实例。
5. 第 56-71 行逐个运行，并把实际 pass 序列写入模块 metadata，方便 XML 审计。

O1 的模板和默认集合均由
[`mir_pass_registry.cpp`](../src/mir/mir_pass_registry.cpp) 构造。当前生产模板共有 139 次
invocation，其中有意重复若干清理、范围传播和生产者/消费者 pass；兼容别名不另行进入默认
管线。运行 `build/compiler --list-mir-pipeline -O1` 得到的输出是判断真实顺序的最终依据，
文档中的阶段列表只负责解释设计意图。

### 0.5 sealed-block SSA 是怎样构造的

入口 [`lowerStructuredMirToCfg`](../src/cfg/cfg_ir.cpp#L7-L11) 创建 `ModuleLowerer`，完成后
立即调用 `verifyCfg`。每个函数由 `FunctionLowerer` 处理：

1. [`createBlock`](../src/cfg/cfg_lowering_function.cpp#L26-L34) 分配稳定 block id，并为
   incomplete phi 建立同下标存储。
2. [`emitBranch`](../src/cfg/cfg_lowering_function.cpp#L73-L80) 与
   [`emitCondBranch`](../src/cfg/cfg_lowering_function.cpp#L82-L94) 同时写 terminator 和边，
   然后清空 `current_`，防止向已终结路径继续发射指令。
3. [`readVariable`](../src/cfg/cfg_lowering_function.cpp#L118-L147) 先查当前定义；未封闭块
   建 incomplete phi，单前驱块递归读取，多前驱块建立 phi 并收集 incoming。
4. [`writeVariable`](../src/cfg/cfg_lowering_function.cpp#L149-L151) 更新
   `(variable, block)` 的当前 SSA 定义。
5. [`sealBlock`](../src/cfg/cfg_lowering_function.cpp#L153-L168) 在 predecessor 已知后补齐
   incomplete phi。
6. [`lowerIf`](../src/cfg/cfg_lowering_stmt.cpp#L79-L107) 和
   [`lowerWhile`](../src/cfg/cfg_lowering_stmt.cpp#L109-L129) 决定何时 block 可以 seal。

因此这里不是“先生成栈变量，再靠优化碰运气 mem2reg”，而是在 CFG 构造时就保证普通
scalar 是 SSA；即使 `-O0` 也使用 SSA，因为这是正确 lowering 设计，不属于可关闭优化。

### 0.6 从 SSA 到 AArch64 的关键实现

#### 指令选择与 phi 消除

[`selectAArch64Instructions`](../src/machine/instruction_selection.cpp#L7-L36) 复制全局对象、
字符串和并行 region，再逐函数运行 `FunctionSelector`。
[`FunctionSelector::run`](../src/machine/instruction_selector_core.cpp#L16-L24) 的顺序是：
建块、选择参数、收集栈对象、收集全局基址、选择每个 block、最后创建 phi edge blocks。

- [`materializeAddress`](../src/machine/instruction_selector_core.cpp#L95-L149) 仅在需要真实
  pointer operand 时物化地址，常量 offset 和 scaled index 尽量留给 load/store。
- [`collectGlobalBases`](../src/machine/instruction_selector_core.cpp#L208-L230) 在 entry
  预取同一函数使用的全局基址，避免循环内反复 `adrp/add`。
- [`selectParameters`](../src/machine/instruction_selector_core.cpp#L237-L260) 按目标 ABI
  分配前八个整数/浮点参数并计算栈参数偏移。
- [`emitParallelCopies`](../src/machine/instruction_selector_phi.cpp#L9-L58) 先发射无环 copy；
  遇到 copy cycle 时引入一个临时虚拟寄存器。
- [`createPhiEdgeBlocks`](../src/machine/instruction_selector_phi.cpp#L60-L87) 为每条 phi
  predecessor edge 生成并行 copy，保证 critical edge 上的值选择正确。

#### MachineIR pre-RA

入口 [`optimizeAArch64Machine`](../src/machine/machine_optimizations.cpp#L5-L15) 每个函数依次：

1. 简化空块和 branch chain。
2. 将纯计算尽量下沉到使用点，缩短 live range。
3. 分析 predecessor、liveness 和 dominator。
4. 恢复自然循环并提高循环内 use 的 spill weight。
5. 对高压力 loop live-through value 做受限 live-range splitting。

顺序不能随意交换：sinking 和 CFG 简化会改变 liveness，故 `analyzeFlow` 必须在其后；
splitting 需要循环和 flow 结果，故位于最后。

#### 活跃性、着色和 spill

[`buildGraph`](../src/machine/register_allocation.cpp#L117-L197) 是寄存器分配的核心：

- 第 125-137 行计算每个 block 的 `use/def`。
- 第 139-155 行迭代数据流方程
  `liveOut[B] = union(liveIn[S])`、
  `liveIn[B] = use[B] union (liveOut[B] - def[B])` 到不再变化。
- 第 161-195 行逆序扫描每条指令；definition 与当时 live 集合中的同 bank value 建干涉边。
- 第 168-175 行标记跨 call 存活的 value。
- 第 176-190 行把 copy 源/目标记为 coalescing preference，并避免给该 copy 人为增加干涉边。

[`colorBank`](../src/machine/register_allocation.cpp#L199-L297) 分 GPR/FPR 构造简化栈。低度数
节点优先移除；必须猜 spill 时按 `spillWeight / degree` 选择代价最低者；回填颜色时先尝试
preference partner 的颜色。无可用颜色才设置 `spilled=true`。

[`allocateAArch64Function`](../src/machine/register_allocation.cpp#L430-L469) 会实际计算两套
候选方案：保守 callee-saved bank 与更大的 caller-saved/mixed bank。第 448-466 行比较
加权 spill、spill 数和残余 copy，只有第二套不更差才保留。最后
[`layoutFrame`](../src/machine/register_allocation.cpp#L320-L384) 统一布局 outgoing arguments、
局部栈对象、spill slots 和需要保存的物理寄存器，frame 按 ABI 对齐。

#### Post-RA 与 Cortex-A53 调度

入口 [`scheduleAArch64Machine`](../src/machine/machine_optimizations.cpp#L17-L31) 先把合适的
小 diamond 折成 select，重定向单用途 copy definition，删除已 coalesce 的 copy，再恢复
loop 并调度。调度实现
[`scheduleLoopBlocks`](../src/machine/machine_opt_scheduler.cpp#L172) 限于单个基本块：

- 只在数据依赖、内存依赖和 terminator 允许时移动。
- 优先拉开 load 与其 use，避免 A53 紧邻 load-use stall。
- 避免连续堆叠同类 load，尝试让整数、访存和分支资源交错。
- 不跨 block，不增加 virtual register，不重新打开寄存器分配，因此不会凭调度新增 spill。

#### 汇编发射

[`writeAArch64Assembly`](../src/backend/aarch64/aarch64_emitter.cpp#L5-L26) 是最终入口。Linux
目标写 `.arch armv8-a` 和 `.cpu cortex-a53`，Apple 目标使用 Mach-O section；两者共用
同一 MachineIR，只在 ABI 和 object-format 细节处分叉。

关键实现：

- [`emitLoadInteger`](../src/backend/aarch64/aarch64_emit_address.cpp#L10) 选择
  `movz/movn/movk`，不假设任意常量都能放进一条指令。
- [`emitLoadStorePair`](../src/backend/aarch64/aarch64_emit_address.cpp#L169) 检查地址、
  宽度、寄存器和合法偏移后才把相邻访存合成 `ldp/stp`。
- [`emitSignedConstantQuotient`](../src/backend/aarch64/aarch64_emit_scalar.cpp#L55) 处理
  32 位常数除法，幂次除数走符号修正移位，其余使用 magic multiplier 和 `smull`。
- [`emitSignedConstantQuotient64`](../src/backend/aarch64/aarch64_emit_scalar.cpp#L94) 对
  64 位除法使用 `smulh`，保留 C/SysY 向零取整语义。
- [`emitPrologue`](../src/backend/aarch64/aarch64_emit_control.cpp#L107) 与
  [`emitEpilogue`](../src/backend/aarch64/aarch64_emit_control.cpp#L182) 根据 frame layout
  保存/恢复寄存器；叶函数在允许时省略 frame record。
- [`writeParallelRuntime`](../src/backend/aarch64/aarch64_module_emitter.cpp#L51) 直接输出
  基于 pthread 的持久 worker runtime；主线程与三个 worker 共同执行四路静态分块。
- `aarch64_emit_vector_*.cpp` 发射经过 MIR 严格模式证明后的 NEON kernel；通用 scalar
  指令选择不会偷偷变成某个测试用例专用汇编。

### 0.7 正确性防线

答辩时应把“匹配到了模式”和“证明可以变换”分开说明。当前实现有五层防线：

1. **前端语义防线：** 类型、数组维度、调用签名和常量表达式先通过 semantic analysis。
2. **MIR 拒绝式匹配：** 高层 Pass 的每个证明条件失败都返回 `false`，不做猜测式变换。
3. **版本化与 fallback：** 无法静态证明但可运行时验证的场景保存初态，guard 失败时恢复并
   顺序执行原循环，例如模归约并行版本。
4. **CFG verifier：** lowering 和 CFG 优化后验证 block id、边、phi 和 terminator。
5. **双目标执行测试：** Apple Silicon `.s` 用于本机链接运行；Cortex-A53 `.s` 是比赛
   目标，并通过全量 O0 functional、O1 performance 和 optimizer compliance 测试。

任何依赖函数名、测试输入、固定输出或未定义行为的“优化”都不属于本编译器设计。Pass
可以识别通用的语义形状，例如 canonical recurrence、affine address 或 closed-world pure
call graph，但不能识别样例身份。

相关实现主要位于：

- `src/mir/`：Structured MacroIR 及优化。
- `src/cfg/`：SSA CFG lowering、分析和优化。
- `src/machine/instruction_selector_*.cpp`：AArch64 指令选择与模式融合。
- `src/machine/machine_opt*.cpp`：MachineIR 控制流、活跃区间和 A53 调度。
- `src/machine/register_allocation.cpp`：活跃性分析、图着色、合并和 spill。
- `src/backend/aarch64/`：AArch64 汇编编码、常数除法、成对访存和栈帧。
- `src/cfg/cfg_ir.cpp`：Structured MIR 到 SSA CFG 的 lowering。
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
| `-O1` | 使用当前生产环境的 MacroIR、SSA、MachineIR 和 A53 调度预设；部分通用 MacroIR 变换保留为显式 opt-in。|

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

当前生产预设把 `const-fold`、`const-prop`、`algebraic-simplify`、`cf-simplify`、
`dce`、`inline-simple`、`pure-call-cse`、`pure-call-licm`、`licm-lite`、
`loop-unroll` 和 `partial-unroll` 保留为显式 opt-in。它们仍位于模板序列的原位置，
因此 `--mir-opt=const-fold,const-prop,...` 会恢复该 pass 的全部预定 invocation，
无需复制一份自定义 pipeline。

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

未显式初始化的全局数组输出到 BSS/zero-initializer，不生成启动期逐元素 store。局部数组
需要清零时，CFG 使用 `llvm.memset` 语义节点。`local-array-init` 在 MIR 层先证明并删除
“第一次读取前已被完整覆盖”的一维数组零初始化；若数组声明后紧接不读取它的终止 guard，
则把初始化下沉到 guard 之后。剩余不超过 128 字节、4 字节对齐的栈清零在指令选择时展开
成 `str/stp wzr/xzr`，更大的区域仍调用 libc `memset`。

**识别示例：** `int global[1000000];` 只占 BSS；函数内 `int local[4096]={0};` 生成一次
`memset`，而非 4096 次显式 store。若随后 canonical loop 在任何读取前覆盖
`local[0..4095]`，则初始化完全删除；若初始化仍有语义且数组只有 16 个 i32，则生成四条
`stp xzr,xzr`。

## 3. Structured MacroIR Pass

当前可枚举的 MIR Pass 中，
`modular-multiply-idiom` 是 `arithmetic-recurrence` 的兼容别名。`-O1` 启用通过
正确性证明和本地消融门槛的 canonical pass；
`parallel-worker-unroll`、`vectorize-affine`、
`parallel-modular-versioning` 和
`axis-swap-conditional-row` 保留为显式可选实验，
默认关闭。命令行可逐项启用、禁用或使用 `--mir-pipeline` 重排并重复执行。
本节按理论上更理想的处理顺序介绍各项优化；当前代码中的真实顺序单独列在 10.1，
二者不要混淆。

### 3.0 MIR Pass 源码实现地图

下面的“入口”链接定位到 Pass 类的 `run()` 所在区域；“关键证明/改写”给出评委继续追问时
应当展开的代码。所有 Pass 都通过 `MirPass::run(MirModule&)` 修改内存对象，不操作 XML。

#### 递归、调用与整数 idiom

| Pass | 实现入口 | 关键证明与改写 |
|---|---|---|
| `memoize-pure-recursion` | [`mir_pass_recursion.cpp:5`](../src/mir/mir_pass_recursion.cpp#L5) | 外层 driver；实际纯度、参数单调下降、调用收集、cache 作用域和返回改写在 [`mir_pass_memoize.cpp`](../src/mir/mir_pass_memoize.cpp#L21) |
| `repeat-reduction` | [`mir_pass_reductions.cpp:272`](../src/mir/mir_pass_reductions.cpp#L272) | 前半文件匹配相同状态转移、闭式重复次数和副作用边界；只替换已证明的完整循环 |
| `repeat-modular-add` | [`mir_pass_modular_add.cpp`](../src/mir/mir_pass_modular_add.cpp) | 角色扫描唯一 induction 与模状态更新，允许透明语句；以 i64 摘要和 i32 首步溢出 guard 生成等价快路径 |
| `bitwise-loop-idiom` | [`mir_pass_integer_idioms.cpp`](../src/mir/mir_pass_integer_idioms.cpp) | 将任意数量 radix-2 bit 上的布尔表达式同态提升为整字按位表达式；支持正向/倒数计数并保留非负 guard/fallback |
| `arithmetic-recurrence` | [`mir_pass_modular_multiply.cpp`](../src/mir/mir_pass_modular_multiply.cpp) | 通用证书及 metadata 在 [`mir_pass_arithmetic_recurrence.cpp`](../src/mir/mir_pass_arithmetic_recurrence.cpp)，GCD/powmod/checksum/polynomial hash 证明见 [`mir_pass_arithmetic_recurrence_loops.cpp`](../src/mir/mir_pass_arithmetic_recurrence_loops.cpp)；模乘递归/循环证明及唯一 guarded 改写仍位于 modular-multiply 文件组。`modular-multiply-idiom` 仅为 CLI 兼容别名 |
| `inline-modular-multiply-fastpath` | [`mir_pass_modular_multiply_inline.cpp:121`](../src/mir/mir_pass_modular_multiply_inline.cpp#L121) | O1 默认启用；只消费前一 pass 写下的参数角色和证明 metadata，以完整范围 guard 选择宽乘快速路径，失败时保留未再次展开的原调用 |
| `inline-tail-recursive` | [`mir_pass_tail_inline.cpp:92`](../src/mir/mir_pass_tail_inline.cpp#L92) | 验证小型尾递归函数、无逃逸控制流、参数替换安全后在调用点展开 |
| `recursive-base-inline` | [`mir_pass_inline.cpp:326`](../src/mir/mir_pass_inline.cpp#L326) | [`extractGuardedReturn`](../src/mir/mir_pass_inline.cpp#L220) 提取 base-case guard，递归分支仍保留原调用 |
| `pure-call-cse` | [`mir_pass_pure_call.cpp`](../src/mir/mir_pass_pure_call.cpp) | 闭世界纯度 fixed point、表达式结构等价和第一类值输入共同决定候选；传递调用图摘要证明 memory-only 调用不写可变标量/固定向量全局时，局部可用性可安全跨越该调用 |
| `nonzero-prop` | [`mir_pass_tail_inline.cpp:251`](../src/mir/mir_pass_tail_inline.cpp#L251) | 只在支配条件建立非零事实的区域改写除法/条件；store、未知 call 和 merge 使事实失效 |
| `exact-divisibility` | [`mir_pass_integer_idioms.cpp:158`](../src/mir/mir_pass_integer_idioms.cpp#L158) | [`matchExactDivisibilityCondition`](../src/mir/mir_pass_integer_idioms.cpp#L42) 证明 `% 2^k == 0`，再由 [`markExactDivisionExpr`](../src/mir/mir_pass_integer_idioms.cpp#L68) 标记对应除法 |
| `tail-recursion` | [`mir_pass_recursion.cpp:130`](../src/mir/mir_pass_recursion.cpp#L130) | 把严格 tail call 改成参数更新加循环；非尾位置、自递归实参副作用和复杂 alias 均拒绝 |
| `guarded-recurrence-batching` | [`mir_pass_guarded_recurrence.cpp`](../src/mir/mir_pass_guarded_recurrence.cpp) | 将 low-bit guard 下的任意 `2^s` 精确商递推及独立仿射状态更新归入 `ArithmeticRecurrenceProof`，按 `floor(ctz(value)/s)` 批量执行 |
| `inline-simple` | [`mir_pass_inline.cpp`](../src/mir/mir_pass_inline.cpp) | 使用表达式成本和深度预算，允许类型完全一致的标量/固定向量局部临时值代换，拒绝数组、递归和危险副作用实参 |
| `wrap-affine` | [`mir_pass_wrapping_affine.cpp:176`](../src/mir/mir_pass_wrapping_affine.cpp#L176) | 将 i32 modulo \(2^{32}\) 下的 affine 链规范化；证明依赖语言的 32 位环绕语义而非某个常量输入 |

#### 通用标量、控制流与循环

| Pass | 实现入口 | 关键证明与改写 |
|---|---|---|
| `const-fold` | [`mir_pass_const_fold.cpp`](../src/mir/mir_pass_const_fold.cpp) | 标量按类型折叠；固定向量的 `+ - * /` 先证明每个 operand 是 construct/splat 精确常量，再逐 lane 复用标量规则，任一 lane 不可求值则保留整个向量式 |
| `algebraic-simplify` | [`mir_pass_algebra.cpp:115`](../src/mir/mir_pass_algebra.cpp#L115) | [`simplifyBinary`](../src/mir/mir_pass_algebra.cpp#L10) 做 `x+0` 等恒等式，删除 operand 前检查副作用 |
| `const-prop` | [`mir_pass_const_prop.cpp`](../src/mir/mir_pass_const_prop.cpp) | 维护结构化标量/固定向量精确常量环境；固定向量只有存储类型与表达式类型完全一致时才记录，call/store 按影响杀死事实，避免传播穿透隐式 lane 转换 |
| `cf-simplify` | [`mir_pass_control.cpp:70`](../src/mir/mir_pass_control.cpp#L70) | [`simplifyControlStmt`](../src/mir/mir_pass_control.cpp#L32) 选择常量分支、删除 `while(0)`、扁平化 block |
| `dce` | [`mir_pass_control.cpp:139`](../src/mir/mir_pass_control.cpp#L139) | [`dceStmt`](../src/mir/mir_pass_control.cpp#L87) 删除无读取 local、纯 Eval 和 terminator 后不可达语句；副作用表达式保留 |
| `dead-global-store` | [`mir_pass_dead_global_store.cpp`](../src/mir/mir_pass_dead_global_store.cpp) | 闭世界收集全局数组及固定向量的 load、取地址、capture 和复合内存操作；仅当对象从未被观察且所有 store 的地址和值均无副作用时，删除全部 store 和对象声明 |
| `localize-entry-globals` | [`mir_pass_dead_global_store.cpp`](../src/mir/mir_pass_dead_global_store.cpp) | 只处理地址不逃逸、仅由一个函数直接访问的可变标量。调用图从语言入口传播“至多执行一次”；否则要求函数顶层无条件 store 不读取旧值并支配全部使用，同时拒绝递归 SCC 和任意同名局部遮蔽。证明后把全局初值移入函数局部并重写直接访问 |
| `local-array-init` | [`mir_pass_local_init.cpp`](../src/mir/mir_pass_local_init.cpp) | 先按对象 use/escape 证明终止 guard 不观察数组，再下沉零初始化；随后以覆盖前缀和 canonical unit-loop 证明首次读取前完整写入，删除死初始化。未知索引、逃逸、call、复杂控制流或覆盖缺口均拒绝 |
| `copy-store-back` | [`mir_pass_memory.cpp:76`](../src/mir/mir_pass_memory.cpp#L76) | [`eliminateCopyStoreBackInBlock`](../src/mir/mir_pass_memory.cpp#L33) 验证中间无别名 store/call 后消除回写并 forward load |
| `axis-swapped-shadow` | [`mir_pass_shadow_layout.cpp`](../src/mir/mir_pass_shadow_layout.cpp) | 闭世界证明 concrete 2D global 不逃逸、无未知 alias，识别同一热循环的行流和轴交换流；对深层单跨步 reduction 使用矩阵规模盈利门槛，并与 `row-update-interchange` 协作，在连续行更新结束后一次性同步转置 shadow |
| `loop-canon` | [`mir_pass_loop_canon.cpp:106`](../src/mir/mir_pass_loop_canon.cpp#L106) | [`tryMarkLoopCanon`](../src/mir/mir_pass_loop_canon.cpp#L34) 识别 init/header/latch，写入 induction、lower、upper、step、bound-op metadata |
| `loop-guard-clamp` | [`mir_pass_loop_canon.cpp`](../src/mir/mir_pass_loop_canon.cpp) | `matchMonotonicGuard` 将前置 continue guard 规范成 exclusive lower/upper；证明边界循环不变、无 call/escaping control 后，对称地抬高 lower 或压低 upper |
| `fixed-point-loop-collapse` | [`mir_pass_fixed_point.cpp`](../src/mir/mir_pass_fixed_point.cpp) | 详细实现见 3.17.1 和 3.17.2；动态状态快照按显式 1 MiB A53 栈预算约束 |
| `pure-call-licm` | [`mir_pass_licm.cpp:103`](../src/mir/mir_pass_licm.cpp#L103) | [`guardPureCallsInStmt`](../src/mir/mir_pass_licm.cpp#L25) 只外提闭世界纯函数，并为可能零次执行的 loop 生成 guard |
| `licm-lite` | [`mir_pass_licm.cpp:123`](../src/mir/mir_pass_licm.cpp#L123) | 依赖 loop write set、无 call、无未知 memory read；默认重复三次以外提依赖链 |
| `arithmetic-recurrence-collapse` | [`mir_pass_arithmetic_recurrence_collapse.cpp`](../src/mir/mir_pass_arithmetic_recurrence_collapse.cpp)、[`mir_pass_arithmetic_recurrence_affine.cpp`](../src/mir/mir_pass_arithmetic_recurrence_affine.cpp) | 优先消费幂二除法闭式 proof；将常量 trip count 的 i32 仿射加法归约闭式求和；对其余有界、纯、单状态 recurrence 以最多 8 份原 step expression 做条件保序展开 |
| `integer-range-prop` | [`mir_range_analysis.cpp`](../src/mir/mir_range_analysis.cpp) | 用 `Empty/Bounded/Top` 格传播 i1/i32/i64、分支约束、调用实参与返回摘要；循环 fixed point 使用深度感知预算，第四层起以 `Top` 保守遍历一次，避免嵌套分析指数增长 |
| `nonnegative-range-prop` | [`mir_pass_registry.cpp`](../src/mir/mir_pass_registry.cpp) | 兼容旧 CLI 的别名，创建完整 `integer-range-prop`，不再维护另一套较弱分析 |
| `divide-conquer-modular-domain` | [`mir_pass_recursive_modular_range.cpp`](../src/mir/mir_pass_recursive_modular_range.cpp) | 证明单位基例与两个不交半区间调用完整覆盖目标切片，验证安全 gap 和统一正模数后，附加显式 paired-halves access pattern 与 positive-power-of-two guard；不改写算术 |
| `bounded-remainder-reduce` | [`mir_pass_modular_domain.cpp`](../src/mir/mir_pass_modular_domain.cpp) | 不读取递归结构，只消费 producer 的模域 proof，在 signed/canonical 两种区间中计算 `% M` 所需的精确条件修正次数；运行时 guard 失败执行原有符号余数路径 |
| `recursive-modular-range` | [`mir_pass_recursive_modular_range.cpp`](../src/mir/mir_pass_recursive_modular_range.cpp) | 兼容旧 CLI 的组合别名，依次执行 `divide-conquer-modular-domain` 与 `bounded-remainder-reduce`；O1 直接调度二者而不调度别名 |
| `stage-recurrence-cache` | [`mir_pass_stage_recurrence_cache.cpp`](../src/mir/mir_pass_stage_recurrence_cache.cpp) | 显式实验；按零起点单位步长、唯一 scalar recurrence、循环不变 key 和循环后状态死亡证明物化 recurrence table。真实 A53 串行配对为约 `0.82x`，不在 O1 默认管线 |
| `partitionable-recurrence` | [`mir_pass_stage_recurrence_cache.cpp`](../src/mir/mir_pass_stage_recurrence_cache.cpp) | 显式实验；证明非负模乘 recurrence 后，为静态分块 worker 用二进制模幂恢复块首状态，不建立 root table。2/4 路与高低阈值 A53 矩阵均无稳定净收益，默认关闭 |
| `loop-unroll` | [`mir_pass_loop_unroll.cpp:134`](../src/mir/mir_pass_loop_unroll.cpp#L134) | [`constantTripCount`](../src/mir/mir_pass_loop_unroll.cpp#L24) 精确求 trip；[`unrollLoopsInBlock`](../src/mir/mir_pass_loop_unroll.cpp#L103) 受全函数代码量预算约束 |
| `memory-cell-promote` | [`mir_pass_memory.cpp:419`](../src/mir/mir_pass_memory.cpp#L419) | [`memoryAddressesCannotAlias`](../src/mir/mir_pass_memory.cpp#L170) 与 [`validateCellPromotionStmt`](../src/mir/mir_pass_memory.cpp#L246) 证明固定 cell 可标量化，退出前写回 |
| `affine-array-contraction` | [`mir_pass_affine_storage.cpp`](../src/mir/mir_pass_affine_storage.cpp)、[`mir_pass_affine_storage_transform.cpp`](../src/mir/mir_pass_affine_storage_transform.cpp) | 前一编译单元证明规范任意维仿射域、唯一当前点写和有限后向依赖距离；后一单元物化 2 的幂环形平面与可观察输出切片快照 |

#### 向量、递推、循环交换与展开

| Pass | 实现入口 | 关键证明与改写 |
|---|---|---|
| `vectorize-muladd` | [`mir_pass_vector_basic.cpp`](../src/mir/mir_pass_vector_basic.cpp) | 角色扫描唯一 store/latch，展开纯标量临时，支持非负常量 lower 后生成 `MirStmtKind::VectorMulAdd`；AXPY/dot 共用该 matcher |
| `vectorize-copy` | [`mir_pass_vector_copy.cpp`](../src/mir/mir_pass_vector_copy.cpp) | 匹配单位步长连续 i32 前向拷贝；运行时证明不重叠时生成 8-lane NEON copy，重叠时执行原方向的标量循环 |
| `row-update-interchange` | [`mir_pass_vector_rows.cpp:220`](../src/mir/mir_pass_vector_rows.cpp#L220) | 证明目标行、系数和源行不重叠后交换 `j/k`，保持每个元素的 k 顺序 |
| `vectorize-axpy` | [`mir_pass_vector_basic.cpp:304`](../src/mir/mir_pass_vector_basic.cpp#L304) | 匹配连续 i32/f32 `dst += coeff*src`；检查方向和 overlap，生成 `VectorAxpy` |
| `vectorize-affine` | [`mir_pass_vector_basic.cpp:282`](../src/mir/mir_pass_vector_basic.cpp#L282) | 实验 pass；两个连续 source 的线性组合，需要完整 no-overlap guard |
| `vectorize-divadd` | [`mir_pass_vector_rows.cpp:287`](../src/mir/mir_pass_vector_rows.cpp#L287) | 匹配连续 float 除加，divisor/addend 必须循环不变且求值无副作用 |
| `vectorize-fill` | [`mir_pass_vector_fill.cpp`](../src/mir/mir_pass_vector_fill.cpp) | 角色扫描常量 fill 和周期 iota，允许透明语句/纯临时/非零 lower；周期 256 上限是 A53 成本策略，尾部由 emitter 标量处理 |
| `vectorize-fixed-update` | [`mir_pass_fixed_vector_update.cpp`](../src/mir/mir_pass_fixed_vector_update.cpp) | 证明四个展开 block lane-equivalent，允许透明语句和任意数量互异局部源数组；四 lane 由 A53 128-bit 目标宽度决定 |
| `row-recurrence-interchange` | [`mir_pass_row_recurrence_interchange.cpp:387`](../src/mir/mir_pass_row_recurrence_interchange.cpp#L387) | 按循环、latch、guard 和向量递推语义角色建模，以 affine row partition 和闭世界 alias facts 证明矩形循环交换 |
| `annihilator-recurrence-skip` | [`mir_pass_recurrence.cpp:151`](../src/mir/mir_pass_recurrence.cpp#L151) | 证明某 recurrence 状态进入吸收元后后续迭代不再改变可观察状态 |
| `vector-noalias-propagation` | [`mir_pass_recurrence.cpp:183`](../src/mir/mir_pass_recurrence.cpp#L183) | 把已证明 distinct 的 array roots 传播给后续向量/行 kernel，不凭类型默认 `restrict` |
| `axis-swap-conditional-dot` | [`mir_pass_axis_swap.cpp:391`](../src/mir/mir_pass_axis_swap.cpp#L391) | [`matchCompleteMatrixAxisSwap`](../src/mir/mir_pass_axis_swap.cpp#L26) 建立完整转置关系，再证明中间无 clobber 与条件点积地址对应 |
| `symmetric-contraction` | [`mir_pass_symmetric_contraction.cpp`](../src/mir/mir_pass_symmetric_contraction.cpp) | 按归纳变量、归约、向量 kernel 和写回的语义角色证明交换两个行索引后结果不变；只计算上三角并镜像写回完整方阵 |
| `axis-swap-conditional-row` | [`mir_pass_axis_swap.cpp:411`](../src/mir/mir_pass_axis_swap.cpp#L411) | 实验 row kernel；只在相同完整关系上工作，因 cache 收益不稳定默认关闭 |
| `unroll-and-jam` | [`mir_pass_unroll_jam.cpp:172`](../src/mir/mir_pass_unroll_jam.cpp#L172) | 按 def-use 语义角色发现外层/内层/归约/写回，证明仿射地址独立后复制相邻外层迭代并融合内循环 |
| `ordered-recurrence-unroll` | [`mir_pass_partial_unroll.cpp:391`](../src/mir/mir_pass_partial_unroll.cpp#L391) | 对必须保序的 recurrence 每次复制两轮，严格维持源迭代顺序并保留尾循环 |
| `piecewise-loop-partition` | [`mir_pass_loop_partition.cpp`](../src/mir/mir_pass_loop_partition.cpp) | 将有界 unit-step 循环按单调常量阈值链拆成连续区间；要求完整 induction/threshold proof、无 `break/continue`，嵌套复制受统一代码增长预算约束，失败保留原循环 |
| `partial-unroll` | [`mir_pass_partial_unroll.cpp:428`](../src/mir/mir_pass_partial_unroll.cpp#L428) | [`makePartialUnrollGuard`](../src/mir/mir_pass_partial_unroll.cpp#L153) 周边逻辑建立 main/tail，受 statement cost 和控制流限制 |

#### 自动并行

| Pass | 实现入口 | 关键证明与改写 |
|---|---|---|
| `parallel-mark` | [`mir_pass_parallel_mark.cpp:5`](../src/mir/mir_pass_parallel_mark.cpp#L5) | driver 调用 access、scalar、alias 和 pure-call 分析；只写 candidate/private/reduction metadata |
| `parallel-modular-versioning` | [`mir_pass_parallel_mark.cpp:135`](../src/mir/mir_pass_parallel_mark.cpp#L135) | 实验 pass；为无法静态证明贡献非负的模归约增加运行时 range guard |
| `modular-add-strength-reduce` | [`mir_pass_parallel_mark.cpp:48`](../src/mir/mir_pass_parallel_mark.cpp#L48) | 恢复并行非负模加的条件减 metadata；普通 signed `% M` 仅在静态证明 dividend 位于 `(-2M,2M)` 时改成双向单次校正，未知范围不生成 runtime guard |
| `parallel-ordered-map` | [`mir_pass_parallel_ordered.cpp`](../src/mir/mir_pass_parallel_ordered.cpp) | 对无法交换次序的 signed 模归约并行计算纯 contribution，写入按迭代序号排列的共享批缓冲，再由主线程严格按源顺序执行双向校正 |
| `parallel-cyclic-schedule` | [`mir_pass_parallel_mark.cpp:102`](../src/mir/mir_pass_parallel_mark.cpp#L102) | 仅为负载不均而迭代间独立的 candidate 标记按运行时线程数 cyclic stride |
| `parallel-outline` | [`mir_pass_parallel_worker.cpp:5`](../src/mir/mir_pass_parallel_worker.cpp#L5) | 实际核心 [`outlineParallelLoop`](../src/mir/mir_pass_parallel_outline.cpp#L5) 构造 worker、capture、reduction 和顺序 fallback |
| `persistent-parallel-fusion` | [`mir_pass_persistent_parallel.cpp`](../src/mir/mir_pass_persistent_parallel.cpp) | 显式 opt-in；以语义角色证明顺序 outer recurrence 内只有一个已 outline、无归约 inner region，生成单次 dispatch、逐轮静态 inner 分块和 acquire/release barrier。A53 官方结果表明高频 barrier 负收益，因此不在 O1 默认管线中 |
| `partitioned-parallel-fusion` | [`mir_pass_persistent_parallel.cpp`](../src/mir/mir_pass_persistent_parallel.cpp) | O1 默认；在上述结构上额外调用 [`provePartitionPreservingWorker`](../src/mir/mir_pass_partition_proof.cpp)，证明所有被写共享对象的每次读写都保留同一分块下标后，将整个 outer recurrence 放入一次 parallel region，线程之间无需 barrier |
| `partitioned-row-recurrence-block` | [`mir_pass_partition_rows.cpp`](../src/mir/mir_pass_partition_rows.cpp) | O1；只消费上述证明产生的 partition worker 和规范 `dot-row-i32`，以四行 delta correction 合并原地线性行递推，同时保留列宽 guard 与原循环尾部 |
| `parallel-worker-unroll` | [`mir_pass_parallel_worker.cpp:86`](../src/mir/mir_pass_parallel_worker.cpp#L86) | 实验 pass；只处理已 outlined 且结构简单的 worker loop |
| `parallel-row-interchange` | [`mir_pass_parallel_rows.cpp:261`](../src/mir/mir_pass_parallel_rows.cpp#L261) | 在已证明 row partition 的并行 region 内交换循环，使 worker 连续访问内存 |

自动并行不是一个“看到大循环就并行”的 pass。核心分析数据结构
`ParallelAccess/ParallelScalarUse` 在
[`mir_pass_internal.h:14-28`](../src/mir/mir_pass_internal.h#L14-L28)：

- [`collectParallelScalars`](../src/mir/mir_pass_parallel_access.cpp#L227) 区分 shared read、
  shared write、private assignment 与合法整数 reduction。
- [`affineInductionIndex`](../src/mir/mir_pass_parallel_access.cpp#L392) 将下标限制为可证明的
  `a*i+b`。
- [`parallelMemoryIsPartitioned`](../src/mir/mir_pass_parallel_alias.cpp#L107) 检查不同迭代
  写集合不重叠，并处理 row-major partition。
- [`stmtCallsOnlyPureScalarFunctions`](../src/mir/mir_pass_parallel_alias.cpp#L183) 拒绝外部
  effect 和数组参数 alias 不明确的 call。
- [`outlineParallelLoop`](../src/mir/mir_pass_parallel_outline.cpp#L5) 再次验证 induction、
  bound、stride、live-after、capture ABI 数量、reduction modulus 和 runtime threshold；
  metadata 不完整时不会生成 `ParallelFor`。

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

**识别条件：** 归纳变量从 0 开始、步长 1、严格上界在循环内不变。实现不再检查 body
长度或固定 child：先展平透明 block，再按角色寻找唯一 latch 和一至两个组成正模更新的
store；纯 `Eval`、纯标量 local 和不携带可观察状态的透明 block 可插入任意位置。要求
`0 < C < M <= INT32_MAX/2`。

**变换：** 在 `count > 0 && x <= INT32_MAX-C` 的 guard 下计算
`(x % M + (count*C) % M) % M`，其中乘法在 i64 中完成；guard 不成立时执行原循环。
首步通过 guard 排除溢出，首轮取模后所有后续 `x+C` 都由模数上界证明不会溢出。

**识别示例：** PRNG stepping、环形计数和模状态机中反复执行常量增量取模的循环；不读取
函数名、调用实参值或测试输入。

### 3.3 `bitwise-loop-idiom`

**目的：** 识别通过逐位 `%2`、`/2` 和权值累加实现的任意 radix-2 布尔函数。

**实现入口：** `src/mir/mir_pass_integer_idioms.cpp` 中的
`proveBitwiseLoopIdiom()` 只负责构造 `BitwiseLoopProof`，证明成功后
`versionBitwiseLoopIdiom()` 才生成快速路径。分析与改写分离，避免“匹配了一部分就开始
修改 IR”。

**证明条件：**

1. 函数可见行为由整数局部变量、唯一循环和返回值组成；无关纯初始化和透明 block 可保留，
   角色名称必须互不相同，重复声明或参数/局部冲突直接拒绝。
2. 循环要么从 `[1,32]` 内常量倒数到零，要么从零按 `index < width` 正向计数；唯一
   unit latch 与 condition 共同证明循环精确执行 `bitCount` 次。
3. 一个或多个不同整数输入各自先以 `% 2` 写入不同临时位，再以 `/ 2` 更新自身；每个取位都
   支配对应的除法和条件判断。位权从 1 开始，每轮条件累加之后恰好乘 2。
4. then 分支除透明 block/Nop 外只有 `result = result + power`；结果从 0 开始并且是唯一
   返回值。额外 else、额外 store 或不同依赖顺序均拒绝。
5. 条件表达式只能由已证明的位临时量、布尔常量、`!`、`==/!=`、逻辑和按位布尔运算构成。
   证明器把 lane 的 `0/1` 分别提升为整字的全零/逐位值，将布尔 AST 同态变换为整字
   `&/|/^/~`；二输入 AND/OR/XOR 仍走原生紧凑形式以保持既有汇编。

**范围证明：** 快速路径带有全部输入均非负的运行时 guard。guard 成立时，有符号
`% 2` 的结果必在 `{0,1}`，有符号 `/ 2` 等于逐位右移，因此上述递推逐位重建原生逻辑
运算的低 `bitCount` 位。少于 32 位时显式加 mask；32 位路径按语言 i32 回绕语义保留
完整位模式。guard 不成立时执行原循环，所以负数的向零除法与负余数行为不会被猜测。

**变换：** 在原函数前插入 guarded fast path，直接返回提升后的整字布尔表达式；负数等未证明范围继续执行原循环。

**审计信息：** 成功后函数携带
`bitwise_idiom_proof="exact_fixed_width_radix2_boolean_expression_..."`，快速分支携带
`predicate_proof="complete_two_bit_truth_table"`。合规测试同时包含等价语法的正向用例
和非目标真值表、错误位权顺序的拒绝用例。

**收益：** 将 1 到 32 次、含整数除法的逐位循环缩成单条逻辑运算。

**识别示例：**

```c
while (remaining) {
  bit_a = a % 2;
  bit_b = b % 2;
  if (bit_a != bit_b) result = result + power;
  a = a / 2;
  b = b / 2;
  power = power * 2;
  remaining = remaining - 1;
}
// 对已证明非负的输入生成 (a ^ b) & low_bits_mask
```

### 3.4 `arithmetic-recurrence`

**目的：** 将算术算法识别统一表达为可审计的状态转移证明，而不是每个 benchmark
idiom 各写一套孤立 matcher。框架目前证明 GCD reduction、binary powmod、checksum、
polynomial rolling hash、重复有符号 2 次幂除法和递归/循环 double-and-add modular
multiply，以及 low-bit guard 下的精确移位与独立仿射伴随状态。

**证书：** `ArithmeticRecurrenceProof` 在
`mir_pass_arithmetic_recurrence_internal.h` 中定义。`kind` 标识算法族；
`stateRoles`/`parameterRoles` 记录语义角色而非固定参数位置，`expressionRoles` 保存
循环不变 bound 等可供 consumer 克隆的表达式；`transition`、`measure`、`invariant`、
`effectBoundary`、`guardPolicy` 逐项记录证明义务；`facts` 提供后续
loop/vector/parallel pass 可消费的运算、shift、base、modulus 和 contribution 摘要。

`recordArithmeticRecurrenceProof` 把证书写到被证明的 loop/function body，同时在函数上
汇总 `arithmetic_recurrence_kinds` 和 proof count。一个函数可以包含多个不同 recurrence，
不存在“按函数名只选一个算法”的分派。

**通用循环证明：**

- GCD 接受两种常见临时量顺序，但必须精确恢复 simultaneous
  `(a,b)->(b,a%b)`；loop guard 证明除数非零，临时量必须局部，额外状态更新拒绝。
- powmod 要求 result identity 为 1，odd-update 先于 square/halve，三条状态转移唯一。
  它先产出证书，不改写；未来消费者还必须补齐非负 domain 和 overflow 证明。
- checksum 要求一个 `+`/`^` accumulator 和一个 canonical induction update，贡献无
  call 且不读取 accumulator。证书保持源顺序，不将浮点 reduction 重新结合。
- polynomial hash 接受有模或 word-wrap 的 `h*base+contribution`，证明 base、modulus
  和 contribution 不依赖 hash state，且循环中没有第二个状态写。
- power-of-two division 接受 `i=0; while(i<bound){value/=2^s;i++;}` 以及比较操作数
  对调的等价形式。`value` 和 `bound` 可来自参数、local、const 或只读 global；
  必须证明 bound 无副作用、循环内不变且不读取被更新状态，循环体除两个精确状态更新
  外只能含无初始化 local/Nop。非零 induction、额外 call/store/control 和非 2 次幂
  除数均拒绝。
- guarded exact-shift 接受 tail backedge 中唯一的 `value/=2^s`/精确 `>>s` 和任意
  数量独立 `state+=delta`/`state-=delta`。低位 guard 证明连续 transition 数为
  `floor(ctz(value)/s)`；delta 必须无副作用且不读取任何演化状态。该 kind 的 consumer
  是 `guarded-recurrence-batching`。

**模乘消费者目的：** 对已证明的递归或循环 double-and-add `(a*b)%m`，在运行时范围
guard 成立时使用 `WideMulMod`，否则执行原程序。

**实现分层：**

- `mir_pass_modular_multiply_support.cpp` 提供透明 block/Nop 展平、scalar assignment
  提取、奇偶条件分类、局部声明唯一性和参数角色查询。
- `mir_pass_modular_multiply_recursive.cpp` 证明递归状态转移，不要求 statement 数量。
  零基例是终止证明；一基例可有可无。`b/2` 可直接传入 self-call，也可先经唯一临时量，
  self-call 可初始化 local 或写入已声明 local。
- `mir_pass_modular_multiply_loop.cpp` 证明循环不变量和唯一 latch 更新。它要求奇数累加
  在 `a` 翻倍与 `b` 除二之前，并拒绝额外写入、call、break/continue 和未知控制流。
- 共享匹配器接受 `%2`/`&1`、`/2`/算术 `>>1`、`x+x`/`x*2` 这些在非负范围内等价的
  MacroIR 规范形，不绑定前端生成的某一种表达式树。
- `mir_pass_modular_multiply.cpp` 只有证明成功后才插入版本化快速路径。

**递归正确性：** 对 `b = 0` 返回 0；递归调用计算
`a * floor(b/2) (mod m)`，随后 double，在奇数分支再加一次 `a`，所以结果为
`a*b (mod m)`。其余参数必须原样传递，整个函数中除未初始化 local 声明外的每条语句
都必须属于这一证明。

**循环正确性：** 每轮保持
`result + a*b` 在模 `m` 意义下不变。若 `b` 为奇数，先把当前 `a` 加入 result；
随后令 `a = 2*a`、`b = floor(b/2)`。非负 `b` 最终变为零，此时 result 就是原乘积。
因此“先翻倍再累加”的近似模式不满足不变量，也不会被改写。

**范围证明：** 两种形式共同要求 `a >= 0`、`b >= 0`、
`0 < m <= 2^30`。递归形式只 double 已经 `%m` 的 partial，并要求
`a + m - 1 <= INT32_MAX`；循环形式首轮直接 double 原始 `a`，所以额外要求
`a <= INT32_MAX/2`。guard 不成立时执行原实现，负数和其他未证明范围不投机。

**变换：** 插入 guarded `WideMulMod`，lowering 为 i64 乘法和 i64 取模，再截断回 i32；
不满足 guard 时保留原递归或循环。

调用点的每个 guard 都记录来源。递归证明若额外证明：负乘数执行 C/SysY 向零除二时，
所有负奇数的 `% 2` 都不会等于正一，因此递归链最终返回零；并且调用点唯一需要的动态
检查就是 `b >= 0`，则该检查的 else 可直接使用常量 0。若还存在模数非零或被乘数
有符号溢出检查，else 必须调用原函数，不能把不同失败原因混为一谈。模域消费者从
`WideMulMod` fast arm 的真实操作数读取范围，并分别验证“原调用 fallback”和“带上述证明的
零 fallback”，不依赖 fallback 恰好具有固定参数位置。

**审计信息：** 通用 metadata 包括 `arithmetic_recurrence_kind`、
`arithmetic_recurrence_proof`、`recurrence_transition`、`recurrence_measure`、
`recurrence_invariant`、`recurrence_effect_boundary` 和 `recurrence_guard_policy`。
模乘兼容 metadata 分别写为
`binary_recursive_state_transition_with_runtime_overflow_guard` 和
`binary_iterative_state_transition_with_runtime_overflow_guard`。正向测试覆盖拆分临时量、
无 `b==1` 基例和循环形式；拒绝测试覆盖错误状态更新顺序。

**收益：** 将 `O(log b)` 的循环/递归、分支和多次模运算替换为短直线序列。

**识别示例：**

```c
int mulmod(int a, int b, int m) {
  if (b == 0) return 0;
  int next;
  next = b / 2;
  int half;
  half = mulmod(a, next, m);
  half = (half + half) % m;
  if (b % 2) return (half + a) % m;
  else return half;
}
// => 在 guard 成立时使用 ((long)a * b) % m
```

循环形式：

```c
int result = 0;
while (b) {
  if (b % 2) result = (result + a) % m;
  a = (a + a) % m;
  b = b / 2;
}
return result;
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

**识别条件：** 被调函数开头存在无副作用的单分支 base guard，then 分支直接返回无副作用
表达式。函数可以带数组形参；只有 base guard 或 base 结果实际通过该形参访问数组时才拒绝，
因为这两棵表达式目前只做标量参数替换。数组仅由递归主体使用时不妨碍基例版本化。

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

**识别条件：** 参数和实参完整类型（包括向量元素类型与 lane 数）完全一致，实参无副作用。函数中的无副作用标量或固定向量局部初始化可先代换进 return 表达式。Pass 最多迭代 4 轮，表达式递归深度上限 96。

**变换：** 以克隆后的实参替换形参，直接用 return 表达式替换 call。

**收益：** 消除 call，并让常量折叠、代数化简和地址计算看到完整表达式。

**识别示例：** `int add1(int x) { return x + 1; }` 的 `add1(4)` 先替换为 `4 + 1`，随后可折叠为 `5`。

### 3.10 `const-fold`

递归折叠常量 unary、binary、比较、逻辑运算和常量 `select`，同时处理数组下标与初始化器。固定向量 `+ - * /` 在 construct/splat 的每个 lane 都是精确常量时逐 lane 复用标量折叠；任何 lane 除零或不可求值时整式保持不变。整数运算遵循目标 i32 语义。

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

**目的：** 在结构化块内传播标量和固定向量精确常量，并传播未被任何函数写入的全局第一类值常量。向量常量只接受每个 lane 都是标量常量、且表达式与存储类型完全一致的 construct/splat。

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

### 3.15.1 `affine-array-contraction`

**目的：** 当一个大数组只是仿射动态规划的历史存储，而后续只观察少量完整末维切片时，
把存储量从完整第一维收缩为依赖距离所需的环形平面，同时保留被输出的切片快照。

证明和改写刻意拆为两个编译单元。`proveConstantFill` 要求任意秩 `rank >= 2` 的规范单位步长
循环巢对当前坐标做唯一常量初始化；`proveUpdate` 要求更新域不越过初始化域、对目标对象恰好
有一次当前坐标写、表达式无 call，并把每个 load 的仿射偏移按字典序分类。任何未来方向读取
都会拒绝；第一维最大后向距离 `d` 决定不少于 `d+1` 的 2 的幂环大小。
`collectDemands` 再做模块级闭世界用途检查：其他函数不能访问对象，更新前后不能存在未分类
用途，更新后的对象地址只能作为 `putarray` 的完整末维切片。索引会代入每层循环的精确退出值，
因此空循环域也保持源 while 的 induction live-out。

例如下面的二维递推不依赖名字、固定边界或固定语句数：

```c
for (i = 0; i < n; ++i)
  for (j = 0; j < m; ++j)
    a[i][j] = 0;
for (i = 1; i < n; ++i)
  for (j = 0; j < m; ++j)
    a[i][j] = a[i - 1][j] + 1;
putarray(m, a[n - 1]);
```

证明得到 `d=1` 后，`materialize` 把 `a` 改为两平面环形对象，所有第一维访问改为
`i & 1`，并在需求平面完成时复制到一维 snapshot，最终 `putarray` 改读 snapshot。若再加入
`a[i + 1][j]`、未知调用、第二个写点、对象逃逸或非 `putarray` 观察，pass 不修改 IR。
这是一项基于 affine dependence 和可观察性闭包的存储优化，不检查函数名、源码路径、参数
数量、固定维数、输入值或 statement 总数；它也不计算或硬编码程序输出。

### 3.15.2 `lexicographic-wavefront`

该 pass 识别任意秩规范单位步长 affine sweep。目标对象必须先由支配性的常量循环巢完整
填充，更新循环对当前坐标有唯一写点，所有同对象 load 都必须能表示为相对当前坐标的常量
offset。证明器先收集完整依赖向量，再合成正整数仿射调度
`phi(x)=sum(w[d]*x[d])`：它检查所有轴对并用有理区间精确求出可行权重；若二维投影不足，
则构造全秩字典序支配权重。候选调度必须满足：

- 字典序未来读可由支配 fill 值替换；
- 每条跨任务依赖在 `phi` 上严格指向更早 frontier；
- `phi` 距离为零时不得跨任务，未参与调度的维度仍按原字典序执行；
- 最大 frontier 后向距离可静态求出；若选择 ring 快路径，还须覆盖其复用生命周期。

O1 中同一 pass 有意运行两次：

```text
wavefront proof
  -> lexicographic future-load forwarding
  -> affine ring contraction
  -> wavefront materialization
```

例如更新 `a[i][j][k]` 读取 `a[i-1][j][k]`、`a[i][j-1][k]` 和
`a[i][j][k-1]` 时，可选择 `phi=i+j`，最后一项继续在 row 内顺序执行。若读取集合包含
`a[i-1][j+1][k]`，证明器可以合成 `phi=2*i+j`；它不会因为 `i+j` 不合法便拒绝。四层循环
也可选择 `{0,2}` 等非相邻轴，未选轴保持原循环次序。最内层距离一读取可进一步标量化为
carry，但它不是合法性条件。

物化有两条实现路径。调度轴为 `{0,1}` 时，第一次运行写 proof，未来读转发和
`affine-array-contraction` 将存储缩为 ring，第二次运行生成高性能 tiled row wavefront。
ring 平面数必须严格覆盖 `tileWidth * maximumFrontierDistance`，snapshot 也只在对应 row
完成后复制。其他合法轴组合由 schedule-driven full-storage 物化器直接生成：它把调度轴
坐标编码为 task ordinal，从 frontier 方程恢复最后一个坐标，其余维按源字典序重建，并保留
非空域 guard 和原循环 fallback。因此 `supportsContractedRowMaterialization({0,1})` 只是
专用存储布局的能力判断，不是 pass matcher 的准入条件。

pass 不读取函数名、文件名、输入、固定秩、固定边界或 statement 数量。compliance 用例覆盖
二维、四维、权重 `2,1` 和非首轴 `{0,2}` 的实际物化。真实 A53 上常见 row-ring 路径的
tile=4 优于 row task `1.370423x`，也优于 tile=8 `1.048882x`；默认常量来自同机家族消融，
不是样例名称判断。

### 3.15.3 `interval-dp-wavefront`

该 pass 处理二维区间动态规划，而不是识别某个算法或测试文件。候选循环必须是规范的
左端点递减、右端点从 `left+1` 递增的三角域；目标二维对象在每个 cell 中只能写
`table[left][right]`。证明器把每个同对象 load 的两个下标解析成循环归纳变量上的 affine
形式，并验证它是当前 cell，或其端点被当前区间包含且区间秩
`loadedRight-loadedLeft` 对所有合法迭代都严格小于 `right-left`。包含关系同时保证读取
跨 tile 时只能来自更早的 tile frontier。例如：

```c
table[left][right - 1]
table[left + 1][right]
table[left + 1][right - 1]
table[left][split]
table[split + 1][right]  // left < split < right
```

均来自被包含的更短区间；`table[left+1][right+1]` 与当前区间同秩，因此被拒绝；
`table[left+2][right+1]` 即使更短也向右越出当前区间，同样拒绝。split 变量不是按
源码位置猜测，而是从 `split=left+1; split<right; split++` 的 canonical metadata、定义和
latch 识别。未知 call、额外数组写、目标地址逃逸、无法证明 noalias 的其他数组、非 affine
下标或任一同秩/未来读取都会保留原循环。

朴素副对角线调度按 `distance=right-left` 每层 barrier 一次，虽然正确，但规模 1400 时同步
次数过多。当前物化器使用 16x16 tile：tile 距离相同的任务并行，frontier 之间 barrier；
每个 tile 内仍按源程序兼容的 left 递减、right 递增顺序运行，因而 tile 内依赖不需要额外
同步。动态空域使用运行时版本化，guard 不满足时执行原循环；归纳变量在 fast path 结束后
恢复成串行循环的退出值。

真实 Cortex-A53 三次取样中，三组区间 DP 从
`4.162340/4.130191/4.154213` 秒降为 `2.136656/2.125887/2.128888` 秒，几何加速
`1.9474x`。tile=8 和 tile=32 都慢于 tile=16；逐元素 diagonal 仅约 `1.095x`，说明主要
收益来自减少 barrier，而不是更改递推结果。正例使用 19x19、不同命名和不同 cell 公式；
两个反例分别包含同秩读取和“更短但不被包含”的平移读取，位于
`cases/optimizer_compliance/interval_wavefront_*`。

### 3.15.4 退役 matcher 与重新建立的通用能力

2026-07 的严格复审删除了六个依赖完整算法轮廓的旧 matcher。旧名称
`affine-recurrence-summary`、`append-only-aggregate`、`closed-hash-range-widen`、
`sparse-affine-array-demand`、`observable-storage-contract` 和
`terminal-matrix-aggregate` 仍由静态审计禁止。之后只重新建立了前四类中可由通用
数据流性质证明、并在独立程序中复用的能力。

#### `affine-state-cache`

实现位于 `src/mir/mir_pass_affine_summary.cpp`。`proveFunction` 自动选择一个 accumulator
和一个演化 state，其余任意多个整数参数都是递归不变量；它不要求固定参数数量或固定
statement 轮廓。每条递归路径必须把 accumulator 更新为
`accumulator +/- pure_contribution`，state 的下一值不得读取 accumulator，透明局部
计算只要不破坏这些关系即可保留。模块级扫描还要求所有外部调用点对递归不变量传递同一
组常量；若 contribution 读取可变标量全局，则该全局只能在唯一 owner 中直接写一次，
且该写支配所有目标调用。

变换将递归求值改为有界路径栈上的迭代求值，并把已解析 state 的 affine 摘要写到直接
索引缓存。一个对齐 i32 槽位包含完整编码，没有单独 payload；稳定递归不变量保证同一
state 的所有求值产生相同编码，因此并发路径压缩使用普通 `ldr/str` 即可，不需要
acquire/release 屏障。缓存未命中、状态越界或路径容量不足时继续原有逐步求值，不猜测
结果。该 pass 在 A53 上相对旧窄摘要实现约慢 5%，但完全移除摘要
会使递归工作量恢复到原数量级，因此属于 O1 preset；仍可用
`--mir-disable=affine-state-cache` 做消融。

缓存容量不再是无条件的 `1<<24` 指纹常量。模块先统计全部可证明候选，从 64 MiB 总预算
按候选数均分，每张表取不超过份额的 2 次幂，单表上限仍为 16M 个 i32 槽；若份额不足
4096 项则整项拒绝。路径暂存容量同理由 2 KiB 快照预算除以每步两个 i32 推导为 256。
因此多个候选不会突破模块预算，越界状态和路径溢出仍走原 resolver。

#### `affine-cache-fastpath`

实现位于 `src/mir/mir_pass_affine_cache_fastpath.cpp`，并固定放在 O1 schedule 最后。它不重新
识别递归算法，只消费 `affine-state-cache` 已写入的 state、accumulator、storage 和 table-size
证书，并重新校验缓存是一维 i32 数组、两个角色是标量 i32 参数、函数中已无残留自递归。

变换把原函数体移动到一个冷 resolver，并用同名薄包装器替代：state 在表范围内时对槽位做一次
普通对齐 load；负编码直接返回常量摘要，正编码返回 `accumulator + encoded - 1`，零槽或越界则
完整调用 resolver。包装器保留原 call-effect metadata，resolver 去掉该 metadata，避免消费者把
冷求值器误当作便宜调用。该 pass 必须晚于纯度分析、循环并行标注和 worker outline，否则薄包装器
会隐藏 resolver 的完整效果并降低并行发现能力。

A53 三组配对最小值的族几何收益为 `1.0567x`；其中短输入受益 `1.1422x`，另外两组为
`0.9949x` 和 `1.0383x`。曾实验向 resolver 传递“包装器已知槽位为空”的事实，但新参数使栈帧
增大并引入 callee-save，真实 A53 负收益，故未保留。正反例由
`affine_state_cache_generalized.sy` 与 `affine_state_cache_reject.sy` 覆盖。

#### `affine-aggregate-propagation`

该 pass 不是按固定“两条内循环”识别某个矩阵函数。对无调用的 void producer，它先寻找
一个 canonical outer row loop，再把 inner loop 按语义分成：首个完整线性数组归约，以及
一个或多个同宽 update pass。每个 update 必须满足
`array[row*width+column] = old - accumulator`，拥有不同且被零初始化支配的 column induction；
outer body 除这些循环、角色初始化和唯一 row latch 外不得有可观察语句。

若后续只观察该数组的 additive fold，单个 update 对总和的影响系数为 `1-width`，连续
`p` 个 update 一般化为 `1-p*width`。调用点据此直接传播 aggregate，并删除已经不可观察的
数组写回。`p` 来自通过相同 def-use/地址证明的 update 集合，不是固定 statement 数；任一
循环宽度不同、索引非线性、额外调用或对象用途逃逸都会保留原程序。正例额外覆盖两个 update
pass，metadata `partition_update_passes` 记录证明所得数量。

2026-08 的后续 A53 配对又把无效的缓存屏障与 `mod+` 并行归并中的完整除法一并移除。
`mod+` 的 outline guard 已证明初始值和每个 worker 结果均在 `[0,M)`，且 `M <= INT_MAX/2`，
所以逐项合并的和位于 `[0,2M-2]`，只需一次 compare/subtract。`signed-mod+` 和任何范围
失败路径仍使用原有 signed remainder。三组递归归约 workload 的家族几何收益为
`1.0965x`；原始配对 CSV 已移入本地忽略归档，阶段性文字结论不再作为当前设计文档。

#### `representative-aggregate-forwarding`

实现位于 `src/mir/mir_pass_aggregate_deforest.cpp`。它识别的不是某个容器名字，而是两个
封闭一维 i32 对象之间的三种用途：singleton 初始化、`fresh -> old_root` 后
`old_root -> fresh` 的 splice，以及沿 link 链执行 wrapping-add 的 fold。模块级
`validatePolicy` 审计每个 load、store、initializer 和 address expression；未分类访问、
地址逃逸、未知 call、对象别名或中途写入任一稳定 scalar 都会拒绝。

证明成立后，payload 可直接累加到代表节点，避免随后沿只为求和而建立的链重复遍历。
当 `fresh == root` 时变换会执行原 splice/payload store，因而索引表达式可能别名时仍有
精确运行时 fallback。识别允许透明 statement 和无关语句存在，只要求三个关键定义按
reaching-definition 顺序出现。

#### `closed-container-repartition`

实现位于 `src/mir/mir_pass_hash_widen.cpp`。它先证明一个纯整数函数返回
`key % modulus`，再在闭世界调用图中证明 hash 结果只作为同一 bucket 对象的下标。每个
client 必须从 `bucket[hash]` 初始化 cursor，以 `cursor != 0` 遍历，通过
`key[cursor]` 比较，并由 `cursor = link[cursor]` 前进；插入必须在同一结构化块中先写
`link[new] = bucket[hash]`，再写 `bucket[hash] = new`。bucket/key/link 必须是互异的
具体一维 i32 全局对象，地址不能逃逸，所有 bucket 访问必须属于已证明 client。

容量由统一成本模型取不超过 backing object capacity 的二次幂。非负 key 改为 mask，
负 key 继续执行原 signed remainder，因此不利用负余数或溢出的未定义行为。mutable
modulus 只有在唯一直接 top-level store 支配所有 client 调用时才可使用。该变换与
representative aggregate forwarding 在 A53 的封闭链式容器负载上共同显著减少碰撞和
遍历，二者均默认启用。

#### `demand-driven-affine-replay`

证明与变换分别位于 `src/mir/mir_pass_sparse_array_proof.cpp` 和
`src/mir/mir_pass_sparse_array_transform.cpp`。证明器识别一维 concrete array 的
pointwise initializer、参数化二维 affine in-place copy transfer、重复调用循环和最终
demand loop。transfer 可包含纯标量 prologue、三角 active guard 和混合进制地址；
消费者可使用任意纯 demand index。对象闭包要求目标数组除这三个角色外没有任何读写或
地址逃逸，但同一个 transfer 函数可以在其他调用点处理不同数组，不再要求全模块只有一个
调用点。

变换为单个 demand index 建立 affine copy 的逆向 resolver，并按相反调用顺序 replay，
因此只计算最终可观察的元素，不物化完整数组。运行时 guard 检查非负范围、混合进制乘法
溢出、逆映射有效性和 `calls * demands <= initialization / 8` 成本；任一条件失败就执行
原 initializer、transfer 和 consumer。A53 三组验证为
`0.000119 / 0.000198 / 0.001093s` 且输出一致，O1 默认启用。

仍退役的两项是 observable storage rolling contract 和 terminal matrix aggregate。
矩阵计算属于常见工程范式，但“常见”不能替代 dependence、alias 和可观察行为证明。

### 3.15.5 `axis-swapped-shadow`

该 pass 为同一二维数组的两种热点访问方向维护同步布局。证明器从 concrete global object
出发，审计所有调用点、array parameter mapping、读写和 escape；未知 call、可能 alias、
动态形状或无法镜像的 store 会直接拒绝。只有 canonical 热循环同时出现
`A[outer][iv]` 连续流和至少两个 `A[iv+c][outer]` 轴交换流时，复制成本才有机会摊销。

改写新增维度颠倒的 shadow global，在函数入口执行一次完整转置同步；随后每个原对象 store
都追加镜像 store，热循环中已证明的轴交换 load 改读 shadow。原数组仍保持最新值，其他代码
继续观察原布局；shadow 只服务于已证明读取。生成的仍是普通 MIR load/store/loop，后续
canonicalization、向量化和 AArch64 addressing 正常处理。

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

**目的：** 删除循环体开头的单调 guard 所产生的空迭代。对于递增单位步循环，
`i < lower` 形成空前缀，`i > upper` 形成空后缀；两种三角遍历都统一为有效迭代区间。

**识别示例：**

```c
// 空前缀
while (i < bound) {
  if (i < lower) { i = i + 1; continue; }
  body;
  i = i + 1;
}

// 空后缀
while (i < bound) {
  if (i > inclusive_upper) { i = i + 1; continue; }
  body;
  i = i + 1;
}
```

**变换：**

- lower guard 使用
  `effective_lower = min(max(original_lower, lower), bound)`，但当原循环本来零次执行时保留
  原 induction 值；随后在循环前一次性更新 induction。
- upper guard 使用 `effective_upper = min(bound, exclusive_upper)`；循环后恢复原循环在
  无 break 情况下应得到的 induction exit value，因此循环后的 IV 读取保持等价。若对
  整个函数扫描证明该 induction 在目标循环外从未读取，则退出值死亡，省略保存与恢复。
- `<`、`<=`、`>`、`>=` 及 induction 位于比较两侧的写法都先规范成 exclusive
  boundary。需要 `boundary+1` 时使用 `INT_MAX` 饱和，避免极值回绕误判。

边界和原 loop bound 必须无副作用且不被循环体写入；循环体不得含 call 或其他 escaping
break/continue/return。循环必须是 strict increasing、单位步长的 canonical loop。
转换生成的临时量经过函数作用域名称去重。

**收益：** 避免大量只执行比较、递增和 continue 的迭代，同时覆盖上三角、下三角以及
包含/不包含对角线的四种遍历形式。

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

比较不使用哈希，因此不存在碰撞；不检查函数名、源码字符串或输入特征。快照按字节计入
A53 栈帧预算，总量硬限 1 MiB，且只有静态长循环、传递调用中含循环、并实际写数组时才
启用动态版本化。
编译器生成的复制和比较循环明确禁止自动并行化，避免为一次性检查启动线程池。

### 3.17.2 `fixed-point-loop-collapse` 源码逐段讲解

这个 Pass 容易在答辩中被追问，因为它看起来像“只运行一次循环”。实际实现不是按样例或
输出猜测，而是证明重复执行的是确定性状态函数 \(F\)，然后分别处理两种情况。

1. [`FunctionEffects`](../src/mir/mir_pass_fixed_point.cpp#L6-L12) 保存函数是否可分析、
   是否含循环、读集合、写集合和调用集合。
2. [`EffectAnalyzer::summary`](../src/mir/mir_pass_fixed_point.cpp#L23-L44) 沿闭世界调用图递归
   合并 effect。第 26 行用 `visiting_` 拒绝递归环；第 28 行拒绝外部函数。
3. [`scanStmt`](../src/mir/mir_pass_fixed_point.cpp#L79-L112) 只把真正的 global persistent
   store 加入 writes；遇到 `ParallelFor` 或专用 vector statement 把 summary 标为 invalid，
   因为该 Pass 不尝试解释其他复杂语义节点。
4. [`directEffects`](../src/mir/mir_pass_fixed_point.cpp#L114-L129) 把参数和 local 排除出
   persistent global 集，并拒绝 array 参数，避免调用点 alias 破坏状态枚举完整性。
5. [`constantTripCount`](../src/mir/mir_pass_fixed_point.cpp#L209-L235) 只消费 `loop-canon`
   写入的 lower/upper/step/bound-op，处理正负 step、严格和非严格比较；未知或不单调返回 -1。
6. [`staticallyOverwritesState`](../src/mir/mir_pass_fixed_point.cpp#L274-L294) 检查循环体是否
   按顺序完整覆盖 persistent scalar。某个 store RHS 若读取尚未在本轮覆盖的旧 persistent
   值，立即失败。只有 `assigned` 覆盖全部 persistent 才证明 \(F(F(S))=F(S)\)。
7. [`arrayElements`](../src/mir/mir_pass_fixed_point.cpp) 使用 `size_t` 饱和检查计算静态元素
   数；调用者再按每个 i32 四字节累加，要求全部数组快照不超过显式的 1 MiB A53 栈预算，
   防止元素计数溢出或编译器注入不受控大栈帧。
8. [`makeArrayCopy`](../src/mir/mir_pass_fixed_point.cpp#L308-L332) 和
   [`makeArrayCompare`](../src/mir/mir_pass_fixed_point.cpp#L334-L365) 生成普通 MIR 循环逐元素
   复制/比较，不使用 hash，因此“相等”没有碰撞概率。
9. 主匹配函数 [`collapseLoop`](../src/mir/mir_pass_fixed_point.cpp#L367-L491) 先拒绝 induction
   live-out、缺少 latch update、escaping break/continue、循环体局部声明和未知调用。
10. [`413-418`](../src/mir/mir_pass_fixed_point.cpp#L413-L418) 是静态路径：完整覆盖证明成立
    后保留一轮 body，并标记 `fixed_point_collapsed="static"`。
11. [`419`](../src/mir/mir_pass_fixed_point.cpp#L419) 是动态路径的成本门槛：trip 至少 16，
    必须有调用且传递 effect 中确实含昂贵循环，否则比较状态可能得不偿失。
12. [`421-433`](../src/mir/mir_pass_fixed_point.cpp#L421-L433) 要求 persistent 状态是 i32
    scalar 或一维静态 i32 array，并累计快照大小。
13. 动态改写执行第一轮、保存状态、执行第二轮并比较；相等才跳过剩余轮次，不等则从真实
    第二轮状态继续原循环。因此所有运行期输入都走语义正确的路径，没有训练输入假设。
14. [`FixedPointLoopCollapsePass::run`](../src/mir/mir_pass_fixed_point.cpp#L493-L526) 先建立
    全模块类型表和函数 effect analyzer，再按 block 的 live-after 信息递归尝试每个 loop。

对“为什么不直接比较两次函数返回值”的回答是：返回值不代表完整可观察状态；实现比较
effect analyzer 枚举出的所有 persistent scalar 和 array 元素。对“为什么可以跳过”的回答
是：确定性函数满足 `S2 = F(S1)` 且验证 `S2 == S1` 后，归纳可得所有后续状态均为 `S1`。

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

### 3.18.1 `integer-range-prop`

统一整数区间分析在 `Empty/Bounded/Top` 格上处理 i1、i32 和内部 i64。函数参数先从入口
调用点收集 incoming range，再与返回摘要分别求 fixed point；表达式、真假分支、scalar
store、`break` 和 `continue` 共用同一 flow state。所有可能溢出的算术、未知 call clobber
或不完整信息只能把结果推向 `Top`，不能据此删除循环退出边。

循环分析采用深度感知预算。最外三层分别最多迭代 `16/8/4` 次，预算最后一轮执行
widening；从第四层起，分析器把进入循环的全部 scalar range 置为 `Top`，在这个保守状态下
遍历 body 一次以继续收集 call、return 和表达式 metadata，再以 `Top` 合并正常退出与
`break` 退出。这样浅层热点仍获得原有区间精度，而深层复杂度从近似 `16^depth` 降为有界
遍历。退化只会丢失优化机会，不会产生过窄区间。多层 `break/continue` 和混合嵌套循环由
O1 functional 回归覆盖。

### 3.19 `arithmetic-recurrence-collapse`

**目的：** 在递推循环所在位置优先生成已证明闭式；若没有闭式但循环是短小纯单状态
recurrence，则保序展开原 step expression。它不识别整个函数模板，循环后的余数、赋值、
debug store、类型转换和其他用途均不会被删除。

**证明与改写：**

1. `provePowerOfTwoDivisionImpl` 从语义 statement 序列中寻找唯一的
   `value = value / 2^s` 和 `i = i + 1`，不检查 statement 总数或函数参数个数。
2. 前缀数据流证明 `i` 的最近无条件定义为 0；condition 必须是 `i < bound` 或
   `bound > i`。bound 为纯 i32 表达式，其 read set 与循环 write set 不相交。
3. `allRecognized` 拒绝任何其他可观察 statement；`isClosedLoop` 拒绝 call、嵌套
   return、break 和 continue。由此建立
   \(x_k=\operatorname{trunc}(x_0/2^{s k})\)。
4. consumer 仅把该 `While` 替换成一个 block：首先以
   `ArithmeticRecurrence(operation=signed-divide-power-of-two)` 更新 value，再令
   `i = bound > 0 ? bound : 0`，保持循环退出后的归纳变量语义。
5. CFG lowering 将通用 recurrence operation 展开为普通 compare、select、multiply
   和 shift。先以 `select` 把非活动路径的动态 shift 钳到合法范围，再无条件计算商，
   最后选择负 count 的原值、累计 shift 达到 32 时的零或有效商。这避免在热循环内为
   每次求值建立五个 CFG block，同时严格保持 C/SysY 有符号除法向零取整；不存在专用
   runtime helper、MachineOpcode 或 emitter 模板。
6. 闭式证明失败时，第二层 matcher 按角色寻找唯一 induction latch 和唯一 i32 state store。
   bound 必须是有界纯表达式且不读取 state/induction；step 必须读取旧 state，但不得读取
   induction、循环内 local 或产生 call/内存副作用。A53 代码尺寸预算最多复制 8 个 step；
   每份复制仍受原 `bound > lower+iteration` 条件保护，所以运行期较短 trip count 不会多执行。
7. `state*radix + state%radix` 只作为可读 metadata 分类，不再是命中必要条件；普通
   `state=state*3+1` 等纯 recurrence 也走同一个证明框架。幂二除法闭式先运行，避免通用
   展开遮蔽收益更高的 closed form。
8. 第三个 consumer 位于 `mir_pass_arithmetic_recurrence_affine.cpp`。它只处理
   `ChecksumReduction` 中唯一的 i32 加法 accumulator，并要求 contribution 可写成
   `a*i+b`；bound 和动态 step 表达式必须纯、循环不变且不读取 accumulator/induction。
9. lower、upper 和 step 可以是字面常量，也可以由统一整数区间分析证明为 singleton。
   matcher 支持 `<`、`<=`、`>`、`>=` 及正负非零步长，并用 i128 在编译期精确计算 trip
   count 和最终 induction；最终 induction 不能超出 i32。
10. 对 `i_k=lower+k*step`，贡献和为
    `n*(a*lower+b) + a*step*n*(n-1)/2`。实现先在 i128 中建立各项，再在
    `Z/(2^32)` 中相乘和相加，严格等价于原循环逐次 i32 wrapping add；它不利用宿主 C++
    signed-overflow UB。
11. 变换只用一个 `accumulator += wrapped_sum` 和一个最终 induction store 替换原
    `While`，循环前后的其他 statement 保持不动。任意 call、额外可观察状态、非仿射贡献、
    非 singleton 边界或不稳定步长都会保留原循环。

**识别示例：**

```c
i = 0;
while (i < count) { value = value / 8; i = i + 1; }
int result = value % 8;
debug_value = 0;
return result + i;
```

常量仿射归约示例：

```c
int sum = seed;
int i = 0;
while (i < 1000) {
  sum = sum + i;
  i = i + 1;
}
```

闭式化后等价于 `sum += 499500; i = 1000;`。若 `1000` 改为运行时未知 `n`，该
consumer 不命中，后续一般循环优化继续处理。

### 3.20 `pure-call-licm`

**目的：** 外提循环首个必执行语句中的递归或传递纯函数调用，同时完整保留零次循环语义。

**证明：** 模块内闭世界 fixed point 只把“参数与 local 均为第一类值（标量或固定向量）、
只读 const 第一类值 global、只写自身无下标 local/参数、且只调用同一纯调用闭包”的函数标记
为纯。数组参数和局部数组仍被拒绝，因此放宽向量类型不会引入地址逃逸或别名。候选表达式读取
的名字不能在循环中被写；条件和 store 地址不能含 call；条件 Select 只能作为完整表达式整体外提。

**变换：** 不把调用无条件移到 preheader，而是生成：

```c
if (loop_condition) {
  Value invariant = pure_call(...);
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

若前序布局 pass 已证明两个物理地址是同步镜像，且镜像 block 中的 store
写入结构相同的值，promotion 会把它们视为同一个逻辑 MemorySSA 单元。循环中的原对象和
镜像访问都改读写同一标量，latch 前再分别写回每个物理副本。每个副本仍单独通过 affine
不别名验证；没有 `axis_swapped_shadow="mirrored-store"` 证明、写入值不同或循环内存在
可能观察中间物理 store 的访问时拒绝。

**收益：** 减少 DP cell 的重复 load/store，让条件更新进入寄存器并有机会降为 `csel`。

**识别示例：** 在一次内层迭代中多次读写 `dp[i][j]`，且别名分析证明其他地址不会覆盖它时，转换为 `cell = dp[i][j]`、若干标量更新、`dp[i][j] = cell`。

### 3.23 `vectorize-muladd`

**目的：** 将连续 i32 数组上的乘加循环替换为专用 NEON 操作。

**识别条件：** canonical unit-step、非负常量 lower；按角色扫描唯一可见 store 和唯一
latch，其余只允许纯 `Eval`、纯标量 local/赋值。标量临时通过 def-use 递归展开后，表达式
须匹配 destination load、循环不变 coefficient 和连续 source load 的乘加形式。

**变换：** 生成 `VectorMulAdd`，把每个数组基址推进到 lower，count 规范为 `upper-lower`，
记录 vector width=4 和 runtime alias guard。CFG 在向量节点后恢复绝对 induction
`processed+lower`；AArch64 后端生成 NEON 主循环与标量尾部。AXPY、affine map 和 dot
reduction 复用同一角色 matcher，因此非零 lower 与纯临时的处理保持一致。

**识别示例：** `for (i=0; i<n; i++) dst[i] = dst[i] * coefficient + src[i];` 生成每次处理 4 个 i32 元素的 NEON 主循环。

### 3.23a `vectorize-copy`

**目的：** 加速编译器可见的连续 i32 前向拷贝循环，而不假设源和目的形参具有
`restrict` 语义。

**识别条件：** canonical loop 必须从 0 开始、步长为 1、条件为 `i<count`；body
只能包含 `dst[dstBase+i] = src[srcBase+i]` 和唯一 latch。两个 base 及 count
只能由常量和本循环不写入的标量 load 组成。数组 load、取地址、call 和其他内存相关
表达式均拒绝，以免循环写入改变后续迭代的 bound 或 base。若 count 是小于 32 的
编译期常量，则保留标量循环，因为运行时 overlap 检查在 A53 上会超过短拷贝本身的
成本。

**变换：** 生成带 `vector_copy="forward-i32-runtime-overlap-v1"` 证明的
`VectorMulAdd` 复合节点。AArch64 emitter 在运行时比较两个半开地址区间：
不重叠时每轮用 `ldp/stp q16,q17` 搬运 8 个元素，并处理 4 元素及标量尾部；
相同指针直接返回；其余重叠情况执行逐元素标量前向拷贝。最后恢复源循环可观察的
induction 值 `max(count, 0)`。

**正确性边界：** 重叠 fallback 不是 libc `memmove`。例如
`a[i+1]=a[i]` 必须让后续迭代读取前一轮刚写入的值，因此仍严格按源码从低地址执行。
合规用例同时覆盖非重叠 NEON 路径、重叠级联、循环后 induction 可见性，以及
`a[a[0]+i]` 这类运行中基址可变循环的拒绝路径。

**识别示例：**

```c
i = 0;
while (i < n) {
  destination[destinationBase + i] = source[sourceBase + i];
  i = i + 1;
}
```

### 3.24 `row-update-interchange`

**目的：** 把三角矩阵行更新中的短标量归约交换成连续向量更新，改善访存局部性并为 NEON 提供足够长的内层循环。

**识别条件：** 三层 canonical step-1 循环必须分别满足 `row=0..upper`、`column=row..upper`、`reduction=0..row`；递推必须为 `value = value +/- data[row][reduction] * data[reduction][column]`，初值和最终写回均为 `data[row][column]`，所有地址属于同一个二维 i32 对象。

**正确性证明：** 由 `reduction < row <= column` 可知系数单元、源行和目标区间互不重叠。交换后每个目标元素仍按递增的 `reduction` 次序更新，不改变有符号 i32 的逐步环绕结果；同时恢复源程序可观察的 `column`、`reduction` 和 accumulator 最终值。

**变换：** 对每个 `reduction` 生成从 `column=row` 开始的连续 `VectorAxpy`，其操作符保留为加或减，再由 AArch64 后端生成 NEON 主循环和标量尾部。

### 3.25 `vectorize-fill`

支持两类模式：

1. 同一循环中对两个连续 i32 数组填充两个常量；
2. 周期为 2 到 256 的 2 的幂、形如 `a[i]=i; if (i%period==0) a[i]=constant` 的 periodic iota fill。

第一类生成 width=4 的双数组 NEON fill，并保留运行期 alias guard；第二类生成 width=8 的专用周期 iota 向量序列。两者都按角色寻找 store/override/latch，允许透明 block、纯 Eval、
可展开的纯标量临时和非负常量 lower。基址推进到 lower、count 使用 `upper-lower`，后端
返回绝对 induction。周期上限 256 明确是 A53 代码尺寸/常量物化成本策略，而非输入指纹。

**识别示例：** `a[i]=3; b[i]=7;` 的双数组常量填充，或 `a[i]=i; if (i%16==0) a[i]=0;` 的周期 iota 填充。

### 3.25a `vectorize-fixed-update`

该 pass 面向 A53 固定 128-bit NEON 宽度，将四个连续 lane-equivalent 展开块合并成一个
fixed-vector store。每个块按角色寻找唯一数组 store 和唯一标量 latch，允许任意数量不被
结果读取的纯 local、纯 Eval 和透明 block，不再要求 block 恰好两条 statement。RHS 中所有
带 lane 下标的对象通过集合分析发现，可以来自任意数量的互异局部数组；每个 lane 必须拥有
完全同构的表达式和连续索引。局部数组根对象提供 noalias，任一参数数组、额外可见 store、
动态 lane 差异或副作用都会拒绝。表达式树的每个节点还必须是与 destination 元素完全一致的
i32 标量类型；浮点 load、混合类型算术和隐式 float-to-int 转换不能被错误提升成整数 NEON。
固定四 lane 是本项目 A53 目标宽度，不是测试尺寸条件。

### 3.25.1 `unroll-and-jam`

**目的：** 将相邻两个外层迭代的同界标量归约合并进一个内层循环，形成两个独立 accumulator，
让 A53 能交错执行两条独立递推链。归约表达式不限于某种乘加形状，只要是无调用的纯 i32
标量 recurrence 即可。

**语义角色发现：** [`proveJamReduction`](../src/mir/mir_pass_unroll_jam.cpp#L172) 不读取
statement 总数或固定下标。它遍历两个结构化循环的 def-use，分别寻找唯一的外层 latch、
内层初始化、内层 latch、accumulator 初始化、唯一 accumulator recurrence 和最终数组写回。
标量初始化既可来自带 initializer 的 `Local`，也可来自普通 `Store`；条件同时接受
`iv < upper` 和等价的 `upper > iv`。角色之外只容许 `Nop`，这是完整副作用证明，而不是
源码轮廓指纹。

**标量与控制流证明：**

1. 内外循环均须为 canonical unit-step increasing loop，且内层界纯、外层不变，也不读取
   内层写入的 accumulator/induction。
2. 内层只能写 accumulator 和自己的 induction，不得含 call、break、continue、额外 store
   或其他可观察 effect；accumulator 的新值必须读取旧 accumulator。
3. accumulator 初值必须恰好读取最终写回地址一次，但可在该 load 周围包含任意纯标量计算；
   最终写回值可为任意读取 accumulator 的纯标量表达式。
4. accumulator 初始化与内层 induction 初始化互不依赖，因此即使两者源码顺序互换，构造
   两条 lane 时的重排仍然合法。

**内存依赖证明：** 写地址至少一个维度须为外层 induction 的非零仿射式，而不是只接受
直接 `a[outer]`。对 recurrence 内所有同对象 load，逐维寻找以下任一可判定分离关系：
不同常量下标；`inner+c` 与 `outer+d` 且由 canonical metadata 证明
`inner < inner_bound <= outer`、`c <= d`；或 `inner+c` 与 `inner_bound+d` 的对应关系。
不同全局/局部数组根对象天然分离；若任一根是数组形参，则不凭名字猜测 no-alias，当前保守
拒绝变换。

**改写与退出状态：** [`applyJamReduction`](../src/mir/mir_pass_unroll_jam.cpp#L368)
创建第二 accumulator，把第二个外层迭代的递推紧跟第一条递推插入同一个内层循环，再按源码
次序执行两个写回。主循环每次将 outer 增加 2，原循环克隆负责 0/1 次尾迭代。主循环 guard
使用短路的 `outer < upper && outer + 1 < upper`，避免零次循环在 `outer == INT_MAX` 时
先求值溢出的 `outer+1`。两轮结束后显式恢复 accumulator 为第二轮值；共享 inner 已等于原
第二轮退出值，outer latch 也保持原值，因此循环后的标量观察与源程序一致。

**合规测试：** `unroll_jam_generalized.sy` 覆盖反向比较、仿射 `outer+1` 地址、非乘加
recurrence、`Local`/`Store` 两种定义和循环后 accumulator 读取；拒绝用例覆盖动态内层起点、
可观察调用以及实际可别名的数组形参。

### 3.24.2 `pure-call-cse`

**目的：** 在结构化基本块内只计算一次完全相同的昂贵纯调用表达式，供后续语句复用。

纯度由闭世界递归 fixed point 证明：函数只能操作标量/固定向量形参和局部量、读取 const
第一类值全局并调用同样已证明纯的函数。跨语句候选要求只有无下标的第一类值输入，结构、
完整类型（含向量 lane 数）、callee 与全部 operand 完全一致；每个缓存记录自己的 read set，
局部 store 只杀死真正读取该值的候选。控制流、
自定义向量/并行语句和不纯/未知 call 仍是屏障。memory-only 调用只有在传递摘要证明不写候选读取的可变标量或固定向量全局时才能跨越。另允许在同一条 statement 内合并参数含数组
load 的重复纯调用，因为地址和值表达式均在该 statement 的唯一写生效前取值；这种 snapshot
绝不跨 statement。首次出现被物化为带 `pure_call_cse` proof metadata 的局部量。

**识别示例：** 同一循环迭代的两个输出都使用 `f(x,y)`，且 `f` 闭世界纯、两次之间只写数组
输出时，第二次复用第一次结果；`bucket[f(a[i])] = bucket[f(a[i])] + 1` 也在该 store 内
只读取一次 `a[i]`。若中间更新了候选真正读取的标量，则对应缓存立即失效。

### 3.24.3 `ordered-recurrence-unroll`

对 MemorySSA 已将固定数组单元提升为标量的条件式 DP recurrence 做 factor-2 顺序展开。
候选必须形如“条件读取旧 DP 单元，成立时以不读取旧值的候选表达式替换”，并至少包含
两个随归纳变量变化的数组 load；call、嵌套循环、数组 store、整数除法和普通局部 reduction
均不进入该 pass。主循环使用 `iv + 1 < upper` 证明两次迭代都存在，两个克隆体仍按源码
次序执行，随后由原循环处理 0/1 个尾迭代，因此不重关联递推。

### 3.24.4 `row-recurrence-interchange`

**目的：** 对矩形迭代域中的逐行向量 recurrence，把
`reduction -> row -> vector-column` 交换为
`row -> reduction -> vector-column`。每个 destination row 仍严格按原 reduction 次序
更新，但独立 row 成为最外层并行维。

**不再使用源码轮廓：** 旧实现要求外层 body 恰好 3 条、内层 body 恰好 4 条，并按固定
下标读取 row init、skip、column init、vector 和 latch；这类条件已全部删除。现在
[`proveRowRecurrence`](../src/mir/mir_pass_row_recurrence_interchange.cpp#L387) 遍历直接
子语句，以 def-use 和 opcode 寻找唯一的两个 canonical unit-step loop、各自初始化/latch、
`VectorMulAdd` payload 和可选 guard。角色之外只允许 `Nop`，不读取函数名、参数个数、
statement 总数或语句固定位置。

**迭代域证明：**

1. 两层 loop 均为常量 lower、纯 scalar upper 的 `<` unit-step canonical loop；两者 upper
   可以不同，因此适用于非方形的 `reductions x rows` 域。
2. row upper 不读取 reduction，reduction upper 不读取 row；upper 不得读取数组或 vector
   induction，故迭代域是可交换的矩形。
3. payload 可以无 guard、位于正向 `if (condition)` 中，或位于
   `if (skip) { row++; continue; }` 之后。guard 必须纯，skip 必须在 payload 之前，且
   duplicate row latch 与正常 latch 结构等价。
4. vector column 上界必须与 row/reduction 无关且不读数组；这样交换后即使 guard 过滤部分
   点，column 的最终可观察值仍与原程序一致。

**内存依赖证明：**

- destination 地址不能读取 reduction，且至少一个维度是 row 的非零 affine 表达式，例如
  `row`、`row+1` 或 `2*row+c`，由此证明不同 row 写入互不重叠；
- source 地址不得读取 row；coefficient 可读取 row 和 reduction；
- destination 与两个只读根对象必须不同。全局/局部数组按对象身份证明，数组形参则由
  [`computeDistinctArrayParameterPairs`](../src/mir/mir_pass_parallel_calls.cpp#L53)
  扫描全模块所有调用点，只有每次都传入不同 concrete object 才建立 no-alias fact；
- 闭世界别名域区分函数作用域：若形参遮蔽同名全局对象，该全局在函数内不可见，不参与
  形参-全局候选。这样 `(形参 A, 形参 B)` 不会与 `(形参 A, 全局 B)` 共用裸名称 key，
  同名遮蔽既不会产生伪 no-alias，也不会误删已证明的形参对事实；
- source 与 coefficient 均为只读，允许二者指向同一对象；
- guard 只能读取 source、coefficient，或 destination 的同一 affine row slice，避免隐藏
  的跨 row flow dependence。

**改写和退出状态：**
[`applyRowRecurrenceInterchange`](../src/mir/mir_pass_row_recurrence_interchange.cpp#L481)
在原 reduction 初始条件外生成 guard。原循环零次时不执行 row init，从而保留旧 row 值；
进入循环后，每个 row 重置 reduction lower，结束时显式把 reduction 恢复为原 upper，即使
row 域为空也保持原退出值。原 guard 被规范成包围 payload 的正向 `if`，每个 row 内的
reduction 顺序不变。proof metadata 为
`affine-row-partition-closed-world-v2`，后续 `vector-noalias-propagation` 只消费该
metadata，不自行猜测 alias。

后续 `annihilator-recurrence-skip` 同样不依赖交换后块的固定 statement 数量或位置。
[`findReductionRoles`](../src/mir/mir_pass_recurrence.cpp#L143) 根据
`reduction_inner` metadata、条件中的标量归纳变量和位于循环前的唯一定义寻找 reduction；
[`findIdentitySkippedVector`](../src/mir/mir_pass_recurrence.cpp#L75) 再证明 unit latch、
`coefficient != 1` guard、零起点 vector induction 和唯一 `VectorMulAdd`。出现第二个候选或
任何无法分类的额外语句都会拒绝吸收元跳过。静态合规脚本同时禁止这两个实现文件重新引入
`statements.size() == N` 或 `statements[N]` 形式的轮廓指纹。

**合规测试：** 原有用例保留 `continue` guard；新增泛化正例使用不同 row/reduction 上界、
正向 guard、`row+1` affine 地址、全局数组和无 guard 的退出状态函数。拒绝用例覆盖
依赖 reduction 的三角 row bound，以及调用点将 source/destination 绑定到同一数组的情形。

### 3.25 `partial-unroll`

**目的：** 为未被向量化或并行化的 canonical unit-step 循环建立通用 main/tail
展开，减少 A53 稳态回边并扩大局部调度窗口。

**共同合法性：** 只接受 `iv < upper`、单位正步长、非负精确 lower、唯一 induction
更新、无 break/continue、无副作用 condition 且 body cost 不超过 96 的循环。upper
必须是常量或循环内不写、也不是可变全局的标量。主循环条件改为
`iv <= upper-factor`，入口 guard 与原始 tail 保证任意运行时 trip count 均正确。

**成本策略：**

- 运行时整数除法循环按 4 展开；
- 含有必须保序 call 的流式循环按 8 展开，调用和 store 仍严格保持源码迭代顺序；
- 无 indexed memory 的廉价纯标量循环按 4 展开；
- 含嵌套循环但无 call/division 的串行循环按 2 展开，限制代码增长。

`parallel-mark` 先于本 pass 运行。自身或子树中已有 `parallel_candidate=true` 的循环完全
留给 parallel outline，不因预先展开破坏分块识别。展开后只重复
fold/algebraic/CF/DCE；不再次 canonicalize，避免清除并行分析 metadata。每个改写后的
循环带 `partial_unroll` metadata，同一循环不会再次从 4 倍膨胀到 16 倍。

**A53 验证：** 2026-07-28 的三组 crypto 配对测试中，加入纯标量 factor-4、串行嵌套
factor-2 和展开后 CFG 清理后，Macrohard/Clang 几何时间比从 1.801x 降到 1.674x；
三次运行取最小值，首轮冷却 5 秒、每次执行间冷却 1 秒，三组输出均正确。

### 3.25.1 `guarded-recurrence-batching`（O1 默认启用）

旧实现只识别 `/2`、单一 `count+1` 和奇偶分支的组合，即使没有读取 benchmark 名称，
算法类别仍然过窄，已完整删除。当前实现位于
[`mir_pass_guarded_recurrence.cpp`](../src/mir/mir_pass_guarded_recurrence.cpp)，并作为
`ArithmeticRecurrenceProof::GuardedExactShift` 的 analyzer/consumer 工作；入口路径证明
独立位于
[`mir_pass_guarded_recurrence_path.cpp`](../src/mir/mir_pass_guarded_recurrence_path.cpp)。

**状态转移模型：**

```text
guard: value 可被 2^s 整除
value' = value / 2^s             或已证明精确的 value >> s
state_i' = state_i +/- delta_i   任意多个
identity_j' = identity_j         任意多个
```

`s` 可以是 1 到 30，而不是固定减半。`delta_i` 可以是任意无副作用 i32 表达式，但不得
读取 `value` 或任何发生演化的 `state_i`；因此它在被合并的 run 内不变。所有更新必须
来自带 `tail_recursion="backedge"` 证明的完整 parallel assignment，临时量与目标一一
对应，最后只有 backedge `continue`。参数个数、参数顺序、透明 Block 层数和 true/else
方向均不参与匹配。

批处理还必须证明从状态机循环入口到目标 guard 的整条路径。状态机只接受
`tail_recursion="function_loop"` 或 `tail_call_inline` 产生的无限循环；路径上的分支条件
必须能由“value 非零且可被 `2^s` 整除”决定。典型的 `value == 0`，以及与不可被
`2^s` 整除常量比较的 base-case guard 可以安全跨越；每轮 global/local store、call、
未知条件、可能在 run 中间成立的退出值或嵌套循环都会使证明失败。这样不会因为合并
backedge 而漏掉下一轮入口处的可观察行为。

**guard 与闭式证明：** analyzer 接受 `% 2^s == 0`、操作数对调/分支取反的等价形式，
并在 MIR 已有 low-bit mask 时接受 `(value & (2^s-1)) == 0`。对非零 i32，
`floor(ctz(value)/s)` 正好是 guard 连续成立的次数；合并后执行
`value >> (runs*s)` 和 `state_i +/- runs*delta_i`。语言定义的 i32 环绕语义保证重复
加减与乘以 runs 等价。零值的 trailing-zero run 无穷，因而不会求值 `ctz(0)`，而是回退
到原 backedge，保持原程序的终止或不终止行为。

**拒绝边界：** guard 与除数不一致、非二次幂除数、第二个精确商状态、delta 读取任一
演化状态、call、数组 store、重复目标、缺失 parallel temporary 或额外控制流全部拒绝。
证明写入 `guarded_exact_shift_affine_state_v1` metadata，并记录 divisor、shift、guard
形式和仿射状态数量。合规正例覆盖 radix-2 无伴随状态、radix-4/8、多状态 `+delta` 与
`-delta`；拒绝例覆盖演化 delta、guard/divisor 不一致、非二次幂、入口副作用和可能在
run 中间成立的提前退出。

`CountTrailingZeros` 是独立的标准 MIR/Machine IR 位操作：LLVM 调试输出使用
`llvm.cttz.i32`，手写 AArch64 后端使用 `rbit` 后接 `clz`。它没有携带算法或样例身份。
原有窄 pass 名称、matcher 名称和 metadata 已移除，静态合规脚本禁止重新引入。

全量 performance 扫描中当前只有三组 `h-1` 触发，但这是扫描结果而非触发条件；radix-2、
radix-4 和 radix-8 的独立合规程序均通过同一证明。路径证明补齐后的三组五轮冷热交替
配对几何平均收益为 `2.182486x`，enabled/disabled 输出全部一致。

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

该版本化直接适用于单位步长：worker 对每个纯 contribution 做范围检查，任一线程失败即设置
粘滞标志，主线程恢复归约初值和 induction 后执行未改写循环，因此负贡献仍严格保持 signed
`%` 的源程序结果。非单位步长且贡献符号未知时不使用可交换 reduction；若纯度、预算和重入
分析允许，则由 `parallel-ordered-map` 只并行 map，并在主线程按迭代序号执行原顺序归约。

除单位步长外，还接受 `iv += invariant_stride` 的 `<` 循环。outline 前必须证明 stride
是循环不变标量、归纳变量在循环后不再读取，并在运行时检查 `stride > 0`；trip count 使用
64 位 ceiling division 计算，分块端点超出 i32 时回退顺序路径。动态步长的 `mod+` 仅在
静态范围分析已证明每次贡献位于 `[0, M)` 时并行，避免分块改变 C 有符号余数的代表元。

**识别示例：** `for (i=0; i<n; i++) a[i]=b[i]+1;` 是分区写候选；
`sum += a[i]` 是整数加法 reduction 候选；带未知 call 或跨迭代数组依赖的循环仍拒绝。

### 3.27 `partitioned-parallel-fusion`

**状态：O1 默认启用；只处理已经通过 `parallel-outline` 的 inner region。**

目标形态是顺序 outer recurrence 中反复执行同一个、按 inner 维度分块的并行 worker：

```text
for outer:
    parallel_for partition:
        update shared[outer][partition]
        using shared[history][partition]
```

通常的 persistent region 每轮需要 barrier，因为下一轮可能读取另一个线程尚未写完的数据。
本 pass 只有在 [`mir_pass_partition_proof.cpp`](../src/mir/mir_pass_partition_proof.cpp)
证明依赖不会跨 partition 时才删除 barrier。证明分两遍完成：

1. 收集 worker 内所有共享写；每个被写 root 必须具有唯一的 partition 下标位置，该位置
   必须是归纳变量的直接 load，其他下标不得读取 partition。
2. 重新遍历这个 root 的全部读写；每个访问都必须在同一位置使用完全相同的 partition。
   任意 call、嵌套 parallel/vector pseudo、标量共享写、`partition+1`、维度位置变化或漏掉
   partition 都拒绝变换。

标量参数和 worker 局部对象按线程私有处理；数组参数仍视为共享对象。证明成立后，
[`makePersistentWorker`](../src/mir/mir_pass_persistent_parallel.cpp) 生成一个线程函数：
每个线程先计算一次静态 chunk，然后在自己的 chunk 上执行全部 outer 迭代。主线程只调用
一次 `__macrohard_parallel_dispatch`；顺序 fallback 与原 outer loop 完整保留。

这不是矩阵或函数名识别。它是基于内存下标的通用 partition-closed dependence proof。
合规正例覆盖原地行递推，拒绝用例包含不能证明的跨迭代访问。三组本地冷热交替配对测试
输出一致，几何平均收益为 `1.496757x`。

### 3.28 `partitioned-row-recurrence-block`

**状态：O1 默认开启；只消费编译器已经证明并构造的
`partition-independent-v1` worker。**

目标是下面一类原地线性行递推，而不是某个矩阵尺寸或函数：

```text
for i:
    for j in this_thread_column_partition:
        state[i][j] = sum(k, coefficient[i][k] * state[k][j])
```

顺序语义要求计算第 `i` 行时，`k<i` 读取新行，`k>=i` 读取旧行。普通 dot-row
因此每生成一行都重新扫描全部 source rows。该 pass 每次处理四个连续输出行：

1. 在 block 开始时按旧状态同时计算四个 base dot product；
2. 第 `q` 行发布后保存逐元素
   `delta_q = new_state[q] - old_state[q]`；
3. 对后续第 `b` 行加入
   `coefficient[b][q] * delta_q (q<b)`，再发布该行。

因为
`coefficient[b][q] * new_q =
 coefficient[b][q] * old_q + coefficient[b][q] * (new_q-old_q)`，
修正后的每一行与原顺序循环逐元素相同；i32 运算都在相同的模 2^32 环中完成。
四行之外的 outer tail 仍运行原循环。

[`blockPartitionWorker`](../src/mir/mir_pass_partition_rows.cpp) 不重新猜测源码形状。
它要求 worker 带有 `partition-independent-v1` 证明，内部调用的是
`parallel-row-interchange` 生成的规范 `dot-row-i32`，destination/source 是同一
i32 root，coefficient 是另一 root，outer induction 必须精确传给输出行参数。
state stride 取自 dot-row operand，coefficient stride 独立取自全局类型；二者不相等
时也不能混用。列 chunk 不是四元素倍数时由运行时 guard 执行原 worker。

MIR 生成 `partitioned-row-recurrence-block-i32`，CFG 和 MachineIR 分别保留为
`vector_partitioned_row_block_i32` 与 `VectorPartitionedRowBlockI32`。LLVM writer
提供逐元素参考实现以验证语义；AArch64 emitter
[`aarch64_emit_vector_row_block.cpp`](../src/backend/aarch64/aarch64_emit_vector_row_block.cpp)
按 16 个连续列分块，为四个输出行各保留四个 NEON accumulator。累加器跨完整的
`k` 归约留在 `v0-v7/v16-v23`，每个 source 向量只 load 一次并更新四条独立链；
发布一行时，累加器原地转换为 delta，随后直接完成三角修正。实现刻意避开 AAPCS64
要求保留低 64 位的 `v8-v15`，因此 worker 不需要动态栈空间，也不需要在热 `k`
循环中反复读写 accumulator/delta 临时行。列数不是四的倍数时仍由运行时 guard
选择原标量循环，16 列尾部则使用同一证明下的 4 列 NEON kernel。

`persistent_parallel_fusion` 合规用例同时验证 state stride 64、coefficient stride 4、
四行快路径和最终可观察输出。三组 `many_mat_cal` 在 Apple Silicon 上进行三次交错配对，
输出全部一致；以最小值计算的几何平均收益为 `5.417779x`。对应历史原始数据已移入本地
忽略归档，不作为当前源码附件。
但是提交 `46f5b75` 的 Cortex-A53 官方评测中三组用例均未通过，而顺序 dot-row
基线此前正确。真实目标调试确认这是后端寄存器破坏问题，而不是该 MIR 变换的
依赖证明或 pthread 运行时问题。

故障定位到后端伪指令的隐式寄存器破坏：行分块 emitter 使用
`x0-x8/x14-x17` 作为内部工作寄存器，但最初没有将该操作标记为
caller-saved clobber，导致寄存器分配器把跨操作仍活跃的值留在 `w3` 等寄存器。
旧版在 OpenWrt Cortex-A53 上稳定以 `SIGSEGV(139)` 失败；gdb 停在
`__macrohard_parallel_worker_4` 的 `ldp w10, w11, [x16], #8`，此时
`x16=0xffffff7d94614100`，调用者是 row-block worker。修复将该伪指令纳入
跨调用活跃约束，并在固定寄存器赋值前暂存可能冲突的入口参数。修复后的 A53
汇编把跨操作值保存在 `w24`，可由 AArch64 assembler 接受。

提交 `d6a6de0` 的修复版随后在真实 A53 上直接汇编链接并运行三组输入，输出全部
一致，程序内计时分别为 `1.344938s`、`1.304632s`、`1.381416s`；第一组同机默认
顺序 row worker 为 `4.423299s`，修复版约快 `3.29x`。三组 Apple Silicon 显式
opt-in 测试也全部输出一致，单次配对几何收益为 `4.479906x`。因此该 pass 恢复为
O1 默认开启。

后续寄存器驻留 microkernel 在同一真实 A53 上与旧动态栈版本各运行三次，三组分别
从 `1.291090/1.267959/1.257827s` 降至
`1.180046/1.173676/1.175374s`，几何平均提升 `1.081483x`，且输出全部一致。
对应原始测量和历史分析已移入本地忽略归档，不作为当前实现说明。

## 4. SSA CFG 优化

CFG 优化在 `-O1` 下运行。Pass 不是独立 CLI 开关。模块先运行 hot leaf inline 和第一轮
常量实参区域内联，再做最多 3 轮轻量标量清理、第二轮区域内联、纯函数分析和全局标量
局部化；随后每个函数最多运行 4 轮完整优化直到稳定。本节的描述顺序采用理论上更理想的
排列：先化简并暴露循环，再做循环不变量与归纳变量优化，最后进行 if-conversion 和 DCE。

每轮函数级优化的固定顺序是：trivial phi elimination、SCCP、SSA 代数化简、常数乘法强度削减、remainder-test simplify、局部 CSE、局部内存 forwarding、单前驱跨块 CSE/forwarding、小 diamond if-conversion、循环分析与 LICM、指针归纳变量强度削减、标量归纳变量强度削减、DCE。后一个优化因此可以消费前一个优化暴露出的模式，下一轮再清理新产生的机会。

### 4.0 CFG 管线源码实现地图

真实 driver 是
[`CfgOptimizationPipeline::run`](../src/cfg/cfg_optimizations.cpp#L27-L108)，不是本节标题的
排列顺序。答辩时可以直接沿代码解释：

- 第 28 行让 O0 立即返回。
- 第 29-33 行依次做 const global propagation、hot leaf inline、常量实参 inline、三轮
  early scalar cleanup，再做第二轮常量实参 inline。
- 第 34-83 行在模块内做纯函数 fixed point。初始假设内部函数纯；一旦发现 clobber、
  非 const global load 或未知/非纯 callee 就单调降为 impure，因此迭代必然终止。
- 第 84 行做 global scalar localization。
- 第 85-102 行每函数最多四轮完整 pipeline，`changed==false` 提前停止。
- 第 106 行统一 `rebuildEdges`，确保 predecessor/successor 与最终 terminator 一致。

| 优化 | 实现入口 | 关键数据/算法 |
|---|---|---|
| const global propagation | [`cfg_opt_globals.cpp:288`](../src/cfg/cfg_opt_globals.cpp#L288) | 只传播初始化可表示、地址未逃逸、无写入的 scalar const global |
| hot leaf inline | [`cfg_opt_inline.cpp:182`](../src/cfg/cfg_opt_inline.cpp#L182) | 调用图无环、热循环站点、callee/block/instruction/caller growth 多重预算 |
| constant argument inline | [`cfg_opt_inline.cpp:279`](../src/cfg/cfg_opt_inline.cpp#L279) | 常量实参克隆后立即交给 SCCP 删除不可达区域 |
| global scalar localization | [`cfg_opt_globals.cpp:251`](../src/cfg/cfg_opt_globals.cpp#L251) | 跨过程 mod/ref 摘要、dominance frontier phi、入口 load 和必要出口 write-back |
| trivial phi | [`cfg_opt_common.cpp:121`](../src/cfg/cfg_opt_common.cpp#L121) | 忽略 self incoming 后只剩唯一 value 才替换 |
| SCCP | [`cfg_opt_sccp.cpp:186`](../src/cfg/cfg_opt_sccp.cpp#L186) | lattice 与 executable edge/worklist 见 4.5 |
| algebraic simplify | [`cfg_opt_scalar.cpp:4`](../src/cfg/cfg_opt_scalar.cpp#L4) | SSA operand 恒等式、compare/select 简化，保留有副作用指令 |
| strength reduction | [`cfg_opt_scalar.cpp:122`](../src/cfg/cfg_opt_scalar.cpp#L122) | 常数乘法变 shift/add/sub；基于 i32 环绕语义 |
| remainder test | [`cfg_opt_scalar.cpp:161`](../src/cfg/cfg_opt_scalar.cpp#L161) | 对 2 次幂 `%` 比较使用 mask，保留 signed remainder 语义条件 |
| local CSE | [`cfg_opt_scalar.cpp:225`](../src/cfg/cfg_opt_scalar.cpp#L225) | block 内 expression key；memory/call clobber 清空相应可用集 |
| local memory forwarding | [`cfg_opt_memory.cpp:159`](../src/cfg/cfg_opt_memory.cpp#L159) | address root、constant offset、store/load width 与 clobber |
| single-predecessor forwarding | [`cfg_opt_memory.cpp:277`](../src/cfg/cfg_opt_memory.cpp#L277) | 只沿唯一 predecessor 传播，避免 merge 路径不一致 |
| diamond if-conversion | [`cfg_opt_memory.cpp:357`](../src/cfg/cfg_opt_memory.cpp#L357) | 两臂短小、无副作用、单 merge phi 时生成 select |
| loop/dominator/LICM | [`cfg_opt_loop_analysis.cpp:52`](../src/cfg/cfg_opt_loop_analysis.cpp#L52) | rebuild edges、dominator、backedge、自然循环、preheader、invariant fixed point |
| pointer induction | [`cfg_opt_loop_strength.cpp:148`](../src/cfg/cfg_opt_loop_strength.cpp#L148) | 把重复 GEP 化为 loop-carried pointer phi；需 base/stride invariant |
| scalar induction | [`cfg_opt_loop_strength.cpp:4`](../src/cfg/cfg_opt_loop_strength.cpp#L4) | 从 primary induction 构造 derived recurrence，删除每轮 multiply |
| DCE | [`cfg_opt_graph.cpp:8`](../src/cfg/cfg_opt_graph.cpp#L8) | 从 terminator、store、call 等 root 反向标活 SSA definition |

CFG Pass 没有独立命令行开关，是因为它们共享并维护 SSA/edge/loop 不变量，当前只以经过
全量验证的固定顺序运行。MIR 自定义 pipeline 面向高层优化消融；CFG 层的答辩重点应放在
算法和正确性，而不是把每个内部 helper 暴露成不稳定 CLI。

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

收敛后给 call 标记 `pureCall`。只有被证明为纯的调用本身才可被 DCE/CSE 删除或合并；runtime
I/O、计时函数和未知调用本身始终保留原可观察次序。这里还区分“调用副作用”和“计时边界”：
普通 `get*`/`put*` 不会被移动，但与其无依赖的纯寄存器计算可以在 MachineIR 中跨过调用以缩短
live range；只有语义表标记的 `starttime`/`stoptime` 会把 `instrumentationBarrier` 依次传到
MacroIR extern、CFG call 和 MachineIR call，严格切断 local/single-predecessor CSE、load
forwarding、CFG LICM、指令选择融合和 pure-computation sinking。优化 pass 不比较计时函数名。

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

**源码实现：** lattice 在
[`cfg_opt_sccp.cpp:122-150`](../src/cfg/cfg_opt_sccp.cpp#L122-L150) 定义为
`Unknown / Constant / Overdefined`。`mergeLattice` 只沿
`Unknown -> Constant -> Overdefined` 单调移动；两个不同常量合并成 Overdefined，因此迭代
不会振荡。[`runSccp:186-239`](../src/cfg/cfg_opt_sccp.cpp#L186-L239) 将参数和 entry
prologue 结果初始化为 Overdefined，只扫描 executable block；phi 只合并 executable
predecessor 的 incoming。纯指令且全部 operand 为常量时才调用
[`foldInstruction`](../src/cfg/cfg_opt_sccp.cpp#L4-L120)。其中：

- 第 21-26 行拒绝 NaN/Infinity 或超出 i32 的 `fptosi`；
- 第 49-59 行显式实现 ordered/unordered 浮点比较；
- 第 84-93 和 108-118 行拒绝除零与 `INT_MIN / -1`；
- i32 加减乘用 `uint32_t` 计算 bits，避免优化器宿主 C++ 有符号溢出。

terminator 若条件是 lattice constant，只把可达 successor 标为 executable。收敛后替换
constant result、改写条件分支、删除不可达块，再由
[`rebuildEdges`](../src/cfg/cfg_opt_sccp.cpp#L152-L184) 清掉失效 predecessor 和 phi
incoming。这里“稀疏”指只传播可执行边和值，而不是在所有路径上做稠密环境合并。

### 4.6 SSA 代数化简

处理常见整数恒等式，并额外消除 `select i1 c, 1, 0`、`zext i1` 后再与 0 比较的布尔往返。
`select c, zext d, 0 != 0` 规范为 `c && d`，替换完成后统一重写 operands、phi 和 terminator。

同一基本块内还会重关联单用途的 i32 常量加法链：
`(x + c1) + c2 -> x + (c1+c2 mod 2^32)`。该规则按 SSA def-use 工作，不依赖相邻位置；
展开后的四次 `iv=iv+1` 因而收敛成一次 `iv=iv+4`，中间 definition 由 DCE 删除。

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

### 5.0 指令选择源码地图

| 文件 | 负责内容 | 重要入口 |
|---|---|---|
| `instruction_selection.cpp` | module/global/string/parallel region 转换 | [`selectAArch64Instructions`](../src/machine/instruction_selection.cpp#L7) |
| `instruction_selector_core.cpp` | virtual register、operand、参数、全局 base、地址延迟物化 | [`FunctionSelector::run`](../src/machine/instruction_selector_core.cpp#L16)、[`materializeAddress`](../src/machine/instruction_selector_core.cpp#L95) |
| `instruction_selector_block.cpp` | block、terminator、compare-branch 和 test-bit branch | [`selectBlock`](../src/machine/instruction_selector_block.cpp#L33) |
| `instruction_selector_ops.cpp` | CFG opcode 到 MachineOpcode、madd/msub/select/call 模式 | [`selectInstruction`](../src/machine/instruction_selector_ops.cpp#L84) |
| `instruction_selector_gep.cpp` | GEP 分解为 base/constant offset/scaled index | [`instruction_selector_gep.cpp`](../src/machine/instruction_selector_gep.cpp#L1) |
| `instruction_selector_phi.cpp` | edge block 和 parallel-copy cycle breaking | [`emitParallelCopies`](../src/machine/instruction_selector_phi.cpp#L9) |
| `instruction_selector_utils.cpp` | LLVM type 到 register class、常量 bits 和 opcode helper | [`instruction_selector_utils.cpp`](../src/machine/instruction_selector_utils.cpp#L1) |

选择器不会输出汇编字符串。它只选择 `MachineOpcode`、operand 和 address；合法立即数、
scratch register、ELF/Mach-O spelling 留给 emitter。这个边界使 instruction selection
可测试，也避免字符串 peephole 成为主要后端表示。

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

SSA `select` 若条件来自单 use 的比较，MachineIR `Select32` 直接携带比较 operands 和
predicate，不生成中间 i1 值。Emitter 分别按比较 predicate 和结果寄存器类选择指令：
整数比较使用 `cmp`，浮点比较使用 `fcmp`；GPR 结果使用 `csel`，FPR 结果使用
`fcsel`。因此 `i1 ? float : float` 不能误生成非法的 `csel sN, ...`。

**识别示例：** `m = a < b ? a : b;` 选择为 `cmp wA,wB; csel wM,wA,wB,lt`。

### 5.5 multiply-add/subtract 融合

同一基本块内、use count 安全的：

- `a*b + c` -> `madd`；
- `c - a*b` -> `msub`。
- `(a << k) + c` -> `add c, a, lsl #k`，其中 `0 <= k < 32`。

selector 以 SSA definition map 查找 producer，不要求 producer 与 consumer 在 CFG
序列中相邻；中间纯指令不妨碍融合。被融合 multiply/shift 不再单独发射。对 3、5、9
倍再加小立即数的模式，emitter 也可能选择 shifted-add 加立即数，避免加载乘数。

**识别示例：** `y=a*b+c` 选择为 `madd wY,wA,wB,wC`，`y=c-a*b` 选择为 `msub`。

### 5.6 phi edge blocks 与并行 copy

phi 在 predecessor-successor edge 上 lowering 为 copy。必要时创建专用 edge block，避免在一条 predecessor 到多个 successor 的路径上无条件执行错误 copy。寄存器分配用 copy preference 尽量把 phi 两端分到同一物理寄存器，post-RA 再删除已合并 copy。

**识别示例：** merge 块的 `%x = phi [%a,left], [%b,right]` 在两条入边分别放 `%x=%a` 和 `%x=%b`，两份 copy 可由 coalescing 消掉。

### 5.7 专用向量 MachineOpcode

`VectorMulAddI32`、`VectorFill2I32` 和 `VectorIotaFillI32` 保持为高层
MachineOpcode，直到 emitter 才展开。这样避免通用 RA/调度错误拆散专门设计的
NEON 循环，并把它们当作调度 barrier。算术递推闭式不走这条路径，而是在 CFG 层
展开成普通整数指令，使 SSA 优化、寄存器分配和调度都能看到其真实依赖。

**识别示例：** MIR 的 `VectorMulAdd` 不展开成几十条普通 MachineIR，而是选择成一个 `VectorMulAddI32`，最终由 emitter 一次生成完整 guarded NEON loop。

### 5.8 第一类固定向量点积

前端的 `dot(a,b)` 或可选 `a ^ b` 语法均直接生成 `VectorDotExpr`，而不是普通函数调用或
`BinaryExpr`。SysY 没有源码级 XOR；caret token 只在对应构建配置中存在。两个 operand
必须具有相同 lane 数；元素类型相同时直接计算，元素类型不同时仅在
`MACROHARD_FINALS_VECTOR_IMPLICIT_CONVERSIONS=ON` 时提升到公共数值向量类型。语义结果是
公共向量的元素标量类型。

MacroIR 保留 `VectorDot` 表达式；CFG lowering 生成纯的
`fixed_vector_dot_i32/f32` pseudo，指令选择再形成 `FixedVectorDotI32/F32`。这条路径让
向量 operands 正常参与 SSA、调用 ABI、活跃性和寄存器分配，同时把水平归约留给掌握真实
lane 宽度的 emitter。整数使用逐 lane `mul` 后 `addv/addp`，浮点使用 `fmul` 后成对
`faddp`；LLVM 调试 writer 使用相同的成对归约树，避免浮点加法顺序不一致。

**识别示例：** 对四 lane `int` 向量，`dot(a,b)` 选择为
`mul vTmp.4s,vA.4s,vB.4s; addv sTmp,vTmp.4s; umov wDst,vTmp.s[0]`。
`a ^ b` 在 caret 配置下生成完全相同的 IR；`1 ^ 2` 被语义检查拒绝，不会成为 XOR。

### 5.9 第一类整数向量除法

语义层接受 `int-vector / int-scalar` 和相同向量类型之间的 `/`。CFG lowering 在 MIR 表达式
上证明除数是否为编译期一致常量：标量常量直接命中，`VectorSplat` 的标量值为常量时命中，
`VectorConstruct` 则要求每个 lane 都是同一个整数常量。识别只消费纯常量表达式，不跳过会
产生副作用的除数求值。

非零一致常量生成 `fixed_vector_sdiv_const_i32`。LLVM writer 将其打印为标准的向量 `sdiv`，
MachineIR 则保留 `FixedVectorSignedDivConstantI32` 直到 A53 emitter：`+/-1` 直接 copy/neg，
绝对值为二的幂时先按符号加入舍入偏置再算术右移，其余常量用 signed magic multiplier；
`smull/smull2` 计算 64-bit lane 乘积，`shrn/shrn2 #32` 取得有符号高半，再执行 magic shift
与向零截断修正。该序列对正负被除数和正负除数都精确，不是浮点倒数近似。

除数未知、为零或常量向量 lane 不一致时，不建立常量 pseudo。lowering 只求值一次除数，
随后对每个 lane 生成 `extractelement -> scalar sdiv -> insertelement`。这既提供无通用 NEON
整数除法指令时的完整 fallback，也让标量 selector、除零处理和负数截断与普通整数 `/` 保持
同一路径。

**识别示例：** `v / 7`、`v / splat(-8)` 和
`v / vector(3,3,3,3)` 使用向量乘法/移位路径；`v / d` 和
`v / vector(d0,d1,d2,d3)` 逐 lane 使用标量 `sdiv`。

### 5.10 第一类向量隐式类型转换

`MACROHARD_FINALS_VECTOR_IMPLICIT_CONVERSIONS` 独立控制向量数值转换，默认开启。开启时，
类型系统把 lane 数相同的 `int`/`float` 向量视为可赋值，并让混合向量算术采用与标量
`commonNumericType` 相同的 float promotion；关闭时恢复严格同元素类型。标量与向量的 lane
数不同，因此该规则不会意外引入 scalar splat。

初始化、赋值、实参和返回值都汇入 CFG lowering 的统一 `castTo`。`<N x i32>` 到
`<N x float>` 生成标准向量 `sitofp`，反向生成 `fptosi`；混合算术和混合点积先把 operand
转换到公共向量类型。MachineIR 使用 `VectorSignedIntToFloat32` 和
`VectorFloat32ToSignedInt`，AArch64 分别发射单条 `scvtf vD.Ns,vS.Ns` 和
`fcvtzs vD.Ns,vS.Ns`。向量局部转发只有在源表达式与存储类型完全相同时才穿透，防止
`vector-lane-simplify` 删除隐式元素转换。

**识别示例：** `float4 r = int4_value + float4_value` 先对整数 operand 发射向量
`scvtf`，再发射 `fadd`；`int4 r = float4_value` 发射向量 `fcvtzs`。关闭开关后，这两种源码
都在语义阶段拒绝，而同类型向量算术保持可用。

### 5.11 通用优化对第一类向量值的适配

固定向量与标量共享 SSA value 模型，因此 CFG 层的 local CSE、DCE 和 LICM 不按结果类型另写
一套算法：CSE key 包含 opcode、完整 LLVM type、object type 和 operands；DCE 按 SSA use 与
指令纯度删除未使用定义；LICM 按 definition block、preheader、operand invariant 与
`isHoistable` 判断。定向测试确认循环内不变的 `<4 x i32>` `add` 从 body 移入 preheader，
重复向量 `mul` 被 CSE，未使用向量表达式被 DCE。

MacroIR 的 `licm-lite` 同样接受 `Type::isFirstClassValue()`，但仍要求 initializer 无调用、可投机
求值、读取不被循环写，并且局部量没有其他 store。`pure-call-cse`/`pure-call-licm` 的闭世界纯度
分析也接受按值向量参数和向量局部量；数组参数仍拒绝。纯调用表达式 key 使用完整
`Type::str()`，所以不同 lane 数或元素类型不会错误合并；跨 memory-only call 的写摘要同时覆盖
可变标量和固定向量全局。

`inline-simple` 可以把无副作用的固定向量局部临时值代换进 return 表达式，实参与形参则比较
完整 `Type`，不会把不同 lane 数的值混为一类。`const-prop` 传播 construct/splat 形式的精确向量
常量，但要求声明/存储类型与表达式类型完全一致，防止绕过隐式 lane 转换。生产管线中的有界多轮
`const-prop -> const-fold` 会继续传播新折叠出的向量常量；`const-fold` 对 `+ - * /` 逐 lane
复用标量规则，并以“任一 lane 失败则整式不变”保持除零等边界。`dead-global-store` 也把不逃逸、
从未读取且 store 求值无副作用的固定向量全局纳入闭世界删除。

`vector-lane-simplify` 承担 MacroIR 的向量局部转发和代数恒等式。整数 uniform splat 与所有
lane 相同的 construct 都可作为精确的 `0`、`1`、`-1`，用于化简 `v+0`、`v-0`、`v*1`、
`v/1`、`v*0` 和整数自消；删除 operand 前仍检查副作用。浮点不套用整数 `+0` 规则，以免改变
signed zero 等边界。

SCCP 当前只把 fixed-vector `zeroinitializer` 纳入 lattice，并精确折叠零向量的整数
`add/sub/mul/and/or/xor`、lane extract/insert、整数/浮点向量转换和整数 dot。任意非零向量常量
暂不进入 SCCP：当前 `CfgValue` 尚无规范 aggregate 常量表示，强行字符串化会让 MachineIR
常量物化和比较规则失去结构保证。此处保持 overdefined，比产生不完整常量更可靠。

## 6. MachineIR 优化与活跃区间管理

### 6.0 Pre-RA 源码地图

[`optimizeAArch64Machine`](../src/machine/machine_optimizations.cpp#L5-L15) 是唯一公开入口。

| 顺序 | 实现 | 为什么在这个位置 |
|---|---|---|
| 1 | [`simplifyMachineControlFlow`](../src/machine/machine_opt_control_flow.cpp#L10) | 删除跳板和不可达块，减少后续分析规模 |
| 2 | [`sinkPureComputations`](../src/machine/machine_opt_sinking.cpp#L10) | 在尚未分配寄存器时缩短 live range |
| 3 | [`analyzeFlow`](../src/machine/machine_opt_analysis.cpp#L9) | 计算 predecessor、live-in/out 和 dominator |
| 4 | [`findNaturalLoops`](../src/machine/machine_opt_analysis.cpp#L89) | 用 backedge `header dominates latch` 恢复循环 |
| 5 | [`applyLoopAwareWeights`](../src/machine/machine_opt_pressure.cpp#L9) | 在着色前提高热循环 value 的 spill cost |
| 6 | [`splitHighPressureLiveThroughValues`](../src/machine/machine_opt_pressure.cpp#L77) | 仅对分析确认的高压力循环插入 preheader spill/exit reload |

MachineIR 的优化必须显式维护 block id、successor、virtual register class 和 spill weight。
它不再具有 MIR 的变量名和高层数组维度，因此依赖证明应在 MIR/CFG 完成，不能在这里根据
指令长相猜测高级语义。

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

中的 `x` 长时间占用寄存器。普通 call 会计入跨调用活跃代价，但不是绝对禁止边界；只要计算
不读写内存、不依赖调用结果且收益仍为正，就可跨过 `getint` 等调用。带
`instrumentationBarrier` 的计时调用、内存 barrier 和控制流边界则严格禁止移动。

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

### 7.0 分配器代码阅读顺序

整个分配器在 [`register_allocation.cpp`](../src/machine/register_allocation.cpp#L1)，建议按
以下顺序阅读：

1. [`BitSet`](../src/machine/register_allocation.cpp#L39-L81)：动态位集合，用于 use/def 和
   live-in/out；`forEach` 用 `ctz` 遍历置位。
2. [`instructionUses`](../src/machine/register_allocation.cpp#L89-L102)：统一收集普通 operand、
   address base 和 terminator use。
3. [`buildGraph`](../src/machine/register_allocation.cpp#L117)：数据流、live-across-call、
   interference、copy preference 和 ABI 颜色偏好。
4. [`colorBank`](../src/machine/register_allocation.cpp#L199-L297)：简化、spill 猜测、select
   和 preference coloring。
5. [`outgoingArgumentSize`](../src/machine/register_allocation.cpp#L299-L318)：按目标 ABI
   计算调用参数区，Apple variadic 是显式分支而非偶然复用 Linux 规则。
6. [`layoutFrame`](../src/machine/register_allocation.cpp#L320)：栈对象、spill 和保存区布局。
7. [`allocateAArch64Function`](../src/machine/register_allocation.cpp#L430-L469)：比较两套颜色
   集并提交成本更低的方案。

这里的“coalescing”是 preference coloring，不是先破坏性合并节点。这样实现更保守：
source/destination 若后来发现有干涉，只会分到不同颜色并保留 copy，不需要撤销 union。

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

对同 bank 的 `Copy`，在不违反 interference 的前提下记录双向颜色偏好。`ParameterRegister`、
普通 call 的寄存器实参和返回值还记录 ABI 物理颜色偏好；若同一 SSA 值要求冲突的 ABI 位置，
该物理偏好自动失效。着色先尊重高价值普通 Copy，再尝试可用 ABI 颜色，且跨调用活跃值仍不能
进入 caller-saved 低色。post-RA 再删除源/目标物理寄存器相同的 copy。

**识别示例：** `%dst = Copy %src` 且两者不干涉时都分到 `w9`，这条 copy 最终不发射。

### 7.4 自适应 caller-saved / mixed allocation

每个无 stack 参数函数会比较两套分配：

1. 传统 callee-saved 主导方案；
2. 扩大 caller-saved 可用范围的 mixed/leaf 方案。

比较顺序是加权 spill cost、spill 数、未合并 copy 数；入口参数搬运也计入 copy 成本。只有
第二方案更好或等价且 copy 不更多时才采用。live-across-call 值仍被限制到调用后可保持的
颜色集合。emitter 把最终未合并的入口和调用实参视为并行复制：先发射不会覆盖待用源的
搬运，自复制不发射，只有物理寄存器置换环使用一个保留 scratch。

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

### 8.0 Post-RA 源码地图

公开入口是 [`scheduleAArch64Machine`](../src/machine/machine_optimizations.cpp#L17-L31)。
第 20-23 行先折叠 select diamond、重定向 producer、删 coalesced copy 并清理 CFG；第
24-27 行重新分析 flow/loop 后才调度；第 28-29 行再次消费调度产生的 producer-copy 相邻
机会。

| 实现 | 源码 | 安全边界 |
|---|---|---|
| select diamond folding | [`machine_opt_postalloc.cpp:105`](../src/machine/machine_opt_postalloc.cpp#L105) | 两臂形状、分配位置和副作用均满足 |
| producer retarget | [`machine_opt_postalloc.cpp:22`](../src/machine/machine_opt_postalloc.cpp#L22) | 单 def/单 use、未 spill、物理输入不被破坏 |
| coalesced copy removal | [`machine_opt_postalloc.cpp:80`](../src/machine/machine_opt_postalloc.cpp#L80) | 源目标已经是同一物理寄存器 |
| dependency scheduler | [`machine_opt_scheduler.cpp:172`](../src/machine/machine_opt_scheduler.cpp#L172) | loop block 内、固定窗口、barrier/alias/RAW/WAR/WAW 约束 |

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

[`scheduleA53Region`](../src/machine/machine_opt_scheduler.cpp) 只从原序列中较早的
指令向较晚的指令建边，因此依赖图天然是 DAG，可以按原序列的逆序计算 critical
path。窗口固定为 16 后，两两构边的 `O(n^2)` 成本有严格小上界。它建立以下依赖：

- RAW：读依赖；
- WAR：反依赖；
- WAW：输出依赖；
- 已分配物理寄存器依赖，同色但不同 virtual register 也视为冲突；
- 保守内存顺序依赖：两个访存中只要至少一个是 store，就保持源码顺序。

`definition == -1` 在 scheduler 本层先返回“不冲突”，use 也检查非负，再调用
[`sameAllocatedRegister`](../src/machine/machine_opt_postalloc.cpp)；后者再次防御负值并用
`vector::at` 检查正索引。这样无结果的 store/call 不可能变成 `allocation[-1]`。

barrier 包括 call、参数 setup、所有会在 emitter 内展开成循环/分支/动态栈调整的复合
向量操作，以及任何涉及 spilled virtual register 的指令。特别是
`VectorDotRowI32` 会在 A53 emitter 内修改 `sp` 并运行多层循环，必须作为完整 barrier。
调度不跨 block，不改变 virtual register、寄存器分配、spill slot 或 frame。

当前 MachineIR 的 control-flow terminator 不存放在 instruction 列表中，branch/return
天然位于调度区域之外。`IntCompare32`、`FloatCompare32` 和 `Select32` 分别由 emitter
原子地发射为 `cmp/fcmp + cset/csel`，不存在跨 MachineInstruction 活跃的 NZCV。
普通 MachineInstruction 最多有一个显式 definition；`ldp/stp`、写回寻址和自定义
NEON 循环只在 emitter 中形成，或保持为 barrier 伪指令。因此当前模型不需要
multi-def/implicit-flags 集合。若以后加入 volatile、atomic、system register、inline
assembly、异常边或把 flags 拆成独立机器指令，必须先把它们加入 barrier 或显式
definition/use，不能直接复用现有调度器。

**识别示例：** `ldr w0,[x1]; add w2,w0,w3` 之间若有 ready 的独立 `add w4,w5,w6`，调度后把独立 add 放到 load-use 间隙；不会跨越 call 或块边界。

### 8.4 双发射启发式

指令被分类为 load/store、普通整数、乘除、浮点等 issue class。旧实现把 critical
path、相邻访存、连续 load 和“未来可能存在 filler”塞进一个加权分数，`+80` 的访存
奖励可以压过 40 cycle 的 critical-path 差距，优先级并不稳定。当前实现改为
`SchedulePriority` 的词典式比较：

1. 最小化最近真实 RAW producer 到 candidate 的估算停顿；
2. 优先 critical path 较长的 ready instruction；
3. load 后直接选择独立非 load filler，并偏好互补 issue class；
4. 尽量保持原始指令位置，降低无收益扰动；
5. 最后才保留 emitter 可能合并成 `ldp/stp` 的相邻访存机会。

WAR、WAW 和保守内存边只约束顺序，不再误算成 producer latency。load 的 filler
奖励发生在“选择 load 之后的下一轮”，不再因为 ready set 中可能有某条 filler 就提前
奖励 load。连续两个普通 load 只有低级 issue-class 劣势，不会压过 critical path；
连续且同类型、同 base、连续 offset 的访问称为 `mayFormLoadStorePair`，它仅表示后续
emitter 可能融合为 `ldp/stp`，不声称两条普通 load 会被 A53 自动双发射。

`estimatedRequiredInstructionGap` 使用中间机器指令条数近似 latency 间隔。A53 可能
双发射，某些操作也占多个周期，因此这是保守的静态代理，不是精确周期模拟。实现和
注释都不再把它称为“已满足/违反 cycle separation”。

Apple Silicon 本地时间不用于决定该调度器是否启用，因为 Apple 核心是强乱序执行，不能代表 A53 的 load-use 和双发射行为。

**识别示例：** ready 集合中同时有普通整数 `add` 和独立 load 时优先交错发射；两个存在 RAW 的 `add` 不会仅为双发射外观而交换。

### 8.5 2026-07-24 调度审查验证

本轮按外部代码审查意见重核了负 definition、barrier、NZCV、multi-def、访存融合和
启发式权重。验证结果：

- O1 optimizer compliance：40/40；
- O0 functional + h_functional：140/140，4 线程；
- O1 performance：60/60，无超时；
- 60 份 Cortex-A53 汇编全部通过
  `clang -target aarch64-linux-gnu -c`；
- 同一源码的旧/新编译器 A53 汇编统计已移入本地忽略归档。

静态统计中寄存器分配和 spill 布局不变，`ldp/stp` 数量不变；总指令增加 9 条
（31,398 -> 31,407，约 0.029%），来自 post-RA producer/copy 相邻机会变化。这个结果
不宣称“指令数严格不增”，但确认没有代码膨胀或重新分配导致的 spill 增长。

## 9. AArch64 emitter 中的性能实现

### 9.0 Emitter 文件职责

| 文件 | 负责内容 |
|---|---|
| [`aarch64_emitter.cpp`](../src/backend/aarch64/aarch64_emitter.cpp#L5) | module 顶层 section、函数、runtime、global 输出顺序 |
| [`aarch64_function_emitter.cpp`](../src/backend/aarch64/aarch64_function_emitter.cpp#L1) | 遍历 block/instruction，物理寄存器名称和符号名 |
| [`aarch64_emit_address.cpp`](../src/backend/aarch64/aarch64_emit_address.cpp#L10) | 常量装载、栈/全局地址、spill operand、`ldp/stp` |
| [`aarch64_emit_scalar.cpp`](../src/backend/aarch64/aarch64_emit_scalar.cpp#L8) | 标量算术、compare/select、常数除法、load/store |
| [`aarch64_emit_instruction.cpp`](../src/backend/aarch64/aarch64_emit_instruction.cpp#L8) | MachineOpcode dispatch 与复合 scalar idiom |
| [`aarch64_emit_control.cpp`](../src/backend/aarch64/aarch64_emit_control.cpp#L8) | terminator、fallthrough、prologue/epilogue |
| [`aarch64_emit_call.cpp`](../src/backend/aarch64/aarch64_emit_call.cpp#L36) | ABI 参数搬运、普通 call 和 ParallelFor 调用 |
| `aarch64_emit_vector_*.cpp` | 各专用 NEON kernel 的主循环、guard 和 scalar tail |
| [`aarch64_module_emitter.cpp`](../src/backend/aarch64/aarch64_module_emitter.cpp#L51) | pthread persistent workers、thunk、global/string/data |

发射器读取 `MachineRegisterLocation` 决定正常 operand 是物理寄存器还是 spill。对于 spilled
use，`readOperand` 先载入保留 scratch；对于 spilled definition，指令写 scratch 后再存回
slot。复杂 opcode 的 scratch 约定集中在 emitter，不会占用图着色可分配颜色。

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

第一类固定向量算术不经过上述整循环 kernel。它直接使用已分配的 `Vec64/Vec128` 寄存器：
逐 lane 整数/浮点 `+ - *` 与浮点 `/` 选择对应 NEON 指令，点积使用逐 lane 乘法和水平
归约。整数 `/` 对一致常量使用精确的 NEON signed magic-number/移位序列，动态或不一致除数
逐 lane 下沉为标量 `sdiv`。向量 spill 保持 16 字节对齐，固定 lane extract/insert 使用合法
立即数 lane 编码。同宽整数/浮点向量转换使用 `scvtf/fcvtzs`，不做逐 lane 标量化。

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
const-prop              6 次
cf-simplify             7 次
dce                     8 次
licm-lite               3 次
pure-call-licm          2 次
loop-canon              5 次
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

- `memoize-pure-recursion`、bitwise 和 arithmetic-recurrence 等结构证明在最前面。它们依赖清晰的源程序状态转移，过早内联、尾递归消除或 CFG 化会让角色更难恢复。
- `inline-tail-recursive`、`recursive-base-inline` 位于 `tail-recursion` 前，使 base fast path 和 caller 展开有机会先发生，再把剩余 self tail-call 变成 backedge。
- `inline-simple` 位于常量和代数清理之前，内联暴露出的表达式能立即被简化。
- `loop-canon` 位于所有依赖 canonical metadata 的循环变换之前。
- `arithmetic-recurrence-collapse` 位于 full unroll 之前，否则它消费的完整递推循环
  会被拆散；
  `licm-lite` 也位于 unroll 之前，避免复制本可外提的计算。
- `pure-call-cse` 紧随递归基例内联，消费内联后暴露出的重复纯表达式，再交给标量清理。
- 精确 SIMD idiom 位于通用 `partial-unroll` 前，优先选择数量级更高的 NEON 变换；未向量化的除法循环才走展开 fallback。
- `unroll-and-jam` 位于普通 partial unroll 前，只合并经二维 affine/range 证明互不依赖的相邻归约。
- `ordered-recurrence-unroll` 位于 MemorySSA promotion 和向量识别之后、普通 partial
  unroll 之前，只展开经固定内存单元提升证明的条件 replacement recurrence。
- `row-recurrence-interchange` 在 vector idiom 形成后交换经闭世界 no-alias 证明的
  row/reduction 维，使后续 `parallel-mark` 能一次性分区完整输出行。
- `parallel-mark` 位于普通 `partial-unroll` 前，先保留可并行候选子树；partial unroll
  只消费确认串行的循环。其后的标量 cleanup 不再运行 `loop-canon`，避免清除并行
  metadata。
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
- `bitwise-loop-idiom`、`arithmetic-recurrence`、`arithmetic-recurrence-collapse`：
  复杂证明和闭式消费只运行一次；modular-multiply 与 power-of-two-division consumer
  消除各自已证明的源模式，其余证书供后续 pass 消费。
- `tail-recursion`：命中后函数已经变成循环。
- `vectorize-muladd`、`vectorize-fill`：命中后变成专用节点，再运行没有意义。
- `partial-unroll`：metadata 已防止重复展开；理论上也不应再次扩大。
- `parallel-mark`：只在最终 IR 上运行一次。
- register allocation：当前后端没有 spill rewrite 后重新建图的多轮 allocator；盲目重复不会改善已固定的分配。
- post-RA scheduler：再次调度可能在相同评分下往返或破坏第一次形成的 pair 邻接，不应无条件重复。

### 10.4 当前 MIR 阶段顺序

下面按职责概括当前顺序。为便于阅读，它合并了重复的清理和 producer/consumer invocation，
不是 139 项 CLI 输出的逐项抄录；实际顺序始终以 `--list-mir-pipeline -O1` 和
`mir_pass_registry.cpp` 为准。管线允许同一 pass 重复，同时继续限制代码增长型变换。

```text
Phase A: 一次性高层复杂度和递归 idiom
  affine-state-cache               # 已证明的通用仿射状态摘要；O1 默认启用
  representative-aggregate-forwarding
  closed-container-repartition
  memoize-pure-recursion
  repeat-reduction
  repeat-modular-add
  bitwise-loop-idiom
  arithmetic-recurrence            # 旧 CLI 名 modular-multiply-idiom 为别名
  inline-modular-multiply-fastpath  # O1 默认启用；证书 + 运行时范围 guard
  inline-tail-recursive
  recursive-base-inline
  pure-call-cse
  nonzero-prop
  exact-divisibility
  tail-recursion
  guarded-recurrence-batching
  inline-simple                     # 内部 bounded fixed point
  wrap-affine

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
  local-array-init
  demand-driven-affine-replay       # 闭世界最终 demand 的 versioned affine 逆向重放
  const-fold
  algebraic-simplify
  dce

Phase D: 循环规范化和先外提后复制
  loop-canon
  loop-guard-clamp
  fixed-point-loop-collapse        # O1 默认启用；静态覆盖证明或精确状态 versioning
  const-prop
  cf-simplify
  dce
  loop-canon                       # 分析版本化后生成的支持循环
  pure-call-licm                   # 连续 2 轮，处理外提后暴露的调用
  pure-call-licm
  licm-lite                        # 连续 3 轮，外提依赖链
  licm-lite
  licm-lite
  const-prop
  const-fold
  algebraic-simplify
  cf-simplify
  dce
  loop-canon                       # 重新分析剩余循环

Phase E: 高收益循环 idiom 与常量循环
  arithmetic-recurrence-collapse
  loop-unroll                      # 共享每函数 growth budget
  const-prop
  const-fold
  algebraic-simplify
  cf-simplify
  dce
  loop-canon                       # 只分析未被消去的循环

Phase F: 内存提升和 SIMD
  axis-swapped-shadow              # 闭世界二维对象的同步转置影子
  memory-cell-promote              # 每循环建议最多 1~2 个并做压力检查
  vectorize-copy                   # 连续 i32 前向拷贝；重叠时保持标量源码顺序
  vectorize-muladd
  row-update-interchange           # 三角行更新交换为连续 k-outer AXPY
  vectorize-axpy
  vectorize-divadd
  vectorize-fill
  row-recurrence-interchange
  annihilator-recurrence-skip
  vector-noalias-propagation
  axis-swap-conditional-row         # 独立行物化版本默认关闭
  axis-swap-conditional-dot
  symmetric-contraction             # 对称双线性收缩：上三角计算并镜像写回
  unroll-and-jam
  ordered-recurrence-unroll
  partial-unroll

Phase G: 最终清理和分析
  const-fold
  algebraic-simplify
  cf-simplify
  dce
  loop-canon                       # 刷新最终循环 metadata
  parallel-mark
  parallel-modular-versioning      # 默认关闭
  modular-add-strength-reduce
  partial-unroll
  const-fold
  algebraic-simplify
  cf-simplify
  dce
  parallel-ordered-map
  parallel-cyclic-schedule
  parallel-outline
  partitioned-parallel-fusion
  vectorize-affine                  # 默认关闭；outline 后的显式实验位置
  parallel-worker-unroll           # 默认关闭
  parallel-row-interchange
  partitioned-row-recurrence-block  # 四行 delta correction，真实 A53 已验证
```

2026-07 的严格合规复审删除了若干依赖完整算法轮廓的实验 pass；其中四类能力后来以
参数角色、对象闭包、reaching definition、调用图 effect 和运行时 fallback 重新建立，
详见本文件的向量与合规章节。矩阵类优化仍只允许基于 affine dependence、
alias、reduction 和目标成本模型实现，不得以固定阶段链替代语义证明。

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

该 pass 允许在显式 pipeline 中重复运行，因此每次先删除自己拥有的 candidate/private/
reduction metadata，再从当前 IR 重算；后续 CFG 化简删除循环体后，不会继续消费旧的并行证明。
访问收集覆盖局部 initializer tree、地址下标、secondary expression、vector operand 和 capture，
避免把隐藏在初始化器或伪指令附属表达式中的数组读漏记为 private。

`parallel-outline` 将候选循环变为独立 worker。运行时采用四路静态分块，主线程执行 tid 0，
三条 pthread 持久等待 generation；trip count 未达到按循环成本计算的阈值时直接调用完整顺序
worker，线程创建失败时主线程补做缺失分块。整数 reduction 每线程使用 identity 初始化，结束后
按固定 tid 顺序合并。

有序 map 使用共享批缓冲时，调用图分析会拒绝递归函数以及可能从任何并行区重入的函数；每批
消费结束后显式把源 induction 推进到 batch end。持久区域融合在比较 caller invariant 与 worker
写集合之前，会把 worker 数组形参映射回 ParallelFor capture 对应的 caller actual object；局部
worker 标量不泄漏到 caller 写集合。分区行更新按语义角色建立偏序，只要求两个独立初始化均在
dot 前、dot 在镜像值和两个不别名写回前、写回在 latch 前，不以固定 statement 顺序作指纹。

对 `iv += invariant_stride` 的正动态步长循环，outline 以 64 位 ceiling division 计算迭代数，
再把每个 iteration chunk 映射回与原序列对齐的 i32 边界。stride 非正、端点越界或循环后仍
需要原归纳变量时保留顺序执行；动态步长模加还要求静态证明 contribution 非负且小于模数。

`mod+` 只匹配纯 i32 贡献与编译期正常数模数，并限制 `M <= INT32_MAX/2`，从而在已证明
范围内保证 `acc + contribution` 不发生有符号溢出。worker 每次只计算一次 contribution，
越界时写入粘滞失败标记；主线程发现任意失败后恢复累加器和归纳变量快照，执行未改写的
原循环。合法 partial 在每次相加后使用一次条件减法代替余数指令，四路合并同样不会溢出。
`parallel-modular-versioning` 保留为显式实验 pass，但不在 O1 默认启用。真实 Cortex-A53
结果显示，即使循环具有很大 trip count，逐项 range guard、线程归约和失败回退仍可让三组
signed modular loop 的几何速度降至原来的约 0.63x。普通已静态证明 nonnegative 的
`mod+` 并行路径不受影响。

`parallel-cyclic-schedule` 只处理已经通过上述依赖与 reduction 证明、单位步长且包含明确
状态机内层循环的候选，例如尾递归消除产生的循环或规范化的 `while (1)`。两个执行线程
分别执行 `lower + tid + 2*k`，以均衡由数据相关迭代次数造成的静态分块偏斜；顺序回退仍以
步长 1 运行原范围。规则 canonical 内层循环不触发该变换。

`parallel-row-interchange` 是通用后续变换：当一个已证明列独立的 worker 完整计算
`out[row][j] = reduction_k(coef[row][k] * src[k][j])` 时生成整数 dot-row 伪指令。
Apple Silicon 后端按 8 列分块，使用两个 NEON 累加器跨完整 `k` 循环驻留；Cortex-A53
后端使用每线程私有临时行，按 `k` 顺序对连续 source row 做四向量 AXPY，最后一次写回。
后者避免在 32 KiB L1D、顺序执行的 A53 上反复进行大 stride 访存；8 个连续 source row
共享一次临时行 load/store，16 列主路径使用四条独立累加链并交错 load/MLA，以拉开
load-use 依赖。每个 source row 用两条 `ldp q` 装入四个向量后再发射四条独立 MLA，
相较四条独立 load 减少前端指令并保持相同寄存器压力。8 列、4 列和标量路径处理尾部。
若 coefficient 读取目标对象，或 coefficient/source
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
- O1 functional + h_functional：140/140；
- O1 optimizer compliance：118/118，静态合规扫描通过；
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

## 15. 评委常见追问与源码答案

### 15.1 “LLVM 在你们的后端里是什么角色？”

LLVM IR 是 SSA CFG 的一种打印输出。证据是 `main.cpp` 在
[`emitLlvm` 分支](../src/main.cpp#L288-L290) 调 `writeLlvmIr` 后结束；`-S` 分支直接调用
[`selectAArch64Instructions`](../src/main.cpp#L292)，没有调用 clang、LLVM library 或
外部汇编生成器。最终 `.s` 的 module 入口是
[`writeAArch64Assembly`](../src/backend/aarch64/aarch64_emitter.cpp#L5)。

### 15.2 “为什么需要 MIR 和 SSA CFG 两层？”

MIR 保留 `While/If/Block` 和高层 vector/parallel 节点，适合证明循环形状、private scalar、
reduction 和 affine memory partition；SSA CFG 把 merge 和数据流显式化，适合 SCCP、CSE、
LICM、induction 与 DCE。若只保留 CFG，高层 Pass 要反复从 backedge 恢复结构；若只保留
MIR，跨块值等价和 liveness 又不够精确。两层不是重复，而是分别保存不同抽象信息。

### 15.3 “phi 是怎么产生和消除的？”

产生：sealed-block SSA 的
[`readVariable`](../src/cfg/cfg_lowering_function.cpp#L118-L147) 在多前驱或未封闭 block
按需创建 phi，`sealBlock` 后补 incoming。简化：
[`eliminateTrivialPhis`](../src/cfg/cfg_opt_common.cpp#L121) 删除唯一值 phi。消除：
[`createPhiEdgeBlocks`](../src/machine/instruction_selector_phi.cpp#L60-L87) 在 predecessor
edge 发射 parallel copy；copy cycle 由第 40-55 行的临时虚拟寄存器打断。

### 15.4 “寄存器分配真的使用 liveness 吗？”

是。完整数据流方程在
[`register_allocation.cpp:117-155`](../src/machine/register_allocation.cpp#L117-L155)，干涉图
逆序扫描在第 161-195 行。一个 definition 与该点所有同 bank live value 建边；call 点的
live value 另记 `liveAcrossCall`。图着色不是按虚拟寄存器编号轮转，也不是简单线性扫描。

### 15.5 “spill 如何保证复杂指令仍然可编码？”

着色失败只在 allocation map 标记 spill；frame layout 给它稳定 slot。Emitter 的
[`readOperand`](../src/backend/aarch64/aarch64_emit_address.cpp#L259) 把 spilled use 载入
保留 scratch，`definitionRegister` 为 spilled def 选择 scratch，指令结束后提交到 slot。
scratch 不属于可着色颜色集，所以不会和普通 value 冲突。

### 15.6 “自动并行为什么正确？”

必须依次满足 canonical induction、无 escaping control、scalar private/reduction、跨迭代
memory partition、call purity 和 alias 证明。指针参数默认 may-alias；只有闭世界所有调用
点都证明 concrete objects distinct 才放宽。Outline 后仍有 runtime trip threshold 和顺序
fallback；模加不确定范围时还保存状态并在失败后恢复原循环。关键入口是
[`markParallelStmt`](../src/mir/mir_pass_parallel_alias.cpp#L194) 与
[`outlineParallelLoop`](../src/mir/mir_pass_parallel_outline.cpp#L5)。

### 15.7 “向量化是否改变浮点归约顺序？”

普通连续 float AXPY/div-add 可以逐 lane 向量化，因为每个元素独立；涉及同一 accumulator
的浮点 reduction 不做非法 reassociation。行 kernel 保持每个输出元素原有 k 顺序。整数
i32 kernel 可使用语言规定的 32 位环绕语义，但仍需证明地址和 reduction 关系。

### 15.8 “常数除法为什么不是错误的模逆元？”

[`emitSignedConstantQuotient`](../src/backend/aarch64/aarch64_emit_scalar.cpp#L55) 使用精确
signed magic division：高半乘法近似 quotient 后做符号和 shift 修正，结果与向零截断除法
一致。余数再按 `x-q*d` 求得。只有在先证明 exact-divisibility 的场景才可直接移位；一般
整数除法没有用模逆元替换。

### 15.9 “哪些优化是目标相关的？”

MIR 和 CFG 大部分目标无关；A53 特性主要位于 MachineIR 和 emitter：

- 32 KiB L1D 友好的连续行 kernel；
- 顺序双发射下拉开 load-use 的 block-local scheduler；
- AArch64 shifted address、`madd/msub/csel/tbz`；
- NEON 128-bit kernel；
- `ldp/stp` 和 Cortex-A53 指令成本选择。

Apple Silicon target 主要用于本机功能验证，不用其乱序核心的局部计时决定 A53 调度顺序。

### 15.10 “如何证明不是针对测试用例？”

检查每个 Pass 的 trigger：它们读取 IR opcode、类型、控制流、常量、闭世界调用图、alias
和范围证明，不读取源文件名、用户函数名、测试输入文件或 expected output。合规脚本
[`check_optimizer_compliance.sh`](../scripts/check_optimizer_compliance.sh) 扫描优化源码，
执行脚本 [`run_optimizer_compliance_tests.sh`](../scripts/run_optimizer_compliance_tests.sh)
用通用变体检查 proof metadata 和运行结果。

## 16. 重要源码行快速索引

| 问题 | 首选源码入口 |
|---|---|
| 完整编译路径 | [`src/main.cpp:249-297`](../src/main.cpp#L249-L297) |
| AST/语义入口 | [`parser.cpp:24`](../src/frontend/parser.cpp#L24)、[`semantic.cpp:38`](../src/frontend/semantic.cpp#L38) |
| MIR 数据结构 | [`ir.h:26-134`](../src/mir/ir.h#L26-L134) |
| MIR 构建 | [`ir_builder.cpp:261`](../src/mir/ir_builder.cpp#L261) |
| Pass 接口和 pipeline | [`mir_passes.h:11-38`](../src/mir/mir_passes.h#L11-L38)、[`mir_passes.cpp:26-71`](../src/mir/mir_passes.cpp#L26-L71) |
| O1 MIR 顺序和默认集合 | [`mir_pass_registry.cpp:44-91`](../src/mir/mir_pass_registry.cpp#L44-L91)、[`248-260`](../src/mir/mir_pass_registry.cpp#L248-L260) |
| MIR 通用副作用/read-write helper | [`mir_pass_common.cpp`](../src/mir/mir_pass_common.cpp#L85) |
| SSA 构造 | [`cfg_lowering_function.cpp:118-168`](../src/cfg/cfg_lowering_function.cpp#L118-L168) |
| CFG verifier | [`cfg_format.cpp`](../src/cfg/cfg_format.cpp#L1) |
| CFG O1 driver | [`cfg_optimizations.cpp:27-108`](../src/cfg/cfg_optimizations.cpp#L27-L108) |
| SCCP lattice | [`cfg_opt_sccp.cpp:122-239`](../src/cfg/cfg_opt_sccp.cpp#L122-L239) |
| 循环/LICM | [`cfg_opt_loop_analysis.cpp:52`](../src/cfg/cfg_opt_loop_analysis.cpp#L52) |
| 指令选择 | [`instruction_selection.cpp:7`](../src/machine/instruction_selection.cpp#L7) |
| phi 消除 | [`instruction_selector_phi.cpp:9-87`](../src/machine/instruction_selector_phi.cpp#L9-L87) |
| Machine pre/post-RA driver | [`machine_optimizations.cpp`](../src/machine/machine_optimizations.cpp#L5) |
| liveness/graph coloring | [`register_allocation.cpp:117-297`](../src/machine/register_allocation.cpp#L117-L297) |
| adaptive allocation/frame | [`register_allocation.cpp:320-469`](../src/machine/register_allocation.cpp#L320-L469) |
| A53 scheduler | [`machine_opt_scheduler.cpp:172`](../src/machine/machine_opt_scheduler.cpp#L172) |
| 汇编总入口 | [`aarch64_emitter.cpp:5`](../src/backend/aarch64/aarch64_emitter.cpp#L5) |
| 地址/立即数/成对访存 | [`aarch64_emit_address.cpp`](../src/backend/aarch64/aarch64_emit_address.cpp#L10) |
| 常数除法与 select | [`aarch64_emit_scalar.cpp`](../src/backend/aarch64/aarch64_emit_scalar.cpp#L55) |
| pthread runtime | [`aarch64_module_emitter.cpp:51`](../src/backend/aarch64/aarch64_module_emitter.cpp#L51) |

本文档以仓库当前源码为准。评审前若修改优化代码，应重新运行文档中的
pass 数量、默认 pipeline、行号链接和全量测试检查。
