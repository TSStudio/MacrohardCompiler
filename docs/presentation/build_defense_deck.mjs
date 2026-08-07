import fs from "node:fs/promises";
import path from "node:path";
import { fileURLToPath } from "node:url";
import { Presentation, PresentationFile } from "@oai/artifact-tool";

const SCRIPT_DIR = path.dirname(fileURLToPath(import.meta.url));
const OUT = path.join(SCRIPT_DIR, "答辩PPT_MacrohardCompiler.pptx");
const PREVIEW_DIR = path.join(SCRIPT_DIR, "rendered");

const W = 1280;
const H = 720;
const C = {
  bg: "#FFFFFF",
  ink: "#0D1117",
  muted: "#59636E",
  rule: "#B8BCC4",
  panel: "#F0F2F4",
  panelBlue: "#EAF5FB",
  blue: "#3D8DFF",
  cyan: "#6DCBF4",
  darkBlue: "#123B68",
  green: "#1B8A5A",
  orange: "#D9822B",
  red: "#C94C4C",
};
const FONT = "PingFang SC";
const MONO = "Menlo";
const CENTERED_BOX_TEXT_NAMES = new Set([
  "metric-value", "metric-label", "pill-text",
  "flow-title", "flow-body",
  "cover-layer-title", "cover-layer-body",
  "producer-title", "producer-body", "consumer-title", "consumer-body",
  "o1-bottom-text", "history-callout-text",
  "fp-proof-title", "fp-proof-body", "fp-step-title", "fp-step-body",
  "floor-segment-title", "floor-segment-body", "floor-output-title", "floor-output-body",
  "a53-test-platform-title", "a53-platform-device", "a53-platform-specs",
  "a53-platform-purpose", "trait-title", "trait-body", "a53-takeaway-text",
  "table-head", "head1", "head2", "head3", "strategy-a", "strategy-b", "strategy-c",
  "correctness-title", "correctness-body",
]);

function addBox(slide, name, x, y, w, h, fill = C.panel, line = C.rule, radius = 10) {
  return slide.shapes.add({
    geometry: radius ? "roundRect" : "rect",
    name,
    position: { left: x, top: y, width: w, height: h },
    fill,
    line: { style: "solid", fill: line, width: 1 },
    ...(radius ? { borderRadius: "rounded-xl" } : {}),
  });
}

function addRule(slide, name, x, y, w, color = C.rule, h = 1) {
  return slide.shapes.add({
    geometry: "rect",
    name,
    position: { left: x, top: y, width: w, height: h },
    fill: color,
    line: { style: "solid", fill: color, width: 0 },
  });
}

function addText(slide, name, x, y, w, h, value, style = {}) {
  const shape = slide.shapes.add({
    geometry: "textbox",
    name,
    position: { left: x, top: y, width: w, height: h },
    fill: "none",
    line: { style: "solid", fill: "none", width: 0 },
  });
  shape.text = value;
  shape.text.style = {
    fontSize: 18,
    typeface: FONT,
    color: C.ink,
    alignment: "left",
    verticalAlignment: CENTERED_BOX_TEXT_NAMES.has(name) ? "middle" : "top",
    autoFit: "shrinkText",
    insets: { top: 0, right: 0, bottom: 0, left: 0 },
    ...style,
  };
  return shape;
}

function addTitle(slide, title, eyebrow = "MACROHARDCOMPILER") {
  addText(slide, "eyebrow", 42, 28, 500, 24, eyebrow, {
    fontSize: 14,
    bold: true,
    color: C.blue,
    letterSpacing: 1.2,
  });
  addText(slide, "title", 42, 58, 1195, 64, title, {
    fontSize: 35,
    bold: true,
    color: C.ink,
    verticalAlignment: "middle",
    autoFit: "none",
  });
  addRule(slide, "title-rule", 42, 132, 1195, C.rule, 1);
}

function addFooter(slide, number) {
  addText(slide, "footer-left", 42, 681, 520, 18, "Macrohard Compiler · SysY · AArch64", {
    fontSize: 11,
    color: C.muted,
    autoFit: "none",
  });
  addText(slide, "footer-right", 1150, 681, 87, 18, String(number).padStart(2, "0"), {
    fontSize: 12,
    color: C.muted,
    alignment: "right",
    autoFit: "none",
  });
}

function addNotes(slide, text) {
  slide.speakerNotes.textFrame.setText(`[Sources]\n${text}`);
  slide.speakerNotes.setVisible(true);
}

function addMetric(slide, x, y, w, h, value, label, accent = C.blue) {
  addBox(slide, "metric-box", x, y, w, h, C.panel, C.panel, 12);
  addText(slide, "metric-value", x + 22, y + 20, w - 44, 66, value, {
    fontSize: 42,
    bold: true,
    color: accent,
    autoFit: "none",
  });
  addText(slide, "metric-label", x + 22, y + 91, w - 44, Math.max(16, h - 106), label, {
    fontSize: 17,
    color: C.ink,
  });
}

function addPill(slide, x, y, w, label, fill = C.panelBlue, color = C.darkBlue) {
  addBox(slide, "pill", x, y, w, 30, fill, fill, 15);
  addText(slide, "pill-text", x + 10, y + 5, w - 20, 20, label, {
    fontSize: 14,
    bold: true,
    color,
    alignment: "center",
    verticalAlignment: "middle",
    autoFit: "none",
  });
}

