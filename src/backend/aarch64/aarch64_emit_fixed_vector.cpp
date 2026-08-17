#include "aarch64_emitter_internal.h"

#include <cstdint>
#include <limits>
#include <stdexcept>

namespace mc::aarch64_detail {

void FunctionEmitter::emitFixedVectorBinary(
    const MachineInstruction& instruction, const std::string& mnemonic,
    int elementBits) {
    const MachineValueClass cls = function_.virtualRegisters.at(
        static_cast<std::size_t>(instruction.definition));
    if (!isVector(cls) || instruction.operands.size() != 2) {
        throw std::runtime_error("invalid fixed-vector binary instruction");
    }
    const std::string lhs = readOperand(instruction.operands[0], 0);
    const std::string rhs = readOperand(instruction.operands[1], 1);
    const std::string destination = definitionRegister(instruction.definition);
    out_ << "  " << mnemonic << ' ' << vectorName(destination, cls, elementBits)
         << ", " << vectorName(lhs, cls, elementBits) << ", "
         << vectorName(rhs, cls, elementBits) << '\n';
    commitDefinition(instruction.definition, destination);
}

void FunctionEmitter::emitFixedVectorMulAdd(
    const MachineInstruction& instruction) {
    const MachineValueClass cls = function_.virtualRegisters.at(
        static_cast<std::size_t>(instruction.definition));
    if (!isVector(cls) || instruction.operands.size() != 3) {
        throw std::runtime_error("invalid fixed-vector multiply-add instruction");
    }
    const std::string lhs = readOperand(instruction.operands[0], 0);
    const std::string rhs = readOperand(instruction.operands[1], 1);
    const std::string addend = readOperand(instruction.operands[2], 2);
    const std::string destination = definitionRegister(instruction.definition, 3);
    if (destination == addend) {
        out_ << "  mla " << vectorName(destination, cls, 32) << ", "
             << vectorName(lhs, cls, 32) << ", "
             << vectorName(rhs, cls, 32) << '\n';
    } else {
        // MLA ties its accumulator to the destination.  When allocation cannot
        // coalesce the dying addend, retain the ordinary two-instruction form;
        // this avoids introducing a move or clobbering a multiplicand.
        out_ << "  mul " << vectorName(destination, cls, 32) << ", "
             << vectorName(lhs, cls, 32) << ", "
             << vectorName(rhs, cls, 32) << '\n';
        out_ << "  add " << vectorName(destination, cls, 32) << ", "
             << vectorName(destination, cls, 32) << ", "
             << vectorName(addend, cls, 32) << '\n';
    }
    commitDefinition(instruction.definition, destination);
}

void FunctionEmitter::emitFixedVectorDot(const MachineInstruction& instruction,
                                         bool floating) {
    if (instruction.operands.size() != 2 || instruction.definition < 0) {
        throw std::runtime_error("invalid fixed-vector dot instruction");
    }
    const MachineValueClass vectorClass = instruction.operands[0].valueClass;
    if (!isVector(vectorClass) || instruction.operands[1].valueClass != vectorClass) {
        throw std::runtime_error("fixed-vector dot operands have incompatible classes");
    }
    const MachineValueClass resultClass = function_.virtualRegisters.at(
        static_cast<std::size_t>(instruction.definition));
    if ((floating && resultClass != MachineValueClass::Fpr32) ||
        (!floating && resultClass != MachineValueClass::Gpr32)) {
        throw std::runtime_error("fixed-vector dot result has an invalid class");
    }

    const std::string lhs = readOperand(instruction.operands[0], 0);
    const std::string rhs = readOperand(instruction.operands[1], 1);
    const std::string product = scratchName(vectorClass, 2);
    const std::string destination = definitionRegister(instruction.definition);
    out_ << "  " << (floating ? "fmul " : "mul ")
         << vectorName(product, vectorClass, 32) << ", "
         << vectorName(lhs, vectorClass, 32) << ", "
         << vectorName(rhs, vectorClass, 32) << '\n';

    if (floating) {
        if (vectorClass == MachineValueClass::Vec128) {
            out_ << "  faddp " << vectorName(product, vectorClass, 32) << ", "
                 << vectorName(product, vectorClass, 32) << ", "
                 << vectorName(product, vectorClass, 32) << '\n';
        }
        out_ << "  faddp " << destination << ", v" << product.substr(1)
             << ".2s\n";
    } else {
        if (vectorClass == MachineValueClass::Vec128) {
            out_ << "  addv s" << product.substr(1) << ", "
                 << vectorName(product, vectorClass, 32) << '\n';
        } else {
            out_ << "  addp " << vectorName(product, vectorClass, 32) << ", "
                 << vectorName(product, vectorClass, 32) << ", "
                 << vectorName(product, vectorClass, 32) << '\n';
        }
        out_ << "  umov " << destination << ", v" << product.substr(1)
             << ".s[0]\n";
    }
    commitDefinition(instruction.definition, destination);
}

void FunctionEmitter::emitFixedVectorSignedConstantQuotient(
    const MachineInstruction& instruction) {
    if (instruction.operands.size() != 1 || instruction.definition < 0 ||
        instruction.immediate == 0 ||
        instruction.immediate < std::numeric_limits<std::int32_t>::min() ||
        instruction.immediate > std::numeric_limits<std::int32_t>::max()) {
        throw std::runtime_error(
            "invalid fixed-vector signed constant division instruction");
    }
    const MachineValueClass cls = function_.virtualRegisters.at(
        static_cast<std::size_t>(instruction.definition));
    if (!isVector(cls) || instruction.operands.front().valueClass != cls) {
        throw std::runtime_error(
            "fixed-vector signed constant division has incompatible classes");
    }

    const std::int32_t divisor = static_cast<std::int32_t>(instruction.immediate);
    const std::string dividend = readOperand(instruction.operands.front(), 0);
    const std::string quotient = scratchName(cls, 5);
    const std::string quotientView = vectorName(quotient, cls, 32);
    const std::string dividendView = vectorName(dividend, cls, 32);

    if (divisor == 1) {
        moveRegister(quotient, dividend, cls);
    } else if (divisor == -1) {
        out_ << "  neg " << quotientView << ", " << dividendView << '\n';
    } else {
        const std::uint64_t absolute =
            divisor < 0
                ? static_cast<std::uint64_t>(-static_cast<std::int64_t>(divisor))
                : static_cast<std::uint64_t>(divisor);
        if ((absolute & (absolute - 1U)) == 0) {
            const int shift = exactLog2(absolute);
            const std::string bias = scratchName(cls, 2);
            const std::string biasView = vectorName(bias, cls, 32);
            if (shift == 1) {
                out_ << "  ushr " << biasView << ", " << dividendView << ", #31\n";
            } else {
                out_ << "  sshr " << biasView << ", " << dividendView << ", #31\n";
                out_ << "  ushr " << biasView << ", " << biasView << ", #"
                     << (32 - shift) << '\n';
            }
            out_ << "  add " << quotientView << ", " << dividendView << ", "
                 << biasView << '\n';
            out_ << "  sshr " << quotientView << ", " << quotientView << ", #"
                 << shift << '\n';
            if (divisor < 0) {
                out_ << "  neg " << quotientView << ", " << quotientView << '\n';
            }
        } else {
            const SignedDivisionMagic magic = signedDivisionMagic(divisor);
            emitLoadInteger("w15", static_cast<std::uint32_t>(magic.multiplier),
                            false);
            const std::string multiplier = scratchName(cls, 4);
            const std::string multiplierView = vectorName(multiplier, cls, 32);
            out_ << "  dup " << multiplierView << ", w15\n";

            const std::string lowProduct = scratchName(MachineValueClass::Vec128, 2);
            const std::string highProduct = scratchName(MachineValueClass::Vec128, 3);
            out_ << "  smull " << vectorName(lowProduct, MachineValueClass::Vec128, 64)
                 << ", " << vectorName(dividend, MachineValueClass::Vec64, 32)
                 << ", " << vectorName(multiplier, MachineValueClass::Vec64, 32)
                 << '\n';
            if (cls == MachineValueClass::Vec128) {
                out_ << "  smull2 "
                     << vectorName(highProduct, MachineValueClass::Vec128, 64)
                     << ", " << dividendView << ", " << multiplierView << '\n';
            }
            out_ << "  shrn " << vectorName(quotient, MachineValueClass::Vec64, 32)
                 << ", " << vectorName(lowProduct, MachineValueClass::Vec128, 64)
                 << ", #32\n";
            if (cls == MachineValueClass::Vec128) {
                out_ << "  shrn2 " << quotientView << ", "
                     << vectorName(highProduct, MachineValueClass::Vec128, 64)
                     << ", #32\n";
            }
            if (divisor > 0 && magic.multiplier < 0) {
                out_ << "  add " << quotientView << ", " << quotientView << ", "
                     << dividendView << '\n';
            } else if (divisor < 0 && magic.multiplier > 0) {
                out_ << "  sub " << quotientView << ", " << quotientView << ", "
                     << dividendView << '\n';
            }
            if (magic.shift != 0) {
                out_ << "  sshr " << quotientView << ", " << quotientView << ", #"
                     << magic.shift << '\n';
            }
            const std::string correction = scratchName(cls, 2);
            const std::string correctionView = vectorName(correction, cls, 32);
            out_ << "  ushr " << correctionView << ", " << quotientView
                 << ", #31\n";
            out_ << "  add " << quotientView << ", " << quotientView << ", "
                 << correctionView << '\n';
        }
    }

    const std::string destination = definitionRegister(instruction.definition, 5);
    moveRegister(destination, quotient, cls);
    commitDefinition(instruction.definition, destination);
}

void FunctionEmitter::emitFixedVectorUnary(
    const MachineInstruction& instruction, const std::string& mnemonic,
    int elementBits) {
    const MachineValueClass cls = function_.virtualRegisters.at(
        static_cast<std::size_t>(instruction.definition));
    if (!isVector(cls) || instruction.operands.size() != 1) {
        throw std::runtime_error("invalid fixed-vector unary instruction");
    }
    const std::string source = readOperand(instruction.operands[0], 0);
    const std::string destination = definitionRegister(instruction.definition);
    out_ << "  " << mnemonic << ' ' << vectorName(destination, cls, elementBits)
         << ", " << vectorName(source, cls, elementBits) << '\n';
    commitDefinition(instruction.definition, destination);
}

void FunctionEmitter::emitFixedVectorLoadStore(
    const MachineInstruction& instruction, bool load) {
    const MachineValueClass cls =
        load ? function_.virtualRegisters.at(
                   static_cast<std::size_t>(instruction.definition))
             : instruction.operands.front().valueClass;
    if (!isVector(cls)) {
        throw std::runtime_error("fixed-vector memory operation has scalar class");
    }
    MemoryReference reference;
    if (instruction.predicate == "indexed-sxtw") {
        std::string base;
        if (instruction.address.base.kind == MachineOperandKind::StackObject) {
            const MachineStackObject& object = function_.stackObjects.at(
                static_cast<std::size_t>(instruction.address.base.stackObject));
            base = object.offset == 0 ? "sp" : readOperand(instruction.address.base, 7);
        } else {
            base = readOperand(instruction.address.base, 7);
        }
        const MachineOperand& indexOperand = instruction.operands.at(load ? 0 : 1);
        const std::string index = readOperand(indexOperand, 6);
        reference = {"[" + base + ", " + index + ", sxtw #" +
                         std::to_string(instruction.immediate) + "]",
                     false};
    } else {
        reference = memoryReference(instruction.address, valueSize(cls));
    }
    const std::string mnemonic =
        reference.unscaled ? (load ? "ldur" : "stur") : (load ? "ldr" : "str");
    if (load) {
        const std::string destination = definitionRegister(instruction.definition);
        out_ << "  " << mnemonic << ' ' << destination << ", " << reference.text
             << '\n';
        commitDefinition(instruction.definition, destination);
        return;
    }
    const std::string source = readOperand(instruction.operands.front(), 0);
    out_ << "  " << mnemonic << ' ' << source << ", " << reference.text << '\n';
}

void FunctionEmitter::emitFixedVectorExtract(
    const MachineInstruction& instruction, bool floating) {
    if (instruction.operands.size() != 1 || instruction.definition < 0) {
        throw std::runtime_error("invalid fixed-vector extract instruction");
    }
    const MachineValueClass vectorClass = instruction.operands.front().valueClass;
    const std::int64_t lanes = static_cast<std::int64_t>(valueSize(vectorClass) / 4);
    if (!isVector(vectorClass) || instruction.immediate < 0 ||
        instruction.immediate >= lanes) {
        throw std::runtime_error("fixed-vector extract lane is out of range");
    }
    const std::string source = readOperand(instruction.operands.front(), 0);
    const std::string destination = definitionRegister(instruction.definition);
    const std::string lane = "v" + source.substr(1) + ".s[" +
                             std::to_string(instruction.immediate) + "]";
    out_ << "  " << (floating ? "mov " : "umov ") << destination << ", "
         << lane << '\n';
    commitDefinition(instruction.definition, destination);
}

void FunctionEmitter::emitFixedVectorInsert(
    const MachineInstruction& instruction, bool floating) {
    if (instruction.operands.size() != 2 || instruction.definition < 0) {
        throw std::runtime_error("invalid fixed-vector insert instruction");
    }
    const MachineValueClass vectorClass =
        function_.virtualRegisters.at(static_cast<std::size_t>(instruction.definition));
    const std::int64_t lanes = static_cast<std::int64_t>(valueSize(vectorClass) / 4);
    if (!isVector(vectorClass) || instruction.immediate < 0 ||
        instruction.immediate >= lanes) {
        throw std::runtime_error("fixed-vector insert lane is out of range");
    }

    const std::string original = readOperand(instruction.operands[0], 0);
    const std::string value = readOperand(instruction.operands[1], 1);
    const std::string temporary = scratchName(vectorClass, 2);
    moveRegister(temporary, original, vectorClass);
    const std::string destinationLane = "v" + temporary.substr(1) + ".s[" +
                                        std::to_string(instruction.immediate) + "]";
    if (floating) {
        out_ << "  mov " << destinationLane << ", v" << value.substr(1)
             << ".s[0]\n";
    } else {
        out_ << "  mov " << destinationLane << ", " << value << '\n';
    }
    const std::string destination = definitionRegister(instruction.definition, 2);
    moveRegister(destination, temporary, vectorClass);
    commitDefinition(instruction.definition, destination);
}

}  // namespace mc::aarch64_detail
