#include "aarch64_emitter_internal.h"

#include <stdexcept>

namespace mc::aarch64_detail {

void FunctionEmitter::emitVectorMulAdd(const MachineInstruction& instruction) {
    const char* working[] = {"x9", "x10", "x11", "w12"};
    for (std::size_t i = 0; i < instruction.operands.size(); ++i) {
        std::string source = readOperand(instruction.operands[i], static_cast<int>(i));
        if (source != working[i]) out_ << "  mov " << working[i] << ", " << source << '\n';
    }

    std::string zero = localLabel("vector_zero");
    std::string sourceSafe = localLabel("vector_source_safe");
    std::string coefficientSafe = localLabel("vector_coefficient_safe");
    std::string vectorLoop = localLabel("vector_loop");
    std::string tail = localLabel("vector_tail");
    std::string tailLoop = localLabel("vector_tail_loop");
    std::string scalarLoop = localLabel("vector_scalar_loop");
    std::string done = localLabel("vector_done");

    out_ << "  cmp w12, #0\n";
    out_ << "  b.le " << zero << '\n';
    out_ << "  mov w17, w12\n";
    if (instruction.predicate != "proven-noalias") {
        out_ << "  sxtw x16, w12\n";
        out_ << "  lsl x16, x16, #2\n";
        out_ << "  add x14, x9, x16\n";
        out_ << "  add x15, x10, x16\n";
        out_ << "  cmp x9, x10\n";
        out_ << "  b.eq " << sourceSafe << '\n';
        out_ << "  cmp x9, x15\n";
        out_ << "  b.hs " << sourceSafe << '\n';
        out_ << "  cmp x10, x14\n";
        out_ << "  b.lo " << scalarLoop << '\n';
        out_ << sourceSafe << ":\n";
        out_ << "  cmp x11, x9\n";
        out_ << "  b.lo " << coefficientSafe << '\n';
        out_ << "  cmp x11, x14\n";
        out_ << "  b.lo " << scalarLoop << '\n';
        out_ << coefficientSafe << ":\n";
    }
    out_ << "  ldr w14, [x11]\n";
    out_ << "  dup v16.4s, w14\n";
    out_ << "  cmp w12, #4\n";
    out_ << "  b.lt " << tail << '\n';
    out_ << vectorLoop << ":\n";
    out_ << "  ldr q17, [x9], #16\n";
    out_ << "  ldr q18, [x10], #16\n";
    out_ << "  mla v18.4s, v17.4s, v16.4s\n";
    out_ << "  str q18, [x9, #-16]\n";
    out_ << "  sub w12, w12, #4\n";
    out_ << "  cmp w12, #4\n";
    out_ << "  b.ge " << vectorLoop << '\n';
    out_ << tail << ":\n";
    out_ << "  cbz w12, " << done << '\n';
    out_ << tailLoop << ":\n";
    out_ << "  ldr w15, [x9], #4\n";
    out_ << "  ldr w16, [x10], #4\n";
    out_ << "  madd w15, w15, w14, w16\n";
    out_ << "  str w15, [x9, #-4]\n";
    out_ << "  subs w12, w12, #1\n";
    out_ << "  b.ne " << tailLoop << '\n';
    out_ << "  b " << done << '\n';
    out_ << scalarLoop << ":\n";
    out_ << "  ldr w14, [x11]\n";
    out_ << "  ldr w15, [x9], #4\n";
    out_ << "  ldr w16, [x10], #4\n";
    out_ << "  madd w15, w15, w14, w16\n";
    out_ << "  str w15, [x9, #-4]\n";
    out_ << "  subs w12, w12, #1\n";
    out_ << "  b.ne " << scalarLoop << '\n';
    out_ << "  b " << done << '\n';
    out_ << zero << ":\n";
    out_ << "  mov w17, wzr\n";
    out_ << done << ":\n";
    std::string destination = definitionRegister(instruction.definition);
    moveRegister(destination, "w17", MachineValueClass::Gpr32);
    commitDefinition(instruction.definition, destination);
}

void FunctionEmitter::emitVectorDot(const MachineInstruction& instruction) {
    const char* working[] = {"x9", "x10", "w11", "w12"};
    for (std::size_t i = 0; i < 4; ++i) {
        std::string source =
            readOperand(instruction.operands.at(i), static_cast<int>(i));
        if (source != working[i]) {
            out_ << "  mov " << working[i] << ", " << source << '\n';
        }
    }

    std::string vector16 = localLabel("dot_vector16");
    std::string vector8 = localLabel("dot_vector8");
    std::string vector4 = localLabel("dot_vector4");
    std::string reduce = localLabel("dot_reduce");
    std::string scalar = localLabel("dot_scalar");
    std::string done = localLabel("dot_done");

    out_ << "  cmp w12, #0\n";
    out_ << "  b.le " << done << '\n';
    out_ << "  movi v16.4s, #0\n";
    out_ << "  movi v17.4s, #0\n";
    out_ << "  movi v18.4s, #0\n";
    out_ << "  movi v19.4s, #0\n";
    out_ << "  cmp w12, #16\n";
    out_ << "  b.lt " << vector8 << '\n';
    out_ << vector16 << ":\n";
    out_ << "  ldp q20, q21, [x9], #32\n";
    out_ << "  ldp q22, q23, [x10], #32\n";
    out_ << "  mla v16.4s, v20.4s, v22.4s\n";
    out_ << "  mla v17.4s, v21.4s, v23.4s\n";
    out_ << "  ldp q24, q25, [x9], #32\n";
    out_ << "  ldp q26, q27, [x10], #32\n";
    out_ << "  mla v18.4s, v24.4s, v26.4s\n";
    out_ << "  mla v19.4s, v25.4s, v27.4s\n";
    out_ << "  sub w12, w12, #16\n";
    out_ << "  cmp w12, #16\n";
    out_ << "  b.ge " << vector16 << '\n';
    out_ << vector8 << ":\n";
    out_ << "  cmp w12, #8\n";
    out_ << "  b.lt " << vector4 << '\n';
    out_ << "  ldp q20, q21, [x9], #32\n";
    out_ << "  ldp q22, q23, [x10], #32\n";
    out_ << "  mla v16.4s, v20.4s, v22.4s\n";
    out_ << "  mla v17.4s, v21.4s, v23.4s\n";
    out_ << "  sub w12, w12, #8\n";
    out_ << vector4 << ":\n";
    out_ << "  cmp w12, #4\n";
    out_ << "  b.lt " << reduce << '\n';
    out_ << "  ldr q20, [x9], #16\n";
    out_ << "  ldr q22, [x10], #16\n";
    out_ << "  mla v18.4s, v20.4s, v22.4s\n";
    out_ << "  sub w12, w12, #4\n";
    out_ << reduce << ":\n";
    out_ << "  add v16.4s, v16.4s, v17.4s\n";
    out_ << "  add v18.4s, v18.4s, v19.4s\n";
    out_ << "  add v16.4s, v16.4s, v18.4s\n";
    out_ << "  addv s16, v16.4s\n";
    out_ << "  mov w13, v16.s[0]\n";
    out_ << "  " << (instruction.predicate == "-" ? "sub" : "add")
         << " w11, w11, w13\n";
    out_ << "  cbz w12, " << done << '\n';
    out_ << scalar << ":\n";
    out_ << "  ldr w14, [x9], #4\n";
    out_ << "  ldr w15, [x10], #4\n";
    out_ << "  " << (instruction.predicate == "-" ? "msub" : "madd")
         << " w11, w14, w15, w11\n";
    out_ << "  subs w12, w12, #1\n";
    out_ << "  b.ne " << scalar << '\n';
    out_ << done << ":\n";
    std::string destination = definitionRegister(instruction.definition);
    moveRegister(destination, "w11", MachineValueClass::Gpr32);
    commitDefinition(instruction.definition, destination);
}

void FunctionEmitter::emitVectorConditionalDot(const MachineInstruction& instruction) {
    const char* working[] = {"x9", "x10", "x11", "x12", "w13"};
    for (std::size_t i = 0; i < instruction.operands.size(); ++i) {
        std::string source = readOperand(instruction.operands[i], static_cast<int>(i));
        if (source != working[i]) out_ << "  mov " << working[i] << ", " << source << '\n';
    }

    std::string vector16 = localLabel("conditional_dot_vector16");
    std::string vector8 = localLabel("conditional_dot_vector8");
    std::string vector4 = localLabel("conditional_dot_vector4");
    std::string reduce = localLabel("conditional_dot_reduce");
    std::string scalar = localLabel("conditional_dot_scalar");
    std::string done = localLabel("conditional_dot_done");

    out_ << "  movi v16.4s, #0\n";
    out_ << "  movi v17.4s, #0\n";
    out_ << "  movi v18.4s, #0\n";
    out_ << "  movi v19.4s, #0\n";
    out_ << "  movi v20.4s, #1\n";
    out_ << "  cmp w13, #16\n";
    out_ << "  b.lt " << vector8 << '\n';
    out_ << vector16 << ":\n";
    out_ << "  ldp q21, q22, [x9], #32\n";
    out_ << "  ldp q23, q24, [x10], #32\n";
    out_ << "  and v21.16b, v21.16b, v23.16b\n";
    out_ << "  and v22.16b, v22.16b, v24.16b\n";
    out_ << "  and v21.16b, v21.16b, v20.16b\n";
    out_ << "  and v22.16b, v22.16b, v20.16b\n";
    out_ << "  cmeq v21.4s, v21.4s, #0\n";
    out_ << "  cmeq v22.4s, v22.4s, #0\n";
    out_ << "  ldp q23, q24, [x11], #32\n";
    out_ << "  ldp q25, q26, [x12], #32\n";
    out_ << "  mul v23.4s, v23.4s, v25.4s\n";
    out_ << "  mul v24.4s, v24.4s, v26.4s\n";
    out_ << "  and v23.16b, v23.16b, v21.16b\n";
    out_ << "  and v24.16b, v24.16b, v22.16b\n";
    out_ << "  add v16.4s, v16.4s, v23.4s\n";
    out_ << "  add v17.4s, v17.4s, v24.4s\n";
    out_ << "  ldp q21, q22, [x9], #32\n";
    out_ << "  ldp q23, q24, [x10], #32\n";
    out_ << "  and v21.16b, v21.16b, v23.16b\n";
    out_ << "  and v22.16b, v22.16b, v24.16b\n";
    out_ << "  and v21.16b, v21.16b, v20.16b\n";
    out_ << "  and v22.16b, v22.16b, v20.16b\n";
    out_ << "  cmeq v21.4s, v21.4s, #0\n";
    out_ << "  cmeq v22.4s, v22.4s, #0\n";
    out_ << "  ldp q23, q24, [x11], #32\n";
    out_ << "  ldp q25, q26, [x12], #32\n";
    out_ << "  mul v23.4s, v23.4s, v25.4s\n";
    out_ << "  mul v24.4s, v24.4s, v26.4s\n";
    out_ << "  and v23.16b, v23.16b, v21.16b\n";
    out_ << "  and v24.16b, v24.16b, v22.16b\n";
    out_ << "  add v18.4s, v18.4s, v23.4s\n";
    out_ << "  add v19.4s, v19.4s, v24.4s\n";
    out_ << "  sub w13, w13, #16\n";
    out_ << "  cmp w13, #16\n";
    out_ << "  b.ge " << vector16 << '\n';
    out_ << vector8 << ":\n";
    out_ << "  cmp w13, #8\n";
    out_ << "  b.lt " << vector4 << '\n';
    out_ << "  ldp q21, q22, [x9], #32\n";
    out_ << "  ldp q23, q24, [x10], #32\n";
    out_ << "  and v21.16b, v21.16b, v23.16b\n";
    out_ << "  and v22.16b, v22.16b, v24.16b\n";
    out_ << "  and v21.16b, v21.16b, v20.16b\n";
    out_ << "  and v22.16b, v22.16b, v20.16b\n";
    out_ << "  cmeq v21.4s, v21.4s, #0\n";
    out_ << "  cmeq v22.4s, v22.4s, #0\n";
    out_ << "  ldp q23, q24, [x11], #32\n";
    out_ << "  ldp q25, q26, [x12], #32\n";
    out_ << "  mul v23.4s, v23.4s, v25.4s\n";
    out_ << "  mul v24.4s, v24.4s, v26.4s\n";
    out_ << "  and v23.16b, v23.16b, v21.16b\n";
    out_ << "  and v24.16b, v24.16b, v22.16b\n";
    out_ << "  add v16.4s, v16.4s, v23.4s\n";
    out_ << "  add v17.4s, v17.4s, v24.4s\n";
    out_ << "  sub w13, w13, #8\n";
    out_ << vector4 << ":\n";
    out_ << "  cmp w13, #4\n";
    out_ << "  b.lt " << reduce << '\n';
    out_ << "  ldr q21, [x9], #16\n";
    out_ << "  ldr q23, [x10], #16\n";
    out_ << "  and v21.16b, v21.16b, v23.16b\n";
    out_ << "  and v21.16b, v21.16b, v20.16b\n";
    out_ << "  cmeq v21.4s, v21.4s, #0\n";
    out_ << "  ldr q23, [x11], #16\n";
    out_ << "  ldr q25, [x12], #16\n";
    out_ << "  mul v23.4s, v23.4s, v25.4s\n";
    out_ << "  and v23.16b, v23.16b, v21.16b\n";
    out_ << "  add v18.4s, v18.4s, v23.4s\n";
    out_ << "  sub w13, w13, #4\n";
    out_ << reduce << ":\n";
    out_ << "  add v16.4s, v16.4s, v17.4s\n";
    out_ << "  add v18.4s, v18.4s, v19.4s\n";
    out_ << "  add v16.4s, v16.4s, v18.4s\n";
    out_ << "  addv s16, v16.4s\n";
    out_ << "  mov w17, v16.s[0]\n";
    out_ << "  cbz w13, " << done << '\n';
    out_ << scalar << ":\n";
    out_ << "  ldr w14, [x9], #4\n";
    out_ << "  ldr w15, [x10], #4\n";
    out_ << "  and w14, w14, w15\n";
    out_ << "  tbnz w14, #0, 1f\n";
    out_ << "  ldr w14, [x11], #4\n";
    out_ << "  ldr w15, [x12], #4\n";
    out_ << "  madd w17, w14, w15, w17\n";
    out_ << "  b 2f\n";
    out_ << "1:\n";
    out_ << "  add x11, x11, #4\n";
    out_ << "  add x12, x12, #4\n";
    out_ << "2:\n";
    out_ << "  subs w13, w13, #1\n";
    out_ << "  b.ne " << scalar << '\n';
    out_ << done << ":\n";
    std::string destination = definitionRegister(instruction.definition);
    moveRegister(destination, "w17", MachineValueClass::Gpr32);
    commitDefinition(instruction.definition, destination);
}

}  // namespace mc::aarch64_detail