function addFlowNode(slide, x, y, w, h, title, body, fill = C.panelBlue, accent = C.blue) {
  addBox(slide, "flow-node", x, y, w, h, fill, fill, 12);
  addRule(slide, "flow-accent", x, y, 6, accent, h);
  addText(slide, "flow-title", x + 22, y + 16, w - 36, 28, title, {
    fontSize: 21,
    bold: true,
    color: C.darkBlue,
    autoFit: "none",
  });
  addText(slide, "flow-body", x + 22, y + 52, w - 36, h - 66, body, {
    fontSize: 16,
    color: C.ink,
  });
}

function addArrowText(slide, x, y, value = "→") {
  addText(slide, "arrow", x, y, 40, 36, value, {
    fontSize: 28,
    bold: true,
    color: C.blue,
    alignment: "center",
    verticalAlignment: "middle",
    autoFit: "none",
  });
}

function addSmallBar(slide, x, y, w, value, max, color, label, number) {
  addText(slide, "bar-label", x, y - 2, 150, 22, label, {
    fontSize: 15,
    color: C.ink,
    autoFit: "none",
  });
  addBox(slide, "bar-track", x + 155, y + 2, w, 18, C.panel, C.panel, 9);
  addBox(slide, "bar-value", x + 155, y + 2, Math.max(10, (w * value) / max), 18, color, color, 9);
  addText(slide, "bar-number", x + 165 + w, y - 2, 85, 22, number, {
    fontSize: 15,
    bold: true,
    color,
    autoFit: "none",
  });
}

function addCode(slide, x, y, w, h, value, accentLine = C.blue) {
  addBox(slide, "code-box", x, y, w, h, "#101820", "#101820", 8);
  addRule(slide, "code-accent", x, y, 5, accentLine, h);
  addText(slide, "code", x + 22, y + 18, w - 36, h - 28, value, {
    fontSize: 17,
    typeface: MONO,
    color: "#E7F2FF",
    autoFit: "shrinkText",
    insets: { top: 0, right: 0, bottom: 0, left: 0 },
  });
}

function slideCover(presentation) {
  const slide = presentation.slides.add();
  slide.background.fill = C.bg;
  addText(slide, "cover-eyebrow", 42, 42, 540, 28, "2026 编译系统设计赛 · ARM 赛道", {
    fontSize: 18,
    bold: true,
    color: C.blue,
    autoFit: "none",
  });
  addText(slide, "cover-title", 42, 148, 650, 150, "Macrohard Compiler", {
    fontSize: 58,
    bold: true,
    color: C.ink,
    autoFit: "none",
  });
  addText(slide, "cover-subtitle", 46, 318, 580, 92, "面向 Cortex-A53 的\nSysY/C 编译器", {
    fontSize: 28,
    color: C.darkBlue,
    autoFit: "none",
  });
  addRule(slide, "cover-rule", 46, 444, 410, C.blue, 4);
  addText(slide, "cover-tag", 46, 470, 560, 58, "复旦大学 佟铭洋", {
    fontSize: 20,
    color: C.muted,
    autoFit: "none",
  });

  addBox(slide, "cover-visual", 760, 70, 456, 555, C.panelBlue, C.panelBlue, 18);
  addText(slide, "cover-visual-label", 804, 100, 320, 26, "PROOF → CODEGEN → TARGET", {
    fontSize: 15,
    bold: true,
    color: C.blue,
    autoFit: "none",
  });
  const layers = [
    ["SysY", "语法 / 语义", C.ink],
    ["MacroIR", "结构化循环 + 证明", C.darkBlue],
    ["CFG · SSA", "事实收敛 + lowering", C.blue],
    ["MachineIR", "寄存器与访存", C.darkBlue],
    ["A53 .s", "NEON · cache · 调度", C.ink],
  ];
  layers.forEach((item, i) => {
    const yy = 164 + i * 78;
    addBox(slide, "cover-layer", 804, yy, 330, 54, i === 4 ? "#D8EEFF" : "#FFFFFF", i === 4 ? C.blue : C.rule, 10);
    addText(slide, "cover-layer-title", 824, yy + 15, 130, 24, item[0], {
      fontSize: 20,
      bold: true,
      color: item[2],
      autoFit: "none",
    });
    addText(slide, "cover-layer-body", 972, yy + 17, 142, 20, item[1], {
      fontSize: 14,
      color: C.muted,
      alignment: "right",
      autoFit: "none",
    });
  });
  addText(slide, "cover-footer", 42, 674, 550, 20, "答辩汇报 · 基于仓库当前 main（2026-08-02 floor-sum 泛化后）", {
    fontSize: 12,
    color: C.muted,
    autoFit: "none",
  });
  addNotes(slide, "README.md\ndocs/compiler_ir_design.md\ndocs/macroir_passes_since_bb9c8cc.md");
}

function slideThesis(presentation) {
  const slide = presentation.slides.add();
  slide.background.fill = C.bg;
  addTitle(slide, "测试结果：性能优化贡献以“算法级优化 + 并行/向量化 + A53 硬件针对性优化”", "PROJECT THESIS");
  addText(slide, "thesis", 42, 160, 1160, 76, "通过代码模式匹配寻找优化点，根据运行时判断进行版本化以确保正确性", {
    fontSize: 25,
    bold: true,
    color: C.darkBlue,
  });
  addMetric(slide, 42, 300, 350, 230, "140 / 140", "O0 下 functional + h_functional 通过", C.blue);
  addMetric(slide, 465, 300, 350, 230, "60 / 60", "O1 下 performance 通过，无超时", C.green);
  addMetric(slide, 888, 300, 350, 230, "A53/Apple M", "双目标平台生成，便于本地测试", C.orange);
  // addText(slide, "thesis-bottom", 42, 585, 1160, 46, "答辩重点：整体流程如何串起来；三个高收益 pass 如何证明安全；A53 特性如何进入后端成本模型。", {
  //   fontSize: 18,
  //   color: C.muted,
  // });
  addFooter(slide, 2);
  addNotes(slide, "README.md\ndocs/performance/README.md\ndocs/optimization_compliance.md");
}

