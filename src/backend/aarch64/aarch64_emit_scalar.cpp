#include "aarch64_emitter_internal.h"

#include <cstdlib>
#include <stdexcept>

namespace mc::aarch64_detail {

void FunctionEmitter::emitAtomicLoadAcquire(
    const MachineInstruction& instruction) {
    if (instruction.operands.size() != 1 || instruction.definition < 0) {
        throw std::runtime_error(
            "atomic acquire load requires one address and one definition (operands=" +
            std::to_string(instruction.operands.size()) +
            ", definition=" + std::to_string(instruction.definition) + ")");
    }
    std::string address = readOperand(instruction.operands.at(0), 0);
    std::string destination = definitionRegister(instruction.definition);
    out_ << "  ldar " << destination << ", [" << address << "]\n";
    commitDefinition(instruction.definition, destination);
}

void FunctionEmitter::emitAtomicStoreRelease(
    const MachineInstruction& instruction) {
    if (instruction.operands.size() != 2) {
        throw std::runtime_error(
            "atomic release store requires address and value operands");
    }
    moveRegister("x9", readOperand(instruction.operands.at(0), 0),
                 MachineValueClass::Gpr64);
    moveRegister("w10", readOperand(instruction.operands.at(1), 1),
                 MachineValueClass::Gpr32);
    out_ << "  stlr w10, [x9]\n";
    if (instruction.definition >= 0) {
        std::string destination = definitionRegister(instruction.definition);
        moveRegister(destination, "w10", MachineValueClass::Gpr32);
        commitDefinition(instruction.definition, destination);
    }
}

void FunctionEmitter::emitAtomicOrRelease(
    const MachineInstruction& instruction) {
    if (instruction.operands.size() != 2) {
        throw std::runtime_error(
            "atomic release OR requires address and value operands");
    }
    moveRegister("x9", readOperand(instruction.operands.at(0), 0),
                 MachineValueClass::Gpr64);
    moveRegister("w10", readOperand(instruction.operands.at(1), 1),
                 MachineValueClass::Gpr32);
    std::string retry = localLabel("atomic_or_retry");
    out_ << retry << ":\n";
    out_ << "  ldaxr w14, [x9]\n";
    out_ << "  orr w14, w14, w10\n";
    out_ << "  stlxr w15, w14, [x9]\n";
    out_ << "  cbnz w15, " << retry << '\n';
    if (instruction.definition >= 0) {
        std::string destination = definitionRegister(instruction.definition);
        moveRegister(destination, "w14", MachineValueClass::Gpr32);
        commitDefinition(instruction.definition, destination);
    }
}

void FunctionEmitter::emitBinary(const MachineInstruction& instruction, const std::string& mnemonic) {
    MachineOperand lhsOperand = instruction.operands.at(0);
    MachineOperand rhsOperand = instruction.operands.at(1);
    MachineValueClass cls =
        function_.virtualRegisters.at(static_cast<std::size_t>(instruction.definition));
    std::string destination = definitionRegister(instruction.definition);

    const bool logical = mnemonic == "and" || mnemonic == "orr" || mnemonic == "eor";
    const bool commutative =
        logical || mnemonic == "add" || mnemonic == "mul" ||
        mnemonic == "fadd" || mnemonic == "fmul";
    if (commutative && lhsOperand.kind == MachineOperandKind::IntegerImmediate &&
        rhsOperand.kind != MachineOperandKind::IntegerImmediate) {
        std::swap(lhsOperand, rhsOperand);
    }

    if (logical && rhsOperand.kind == MachineOperandKind::IntegerImmediate &&
        isLogicalImmediate32(static_cast<std::uint32_t>(rhsOperand.integer))) {
        std::string lhs = readOperand(lhsOperand, 0);
        out_ << "  " << mnemonic << ' ' << destination << ", " << lhs << ", #"
             << static_cast<std::uint32_t>(rhsOperand.integer) << '\n';
    } else if (mnemonic == "mul" &&
               rhsOperand.kind == MachineOperandKind::IntegerImmediate) {
        std::string lhs = readOperand(lhsOperand, 0);
        const std::int64_t multiplier = rhsOperand.integer;
        const std::uint64_t magnitude = absoluteMagnitude(multiplier);
        const bool powerOfTwo = magnitude != 0 && (magnitude & (magnitude - 1U)) == 0;
        const std::uint64_t plusOneBase =
            multiplier > 1 ? static_cast<std::uint64_t>(multiplier - 1) : 0;
        const bool powerOfTwoPlusOne =
            plusOneBase != 0 && (plusOneBase & (plusOneBase - 1U)) == 0;
        const int width = is64Bit(cls) ? 64 : 32;
        if (multiplier == 0) {
            moveRegister(destination, is64Bit(cls) ? "xzr" : "wzr", cls);
        } else if (multiplier == 1) {
            moveRegister(destination, lhs, cls);
        } else if (multiplier == -1) {
            out_ << "  neg " << destination << ", " << lhs << '\n';
        } else if (powerOfTwo && exactLog2(magnitude) < width) {
            const int shift = exactLog2(magnitude);
            if (multiplier < 0) {
                out_ << "  neg " << destination << ", " << lhs << ", lsl #" << shift << '\n';
            } else {
                out_ << "  lsl " << destination << ", " << lhs << ", #" << shift << '\n';
            }
        } else if (powerOfTwoPlusOne && exactLog2(plusOneBase) < width) {
            out_ << "  add " << destination << ", " << lhs << ", " << lhs << ", lsl #"
                 << exactLog2(plusOneBase) << '\n';
        } else {
            std::string rhs = readOperand(rhsOperand, 1);
            out_ << "  mul " << destination << ", " << lhs << ", " << rhs << '\n';
        }
    } else if (mnemonic == "sub" &&
               lhsOperand.kind == MachineOperandKind::IntegerImmediate &&
               lhsOperand.integer == 0 &&
               rhsOperand.kind != MachineOperandKind::IntegerImmediate) {
        std::string rhs = readOperand(rhsOperand, 0);
        out_ << "  neg " << destination << ", " << rhs << '\n';
    } else if ((mnemonic == "add" || mnemonic == "sub") &&
               rhsOperand.kind == MachineOperandKind::IntegerImmediate) {
        bool subtract = mnemonic == "sub";
        if (rhsOperand.integer < 0) subtract = !subtract;
        std::uint16_t immediate = 0;
        bool shifted = false;
        if (!encodeAddSubImmediate(absoluteMagnitude(rhsOperand.integer), immediate,
                                   shifted)) {
            std::string lhs = readOperand(lhsOperand, 0);
            std::string rhs = readOperand(rhsOperand, 1);
            out_ << "  " << mnemonic << ' ' << destination << ", " << lhs << ", " << rhs
                 << '\n';
            commitDefinition(instruction.definition, destination);
            return;
        }
        std::string lhs = readOperand(lhsOperand, 0);
        out_ << "  " << (subtract ? "sub" : "add") << ' ' << destination << ", " << lhs
             << ", #" << immediate;
        if (shifted) out_ << ", lsl #12";
        out_ << '\n';
    } else {
        std::string lhs = readOperand(lhsOperand, 0);
        std::string rhs = readOperand(rhsOperand, 1);
        out_ << "  " << mnemonic << ' ' << destination << ", " << lhs << ", " << rhs << '\n';
    }
    commitDefinition(instruction.definition, destination);
    (void)cls;
}

void FunctionEmitter::emitSignedConstantQuotient(const std::string& dividend, std::int32_t divisor) {
    if (divisor == 1) {
        if (dividend != "w14") out_ << "  mov w14, " << dividend << '\n';
        return;
    }
    if (divisor == -1) {
        out_ << "  neg w14, " << dividend << '\n';
        return;
    }

    std::uint64_t absolute = divisor < 0
                                 ? static_cast<std::uint64_t>(-static_cast<std::int64_t>(divisor))
                                 : static_cast<std::uint64_t>(divisor);
    if ((absolute & (absolute - 1U)) == 0) {
        int shift = exactLog2(absolute);
        if (shift == 1) {
            out_ << "  add w14, " << dividend << ", " << dividend << ", lsr #31\n";
        } else {
            out_ << "  asr w14, " << dividend << ", #31\n";
            out_ << "  add w14, " << dividend << ", w14, lsr #" << (32 - shift) << '\n';
        }
        out_ << "  asr w14, w14, #" << shift << '\n';
        if (divisor < 0) out_ << "  neg w14, w14\n";
        return;
    }

    SignedDivisionMagic magic = signedDivisionMagic(divisor);
    emitLoadInteger("w15", static_cast<std::uint32_t>(magic.multiplier), false);
    out_ << "  smull x14, " << dividend << ", w15\n";
    out_ << "  asr x14, x14, #32\n";
    if (divisor > 0 && magic.multiplier < 0) {
        out_ << "  add w14, w14, " << dividend << '\n';
    } else if (divisor < 0 && magic.multiplier > 0) {
        out_ << "  sub w14, w14, " << dividend << '\n';
    }
    if (magic.shift != 0) out_ << "  asr w14, w14, #" << magic.shift << '\n';
    out_ << "  add w14, w14, w14, lsr #31\n";
}

void FunctionEmitter::emitSignedConstantQuotient64(const std::string& dividend, std::int64_t divisor) {
    if (divisor == 1) {
        if (dividend != "x14") out_ << "  mov x14, " << dividend << '\n';
        return;
    }
    if (divisor == -1) {
        out_ << "  neg x14, " << dividend << '\n';
        return;
    }

    const std::uint64_t absolute =
        divisor < 0 ? static_cast<std::uint64_t>(-(divisor + 1)) + 1U
                    : static_cast<std::uint64_t>(divisor);
    if ((absolute & (absolute - 1U)) == 0) {
        const int shift = exactLog2(absolute);
        if (shift == 1) {
            out_ << "  add x14, " << dividend << ", " << dividend << ", lsr #63\n";
        } else {
            out_ << "  asr x14, " << dividend << ", #63\n";
            out_ << "  add x14, " << dividend << ", x14, lsr #" << (64 - shift) << '\n';
        }
        out_ << "  asr x14, x14, #" << shift << '\n';
        if (divisor < 0) out_ << "  neg x14, x14\n";
        return;
    }

    const SignedDivisionMagic64 magic = signedDivisionMagic64(divisor);
    emitLoadInteger("x15", static_cast<std::uint64_t>(magic.multiplier), true);
    out_ << "  smulh x14, " << dividend << ", x15\n";
    if (divisor > 0 && magic.multiplier < 0) {
        out_ << "  add x14, x14, " << dividend << '\n';
    } else if (divisor < 0 && magic.multiplier > 0) {
        out_ << "  sub x14, x14, " << dividend << '\n';
    }
    if (magic.shift != 0) out_ << "  asr x14, x14, #" << magic.shift << '\n';
    out_ << "  add x14, x14, x14, lsr #63\n";
}

std::string FunctionEmitter::intCondition(const std::string& predicate) const {
    if (predicate == "eq") return "eq";
    if (predicate == "ne") return "ne";
    if (predicate == "slt") return "lt";
    if (predicate == "sgt") return "gt";
    if (predicate == "sle") return "le";
    if (predicate == "sge") return "ge";
    throw std::runtime_error("unknown integer comparison predicate");
}

std::string FunctionEmitter::floatCondition(const std::string& predicate) const {
    if (predicate == "oeq") return "eq";
    if (predicate == "une") return "ne";
    if (predicate == "olt") return "mi";
    if (predicate == "ogt") return "gt";
    if (predicate == "ole") return "ls";
    if (predicate == "oge") return "ge";
    throw std::runtime_error("unknown floating comparison predicate");
}

std::string FunctionEmitter::invertedIntCondition(const std::string& predicate) const {
    if (predicate == "eq") return "ne";
    if (predicate == "ne") return "eq";
    if (predicate == "slt") return "ge";
    if (predicate == "sgt") return "le";
    if (predicate == "sle") return "gt";
    if (predicate == "sge") return "lt";
    throw std::runtime_error("unknown integer comparison predicate");
}

std::string FunctionEmitter::invertedFloatCondition(const std::string& predicate) const {
    if (predicate == "oeq") return "ne";
    if (predicate == "une") return "eq";
    if (predicate == "olt") return "pl";
    if (predicate == "ogt") return "le";
    if (predicate == "ole") return "hi";
    if (predicate == "oge") return "lt";
    throw std::runtime_error("unknown floating comparison predicate");
}

void FunctionEmitter::emitCompare(const MachineInstruction& instruction, bool floating) {
    std::string lhs = readOperand(instruction.operands.at(0), 0);
    const MachineOperand& rhsOperand = instruction.operands.at(1);
    std::uint16_t immediate = 0;
    bool shifted = false;
    if (!floating && rhsOperand.kind == MachineOperandKind::IntegerImmediate &&
        encodeAddSubImmediate(absoluteMagnitude(rhsOperand.integer), immediate,
                              shifted)) {
        out_ << "  " << (rhsOperand.integer < 0 ? "cmn " : "cmp ") << lhs << ", #"
             << immediate;
        if (shifted) out_ << ", lsl #12";
        out_ << '\n';
    } else {
        std::string rhs = readOperand(rhsOperand, 1);
        out_ << "  " << (floating ? "fcmp " : "cmp ") << lhs << ", " << rhs << '\n';
    }
    std::string destination = definitionRegister(instruction.definition);
    out_ << "  cset " << destination << ", "
         << (floating ? floatCondition(instruction.predicate)
                      : intCondition(instruction.predicate))
         << '\n';
    commitDefinition(instruction.definition, destination);
}

void FunctionEmitter::emitSelect(const MachineInstruction& instruction) {
    const MachineValueClass resultClass =
        function_.virtualRegisters.at(static_cast<std::size_t>(instruction.definition));
    const bool floatingResult =
        resultClass == MachineValueClass::Fpr32 || resultClass == MachineValueClass::Fpr64;
    const bool floatingComparison =
        instruction.predicate == "oeq" || instruction.predicate == "une" ||
        instruction.predicate == "olt" || instruction.predicate == "ogt" ||
        instruction.predicate == "ole" || instruction.predicate == "oge";
    std::size_t valueOffset = instruction.predicate.empty() ? 1 : 2;
    if (instruction.predicate.empty()) {
        std::string condition = readOperand(instruction.operands.at(0), 0);
        out_ << "  cmp " << condition << ", #0\n";
    } else if (floatingComparison) {
        std::string lhs = readOperand(instruction.operands.at(0), 0);
        std::string rhs = readOperand(instruction.operands.at(1), 1);
        out_ << "  fcmp " << lhs << ", " << rhs << '\n';
    } else {
        std::string lhs = readOperand(instruction.operands.at(0), 0);
        const MachineOperand& rhsOperand = instruction.operands.at(1);
        std::uint16_t immediate = 0;
        bool shifted = false;
        if (rhsOperand.kind == MachineOperandKind::IntegerImmediate &&
            encodeAddSubImmediate(absoluteMagnitude(rhsOperand.integer), immediate,
                                  shifted)) {
            out_ << "  " << (rhsOperand.integer < 0 ? "cmn " : "cmp ") << lhs << ", #"
                 << immediate;
            if (shifted) out_ << ", lsl #12";
            out_ << '\n';
        } else {
            std::string rhs = readOperand(rhsOperand, 1);
            out_ << "  cmp " << lhs << ", " << rhs << '\n';
        }
    }
    std::string trueValue = readOperand(instruction.operands.at(valueOffset), 1);
    std::string falseValue = readOperand(instruction.operands.at(valueOffset + 1), 2);
    std::string destination = definitionRegister(instruction.definition);
    out_ << "  " << (floatingResult ? "fcsel " : "csel ") << destination << ", "
         << trueValue << ", " << falseValue << ", "
         << (instruction.predicate.empty()
                 ? "ne"
                 : (floatingComparison ? floatCondition(instruction.predicate)
                                       : intCondition(instruction.predicate)))
         << '\n';
    commitDefinition(instruction.definition, destination);
}

void FunctionEmitter::emitLoadStore(const MachineInstruction& instruction, bool load, bool floating,
                                    bool wide) {
    MachineValueClass cls = floating ? (wide ? MachineValueClass::Fpr64 : MachineValueClass::Fpr32)
                                     : (wide ? MachineValueClass::Gpr64 : MachineValueClass::Gpr32);
    MemoryReference reference;
    if (instruction.predicate == "indexed-sxtw") {
        std::string base;
        if (instruction.address.base.kind == MachineOperandKind::StackObject) {
            const MachineStackObject& object = function_.stackObjects.at(
                static_cast<std::size_t>(instruction.address.base.stackObject));
            // A zero-offset stack object is already addressed by SP.  Keeping SP
            // as the indexed base avoids materializing an otherwise dead frame
            // address in every iteration of a local-array loop.
            base = object.offset == 0 ? "sp" : readOperand(instruction.address.base, 7);
        } else {
            base = readOperand(instruction.address.base, 7);
        }
        const MachineOperand& indexOperand = instruction.operands.at(load ? 0 : 1);
        std::string index = readOperand(indexOperand, 6);
        reference = {"[" + base + ", " + index + ", sxtw #" +
                         std::to_string(instruction.immediate) + "]",
                     false};
    } else {
        reference = memoryReference(instruction.address, wide ? 8 : 4);
    }
    std::string mnemonic = reference.unscaled ? (load ? "ldur" : "stur")
                                              : (load ? "ldr" : "str");
    if (load) {
        std::string destination = definitionRegister(instruction.definition);
        out_ << "  " << mnemonic << ' ' << destination << ", " << reference.text << '\n';
        commitDefinition(instruction.definition, destination);
    } else {
        const MachineOperand& sourceOperand = instruction.operands.front();
        std::string source =
            !floating &&
                    sourceOperand.kind == MachineOperandKind::IntegerImmediate &&
                    sourceOperand.integer == 0
                ? (wide ? "xzr" : "wzr")
                : readOperand(sourceOperand, 0);
        out_ << "  " << mnemonic << ' ' << source << ", " << reference.text << '\n';
    }
    (void)cls;
}

}  // namespace mc::aarch64_detail
