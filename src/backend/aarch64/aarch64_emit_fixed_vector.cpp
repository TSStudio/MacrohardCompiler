#include "aarch64_emitter_internal.h"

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
        const std::string base = readOperand(instruction.address.base, 7);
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