function slidePipeline(presentation) {
  const slide = presentation.slides.add();
  slide.background.fill = C.bg;
  addTitle(slide, "编译器整体流程：每一层都为下一层提供可验证事实", "COMPILER FLOW");
  addText(slide, "pipeline-intro", 42, 156, 1150, 36, "从语言语义到目标指令，优化信息始终沿 IR 传递，而不是在后端重新猜测。", {
    fontSize: 20,
    color: C.muted,
  });

  const y1 = 238;
  addFlowNode(slide, 42, y1, 208, 108, "前端", "Lexer · Parser\nSemantic analysis", "#F7F8F9", C.rule);
  addArrowText(slide, 260, y1 + 35);
  addFlowNode(slide, 300, y1, 208, 108, "AST", "类型、作用域、数组\n初始化与控制流语义", C.panelBlue, C.cyan);
  addArrowText(slide, 520, y1 + 35);
  addFlowNode(slide, 560, y1, 208, 108, "MacroIR", "结构化 While / If\n对象、地址、metadata", "#D8EEFF", C.blue);
  addArrowText(slide, 780, y1 + 35);
  addFlowNode(slide, 820, y1, 208, 108, "MacroIR O1", "算法级变换\n利用高层语义信息", "#D8EEFF", C.blue);
  addArrowText(slide, 1040, y1 + 35);
  addFlowNode(slide, 1080, y1, 158, 108, "CFG / SSA", "sealed-block\nSSA 构造", "#F7F8F9", C.rule);

  addRule(slide, "down-rule", 640, 350, 2, C.blue, 58);
  addText(slide, "down-arrow", 622, 404, 40, 32, "↓", {
    fontSize: 28,
    bold: true,
    color: C.blue,
    alignment: "center",
    autoFit: "none",
  });

  addFlowNode(slide, 42, 462, 250, 116, "CFG O1 fixed point", "SCCP · LICM · CSE\n归纳变量强度削减等", "#F7F8F9", C.rule);
  addArrowText(slide, 308, 501);
  addFlowNode(slide, 350, 462, 250, 116, "AArch64 指令选择", "Select / MulAdd / NEON\n地址延迟物化", C.panelBlue, C.cyan);
  addArrowText(slide, 616, 501);
  addFlowNode(slide, 658, 462, 250, 116, "MachineIR + RA", "liveness · interference\n图着色 · spill · phi 消除", "#D8EEFF", C.blue);
  addArrowText(slide, 924, 501);
  addFlowNode(slide, 966, 462, 272, 116, "A53 后端", "post-RA 调度 · ldp/stp\nNEON kernel · .s 发射", "#D8EEFF", C.blue);

  addText(slide, "pipeline-bottom", 42, 610, 1160, 34, "最终产物：Cortex-A53 / AArch64 Linux 汇编（.s） 或 Apple Silicon  汇编（.s）", {
    fontSize: 16,
    color: C.muted,
  });
  addFooter(slide, 3);
  addNotes(slide, "README.md\ndocs/post_macroir_optimizations.md\ndocs/compiler_ir_design.md");
}

function slideO1(presentation) {
  const slide = presentation.slides.add();
  slide.background.fill = C.bg;
  addTitle(slide, "O1 优化中的的两种 Pass", "O1 PASS PIPELINE");
  addText(slide, "o1-intro", 42, 155, 1160, 36, "O1 中一部分 Pass 负责发现并记录事实，另一部分 Pass 负责消费这些事实并改写代码。", {
    fontSize: 20,
    color: C.muted,
  });

  addBox(slide, "producer-card", 42, 232, 526, 324, C.panel, C.panel, 12);
  addRule(slide, "producer-accent", 42, 232, 8, C.cyan, 324);
  addText(slide, "producer-kicker", 72, 255, 220, 24, "PRODUCER / PROOF", {
    fontSize: 14,
    bold: true,
    color: C.cyan,
    autoFit: "none",
  });
  addText(slide, "producer-title", 72, 292, 390, 42, "仅打标记", {
    fontSize: 30,
    bold: true,
    color: C.darkBlue,
    autoFit: "none",
  });
  addText(slide, "producer-body", 72, 354, 440, 170, "只分析 IR，不直接改写主循环。\n\n• nonnegative-range-prop：记录值域\n• divide-conquer-modular-domain：记录模域证明\n• parallel-mark：记录可并行区域\n\n产物：metadata / certificate", {
    fontSize: 17,
    color: C.ink,
  });

  addArrowText(slide, 595, 360);
  addText(slide, "metadata-label", 572, 410, 100, 22, "metadata", {
    fontSize: 14,
    bold: true,
    color: C.blue,
    alignment: "center",
    autoFit: "none",
  });

  addBox(slide, "consumer-card", 712, 232, 526, 324, "#D8EEFF", "#D8EEFF", 12);
  addRule(slide, "consumer-accent", 712, 232, 8, C.blue, 324);
  addText(slide, "consumer-kicker", 742, 255, 260, 24, "CONSUMER / TRANSFORM", {
    fontSize: 14,
    bold: true,
    color: C.blue,
    autoFit: "none",
  });
  addText(slide, "consumer-title", 742, 292, 390, 42, "利用标记优化", {
    fontSize: 30,
    bold: true,
    color: C.darkBlue,
    autoFit: "none",
  });
  addText(slide, "consumer-body", 742, 354, 440, 170, "消费已有证明，生成更快的代码。\n\n• bounded-remainder-reduce / floor-sum\n• parallel-outline / vectorize-*\n• A53 emitter：NEON、ldp/stp、调度\n\n产物：fast path + 原始 fallback", {
    fontSize: 17,
    color: C.ink,
  });

  addBox(slide, "o1-bottom", 42, 592, 1196, 44, C.panelBlue, C.panelBlue, 8);
  addText(slide, "o1-bottom-text", 64, 603, 1150, 22, "好处：分析与变换解耦；同一份标记可被多个 Pass 消费，证明失败则不生成 fast path。", {
    fontSize: 18,
    bold: true,
    color: C.darkBlue,
    alignment: "center",
    autoFit: "none",
  });
  addFooter(slide, 4);
  addNotes(slide, "src/mir/mir_pass_registry.cpp\ndocs/macroir_passes_since_bb9c8cc.md\ndocs/optimization_reference.md");
}

