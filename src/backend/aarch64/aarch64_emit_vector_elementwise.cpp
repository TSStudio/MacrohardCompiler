#include "aarch64_emitter_internal.h"

#include <stdexcept>

namespace mc::aarch64_detail {

void FunctionEmitter::emitVectorFill(const MachineInstruction& instruction) {
    const char* working[] = {"x9", "x10", "w11", "w12", "w14"};
    const int scratchIndices[] = {0, 1, 2, 3, 5};
    for (std::size_t i = 0; i < instruction.operands.size(); ++i) {
        std::string source = readOperand(instruction.operands[i], scratchIndices[i]);
        if (source != working[i]) out_ << "  mov " << working[i] << ", " << source << '\n';
    }
    std::string zero = localLabel("fill_zero");
    std::string safe = localLabel("fill_safe");
    std::string vectorLoop = localLabel("fill_vector_loop");
    std::string tail = localLabel("fill_tail");
    std::string tailLoop = localLabel("fill_tail_loop");
    std::string scalarLoop = localLabel("fill_scalar_loop");
    std::string done = localLabel("fill_done");

    out_ << "  cmp w14, #0\n";
    out_ << "  b.le " << zero << '\n';
    out_ << "  sxtw x15, w14\n";
    out_ << "  lsl x15, x15, #2\n";
    out_ << "  add x16, x9, x15\n";
    out_ << "  add x17, x10, x15\n";
    out_ << "  cmp x9, x10\n";
    out_ << "  b.eq " << safe << '\n';
    out_ << "  cmp x9, x17\n";
    out_ << "  b.hs " << safe << '\n';
    out_ << "  cmp x10, x16\n";
    out_ << "  b.lo " << scalarLoop << '\n';
    out_ << safe << ":\n";
    out_ << "  dup v16.4s, w11\n";
    out_ << "  dup v17.4s, w12\n";
    out_ << "  mov w15, w14\n";
    out_ << "  cmp w15, #4\n";
    out_ << "  b.lt " << tail << '\n';
    out_ << vectorLoop << ":\n";
    out_ << "  str q16, [x9], #16\n";
    out_ << "  str q17, [x10], #16\n";
    out_ << "  sub w15, w15, #4\n";
    out_ << "  cmp w15, #4\n";
    out_ << "  b.ge " << vectorLoop << '\n';
    out_ << tail << ":\n";
    out_ << "  cbz w15, " << done << '\n';
    out_ << tailLoop << ":\n";
    out_ << "  str w11, [x9], #4\n";
    out_ << "  str w12, [x10], #4\n";
    out_ << "  subs w15, w15, #1\n";
    out_ << "  b.ne " << tailLoop << '\n';
    out_ << "  b " << done << '\n';
    out_ << scalarLoop << ":\n";
    out_ << "  mov w15, w14\n";
    std::string scalarBody = localLabel("fill_scalar_body");
    out_ << scalarBody << ":\n";
    out_ << "  str w11, [x9], #4\n";
    out_ << "  str w12, [x10], #4\n";
    out_ << "  subs w15, w15, #1\n";
    out_ << "  b.ne " << scalarBody << '\n';
    out_ << "  b " << done << '\n';
    out_ << zero << ":\n";
    out_ << "  mov w14, wzr\n";
    out_ << done << ":\n";
    std::string destination = definitionRegister(instruction.definition);
    moveRegister(destination, "w14", MachineValueClass::Gpr32);
    commitDefinition(instruction.definition, destination);
}

void FunctionEmitter::emitVectorAxpy(const MachineInstruction& instruction, bool floating) {
    std::string destinationSource = readOperand(instruction.operands.at(0), 0);
    std::string sourceSource = readOperand(instruction.operands.at(1), 1);
    std::string coefficientSource = readOperand(instruction.operands.at(2), 2);
    std::string countSource = readOperand(instruction.operands.at(3), 3);
    moveRegister("x9", destinationSource, MachineValueClass::Gpr64);
    moveRegister("x10", sourceSource, MachineValueClass::Gpr64);
    if (floating)
        moveRegister("s20", coefficientSource, MachineValueClass::Fpr32);
    else
        moveRegister("w11", coefficientSource, MachineValueClass::Gpr32);
    moveRegister("w12", countSource, MachineValueClass::Gpr32);
    std::string zero = localLabel("axpy_zero");
    std::string safe = localLabel("axpy_safe");
    std::string scalar = localLabel("axpy_scalar");
    std::string vector16 = localLabel("axpy_vector16");
    std::string vector4 = localLabel("axpy_vector4");
    std::string tail = localLabel("axpy_tail");
    std::string done = localLabel("axpy_done");
    out_ << "  cmp w12, #0\n";
    out_ << "  b.le " << zero << '\n';
    out_ << "  mov w17, w12\n";
    if (instruction.symbol != "proven-noalias") {
        out_ << "  sxtw x14, w12\n";
        out_ << "  lsl x14, x14, #2\n";
        out_ << "  add x15, x9, x14\n";
        out_ << "  add x16, x10, x14\n";
        out_ << "  cmp x9, x10\n";
        out_ << "  b.eq " << safe << '\n';
        out_ << "  cmp x9, x16\n";
        out_ << "  b.hs " << safe << '\n';
        out_ << "  cmp x10, x15\n";
        out_ << "  b.lo " << scalar << '\n';
        out_ << safe << ":\n";
    }
    if (floating)
        out_ << "  dup v18.4s, v20.s[0]\n";
    else
        out_ << "  dup v18.4s, w11\n";
    out_ << "  cmp w12, #16\n";
    out_ << "  b.lt " << vector4 << '\n';
    out_ << vector16 << ":\n";
    out_ << "  ldp q16, q17, [x9]\n";
    out_ << "  ldp q23, q24, [x10], #32\n";
    out_ << "  ldp q21, q22, [x9, #32]\n";
    if (floating) {
        out_ << "  fmul v23.4s, v23.4s, v18.4s\n";
        out_ << "  fmul v24.4s, v24.4s, v18.4s\n";
    } else {
        out_ << "  " << (instruction.predicate == "-" ? "mls" : "mla")
             << " v16.4s, v23.4s, v18.4s\n";
        out_ << "  " << (instruction.predicate == "-" ? "mls" : "mla")
             << " v17.4s, v24.4s, v18.4s\n";
    }
    out_ << "  ldp q25, q26, [x10], #32\n";
    if (floating) {
        out_ << "  fmul v25.4s, v25.4s, v18.4s\n";
        out_ << "  fmul v26.4s, v26.4s, v18.4s\n";
        const char* operation = instruction.predicate == "-" ? "fsub" : "fadd";
        out_ << "  " << operation << " v16.4s, v16.4s, v23.4s\n";
        out_ << "  " << operation << " v17.4s, v17.4s, v24.4s\n";
        out_ << "  " << operation << " v21.4s, v21.4s, v25.4s\n";
        out_ << "  " << operation << " v22.4s, v22.4s, v26.4s\n";
    } else {
        out_ << "  " << (instruction.predicate == "-" ? "mls" : "mla")
             << " v21.4s, v25.4s, v18.4s\n";
        out_ << "  " << (instruction.predicate == "-" ? "mls" : "mla")
             << " v22.4s, v26.4s, v18.4s\n";
    }
    out_ << "  stp q16, q17, [x9], #32\n";
    out_ << "  stp q21, q22, [x9], #32\n";
    out_ << "  sub w12, w12, #16\n";
    out_ << "  cmp w12, #16\n";
    out_ << "  b.ge " << vector16 << '\n';
    out_ << vector4 << ":\n";
    out_ << "  cmp w12, #4\n";
    out_ << "  b.lt " << tail << '\n';
    out_ << "  ldr q16, [x9]\n";
    out_ << "  ldr q17, [x10], #16\n";
    if (floating) {
        out_ << "  fmul v17.4s, v17.4s, v18.4s\n";
        out_ << "  " << (instruction.predicate == "-" ? "fsub" : "fadd")
             << " v16.4s, v16.4s, v17.4s\n";
    } else {
        out_ << "  " << (instruction.predicate == "-" ? "mls" : "mla")
             << " v16.4s, v17.4s, v18.4s\n";
    }
    out_ << "  str q16, [x9], #16\n";
    out_ << "  sub w12, w12, #4\n";
    out_ << "  b " << vector4 << '\n';
    out_ << tail << ":\n";
    out_ << "  cbz w12, " << done << '\n';
    out_ << scalar << ":\n";
    if (floating) {
        out_ << "  ldr s17, [x9]\n";
        out_ << "  ldr s18, [x10], #4\n";
        out_ << "  fmul s18, s18, s20\n";
        out_ << "  " << (instruction.predicate == "-" ? "fsub" : "fadd")
             << " s17, s17, s18\n";
        out_ << "  str s17, [x9], #4\n";
    } else {
        out_ << "  ldr w14, [x9]\n";
        out_ << "  ldr w15, [x10], #4\n";
        out_ << "  mul w15, w15, w11\n";
        out_ << "  " << (instruction.predicate == "-" ? "sub" : "add")
             << " w14, w14, w15\n";
        out_ << "  str w14, [x9], #4\n";
    }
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

void FunctionEmitter::emitVectorAffine(const MachineInstruction& instruction) {
    moveRegister("x9", readOperand(instruction.operands.at(0), 0), MachineValueClass::Gpr64);
    moveRegister("x10", readOperand(instruction.operands.at(1), 1), MachineValueClass::Gpr64);
    moveRegister("x11", readOperand(instruction.operands.at(2), 2), MachineValueClass::Gpr64);
    moveRegister("w12", readOperand(instruction.operands.at(3), 3), MachineValueClass::Gpr32);
    moveRegister("w13", readOperand(instruction.operands.at(4), 4), MachineValueClass::Gpr32);
    moveRegister("w14", readOperand(instruction.operands.at(5), 5), MachineValueClass::Gpr32);
    std::string zero = localLabel("affine_zero");
    std::string checkSecond = localLabel("affine_check_second");
    std::string safe = localLabel("affine_safe");
    std::string scalar = localLabel("affine_scalar");
    std::string vectorLoop = localLabel("affine_vector");
    std::string tail = localLabel("affine_tail");
    std::string done = localLabel("affine_done");
    out_ << "  cmp w14, #0\n";
    out_ << "  b.le " << zero << '\n';
    out_ << "  mov w17, w14\n";
    out_ << "  sxtw x15, w14\n";
    out_ << "  lsl x15, x15, #2\n";
    out_ << "  add x16, x9, x15\n";
    out_ << "  cmp x9, x10\n";
    out_ << "  b.eq " << checkSecond << '\n';
    out_ << "  add x17, x10, x15\n";
    out_ << "  cmp x9, x17\n";
    out_ << "  b.hs " << checkSecond << '\n';
    out_ << "  cmp x10, x16\n";
    out_ << "  b.lo " << scalar << '\n';
    out_ << checkSecond << ":\n";
    out_ << "  cmp x9, x11\n";
    out_ << "  b.eq " << safe << '\n';
    out_ << "  add x17, x11, x15\n";
    out_ << "  cmp x9, x17\n";
    out_ << "  b.hs " << safe << '\n';
    out_ << "  cmp x11, x16\n";
    out_ << "  b.lo " << scalar << '\n';
    out_ << safe << ":\n";
    out_ << "  dup v18.4s, w12\n";
    out_ << "  dup v19.4s, w13\n";
    out_ << "  cmp w14, #4\n";
    out_ << "  b.lt " << tail << '\n';
    out_ << vectorLoop << ":\n";
    out_ << "  ldr q16, [x10], #16\n";
    out_ << "  ldr q17, [x11], #16\n";
    out_ << "  mul v16.4s, v16.4s, v18.4s\n";
    out_ << "  mla v16.4s, v17.4s, v19.4s\n";
    out_ << "  str q16, [x9], #16\n";
    out_ << "  sub w14, w14, #4\n";
    out_ << "  cmp w14, #4\n";
    out_ << "  b.ge " << vectorLoop << '\n';
    out_ << tail << ":\n";
    out_ << "  cbz w14, " << done << '\n';
    out_ << scalar << ":\n";
    out_ << "  ldr w15, [x10], #4\n";
    out_ << "  ldr w16, [x11], #4\n";
    out_ << "  mul w15, w15, w12\n";
    out_ << "  madd w15, w16, w13, w15\n";
    out_ << "  str w15, [x9], #4\n";
    out_ << "  subs w14, w14, #1\n";
    out_ << "  b.ne " << scalar << '\n';
    out_ << "  b " << done << '\n';
    out_ << zero << ":\n";
    out_ << "  mov w17, wzr\n";
    out_ << done << ":\n";
    std::string destination = definitionRegister(instruction.definition);
    moveRegister(destination, "w17", MachineValueClass::Gpr32);
    commitDefinition(instruction.definition, destination);
}

}  // namespace mc::aarch64_detail
