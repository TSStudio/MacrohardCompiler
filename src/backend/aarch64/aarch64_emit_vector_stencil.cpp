#include "aarch64_emitter_internal.h"

#include <stdexcept>

namespace mc::aarch64_detail {

void FunctionEmitter::emitVectorStencil2D(
    const MachineInstruction& instruction) {
  if (instruction.operands.size() != 8) {
    throw std::runtime_error("invalid vector stencil operand count");
  }
  moveRegister("x9", readOperand(instruction.operands[0], 0),
               MachineValueClass::Gpr64);
  moveRegister("x10", readOperand(instruction.operands[1], 1),
               MachineValueClass::Gpr64);
  moveRegister("x11", readOperand(instruction.operands[2], 2),
               MachineValueClass::Gpr64);
  moveRegister("w12", readOperand(instruction.operands[3], 3),
               MachineValueClass::Gpr32);
  moveRegister("w13", readOperand(instruction.operands[4], 4),
               MachineValueClass::Gpr32);
  moveRegister("w14", readOperand(instruction.operands[5], 5),
               MachineValueClass::Gpr32);
  moveRegister("w15", readOperand(instruction.operands[6], 6),
               MachineValueClass::Gpr32);
  moveRegister("w16", readOperand(instruction.operands[7], 7),
               MachineValueClass::Gpr32);

  const std::string repeat = localLabel("stencil_repeat");
  const std::string row = localLabel("stencil_row");
  const std::string vector8 = localLabel("stencil_vector8");
  const std::string vector4 = localLabel("stencil_vector4");
  const std::string tail = localLabel("stencil_tail");
  const std::string rowDone = localLabel("stencil_row_done");
  const std::string repeatDone = localLabel("stencil_repeat_done");
  const std::string done = localLabel("stencil_done");

  auto emitScalarRange = [&](const std::string& prefix,
                             const std::string& finished) {
    const std::string loop = localLabel(prefix + "_loop");
    const std::string kernelRow = localLabel(prefix + "_kernel_row");
    const std::string kernelColumn = localLabel(prefix + "_kernel_column");
    const std::string nextKernelRow =
        localLabel(prefix + "_next_kernel_row");
    const std::string store = localLabel(prefix + "_store");
    out_ << loop << ":\n";
    out_ << "  cmp w1, w7\n";
    out_ << "  b.ge " << finished << '\n';
    out_ << "  mov w6, wzr\n";
    out_ << "  mov w2, wzr\n";
    out_ << kernelRow << ":\n";
    out_ << "  cmp w2, w14\n";
    out_ << "  b.ge " << store << '\n';
    out_ << "  add w4, w0, w2\n";
    out_ << "  sub w4, w4, w15\n";
    out_ << "  cmp w4, #0\n";
    out_ << "  b.lt " << nextKernelRow << '\n';
    out_ << "  cmp w4, w12\n";
    out_ << "  b.ge " << nextKernelRow << '\n';
    out_ << "  mov w3, wzr\n";
    out_ << kernelColumn << ":\n";
    out_ << "  cmp w3, w14\n";
    out_ << "  b.ge " << nextKernelRow << '\n';
    out_ << "  add w5, w1, w3\n";
    out_ << "  sub w5, w5, w15\n";
    out_ << "  cmp w5, #0\n";
    out_ << "  b.lt 1f\n";
    out_ << "  cmp w5, w13\n";
    out_ << "  b.ge 1f\n";
    out_ << "  madd w8, w4, w13, w5\n";
    out_ << "  ldr w8, [x10, w8, sxtw #2]\n";
    out_ << "  madd w5, w2, w14, w3\n";
    out_ << "  ldr w5, [x11, w5, sxtw #2]\n";
    out_ << "  madd w6, w8, w5, w6\n";
    out_ << "1:\n";
    out_ << "  add w3, w3, #1\n";
    out_ << "  b " << kernelColumn << '\n';
    out_ << nextKernelRow << ":\n";
    out_ << "  add w2, w2, #1\n";
    out_ << "  b " << kernelRow << '\n';
    out_ << store << ":\n";
    out_ << "  madd w8, w0, w13, w1\n";
    out_ << "  str w6, [x9, w8, sxtw #2]\n";
    out_ << "  add w1, w1, #1\n";
    out_ << "  b " << loop << '\n';
  };

  out_ << "  cmp w16, #0\n";
  out_ << "  b.le " << done << '\n';
  out_ << repeat << ":\n";
  out_ << "  mov w0, wzr\n";
  out_ << row << ":\n";
  out_ << "  cmp w0, w12\n";
  out_ << "  b.ge " << repeatDone << '\n';
  out_ << "  mov w1, wzr\n";
  out_ << "  cmp w15, w13\n";
  out_ << "  csel w7, w15, w13, lt\n";
  emitScalarRange("stencil_left", vector8);

  out_ << vector8 << ":\n";
  out_ << "  sub w6, w13, w15\n";
  out_ << "  add w7, w1, #8\n";
  out_ << "  cmp w7, w6\n";
  out_ << "  b.gt " << vector4 << '\n';
  out_ << "  movi v16.4s, #0\n";
  out_ << "  movi v19.4s, #0\n";
  out_ << "  mov w2, wzr\n";
  const std::string vector8Rows = localLabel("stencil_vector8_rows");
  const std::string vector8Columns = localLabel("stencil_vector8_columns");
  const std::string vector8NextRow = localLabel("stencil_vector8_next_row");
  const std::string vector8Store = localLabel("stencil_vector8_store");
  out_ << vector8Rows << ":\n";
  out_ << "  cmp w2, w14\n";
  out_ << "  b.ge " << vector8Store << '\n';
  out_ << "  add w4, w0, w2\n";
  out_ << "  sub w4, w4, w15\n";
  out_ << "  cmp w4, #0\n";
  out_ << "  b.lt " << vector8NextRow << '\n';
  out_ << "  cmp w4, w12\n";
  out_ << "  b.ge " << vector8NextRow << '\n';
  out_ << "  mov w3, wzr\n";
  out_ << vector8Columns << ":\n";
  out_ << "  cmp w3, w14\n";
  out_ << "  b.ge " << vector8NextRow << '\n';
  out_ << "  add w5, w1, w3\n";
  out_ << "  sub w5, w5, w15\n";
  out_ << "  madd w7, w4, w13, w5\n";
  out_ << "  add x17, x10, w7, sxtw #2\n";
  out_ << "  ldr q17, [x17]\n";
  out_ << "  madd w8, w2, w14, w3\n";
  out_ << "  ldr w8, [x11, w8, sxtw #2]\n";
  out_ << "  dup v18.4s, w8\n";
  out_ << "  mla v16.4s, v17.4s, v18.4s\n";
  out_ << "  ldr q20, [x17, #16]\n";
  out_ << "  mla v19.4s, v20.4s, v18.4s\n";
  out_ << "  add w3, w3, #1\n";
  out_ << "  b " << vector8Columns << '\n';
  out_ << vector8NextRow << ":\n";
  out_ << "  add w2, w2, #1\n";
  out_ << "  b " << vector8Rows << '\n';
  out_ << vector8Store << ":\n";
  out_ << "  madd w7, w0, w13, w1\n";
  out_ << "  add x17, x9, w7, sxtw #2\n";
  out_ << "  stp q16, q19, [x17]\n";
  out_ << "  add w1, w1, #8\n";
  out_ << "  b " << vector8 << '\n';

  out_ << vector4 << ":\n";
  out_ << "  sub w6, w13, w15\n";
  out_ << "  add w7, w1, #4\n";
  out_ << "  cmp w7, w6\n";
  out_ << "  b.gt " << tail << '\n';
  out_ << "  movi v16.4s, #0\n";
  out_ << "  mov w2, wzr\n";
  const std::string vector4Rows = localLabel("stencil_vector4_rows");
  const std::string vector4Columns = localLabel("stencil_vector4_columns");
  const std::string vector4NextRow = localLabel("stencil_vector4_next_row");
  const std::string vector4Store = localLabel("stencil_vector4_store");
  out_ << vector4Rows << ":\n";
  out_ << "  cmp w2, w14\n";
  out_ << "  b.ge " << vector4Store << '\n';
  out_ << "  add w4, w0, w2\n";
  out_ << "  sub w4, w4, w15\n";
  out_ << "  cmp w4, #0\n";
  out_ << "  b.lt " << vector4NextRow << '\n';
  out_ << "  cmp w4, w12\n";
  out_ << "  b.ge " << vector4NextRow << '\n';
  out_ << "  mov w3, wzr\n";
  out_ << vector4Columns << ":\n";
  out_ << "  cmp w3, w14\n";
  out_ << "  b.ge " << vector4NextRow << '\n';
  out_ << "  add w5, w1, w3\n";
  out_ << "  sub w5, w5, w15\n";
  out_ << "  madd w7, w4, w13, w5\n";
  out_ << "  add x17, x10, w7, sxtw #2\n";
  out_ << "  ldr q17, [x17]\n";
  out_ << "  madd w8, w2, w14, w3\n";
  out_ << "  ldr w8, [x11, w8, sxtw #2]\n";
  out_ << "  dup v18.4s, w8\n";
  out_ << "  mla v16.4s, v17.4s, v18.4s\n";
  out_ << "  add w3, w3, #1\n";
  out_ << "  b " << vector4Columns << '\n';
  out_ << vector4NextRow << ":\n";
  out_ << "  add w2, w2, #1\n";
  out_ << "  b " << vector4Rows << '\n';
  out_ << vector4Store << ":\n";
  out_ << "  madd w7, w0, w13, w1\n";
  out_ << "  add x17, x9, w7, sxtw #2\n";
  out_ << "  str q16, [x17]\n";
  out_ << "  add w1, w1, #4\n";
  out_ << "  b " << vector4 << '\n';

  out_ << tail << ":\n";
  out_ << "  mov w7, w13\n";
  emitScalarRange("stencil_tail_scalar", rowDone);
  out_ << rowDone << ":\n";
  out_ << "  add w0, w0, #1\n";
  out_ << "  b " << row << '\n';
  out_ << repeatDone << ":\n";
  out_ << "  subs w16, w16, #1\n";
  out_ << "  b.ne " << repeat << '\n';
  out_ << done << ":\n";
  if (instruction.definition >= 0) {
    const std::string destination =
        definitionRegister(instruction.definition);
    moveRegister(destination, "wzr", MachineValueClass::Gpr32);
    commitDefinition(instruction.definition, destination);
  }
}

}  // namespace mc::aarch64_detail