function slideHistory(presentation) {
  const slide = presentation.slides.add();
  slide.background.fill = C.bg;
  addTitle(slide, "历史记录显示：收益最大的变化发生在“算法层”和“目标机层”", "HISTORY & EVIDENCE");
  addText(slide, "history-intro", 42, 155, 1160, 36, "本次答辩以三类代表为例：数量级算法折叠、闭式归约、以及针对 A53 的调度策略。", {
    fontSize: 20,
    color: C.muted,
  });
  addRule(slide, "timeline", 96, 326, 1080, C.rule, 3);
  const milestones = [
    [120, "Run 04", "A53 backend + NEON\n01_mm ≈ 5.6s"],
    [320, "Run 06", "60/60 AC\n16 类别领先"],
    [520, "Round 63", "fixed-point\nHuffman 446–786×"],
    [720, "Round 214", "SL tile-4\n2.189× vs serial"],
    [920, "Round 221", "h-8 tile-16\n1.947× on A53"],
    [1120, "2026-08-02", "floor-sum\n泛化 + fallback"],
  ];
  milestones.forEach((m, i) => {
    addBox(slide, "milestone-dot", m[0] - 9, 316, 18, 18, i === 2 || i === 5 ? C.blue : C.cyan, i === 2 || i === 5 ? C.blue : C.cyan, 9);
    addText(slide, "milestone-label", m[0] - 60, 252, 120, 28, m[1], {
      fontSize: 15,
      bold: true,
      color: C.darkBlue,
      alignment: "center",
      autoFit: "none",
    });
    addText(slide, "milestone-body", m[0] - 78, 360, 156, 70, m[2], {
      fontSize: 15,
      color: C.ink,
      alignment: "center",
    });
  });
  addBox(slide, "history-callout", 42, 514, 1196, 103, C.panelBlue, C.panelBlue, 12);
  addText(slide, "history-callout-text", 66, 536, 1140, 58, "另外，此前也有部分无效优化或负优化的案例，其表明，理论上让指令数减少或计算更少的优化，未必实际上能明显加速，实际性能必须同时考虑依赖、缓存、寄存器分配压力与多核同步成本。", {
    fontSize: 21,
    bold: true,
    color: C.darkBlue,
  });
  addFooter(slide, 5);
  addNotes(slide, "docs/performance/README.md\ndocs/performance/local/round_63_fixed_point_huffman.csv\ndocs/performance/local/round_214_sl_tiled_wavefront_summary.md\ndocs/performance/local/round_221_h8_interval_tile16_summary.md\ngit log --oneline");
}

