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
    if (instruction.operands.size() != 4 && instruction.operands.size() != 5) {
        throw std::runtime_error("invalid vector iota fill operand count");
    }
    std::string pointer = readOperand(instruction.operands.at(0), 0);
    std::string count = readOperand(instruction.operands.at(1), 1);
    std::string replacement = readOperand(instruction.operands.at(2), 2);
    std::int64_t period = instruction.operands.at(3).integer;
    const bool hasStart = instruction.operands.size() == 5;
    std::string start =
        hasStart ? readOperand(instruction.operands.at(4), 4) : std::string();
    if (pointer != "x9") out_ << "  mov x9, " << pointer << '\n';
    if (count != "w10") out_ << "  mov w10, " << count << '\n';
    if (replacement != "w11") out_ << "  mov w11, " << replacement << '\n';
    if (hasStart && start != "w15") out_ << "  mov w15, " << start << '\n';

    std::string zero = localLabel("iota_zero");
    std::string tail = localLabel("iota_tail");
    std::string vectorLoop = localLabel("iota_vector_loop");
    std::string tailLoop = localLabel("iota_tail_loop");
    std::string done = localLabel("iota_done");
    out_ << "  cmp w10, #0\n";
    out_ << "  b.le " << zero << '\n';
    out_ << "  mov w12, w10\n";
    if (hasStart) {
        out_ << "  mov w13, w15\n";
    } else {
        out_ << "  mov w13, wzr\n";
    }
    out_ << "  cmp w12, #8\n";
    out_ << "  b.lt " << tail << '\n';
    out_ << "  movi v16.4s, #0\n";
    out_ << "  mov w14, #1\n";
    out_ << "  ins v16.s[1], w14\n";
    out_ << "  mov w14, #2\n";
    out_ << "  ins v16.s[2], w14\n";
    out_ << "  mov w14, #3\n";
    out_ << "  ins v16.s[3], w14\n";
    if (hasStart) {
        out_ << "  dup v18.4s, w15\n";
        out_ << "  add v16.4s, v16.4s, v18.4s\n";
    }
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
    if (hasStart) {
        out_ << "  mov w13, w15\n";
    } else {
        out_ << "  mov w13, wzr\n";
    }
    out_ << done << ":\n";
    std::string destination = definitionRegister(instruction.definition);
    moveRegister(destination, "w13", MachineValueClass::Gpr32);
    commitDefinition(instruction.definition, destination);
}

void FunctionEmitter::emitVectorCopyI32(
    const MachineInstruction& instruction) {
    if (instruction.operands.size() != 3) {
        throw std::runtime_error("invalid vector copy operand count");
    }
    const std::string vector = localLabel("copy_vector");
    const std::string vectorLoop = localLabel("copy_vector_loop");
    const std::string vector4 = localLabel("copy_vector4");
    const std::string scalar = localLabel("copy_scalar");
    const std::string scalarLoop = localLabel("copy_scalar_loop");
    const std::string zero = localLabel("copy_zero");
    const std::string done = localLabel("copy_done");
    const bool noAlias = instruction.predicate == "noalias";

    // A proven no-alias copy of a compile-time 16-element block is a fixed
    // 64-byte transfer, not a runtime-sized copy. Keep the generic path for
    // all other lengths and for overlapping copies.
    if (noAlias && instruction.operands[2].kind == MachineOperandKind::IntegerImmediate &&
        instruction.operands[2].integer == 16) {
        auto readCopyBase = [&](const MachineOperand& operand, int scratch) {
            if (operand.kind == MachineOperandKind::StackObject) {
                const MachineStackObject& object = function_.stackObjects.at(
                    static_cast<std::size_t>(operand.stackObject));
                if (object.offset == 0) return std::string("sp");
            }
            return readOperand(operand, scratch);
        };
        const std::string destination = readCopyBase(instruction.operands[0], 0);
        const std::string source = readCopyBase(instruction.operands[1], 1);
        out_ << "  ldp q16, q17, [" << source << "]\n";
        out_ << "  ldp q18, q19, [" << source << ", #32]\n";
        out_ << "  stp q16, q17, [" << destination << "]\n";
        out_ << "  stp q18, q19, [" << destination << ", #32]\n";
        if (instruction.definition >= 0) {
            emitLoadInteger("w16", 16, false);
            const std::string result = definitionRegister(instruction.definition);
            moveRegister(result, "w16", MachineValueClass::Gpr32);
            commitDefinition(instruction.definition, result);
        }
        return;
    }

    moveRegister("x9", readOperand(instruction.operands[0], 0),
                 MachineValueClass::Gpr64);
    moveRegister("x10", readOperand(instruction.operands[1], 1),
                 MachineValueClass::Gpr64);
    moveRegister("w11", readOperand(instruction.operands[2], 2),
                 MachineValueClass::Gpr32);

    out_ << "  cmp w11, #0\n";
    out_ << "  b.le " << zero << '\n';
    out_ << "  mov w16, w11\n";
    out_ << "  cmp x9, x10\n";
    out_ << "  b.eq " << done << '\n';
    if (noAlias) {
        out_ << "  b " << vector << '\n';
    } else {
        out_ << "  uxtw x12, w11\n";
        out_ << "  lsl x12, x12, #2\n";
        out_ << "  add x14, x9, x12\n";
        out_ << "  add x15, x10, x12\n";
        out_ << "  cmp x14, x10\n";
        out_ << "  b.ls " << vector << '\n';
        out_ << "  cmp x15, x9\n";
        out_ << "  b.ls " << vector << '\n';
        out_ << "  b " << scalar << '\n';
    }

    out_ << vector << ":\n";
    out_ << "  cmp w11, #8\n";
    out_ << "  b.lt " << vector4 << '\n';
    out_ << vectorLoop << ":\n";
    out_ << "  ldp q16, q17, [x10], #32\n";
    out_ << "  stp q16, q17, [x9], #32\n";
    out_ << "  sub w11, w11, #8\n";
    out_ << "  cmp w11, #8\n";
    out_ << "  b.ge " << vectorLoop << '\n';
    out_ << vector4 << ":\n";
    out_ << "  cmp w11, #4\n";
    out_ << "  b.lt " << scalar << '\n';
    out_ << "  ldr q16, [x10], #16\n";
    out_ << "  str q16, [x9], #16\n";
    out_ << "  sub w11, w11, #4\n";

    out_ << scalar << ":\n";
    out_ << "  cbz w11, " << done << '\n';
    out_ << scalarLoop << ":\n";
    out_ << "  ldr w14, [x10], #4\n";
    out_ << "  str w14, [x9], #4\n";
    out_ << "  subs w11, w11, #1\n";
    out_ << "  b.ne " << scalarLoop << '\n';
    out_ << "  b " << done << '\n';
    out_ << zero << ":\n";
    out_ << "  mov w16, wzr\n";
    out_ << done << ":\n";
    if (instruction.definition >= 0) {
        std::string destination =
            definitionRegister(instruction.definition);
        moveRegister(destination, "w16", MachineValueClass::Gpr32);
        commitDefinition(instruction.definition, destination);
    }
}

void FunctionEmitter::emitCountTrailingZeros(const MachineInstruction& instruction) {
    std::string source = readOperand(instruction.operands.at(0), 0);
    std::string destination = definitionRegister(instruction.definition);
    out_ << "  rbit " << destination << ", " << source << '\n';
    out_ << "  clz " << destination << ", " << destination << '\n';
    commitDefinition(instruction.definition, destination);
}

}  // namespace mc::aarch64_detail
