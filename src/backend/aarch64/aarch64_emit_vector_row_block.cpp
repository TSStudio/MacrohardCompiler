#include "aarch64_emitter_internal.h"

#include <array>

namespace mc::aarch64_detail {
namespace {

void emitRepeatedAdd(std::ostream& out, const char* destination,
                     const char* source, const char* increment, int count) {
  out << "  mov " << destination << ", " << source << '\n';
  for (int index = 0; index < count; ++index) {
    out << "  add " << destination << ", " << destination << ", "
        << increment << '\n';
  }
}

}  // namespace

void FunctionEmitter::emitVectorPartitionedRowBlock(
    const MachineInstruction& instruction) {
  moveRegister("x9", readOperand(instruction.operands.at(0), 0),
               MachineValueClass::Gpr64);
  moveRegister("x10", readOperand(instruction.operands.at(1), 1),
               MachineValueClass::Gpr64);
  moveRegister("w11", readOperand(instruction.operands.at(2), 2),
               MachineValueClass::Gpr32);
  moveRegister("w12", readOperand(instruction.operands.at(3), 3),
               MachineValueClass::Gpr32);
  // Stage columns before assigning w8/w13: both are allocatable registers, so
  // a later operand may still reside in either one.
  moveRegister("w15", readOperand(instruction.operands.at(4), 4),
               MachineValueClass::Gpr32);
  moveRegister("w14", readOperand(instruction.operands.at(5), 5),
               MachineValueClass::Gpr32);
  moveRegister("w8", readOperand(instruction.operands.at(6), 8),
               MachineValueClass::Gpr32);
  moveRegister("w13", "w15", MachineValueClass::Gpr32);

  const std::string done = localLabel("partition_row_block_done");
  const std::string outer = localLabel("partition_row_block_outer");
  const std::string zero = localLabel("partition_row_block_zero");
  const std::string k8Check = localLabel("partition_row_block_k8_check");
  const std::string k8 = localLabel("partition_row_block_k8");
  const std::string k8Columns = localLabel("partition_row_block_k8_columns");
  const std::string k1Check = localLabel("partition_row_block_k1_check");
  const std::string k1 = localLabel("partition_row_block_k1");
  const std::string k1Columns = localLabel("partition_row_block_k1_columns");
  const std::string correction = localLabel("partition_row_block_correct");

  out_ << "  mov w17, wzr\n";
  out_ << "  cmp w11, #4\n";
  out_ << "  b.lt " << done << '\n';
  out_ << "  cmp w12, #0\n";
  out_ << "  b.le " << done << '\n';
  out_ << "  cmp w13, #0\n";
  out_ << "  b.le " << done << '\n';
  out_ << "  sxtw x14, w14\n";
  out_ << "  lsl x14, x14, #2\n";
  out_ << "  sxtw x8, w8\n";
  out_ << "  lsl x8, x8, #2\n";
  out_ << "  sxtw x15, w13\n";
  out_ << "  lsl x15, x15, #2\n";
  out_ << "  lsl x16, x15, #3\n";
  out_ << "  add x16, x16, #16\n";
  out_ << "  sub sp, sp, x16\n";
  out_ << "  sub x16, x16, #16\n";
  out_ << "  str x8, [sp, x16]\n";

  out_ << outer << ":\n";
  out_ << "  movi v0.4s, #0\n";
  out_ << "  mov x0, sp\n";
  out_ << "  add x1, x0, x15\n";
  out_ << "  add x2, x1, x15\n";
  out_ << "  add x3, x2, x15\n";
  out_ << zero << ":\n";
  out_ << "  str q0, [x0], #16\n";
  out_ << "  str q0, [x1], #16\n";
  out_ << "  str q0, [x2], #16\n";
  out_ << "  str q0, [x3], #16\n";
  out_ << "  mov x8, sp\n";
  out_ << "  sub x8, x0, x8\n";
  out_ << "  cmp x8, x15\n";
  out_ << "  b.lt " << zero << '\n';

  out_ << "  lsl x8, x15, #3\n";
  out_ << "  ldr x8, [sp, x8]\n";
  out_ << "  mov x4, x10\n";
  out_ << "  add x5, x4, x8\n";
  out_ << "  add x6, x5, x8\n";
  out_ << "  add x7, x6, x8\n";
  out_ << "  mov w16, wzr\n";
  out_ << k8Check << ":\n";
  out_ << "  add w8, w16, #8\n";
  out_ << "  cmp w8, w12\n";
  out_ << "  b.gt " << k1Check << '\n';

  const std::array<int, 8> coefficientRegisters = {
      16, 17, 18, 19, 20, 21, 22, 23};
  out_ << k8 << ":\n";
  for (int reg : coefficientRegisters) {
    out_ << "  ld1 {v" << reg << ".s}[0], [x4], #4\n";
    out_ << "  ld1 {v" << reg << ".s}[1], [x5], #4\n";
    out_ << "  ld1 {v" << reg << ".s}[2], [x6], #4\n";
    out_ << "  ld1 {v" << reg << ".s}[3], [x7], #4\n";
  }
  out_ << "  mov x0, sp\n";
  out_ << "  add x1, x0, x15\n";
  out_ << "  add x2, x1, x15\n";
  out_ << "  add x3, x2, x15\n";
  out_ << k8Columns << ":\n";
  out_ << "  ldr q0, [x0]\n";
  out_ << "  ldr q1, [x1]\n";
  out_ << "  ldr q2, [x2]\n";
  out_ << "  ldr q3, [x3]\n";
  out_ << "  mov x8, sp\n";
  out_ << "  sub x8, x0, x8\n";
  out_ << "  madd x8, x16, x14, x8\n";
  out_ << "  add x8, x9, x8\n";
  for (int reg : coefficientRegisters) {
    out_ << "  ldr q24, [x8]\n";
    out_ << "  add x8, x8, x14\n";
    out_ << "  mla v0.4s, v24.4s, v" << reg << ".s[0]\n";
    out_ << "  mla v1.4s, v24.4s, v" << reg << ".s[1]\n";
    out_ << "  mla v2.4s, v24.4s, v" << reg << ".s[2]\n";
    out_ << "  mla v3.4s, v24.4s, v" << reg << ".s[3]\n";
  }
  out_ << "  str q0, [x0], #16\n";
  out_ << "  str q1, [x1], #16\n";
  out_ << "  str q2, [x2], #16\n";
  out_ << "  str q3, [x3], #16\n";
  out_ << "  mov x8, sp\n";
  out_ << "  sub x8, x0, x8\n";
  out_ << "  cmp x8, x15\n";
  out_ << "  b.lt " << k8Columns << '\n';
  out_ << "  add w16, w16, #8\n";
  out_ << "  b " << k8Check << '\n';

  out_ << k1Check << ":\n";
  out_ << "  cmp w16, w12\n";
  out_ << "  b.ge " << correction << '\n';
  out_ << k1 << ":\n";
  out_ << "  ldr w8, [x4], #4\n";
  out_ << "  dup v16.4s, w8\n";
  out_ << "  ldr w8, [x5], #4\n";
  out_ << "  dup v17.4s, w8\n";
  out_ << "  ldr w8, [x6], #4\n";
  out_ << "  dup v18.4s, w8\n";
  out_ << "  ldr w8, [x7], #4\n";
  out_ << "  dup v19.4s, w8\n";
  out_ << "  mov x0, sp\n";
  out_ << "  add x1, x0, x15\n";
  out_ << "  add x2, x1, x15\n";
  out_ << "  add x3, x2, x15\n";
  out_ << k1Columns << ":\n";
  out_ << "  ldr q0, [x0]\n";
  out_ << "  ldr q1, [x1]\n";
  out_ << "  ldr q2, [x2]\n";
  out_ << "  ldr q3, [x3]\n";
  out_ << "  mov x8, sp\n";
  out_ << "  sub x8, x0, x8\n";
  out_ << "  madd x8, x16, x14, x8\n";
  out_ << "  add x8, x9, x8\n";
  out_ << "  ldr q24, [x8]\n";
  out_ << "  mla v0.4s, v24.4s, v16.4s\n";
  out_ << "  mla v1.4s, v24.4s, v17.4s\n";
  out_ << "  mla v2.4s, v24.4s, v18.4s\n";
  out_ << "  mla v3.4s, v24.4s, v19.4s\n";
  out_ << "  str q0, [x0], #16\n";
  out_ << "  str q1, [x1], #16\n";
  out_ << "  str q2, [x2], #16\n";
  out_ << "  str q3, [x3], #16\n";
  out_ << "  mov x8, sp\n";
  out_ << "  sub x8, x0, x8\n";
  out_ << "  cmp x8, x15\n";
  out_ << "  b.lt " << k1Columns << '\n';
  out_ << "  add w16, w16, #1\n";
  out_ << "  cmp w16, w12\n";
  out_ << "  b.lt " << k1 << '\n';

  out_ << correction << ":\n";
  for (int row = 0; row < 4; ++row) {
    for (int previous = 0; previous < row; ++previous) {
      out_ << "  lsl x8, x15, #3\n";
      out_ << "  ldr x8, [sp, x8]\n";
      emitRepeatedAdd(out_, "x4", "x10", "x8", row);
      out_ << "  add w8, w17, #" << previous << '\n';
      out_ << "  ldr w8, [x4, w8, sxtw #2]\n";
      out_ << "  dup v16.4s, w8\n";
      emitRepeatedAdd(out_, "x0", "sp", "x15", row);
      emitRepeatedAdd(out_, "x1", "sp", "x15", 4 + previous);
      out_ << "  add x2, x0, x15\n";
      const std::string adjust =
          localLabel("partition_row_block_adjust");
      out_ << adjust << ":\n";
      out_ << "  ldr q0, [x0]\n";
      out_ << "  ldr q1, [x1], #16\n";
      out_ << "  mla v0.4s, v1.4s, v16.4s\n";
      out_ << "  str q0, [x0], #16\n";
      out_ << "  cmp x0, x2\n";
      out_ << "  b.lt " << adjust << '\n';
    }

    emitRepeatedAdd(out_, "x0", "sp", "x15", row);
    emitRepeatedAdd(out_, "x1", "sp", "x15", 4 + row);
    out_ << "  add w8, w17, #" << row << '\n';
    out_ << "  smaddl x2, w8, w14, x9\n";
    out_ << "  add x3, x0, x15\n";
    const std::string publish =
        localLabel("partition_row_block_publish");
    out_ << publish << ":\n";
    out_ << "  ldr q0, [x0], #16\n";
    out_ << "  ldr q1, [x2]\n";
    out_ << "  sub v1.4s, v0.4s, v1.4s\n";
    out_ << "  str q1, [x1], #16\n";
    out_ << "  str q0, [x2], #16\n";
    out_ << "  cmp x0, x3\n";
    out_ << "  b.lt " << publish << '\n';
  }

  out_ << "  add w17, w17, #4\n";
  out_ << "  lsl x8, x15, #3\n";
  out_ << "  ldr x8, [sp, x8]\n";
  out_ << "  add x10, x10, x8, lsl #2\n";
  out_ << "  cmp w17, w11\n";
  out_ << "  b.lt " << outer << '\n';
  out_ << "  lsl x16, x15, #3\n";
  out_ << "  add x16, x16, #16\n";
  out_ << "  add sp, sp, x16\n";
  out_ << done << ":\n";
  std::string destination = definitionRegister(instruction.definition);
  moveRegister(destination, "w17", MachineValueClass::Gpr32);
  commitDefinition(instruction.definition, destination);
}

}  // namespace mc::aarch64_detail