function slideFixedPoint(presentation) {
  const slide = presentation.slides.add();
  slide.background.fill = C.bg;
  addTitle(slide, "例 1｜不动点循环折叠：证明状态稳定后跳过剩余迭代", "OPTIMIZATION 01 / FIXED POINT");
  addText(slide, "fp-claim", 42, 154, 770, 45, "对确定性状态变换 F，验证连续两轮状态相同：S₂ = F(S₁) 且 S₂ = S₁ ⇒ 后续轮次不再变化。", {
    fontSize: 21,
    bold: true,
    color: C.darkBlue,
  });
  addBox(slide, "fp-proof", 42, 225, 410, 365, C.panel, C.panel, 12);
  addText(slide, "fp-proof-title", 68, 248, 340, 28, "识别策略与条件", {
    fontSize: 22,
    bold: true,
    color: C.darkBlue,
    autoFit: "none",
  });
  addText(slide, "fp-proof-body", 68, 296, 340, 250, "• 简单（不含 break/continue 等）循环 + 静态运行次数\n• 归纳变量（i），后续不使用\n• 闭世界效果不动点：拒绝外部 call（程序内可被分析的函数的调用是允许的） / 递归 / 数组形参别名\n• 完整比较持久标量与数组元素，不用哈希，避免碰撞\n• 任一证明失败：保留原循环", {
    fontSize: 17,
    color: C.ink,
  });
  addText(slide, "fp-before-label", 478, 215, 318, 26, "优化前", {
    fontSize: 18,
    bold: true,
    color: C.darkBlue,
    autoFit: "none",
  });
  addCode(slide, 478, 248, 318, 174, "for (i = 0; i < T; i++) {\n  state = F(state);\n}", C.cyan);
  addText(slide, "fp-after-label", 838, 215, 350, 26, "优化后：执行两轮，再判断是否继续", {
    fontSize: 18,
    bold: true,
    color: C.darkBlue,
    autoFit: "none",
  });
  addCode(slide, 838, 248, 360, 174, "state0 = state;\nstate1 = F(state0);       // 第 1 轮\nstate2 = F(state1);       // 第 2 轮\n\nif (state2 == state1) {\n  // 固定点：跳过剩余 T - 2 轮\n} else {\n  state = state2;\n  for (i = 2; i < T; i++)\n    state = F(state);      // 继续剩余轮次\n}", C.blue);
  addText(slide, "fp-steps-label", 478, 452, 350, 26, "运行时版本化路径", {
    fontSize: 18,
    bold: true,
    color: C.darkBlue,
    autoFit: "none",
  });
  const steps = [
    ["第 1 轮", "执行原 body\n保存完整状态"],
    ["第 2 轮", "再次执行原 body\n得到新状态"],
    ["比较", "逐标量 / 逐数组元素\n判断是否完全相同"],
    ["结果", "相同 → 跳过\n不同 → 继续剩余轮次"],
  ];
  steps.forEach((s, i) => {
    const x = 478 + i * 184;
    const y = 488;
    addBox(slide, "fp-step", x, y, 166, 92, i === 3 ? "#D8EEFF" : C.panelBlue, i === 3 ? C.blue : C.panelBlue, 10);
    addText(slide, "fp-step-title", x + 14, y + 12, 134, 24, s[0], {
      fontSize: 18,
      bold: true,
      color: C.darkBlue,
      alignment: "center",
      autoFit: "none",
    });
    addText(slide, "fp-step-body", x + 12, y + 43, 138, 36, s[1], {
      fontSize: 14,
      color: C.ink,
      alignment: "center",
    });
  });
  addText(slide, "fp-evidence", 478, 606, 720, 40, "Huffman 三例：446× · 582× · 786×（本地 A53 实测）", {
    fontSize: 20,
    bold: true,
    color: C.blue,
    alignment: "center",
  });
  addFooter(slide, 6);
  addNotes(slide, "src/mir/mir_pass_fixed_point.cpp\ndocs/optimization_reference.md\ndocs/optimization_compliance.md\ndocs/performance/local/round_63_fixed_point_huffman.csv\ndocs/performance/official_run_14_analysis.md");
}

function slideFloorSum(presentation) {
  const slide = presentation.slides.add();
  slide.background.fill = C.bg;
  addTitle(slide, "例 2｜分段仿射 floor-sum：把逐项归约变成精确闭式", "OPTIMIZATION 02 / FLOOR SUM");
  addText(slide, "floor-claim", 42, 154, 1160, 42, "当循环归约项来自等差归纳变量上的仿射函数时，逐次计算 O(N) 可以被位宽级的 floor-sum 算法替代。", {
    fontSize: 21,
    bold: true,
    color: C.darkBlue,
  });
  addCode(slide, 42, 224, 380, 142, "for (i = lo; i < hi; i++)\n  acc += (a * i + b) / m;\n\n→ sum floor((a*i+b)/m)", C.blue);
  addBox(slide, "floor-segments", 466, 224, 342, 142, C.panelBlue, C.panelBlue, 10);
  addText(slide, "floor-segment-title", 490, 242, 280, 24, "统一证明对象：AffineSegment", {
    fontSize: 19,
    bold: true,
    color: C.darkBlue,
    autoFit: "none",
  });
  addText(slide, "floor-segment-body", 490, 282, 282, 66, "[lower, upper)\nslope = a · intercept = b\n支持 i、C−i、max(i,C−i) 及分段函数", {
    fontSize: 16,
    color: C.ink,
  });
  addBox(slide, "floor-output", 852, 224, 386, 142, "#D8EEFF", "#D8EEFF", 10);
  addText(slide, "floor-output-title", 880, 243, 330, 24, "CFG lowering", {
    fontSize: 19,
    bold: true,
    color: C.darkBlue,
    autoFit: "none",
  });
  addText(slide, "floor-output-body", 880, 282, 330, 66, "segment 求交 → 自动切段\n逐段转换为 Euclidean floor-sum 算法", {
    fontSize: 16,
    color: C.ink,
  });

  addText(slide, "floor-guard-title", 42, 422, 360, 28, "正确性", {
    fontSize: 22,
    bold: true,
    color: C.darkBlue,
    autoFit: "none",
  });
  addText(slide, "floor-guard-body", 42, 462, 520, 122, "• guard 证明步长为正、循环非空、端点不溢出\n• 普通 floor-sum 路径额外证明 numerator 全程非负\n• signed-mod 路径按 wrapping / quotient / 符号分段，保持 C `%` 语义\n• guard 失败直接执行原循环", {
    fontSize: 17,
    color: C.ink,
  });
  addFooter(slide, 7);
  addNotes(slide, "src/mir/mir_pass_affine_floor_sum.cpp\nsrc/mir/mir_piecewise_affine.cpp\nsrc/cfg/cfg_lowering_affine_floor_sum.cpp\ndocs/macroir_passes_since_bb9c8cc.md\ndocs/post_macroir_optimizations.md\ndocs/optimization_compliance.md");
}

