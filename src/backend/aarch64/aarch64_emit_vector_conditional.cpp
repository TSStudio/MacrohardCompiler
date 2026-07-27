#include "aarch64_emitter_internal.h"

#include <stdexcept>

namespace mc::aarch64_detail {

void FunctionEmitter::emitVectorConditionalDotRow(const MachineInstruction& instruction) {
  const bool reduceToMinimum = instruction.predicate == "row-min";
  moveRegister("x9", readOperand(instruction.operands.at(0), 0),
               MachineValueClass::Gpr64);
  moveRegister("x10", readOperand(instruction.operands.at(1), 1),
               MachineValueClass::Gpr64);
  moveRegister("x11", readOperand(instruction.operands.at(2), 2),
               MachineValueClass::Gpr64);
  moveRegister("x12", readOperand(instruction.operands.at(3), 3),
               MachineValueClass::Gpr64);
  moveRegister("x14", readOperand(instruction.operands.at(4), 5),
               MachineValueClass::Gpr64);
  moveRegister("w15", readOperand(instruction.operands.at(5), 6),
               MachineValueClass::Gpr32);
  moveRegister("w16", readOperand(instruction.operands.at(6), 7),
               MachineValueClass::Gpr32);
  moveRegister("w17", readOperand(instruction.operands.at(7), 8),
               MachineValueClass::Gpr32);

  std::string block32 = localLabel("conditional_dot_row_block32");
  std::string block32Rows = localLabel("conditional_dot_row_block32_rows");
  std::string block8 = localLabel("conditional_dot_row_block8");
  std::string block8Rows = localLabel("conditional_dot_row_block8_rows");
  std::string block4 = localLabel("conditional_dot_row_block4");
  std::string block4Rows = localLabel("conditional_dot_row_block4_rows");
  std::string scalar = localLabel("conditional_dot_row_scalar");
  std::string scalarRows = localLabel("conditional_dot_row_scalar_rows");
  std::string scalarStore = localLabel("conditional_dot_row_scalar_store");
  std::string done = localLabel("conditional_dot_row_done");

  if (reduceToMinimum) out_ << "  mov w13, #0x7fffffff\n";
  out_ << "  cmp w16, #0\n";
  out_ << "  b.le " << done << '\n';
  out_ << "  sxtw x17, w17\n";
  out_ << "  lsl x17, x17, #2\n";
  out_ << "  cmp w16, #32\n";
  out_ << "  b.lt " << block8 << '\n';
  out_ << block32 << ":\n";
  for (int accumulator = 16; accumulator < 24; ++accumulator) {
    out_ << "  movi v" << accumulator << ".4s, #0\n";
  }
  out_ << "  mov x0, x10\n";
  out_ << "  mov x1, x11\n";
  out_ << "  mov x2, x12\n";
  out_ << "  mov x3, x14\n";
  out_ << "  mov w4, w15\n";
  out_ << "  cbz w4, 3f\n";
  out_ << block32Rows << ":\n";
  out_ << "  ldr w5, [x2], #4\n";
  out_ << "  ldr w6, [x3], #4\n";
  out_ << "  dup v24.4s, w5\n";
  out_ << "  dup v25.4s, w6\n";
  for (int pair = 0; pair < 4; ++pair) {
    int offset = pair * 32;
    int accumulator = 16 + pair * 2;
    out_ << "  ldp q26, q27, [x0, #" << offset << "]\n";
    out_ << "  and v26.16b, v26.16b, v24.16b\n";
    out_ << "  and v27.16b, v27.16b, v24.16b\n";
    out_ << "  shl v26.4s, v26.4s, #31\n";
    out_ << "  shl v27.4s, v27.4s, #31\n";
    out_ << "  cmeq v26.4s, v26.4s, #0\n";
    out_ << "  cmeq v27.4s, v27.4s, #0\n";
    out_ << "  ldp q28, q29, [x1, #" << offset << "]\n";
    out_ << "  mul v28.4s, v28.4s, v25.4s\n";
    out_ << "  mul v29.4s, v29.4s, v25.4s\n";
    out_ << "  and v28.16b, v28.16b, v26.16b\n";
    out_ << "  and v29.16b, v29.16b, v27.16b\n";
    out_ << "  add v" << accumulator << ".4s, v" << accumulator
         << ".4s, v28.4s\n";
    out_ << "  add v" << accumulator + 1 << ".4s, v" << accumulator + 1
         << ".4s, v29.4s\n";
  }
  out_ << "  add x0, x0, x17\n";
  out_ << "  add x1, x1, x17\n";
  out_ << "  subs w4, w4, #1\n";
  out_ << "  b.ne " << block32Rows << '\n';
  out_ << "3:\n";
  if (reduceToMinimum) {
    for (int accumulator = 16; accumulator < 24; ++accumulator) {
      out_ << "  sminv s24, v" << accumulator << ".4s\n";
      out_ << "  fmov w5, s24\n";
      out_ << "  cmp w5, w13\n";
      out_ << "  csel w13, w5, w13, lt\n";
    }
  } else {
    out_ << "  stp q16, q17, [x9], #32\n";
    out_ << "  stp q18, q19, [x9], #32\n";
    out_ << "  stp q20, q21, [x9], #32\n";
    out_ << "  stp q22, q23, [x9], #32\n";
  }
  out_ << "  add x10, x10, #128\n";
  out_ << "  add x11, x11, #128\n";
  out_ << "  sub w16, w16, #32\n";
  out_ << "  cmp w16, #32\n";
  out_ << "  b.ge " << block32 << '\n';

  out_ << block8 << ":\n";
  out_ << "  cmp w16, #8\n";
  out_ << "  b.lt " << block4 << '\n';
  out_ << "  movi v16.4s, #0\n";
  out_ << "  movi v17.4s, #0\n";
  out_ << "  mov x0, x10\n";
  out_ << "  mov x1, x11\n";
  out_ << "  mov x2, x12\n";
  out_ << "  mov x3, x14\n";
  out_ << "  mov w4, w15\n";
  out_ << "  cbz w4, 1f\n";
  out_ << block8Rows << ":\n";
  out_ << "  ldr w5, [x2], #4\n";
  out_ << "  ldr w6, [x3], #4\n";
  out_ << "  ldp q19, q20, [x0]\n";
  out_ << "  dup v18.4s, w5\n";
  out_ << "  add x0, x0, x17\n";
  out_ << "  and v19.16b, v19.16b, v18.16b\n";
  out_ << "  and v20.16b, v20.16b, v18.16b\n";
  out_ << "  shl v19.4s, v19.4s, #31\n";
  out_ << "  shl v20.4s, v20.4s, #31\n";
  out_ << "  cmeq v19.4s, v19.4s, #0\n";
  out_ << "  cmeq v20.4s, v20.4s, #0\n";
  out_ << "  ldp q21, q22, [x1]\n";
  out_ << "  dup v23.4s, w6\n";
  out_ << "  add x1, x1, x17\n";
  out_ << "  mul v21.4s, v21.4s, v23.4s\n";
  out_ << "  mul v22.4s, v22.4s, v23.4s\n";
  out_ << "  and v21.16b, v21.16b, v19.16b\n";
  out_ << "  and v22.16b, v22.16b, v20.16b\n";
  out_ << "  add v16.4s, v16.4s, v21.4s\n";
  out_ << "  add v17.4s, v17.4s, v22.4s\n";
  out_ << "  subs w4, w4, #1\n";
  out_ << "  b.ne " << block8Rows << '\n';
  out_ << "1:\n";
  if (reduceToMinimum) {
    for (int accumulator = 16; accumulator < 18; ++accumulator) {
      out_ << "  sminv s24, v" << accumulator << ".4s\n";
      out_ << "  fmov w5, s24\n";
      out_ << "  cmp w5, w13\n";
      out_ << "  csel w13, w5, w13, lt\n";
    }
  } else {
    out_ << "  stp q16, q17, [x9], #32\n";
  }
  out_ << "  add x10, x10, #32\n";
  out_ << "  add x11, x11, #32\n";
  out_ << "  sub w16, w16, #8\n";
  out_ << "  cmp w16, #8\n";
  out_ << "  b.ge " << block8 << '\n';

  out_ << block4 << ":\n";
  out_ << "  cmp w16, #4\n";
  out_ << "  b.lt " << scalar << '\n';
  out_ << "  movi v16.4s, #0\n";
  out_ << "  mov x0, x10\n";
  out_ << "  mov x1, x11\n";
  out_ << "  mov x2, x12\n";
  out_ << "  mov x3, x14\n";
  out_ << "  mov w4, w15\n";
  out_ << "  cbz w4, 2f\n";
  out_ << block4Rows << ":\n";
  out_ << "  ldr w5, [x2], #4\n";
  out_ << "  ldr w6, [x3], #4\n";
  out_ << "  ldr q19, [x0]\n";
  out_ << "  dup v18.4s, w5\n";
  out_ << "  add x0, x0, x17\n";
  out_ << "  and v19.16b, v19.16b, v18.16b\n";
  out_ << "  shl v19.4s, v19.4s, #31\n";
  out_ << "  cmeq v19.4s, v19.4s, #0\n";
  out_ << "  ldr q21, [x1]\n";
  out_ << "  dup v23.4s, w6\n";
  out_ << "  add x1, x1, x17\n";
  out_ << "  mul v21.4s, v21.4s, v23.4s\n";
  out_ << "  and v21.16b, v21.16b, v19.16b\n";
  out_ << "  add v16.4s, v16.4s, v21.4s\n";
  out_ << "  subs w4, w4, #1\n";
  out_ << "  b.ne " << block4Rows << '\n';
  out_ << "2:\n";
  if (reduceToMinimum) {
    out_ << "  sminv s24, v16.4s\n";
    out_ << "  fmov w5, s24\n";
    out_ << "  cmp w5, w13\n";
    out_ << "  csel w13, w5, w13, lt\n";
  } else {
    out_ << "  str q16, [x9], #16\n";
  }
  out_ << "  add x10, x10, #16\n";
  out_ << "  add x11, x11, #16\n";
  out_ << "  sub w16, w16, #4\n";

  out_ << scalar << ":\n";
  out_ << "  cbz w16, " << done << '\n';
  out_ << "  mov w4, wzr\n";
  out_ << "  mov x0, x10\n";
  out_ << "  mov x1, x11\n";
  out_ << "  mov x2, x12\n";
  out_ << "  mov x3, x14\n";
  out_ << "  mov w8, w15\n";
  out_ << "  cbz w8, " << scalarStore << '\n';
  out_ << scalarRows << ":\n";
  out_ << "  ldr w5, [x2], #4\n";
  out_ << "  ldr w6, [x0]\n";
  out_ << "  ldr w7, [x3], #4\n";
  out_ << "  and w5, w5, w6\n";
  out_ << "  ldr w6, [x1]\n";
  out_ << "  mul w7, w7, w6\n";
  out_ << "  tst w5, #1\n";
  out_ << "  csel w7, w7, wzr, eq\n";
  out_ << "  add w4, w4, w7\n";
  out_ << "  add x0, x0, x17\n";
  out_ << "  add x1, x1, x17\n";
  out_ << "  subs w8, w8, #1\n";
  out_ << "  b.ne " << scalarRows << '\n';
  out_ << scalarStore << ":\n";
  if (reduceToMinimum) {
    out_ << "  cmp w4, w13\n";
    out_ << "  csel w13, w4, w13, lt\n";
  } else {
    out_ << "  str w4, [x9], #4\n";
  }
  out_ << "  add x10, x10, #4\n";
  out_ << "  add x11, x11, #4\n";
  out_ << "  subs w16, w16, #1\n";
  out_ << "  b.ne " << scalar << '\n';
  out_ << done << ":\n";
  if (reduceToMinimum) out_ << "  str w13, [x9]\n";
  if (instruction.definition >= 0) {
    std::string destination = definitionRegister(instruction.definition);
    moveRegister(destination, "wzr", MachineValueClass::Gpr32);
    commitDefinition(instruction.definition, destination);
  }
}


}  // namespace mc::aarch64_detail
