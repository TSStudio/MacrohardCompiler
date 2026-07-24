#include "aarch64_emitter_internal.h"

#include <stdexcept>

namespace mc::aarch64_detail {

void FunctionEmitter::emitVectorDivAdd(const MachineInstruction& instruction) {
  moveRegister("x9", readOperand(instruction.operands.at(0), 0),
               MachineValueClass::Gpr64);
  moveRegister("s20", readOperand(instruction.operands.at(1), 1),
               MachineValueClass::Fpr32);
  moveRegister("s21", readOperand(instruction.operands.at(2), 2),
               MachineValueClass::Fpr32);
  moveRegister("w12", readOperand(instruction.operands.at(3), 3),
               MachineValueClass::Gpr32);
  std::string zero = localLabel("divadd_zero");
  std::string vectorLoop = localLabel("divadd_vector");
  std::string tail = localLabel("divadd_tail");
  std::string scalar = localLabel("divadd_scalar");
  std::string done = localLabel("divadd_done");
  out_ << "  cmp w12, #0\n";
  out_ << "  b.le " << zero << '\n';
  out_ << "  mov w17, w12\n";
  out_ << "  dup v18.4s, v20.s[0]\n";
  out_ << "  dup v19.4s, v21.s[0]\n";
  out_ << "  cmp w12, #4\n";
  out_ << "  b.lt " << tail << '\n';
  out_ << vectorLoop << ":\n";
  out_ << "  ldr q16, [x9]\n";
  out_ << "  fdiv v16.4s, v16.4s, v18.4s\n";
  out_ << "  fadd v16.4s, v16.4s, v19.4s\n";
  out_ << "  str q16, [x9], #16\n";
  out_ << "  sub w12, w12, #4\n";
  out_ << "  cmp w12, #4\n";
  out_ << "  b.ge " << vectorLoop << '\n';
  out_ << tail << ":\n";
  out_ << "  cbz w12, " << done << '\n';
  out_ << scalar << ":\n";
  out_ << "  ldr s18, [x9]\n";
  out_ << "  fdiv s18, s18, s20\n";
  out_ << "  fadd s18, s18, s21\n";
  out_ << "  str s18, [x9], #4\n";
  out_ << "  subs w12, w12, #1\n";
  out_ << "  b.ne " << scalar << '\n';
  out_ << "  b " << done << '\n';
  out_ << zero << ":\n";
  out_ << "  mov w17, wzr\n";
  out_ << done << ":\n";
  std::string destination = definitionRegister(instruction.definition);
  moveRegister(destination, "w17", MachineValueClass::Gpr32);
  commitDefinition(instruction.definition, destination);
}

void FunctionEmitter::emitVectorIotaFill(const MachineInstruction& instruction) {
  std::string pointer = readOperand(instruction.operands.at(0), 0);
  std::string count = readOperand(instruction.operands.at(1), 1);
  std::string replacement = readOperand(instruction.operands.at(2), 2);
  std::int64_t period = instruction.operands.at(3).integer;
  if (pointer != "x9") out_ << "  mov x9, " << pointer << '\n';
  if (count != "w10") out_ << "  mov w10, " << count << '\n';
  if (replacement != "w11") out_ << "  mov w11, " << replacement << '\n';

  std::string zero = localLabel("iota_zero");
  std::string tail = localLabel("iota_tail");
  std::string vectorLoop = localLabel("iota_vector_loop");
  std::string tailLoop = localLabel("iota_tail_loop");
  std::string done = localLabel("iota_done");
  out_ << "  cmp w10, #0\n";
  out_ << "  b.le " << zero << '\n';
  out_ << "  mov w12, w10\n";
  out_ << "  mov w13, wzr\n";
  out_ << "  cmp w12, #8\n";
  out_ << "  b.lt " << tail << '\n';
  out_ << "  movi v16.4s, #0\n";
  out_ << "  mov w14, #1\n";
  out_ << "  ins v16.s[1], w14\n";
  out_ << "  mov w14, #2\n";
  out_ << "  ins v16.s[2], w14\n";
  out_ << "  mov w14, #3\n";
  out_ << "  ins v16.s[3], w14\n";
  out_ << "  movi v17.4s, #4\n";
  out_ << "  add v17.4s, v16.4s, v17.4s\n";
  emitLoadInteger("w14", static_cast<std::uint32_t>(period - 1), false);
  out_ << "  dup v21.4s, w14\n";
  out_ << "  dup v22.4s, w11\n";
  out_ << "  movi v23.4s, #8\n";
  out_ << vectorLoop << ":\n";
  out_ << "  and v19.16b, v16.16b, v21.16b\n";
  out_ << "  and v20.16b, v17.16b, v21.16b\n";
  out_ << "  cmeq v19.4s, v19.4s, #0\n";
  out_ << "  cmeq v20.4s, v20.4s, #0\n";
  out_ << "  bsl v19.16b, v22.16b, v16.16b\n";
  out_ << "  bsl v20.16b, v22.16b, v17.16b\n";
  out_ << "  stp q19, q20, [x9], #32\n";
  out_ << "  add v16.4s, v16.4s, v23.4s\n";
  out_ << "  add v17.4s, v17.4s, v23.4s\n";
  out_ << "  add w13, w13, #8\n";
  out_ << "  sub w12, w12, #8\n";
  out_ << "  cmp w12, #8\n";
  out_ << "  b.ge " << vectorLoop << '\n';
  out_ << tail << ":\n";
  out_ << "  cbz w12, " << done << '\n';
  emitLoadInteger("w14", static_cast<std::uint32_t>(period - 1), false);
  out_ << tailLoop << ":\n";
  out_ << "  tst w13, w14\n";
  out_ << "  csel w15, w11, w13, eq\n";
  out_ << "  str w15, [x9], #4\n";
  out_ << "  add w13, w13, #1\n";
  out_ << "  subs w12, w12, #1\n";
  out_ << "  b.ne " << tailLoop << '\n';
  out_ << "  b " << done << '\n';
  out_ << zero << ":\n";
  out_ << "  mov w13, wzr\n";
  out_ << done << ":\n";
  std::string destination = definitionRegister(instruction.definition);
  moveRegister(destination, "w13", MachineValueClass::Gpr32);
  commitDefinition(instruction.definition, destination);
}

void FunctionEmitter::emitRepeatDivRemPow2(const MachineInstruction& instruction) {
  std::string value = readOperand(instruction.operands.at(0), 0);
  if (value != "w9") out_ << "  mov w9, " << value << '\n';
  std::string count = readOperand(instruction.operands.at(1), 1);
  if (count != "w10") out_ << "  mov w10, " << count << '\n';
  int shift = static_cast<int>(instruction.immediate);
  int zeroThreshold = (32 + shift - 1) / shift;
  std::uint32_t remainderMask = (1U << shift) - 1U;
  std::string quotientReady = localLabel("repeat_div_quotient");
  std::string zero = localLabel("repeat_div_zero");
  std::string done = localLabel("repeat_div_done");

  out_ << "  cmp w10, #0\n";
  out_ << "  b.le " << quotientReady << '\n';
  out_ << "  cmp w10, #" << zeroThreshold << '\n';
  out_ << "  b.ge " << zero << '\n';
  emitLoadInteger("w11", static_cast<std::uint32_t>(shift), false);
  out_ << "  mul w10, w10, w11\n";
  out_ << "  asr w11, w9, #31\n";
  emitLoadInteger("w12", 0xffffffffU, false);
  out_ << "  lsl w12, w12, w10\n";
  out_ << "  mvn w12, w12\n";
  out_ << "  and w11, w11, w12\n";
  out_ << "  add w9, w9, w11\n";
  out_ << "  asr w9, w9, w10\n";
  out_ << quotientReady << ":\n";
  emitLoadInteger("w12", remainderMask, false);
  out_ << "  asr w11, w9, #31\n";
  out_ << "  and w11, w11, w12\n";
  out_ << "  add w9, w9, w11\n";
  out_ << "  and w9, w9, w12\n";
  out_ << "  sub w9, w9, w11\n";
  out_ << "  b " << done << '\n';
  out_ << zero << ":\n";
  out_ << "  mov w9, wzr\n";
  out_ << done << ":\n";
  std::string destination = definitionRegister(instruction.definition);
  moveRegister(destination, "w9", MachineValueClass::Gpr32);
  commitDefinition(instruction.definition, destination);
}

void FunctionEmitter::emitCountTrailingZeros(const MachineInstruction& instruction) {
  std::string source = readOperand(instruction.operands.at(0), 0);
  std::string destination = definitionRegister(instruction.definition);
  out_ << "  rbit " << destination << ", " << source << '\n';
  out_ << "  clz " << destination << ", " << destination << '\n';
  commitDefinition(instruction.definition, destination);
}


}  // namespace mc::aarch64_detail