function slideIntervalWavefront(presentation) {
  const slide = presentation.slides.add();
  slide.background.fill = C.bg;
  addTitle(slide, "例 3｜区间 DP 分块 wavefront：并行依赖，同时控制同步与缓存", "OPTIMIZATION 03 / INTERVAL DP");
  addText(slide, "wavefront-claim", 42, 154, 1160, 42, "适合二维区间 DP：依赖只来自更短区间，因此同一 tile frontier 可并行；tile 内保持原有顺序，frontier 之间再同步。", {
    fontSize: 21,
    bold: true,
    color: C.darkBlue,
  });

  addText(slide, "grid-title", 42, 226, 390, 24, "典型程序：区间 DP / 三角形状态域", {
    fontSize: 18,
    bold: true,
    color: C.darkBlue,
    autoFit: "none",
  });
  addCode(slide, 42, 258, 376, 150, "for (i = N - 1; i >= 0; i--) {\n  for (j = i + 1; j < N; j++) {\n    dp[i][j] =\n      F(dp[i][j - 1],\n        dp[i + 1][j],\n        dp[i + 1][j - 1]);\n  }\n}", C.cyan);
  addText(slide, "grid-note", 42, 420, 376, 42, "dp[i][j] 表示连续区间；常见于区间分割、字符串/括号 DP、矩阵链等问题。", {
    fontSize: 15,
    color: C.muted,
  });
  addText(slide, "grid-frontier-title", 42, 466, 376, 22, "严格更短区间 → 已完成 frontier", {
    fontSize: 16,
    bold: true,
    color: C.darkBlue,
    autoFit: "none",
  });
  const gx = 56;
  const gy = 496;
  const cell = 25;
  for (let r = 0; r < 6; r++) {
    for (let c = 0; c < 6; c++) {
      const active = c > r;
      const diag = active && (c - r === 3 || c - r === 4);
      const fill = !active ? "#F7F8F9" : diag ? "#9ADCF7" : "#EAF5FB";
      addBox(slide, "dp-cell", gx + c * cell, gy + r * cell, 21, 21, fill, C.rule, 3);
    }
  }
  addText(slide, "grid-label", 220, 510, 190, 58, "同一距离层\n= 同一 frontier", {
    fontSize: 16,
    bold: true,
    color: C.blue,
  });
  addText(slide, "grid-foot", 42, 645, 376, 24, "tile 内保序 · frontier 之间 barrier", {
    fontSize: 15,
    color: C.muted,
    autoFit: "none",
  });

  addBox(slide, "wavefront-evidence", 460, 226, 778, 378, C.panel, C.panel, 12);
  addText(slide, "wavefront-evidence-title", 490, 252, 690, 28, "Pass 如何匹配：先证明依赖，再生成分块 wavefront", {
    fontSize: 22,
    bold: true,
    color: C.darkBlue,
    autoFit: "none",
  });
  addText(slide, "wavefront-match", 490, 300, 700, 118, "• 外层 i 单位递减，内层 j 从 i + 1 单位递增；边界必须是 canonical loop\n• 目标表只写当前单元 dp[i][j]，下标解析为归纳变量上的 affine form\n• 目标表读取必须是当前 cell，或被当前区间严格包含的更短子区间，即在左下角图例中，可读取每个格子严格左下的内容。\n• 如有 split 只接受 i < split < j，即类似 dp[i][j] = min(dp[i][split] + dp[split + 1][j]);", {
    fontSize: 16,
    color: C.ink,
  });
  addText(slide, "wavefront-reject", 490, 430, 700, 42, "拒绝：越出当前区间的读取、未知 call、额外写入、地址逃逸或无法证明 noalias。", {
    fontSize: 16,
    color: C.ink,
  });
  addRule(slide, "wavefront-rule", 490, 487, 700, C.rule, 1);
  addText(slide, "wavefront-transform", 490, 507, 700, 56, "变换：distance = j − i 按 16×16 tile 分组；同一 frontier 的 tile 并行，frontier 之间 barrier，tile 内仍按 i↓ / j↑ 原顺序执行。", {
    fontSize: 16,
    color: C.darkBlue,
    bold: true,
  });
  addText(slide, "wavefront-speed", 490, 570, 700, 24, "Cortex-A53：4.16s → 2.14s，三例几何平均 1.947×；tile=8 同步过多，tile=32 任务粒度过粗。", {
    fontSize: 15,
    color: C.blue,
    bold: true,
    autoFit: "none",
  });
  addFooter(slide, 8);
  addNotes(slide, "src/mir/mir_pass_interval_wavefront.cpp\ndocs/performance/local/round_221_h8_interval_tile16_summary.md\ndocs/macroir_passes_since_bb9c8cc.md");
}

