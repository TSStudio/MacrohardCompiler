#include "aarch64_emitter_internal.h"

#include <array>
#include <stdexcept>
#include <vector>

namespace mc::aarch64_detail {

void FunctionEmitter::emitVectorDotRowRegisterBlock(const MachineInstruction& instruction) {
  moveRegister("x9", readOperand(instruction.operands.at(0), 0),
               MachineValueClass::Gpr64);
  moveRegister("x10", readOperand(instruction.operands.at(1), 1),
               MachineValueClass::Gpr64);
  moveRegister("x11", readOperand(instruction.operands.at(2), 2),
               MachineValueClass::Gpr64);
  moveRegister("w12", readOperand(instruction.operands.at(3), 3),
               MachineValueClass::Gpr32);
  moveRegister("w13", readOperand(instruction.operands.at(4), 4),
               MachineValueClass::Gpr32);
  moveRegister("w14", readOperand(instruction.operands.at(5), 5),
               MachineValueClass::Gpr32);
  out_ << "  sxtw x14, w14\n";
  out_ << "  lsl x14, x14, #2\n";
  out_ << "  mov w17, w13\n";

  std::string block8 = localLabel("dot_row_block8");
  std::string block8Rows = localLabel("dot_row_block8_rows");
  std::string block8Store = localLabel("dot_row_block8_store");
  std::string block4 = localLabel("dot_row_block4");
  std::string block4Rows = localLabel("dot_row_block4_rows");
  std::string block4Store = localLabel("dot_row_block4_store");
  std::string scalar = localLabel("dot_row_scalar");
  std::string scalarRows = localLabel("dot_row_scalar_rows");
  std::string scalarStore = localLabel("dot_row_scalar_store");
  std::string done = localLabel("dot_row_done");

  out_ << "  cmp w13, #8\n";
  out_ << "  b.lt " << block4 << '\n';
  out_ << block8 << ":\n";
  out_ << "  movi v16.4s, #0\n";
  out_ << "  movi v19.4s, #0\n";
  out_ << "  mov x15, x10\n";
  out_ << "  mov x16, x11\n";
  out_ << "  mov w7, w12\n";
  out_ << "  cbz w7, " << block8Store << '\n';
  out_ << block8Rows << ":\n";
  out_ << "  ldr w6, [x16], #4\n";
  out_ << "  ldp q17, q20, [x15]\n";
  out_ << "  dup v18.4s, w6\n";
  out_ << "  add x15, x15, x14\n";
  out_ << "  mla v16.4s, v17.4s, v18.4s\n";
  out_ << "  mla v19.4s, v20.4s, v18.4s\n";
  out_ << "  subs w7, w7, #1\n";
  out_ << "  b.ne " << block8Rows << '\n';
  out_ << block8Store << ":\n";
  out_ << "  stp q16, q19, [x9], #32\n";
  out_ << "  add x10, x10, #32\n";
  out_ << "  sub w13, w13, #8\n";
  out_ << "  cmp w13, #8\n";
  out_ << "  b.ge " << block8 << '\n';

  out_ << block4 << ":\n";
  out_ << "  cmp w13, #4\n";
  out_ << "  b.lt " << scalar << '\n';
  out_ << "  movi v16.4s, #0\n";
  out_ << "  mov x15, x10\n";
  out_ << "  mov x16, x11\n";
  out_ << "  mov w7, w12\n";
  out_ << "  cbz w7, " << block4Store << '\n';
  out_ << block4Rows << ":\n";
  out_ << "  ldr w6, [x16], #4\n";
  out_ << "  ldr q17, [x15]\n";
  out_ << "  dup v18.4s, w6\n";
  out_ << "  add x15, x15, x14\n";
  out_ << "  mla v16.4s, v17.4s, v18.4s\n";
  out_ << "  subs w7, w7, #1\n";
  out_ << "  b.ne " << block4Rows << '\n';
  out_ << block4Store << ":\n";
  out_ << "  str q16, [x9], #16\n";
  out_ << "  add x10, x10, #16\n";
  out_ << "  sub w13, w13, #4\n";

  out_ << scalar << ":\n";
  out_ << "  cbz w13, " << done << '\n';
  out_ << "  mov w6, wzr\n";
  out_ << "  mov x15, x10\n";
  out_ << "  mov x16, x11\n";
  out_ << "  mov w7, w12\n";
  out_ << "  cbz w7, " << scalarStore << '\n';
  out_ << scalarRows << ":\n";
  out_ << "  ldr w5, [x16], #4\n";
  out_ << "  ldr w4, [x15]\n";
  out_ << "  add x15, x15, x14\n";
  out_ << "  madd w6, w4, w5, w6\n";
  out_ << "  subs w7, w7, #1\n";
  out_ << "  b.ne " << scalarRows << '\n';
  out_ << scalarStore << ":\n";
  out_ << "  str w6, [x9], #4\n";
  out_ << "  add x10, x10, #4\n";
  out_ << "  subs w13, w13, #1\n";
  out_ << "  b.ne " << scalar << '\n';
  out_ << done << ":\n";
  std::string destination = definitionRegister(instruction.definition);
  moveRegister(destination, "w17", MachineValueClass::Gpr32);
  commitDefinition(instruction.definition, destination);
}

void FunctionEmitter::emitVectorDotRowA53(const MachineInstruction& instruction) {
  moveRegister("x9", readOperand(instruction.operands.at(0), 0),
               MachineValueClass::Gpr64);
  moveRegister("x10", readOperand(instruction.operands.at(1), 1),
               MachineValueClass::Gpr64);
  moveRegister("x11", readOperand(instruction.operands.at(2), 2),
               MachineValueClass::Gpr64);
  moveRegister("w12", readOperand(instruction.operands.at(3), 3),
               MachineValueClass::Gpr32);
  moveRegister("w13", readOperand(instruction.operands.at(4), 4),
               MachineValueClass::Gpr32);
  moveRegister("w14", readOperand(instruction.operands.at(5), 5),
               MachineValueClass::Gpr32);

  std::string zeroTemp = localLabel("dot_row_a53_zero");
  std::string rows8 = localLabel("dot_row_a53_rows8");
  std::string rows8Block16 = localLabel("dot_row_a53_rows8_block16");
  std::string rows = localLabel("dot_row_a53_rows");
  std::string block8 = localLabel("dot_row_a53_block8");
  std::string block4 = localLabel("dot_row_a53_block4");
  std::string scalar = localLabel("dot_row_a53_scalar");
  std::string nextRow = localLabel("dot_row_a53_next_row");
  std::string copy = localLabel("dot_row_a53_copy");
  std::string copy8 = localLabel("dot_row_a53_copy8");
  std::string copy4 = localLabel("dot_row_a53_copy4");
  std::string copyScalar = localLabel("dot_row_a53_copy_scalar");
  std::string restore = localLabel("dot_row_a53_restore");
  std::string done = localLabel("dot_row_a53_done");

  out_ << "  mov w17, w13\n";
  out_ << "  cmp w13, #0\n";
  out_ << "  b.le " << done << '\n';
  out_ << "  sxtw x2, w14\n";
  out_ << "  lsl x2, x2, #2\n";
  out_ << "  sxtw x14, w13\n";
  out_ << "  lsl x14, x14, #2\n";
  out_ << "  add x14, x14, #15\n";
  out_ << "  and x14, x14, #-16\n";
  out_ << "  sub sp, sp, x14\n";

  out_ << "  movi v16.4s, #0\n";
  out_ << "  mov x15, sp\n";
  out_ << "  mov x16, x14\n";
  out_ << zeroTemp << ":\n";
  out_ << "  str q16, [x15], #16\n";
  out_ << "  subs x16, x16, #16\n";
  out_ << "  b.ne " << zeroTemp << '\n';

  out_ << "  mov x15, x10\n";
  out_ << "  mov x16, x11\n";
  out_ << "  mov w7, w12\n";
  out_ << "  cmp w7, #0\n";
  out_ << "  b.le " << copy << '\n';
  out_ << "  cmp w7, #8\n";
  out_ << "  b.lt " << rows << '\n';
  out_ << "  tst w13, #15\n";
  out_ << "  b.ne " << rows << '\n';

  // Four independent accumulators cover 16 columns. This keeps dependent MLA
  // operations far enough apart for the in-order A53 and halves coefficient
  // setup relative to two separate eight-column blocks.
  out_ << rows8 << ":\n";
  out_ << "  ldp w10, w11, [x16], #8\n";
  out_ << "  dup v20.4s, w10\n";
  out_ << "  dup v21.4s, w11\n";
  out_ << "  ldp w10, w11, [x16], #8\n";
  out_ << "  dup v22.4s, w10\n";
  out_ << "  dup v23.4s, w11\n";
  out_ << "  ldp w10, w11, [x16], #8\n";
  out_ << "  dup v24.4s, w10\n";
  out_ << "  dup v25.4s, w11\n";
  out_ << "  ldp w10, w11, [x16], #8\n";
  out_ << "  dup v26.4s, w10\n";
  out_ << "  dup v27.4s, w11\n";
  out_ << "  mov x0, sp\n";
  out_ << "  mov x1, x15\n";
  out_ << "  add x3, x1, x2\n";
  out_ << "  add x4, x3, x2\n";
  out_ << "  add x5, x4, x2\n";
  out_ << "  add x6, x5, x2\n";
  out_ << "  add x8, x6, x2\n";
  out_ << "  add x11, x8, x2\n";
  out_ << "  add x12, x11, x2\n";
  out_ << "  mov w10, w13\n";
  out_ << rows8Block16 << ":\n";
  out_ << "  ldp q16, q17, [x0]\n";
  out_ << "  ldp q18, q19, [x0, #32]\n";
  const std::array<const char*, 8> rowPointers = {
      "x1", "x3", "x4", "x5", "x6", "x8", "x11", "x12"};
  for (std::size_t row = 0; row < rowPointers.size(); ++row) {
    out_ << "  ldr q28, [" << rowPointers[row] << "], #16\n";
    out_ << "  ldr q29, [" << rowPointers[row] << "], #16\n";
    out_ << "  mla v16.4s, v28.4s, v" << (20 + row) << ".4s\n";
    out_ << "  ldr q28, [" << rowPointers[row] << "], #16\n";
    out_ << "  mla v17.4s, v29.4s, v" << (20 + row) << ".4s\n";
    out_ << "  ldr q29, [" << rowPointers[row] << "], #16\n";
    out_ << "  mla v18.4s, v28.4s, v" << (20 + row) << ".4s\n";
    out_ << "  mla v19.4s, v29.4s, v" << (20 + row) << ".4s\n";
  }
  out_ << "  sub w10, w10, #16\n";
  out_ << "  stp q16, q17, [x0]\n";
  out_ << "  stp q18, q19, [x0, #32]\n";
  out_ << "  add x0, x0, #64\n";
  out_ << "  cbnz w10, " << rows8Block16 << '\n';
  out_ << "  add x15, x15, x2, lsl #3\n";
  out_ << "  sub w7, w7, #8\n";
  out_ << "  cmp w7, #8\n";
  out_ << "  b.ge " << rows8 << '\n';
  out_ << "  cbz w7, " << copy << '\n';

  out_ << rows << ":\n";
  out_ << "  ldr w6, [x16], #4\n";
  out_ << "  dup v18.4s, w6\n";
  out_ << "  mov x0, sp\n";
  out_ << "  mov x1, x15\n";
  out_ << "  mov w5, w13\n";
  out_ << "  cmp w5, #8\n";
  out_ << "  b.lt " << block4 << '\n';
  out_ << block8 << ":\n";
  out_ << "  ldp q16, q17, [x0]\n";
  out_ << "  ldp q19, q20, [x1], #32\n";
  out_ << "  mla v16.4s, v19.4s, v18.4s\n";
  out_ << "  mla v17.4s, v20.4s, v18.4s\n";
  out_ << "  stp q16, q17, [x0], #32\n";
  out_ << "  sub w5, w5, #8\n";
  out_ << "  cmp w5, #8\n";
  out_ << "  b.ge " << block8 << '\n';
  out_ << block4 << ":\n";
  out_ << "  cmp w5, #4\n";
  out_ << "  b.lt " << scalar << '\n';
  out_ << "  ldr q16, [x0]\n";
  out_ << "  ldr q19, [x1], #16\n";
  out_ << "  mla v16.4s, v19.4s, v18.4s\n";
  out_ << "  str q16, [x0], #16\n";
  out_ << "  sub w5, w5, #4\n";
  out_ << scalar << ":\n";
  out_ << "  cbz w5, " << nextRow << '\n';
  out_ << "  ldr w4, [x0]\n";
  out_ << "  ldr w3, [x1], #4\n";
  out_ << "  madd w4, w3, w6, w4\n";
  out_ << "  str w4, [x0], #4\n";
  out_ << "  subs w5, w5, #1\n";
  out_ << "  b.ne " << scalar << '\n';
  out_ << nextRow << ":\n";
  out_ << "  add x15, x15, x2\n";
  out_ << "  subs w7, w7, #1\n";
  out_ << "  b.ne " << rows << '\n';

  out_ << copy << ":\n";
  out_ << "  mov x0, sp\n";
  out_ << "  mov x1, x9\n";
  out_ << "  mov w5, w13\n";
  out_ << "  cmp w5, #8\n";
  out_ << "  b.lt " << copy4 << '\n';
  out_ << copy8 << ":\n";
  out_ << "  ldp q16, q17, [x0], #32\n";
  out_ << "  stp q16, q17, [x1], #32\n";
  out_ << "  sub w5, w5, #8\n";
  out_ << "  cmp w5, #8\n";
  out_ << "  b.ge " << copy8 << '\n';
  out_ << copy4 << ":\n";
  out_ << "  cmp w5, #4\n";
  out_ << "  b.lt " << copyScalar << '\n';
  out_ << "  ldr q16, [x0], #16\n";
  out_ << "  str q16, [x1], #16\n";
  out_ << "  sub w5, w5, #4\n";
  out_ << copyScalar << ":\n";
  out_ << "  cbz w5, " << restore << '\n';
  out_ << "  ldr w4, [x0], #4\n";
  out_ << "  str w4, [x1], #4\n";
  out_ << "  subs w5, w5, #1\n";
  out_ << "  b.ne " << copyScalar << '\n';
  out_ << restore << ":\n";
  out_ << "  add sp, sp, x14\n";
  out_ << done << ":\n";
  std::string destination = definitionRegister(instruction.definition);
  moveRegister(destination, "w17", MachineValueClass::Gpr32);
  commitDefinition(instruction.definition, destination);
}

void FunctionEmitter::emitVectorDotRow(const MachineInstruction& instruction) {
  if (apple()) {
    emitVectorDotRowRegisterBlock(instruction);
  } else {
    emitVectorDotRowA53(instruction);
  }
}


}  // namespace mc::aarch64_detail