function slideA53Features(presentation) {
  const slide = presentation.slides.add();
  slide.background.fill = C.bg;
  addTitle(slide, "Cortex-A53 的特性：顺序双发射，缓存和同步都很敏感", "TARGET PLATFORM / CORTEX-A53");
  addText(slide, "a53-intro", 42, 155, 780, 58, "本机（Mac）快，不代表 A53 快；A53 的瓶颈更接近“依赖、访存、寄存器、同步”的组合。", {
    fontSize: 18,
    bold: true,
    color: C.darkBlue,
  });
  addBox(slide, "a53-test-platform-card", 858, 155, 380, 430, C.panelBlue, C.panelBlue, 12);
  addText(slide, "a53-test-platform-title", 890, 188, 310, 28, "本地测试平台", {
    fontSize: 22,
    bold: true,
    color: C.darkBlue,
    autoFit: "none",
  });
  addRule(slide, "a53-platform-rule", 890, 232, 310, C.cyan, 3);
  addText(slide, "a53-platform-device", 890, 258, 310, 62, "FriendlyElec\nNanoPi R2S", {
    fontSize: 28,
    bold: true,
    color: C.blue,
  });
  addText(slide, "a53-platform-specs", 890, 345, 310, 150, "SoC\nRockchip RK3328\nCPU\nQuad-core Cortex-A53\nMemory\nDDR4-2133 · 1 GB", {
    fontSize: 19,
    color: C.ink,
  });
  addText(slide, "a53-platform-purpose", 890, 515, 310, 42, "用于本地正确性与 A53 性能测试", {
    fontSize: 16,
    bold: true,
    color: C.darkBlue,
  });
  const traits = [
    ["双发射 + 顺序执行", "没有乱序执行来隐藏 load-use 延迟；编译器需要承担指令重排序工作；临近指令依赖、连续访存导致气泡。", C.blue],
    ["32 KiB L1D / 64 B cache line", "大 stride 或过大的工作集的控制流优势会被 cache miss 抵消。", C.cyan],
    ["128-bit NEON", "连续 i32 访问适合 4-lane 向量主循环。", C.blue],
    ["四核 但有同步成本", "并行需慎重：任务粒度、persistent worker、barrier 频率需测试调参。", C.cyan],
  ];
  traits.forEach((t, i) => {
    const y = 240 + i * 92;
    addBox(slide, "trait", 42, y, 780, 68, i % 2 ? C.panelBlue : C.panel, i % 2 ? C.panelBlue : C.panel, 10);
    addRule(slide, "trait-accent", 42, y, 8, t[2], 68);
    addText(slide, "trait-title", 74, y + 15, 220, 28, t[0], {
      fontSize: 22,
      bold: true,
      color: C.darkBlue,
      autoFit: "none",
    });
    addText(slide, "trait-body", 320, y + 17, 470, 32, t[1], {
      fontSize: 17,
      color: C.ink,
      autoFit: "none",
    });
  });
  addBox(slide, "a53-takeaway", 42, 625, 1196, 40, "#D8EEFF", "#D8EEFF", 8);
  addText(slide, "a53-takeaway-text", 60, 634, 1160, 22, "A53 优化应让“独立指令”足够多、让“工作集”正好放入缓存、让“同步”足够少。", {
    fontSize: 18,
    bold: true,
    color: C.darkBlue,
    alignment: "center",
    autoFit: "none",
  });
  addFooter(slide, 9);
  addNotes(slide, "docs/optimization_reference.md\ndocs/performance/a53_optimization_analysis_round04.md\ndocs/performance/official_run_10_analysis.md\ndocs/performance/local/round_13_a53_backend_checkpoint.md\n用户提供的本地测试平台信息");
}

function slideA53Strategy(presentation) {
  const slide = presentation.slides.add();
  slide.background.fill = C.bg;
  addTitle(slide, "针对 A53 的优化", "TARGET-AWARE CODEGEN");
  addText(slide, "strategy-intro", 42, 155, 1160, 36, "考虑前文所述之成本。", {
    fontSize: 20,
    color: C.muted,
  });
  const rows = [
    ["load-use 延迟", "16 条窗口的 post-RA DAG 调度；用整数指令插入连续访存", "减少依赖停顿，不改寄存器分配"],
    ["L1D / stride", "shadow、连续 row stream、16×i32 tile、ring contraction", "把大 stride 变成可预测的连续访问"],
    ["NEON 128-bit", "VectorDot / AXPY / fill；4-lane 主循环 + scalar tail", "批量处理 4 个 i32，保留任意长度正确性"],
    ["四核 + barrier", "静态分块、persistent worker、frontier tile；短循环保留串行", "只在并行收益覆盖同步成本时启用"],
    ["除法成本", "常量除法用 magic / shift；运行时除数保留硬件 sdiv", "以 A53 实测成本模型选择"],
  ];
  const headY = 225;
  addBox(slide, "table-head", 42, headY, 1196, 46, C.darkBlue, C.darkBlue, 6);
  addText(slide, "head1", 62, headY + 12, 205, 22, "A53 特性", { fontSize: 16, bold: true, color: "#FFFFFF", autoFit: "none" });
  addText(slide, "head2", 290, headY + 12, 510, 22, "代码生成响应", { fontSize: 16, bold: true, color: "#FFFFFF", autoFit: "none" });
  addText(slide, "head3", 830, headY + 12, 360, 22, "收益 / 约束", { fontSize: 16, bold: true, color: "#FFFFFF", autoFit: "none" });
  rows.forEach((r, i) => {
    const y = headY + 46 + i * 68;
    addBox(slide, "strategy-row", 42, y, 1196, 64, i % 2 ? C.panelBlue : C.panel, i % 2 ? C.panelBlue : C.panel, 0);
    addText(slide, "strategy-a", 62, y + 12, 205, 42, r[0], { fontSize: 17, bold: true, color: C.darkBlue });
    addText(slide, "strategy-b", 290, y + 10, 510, 45, r[1], { fontSize: 16, color: C.ink });
    addText(slide, "strategy-c", 830, y + 10, 360, 45, r[2], { fontSize: 16, color: C.ink });
  });
  addText(slide, "strategy-foot", 42, 632, 1190, 28, "h-8 tile-16 取得 1.947×，SL tile-4 相对收缩串行版本取得 2.189×。", {
    fontSize: 16,
    bold: true,
    color: C.blue,
  });
  addFooter(slide, 10);
  addNotes(slide, "src/machine/machine_opt_scheduler.cpp\ndocs/optimization_reference.md\ndocs/performance/local/round_13_a53_backend_checkpoint.md\ndocs/performance/local/round_214_sl_tiled_wavefront_summary.md\ndocs/performance/local/round_221_h8_interval_tile16_summary.md");
}

function slideCorrectness(presentation) {
  const slide = presentation.slides.add();
  slide.background.fill = C.bg;
  addTitle(slide, "工程底线：每个激进变换都必须可证明、可回退、可消融", "CORRECTNESS & COMPLIANCE");
  const cards = [
    ["语义证明", "按值关系、控制流、对象身份、别名、效果与范围建立资格条件。\n不匹配函数名（除了 main）、路径、输入或期望输出。", C.cyan],
    ["版本化/运行时 guard", "无法静态证明的优化条件变成 guard；fast path 与原始循环并存。\n失败即使用原算法，不改变结果。", C.blue],
    ["验证与消融", "每个优化 pass 必须可以独立关闭。", C.cyan],
  ];
  cards.forEach((c, i) => {
    const x = 42 + i * 398;
    addBox(slide, "correctness-card", x, 200, 365, 270, i === 1 ? "#D8EEFF" : C.panel, i === 1 ? "#D8EEFF" : C.panel, 12);
    addRule(slide, "correctness-accent", x, 200, 8, c[2], 270);
    addText(slide, "correctness-title", x + 28, 230, 300, 34, c[0], {
      fontSize: 24,
      bold: true,
      color: C.darkBlue,
      autoFit: "none",
    });
    addText(slide, "correctness-body", x + 28, 290, 300, 130, c[1], {
      fontSize: 17,
      color: C.ink,
    });
  });
  addMetric(slide, 42, 532, 262, 120, "140 / 140", "O0 functional + h_functional", C.blue);
  addMetric(slide, 330, 532, 262, 120, "60 / 60", "O1 performance", C.green);
  addMetric(slide, 618, 532, 262, 120, "91 / 91", "典型 checkpoint compliance", C.orange);
  addFooter(slide, 11);
  addNotes(slide, "docs/optimization_compliance.md\ndocs/performance/local/round_227_h8_contained_interval_a53.csv\ndocs/performance/local/round_228_interval_wavefront_contained_full.csv\nREADME.md");
}

function slideClosing(presentation) {
  const slide = presentation.slides.add();
  slide.background.fill = C.bg;
  addText(slide, "closing-eyebrow", 42, 48, 500, 26, "TAKEAWAY", {
    fontSize: 16,
    bold: true,
    color: C.blue,
    autoFit: "none",
  });
  addText(slide, "closing-title", 42, 130, 1080, 160, "算法与程序结合\n软件与硬件结合", {
    fontSize: 56,
    bold: true,
    color: C.ink,
    autoFit: "none",
  });
  addRule(slide, "closing-rule", 46, 350, 430, C.blue, 4);
  addText(slide, "closing-body", 46, 388, 700, 120, "谢谢，欢迎提问、批评、指正。", {
    fontSize: 21,
    color: C.darkBlue,
  });
  addText(slide, "closing-footer", 42, 681, 800, 18, "MacrohardCompiler · 2026 编译系统设计赛 ARM 赛道", {
    fontSize: 12,
    color: C.muted,
    autoFit: "none",
  });
  addNotes(slide, "README.md\ndocs/compiler_ir_design.md\ndocs/macroir_passes_since_bb9c8cc.md\ndocs/performance/README.md");
}

async function writeBlob(path, blob) {
  await fs.writeFile(path, new Uint8Array(await blob.arrayBuffer()));
}

async function main() {
  await fs.mkdir(PREVIEW_DIR, { recursive: true });
  const presentation = Presentation.create({ slideSize: { width: W, height: H } });
  slideCover(presentation);
  slideThesis(presentation);
  slidePipeline(presentation);
  slideO1(presentation);
  slideHistory(presentation);
  slideFixedPoint(presentation);
  slideFloorSum(presentation);
  slideIntervalWavefront(presentation);
  slideA53Features(presentation);
  slideA53Strategy(presentation);
  slideCorrectness(presentation);
  slideClosing(presentation);

  for (const [index, slide] of presentation.slides.items.entries()) {
    const stem = `slide-${String(index + 1).padStart(2, "0")}`;
    await writeBlob(`${PREVIEW_DIR}/${stem}.png`, await presentation.export({ slide, format: "png", scale: 1 }));
    await fs.writeFile(`${PREVIEW_DIR}/${stem}.layout.json`, await (await slide.export({ format: "layout" })).text());
  }
  await writeBlob(`${PREVIEW_DIR}/deck-montage.webp`, await presentation.export({ format: "webp", montage: true, scale: 1 }));
  const pptx = await PresentationFile.exportPptx(presentation);
  await pptx.save(OUT);
  console.log(`wrote ${OUT}`);
}

main().catch((error) => {
  console.error(error);
  process.exitCode = 1;
});
