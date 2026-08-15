#include "instruction_selector_internal.h"

#include <algorithm>
#include <set>
#include <stdexcept>
#include <utility>

namespace mc::isel_detail {

FunctionSelector::FunctionSelector(const CfgFunction& cfg, AArch64Target target) : cfg_(cfg), target_(target) {
    result_.loc = cfg.loc;
    result_.name = cfg.name;
    result_.returnsVoid = cfg.returnType == "void";
    if (!result_.returnsVoid) result_.returnClass = valueClass(cfg.returnType);
}

MachineFunction FunctionSelector::run() {
    createBlocks();
    selectParameters();
    collectStackObjects();
    collectGlobalBases();
    for (const auto& block : cfg_.blocks) selectBlock(*block);
    createPhiEdgeBlocks();
    return std::move(result_);
}
MachineBlock& FunctionSelector::block(int id) { return result_.blocks.at(static_cast<std::size_t>(id)); }

int FunctionSelector::newVirtual(MachineValueClass valueClass) {
    int id = static_cast<int>(result_.virtualRegisters.size());
    result_.virtualRegisters.push_back(valueClass);
    result_.spillWeights.push_back(0.0);
    return id;
}

int FunctionSelector::virtualFor(const CfgValue& value) {
    auto found = virtualRegisters_.find(value.name);
    if (found != virtualRegisters_.end()) return found->second;
    int id = newVirtual(valueClass(value.type));
    virtualRegisters_[value.name] = id;
    return id;
}

MachineOperand FunctionSelector::virtualOperand(const CfgValue& value) {
    MachineOperand result;
    result.kind = MachineOperandKind::VirtualRegister;
    result.valueClass = valueClass(value.type);
    result.virtualRegister = virtualFor(value);
    return result;
}

MachineOperand FunctionSelector::immediateOperand(const CfgValue& value) {
    MachineOperand result;
    result.valueClass = valueClass(value.type);
    if (isFixedVectorType(value.type)) {
        if (value.name != "undef" && value.name != "zeroinitializer" && !value.name.empty()) {
            throw std::runtime_error("only zero fixed-vector constants are currently materializable");
        }
        result.kind = MachineOperandKind::IntegerImmediate;
        result.integer = 0;
    } else if (value.type == "float") {
        result.kind = MachineOperandKind::FloatImmediate;
        result.bits = floatBitsFromLlvm(value.name);
    } else if (value.type == "double") {
        result.kind = MachineOperandKind::FloatImmediate;
        result.bits = parseHexBits(value.name);
    } else {
        result.kind = MachineOperandKind::IntegerImmediate;
        result.integer = integerConstant(value);
    }
    return result;
}

MachineOperand FunctionSelector::rawOperand(const CfgValue& value) {
    if (!value.valid()) return {};
    if (value.name.front() == '%') return virtualOperand(value);
    if (value.name.front() == '@') {
        MachineOperand result;
        result.kind = MachineOperandKind::Symbol;
        result.valueClass = MachineValueClass::Gpr64;
        result.symbol = value.name;
        return result;
    }
    return immediateOperand(value);
}

void FunctionSelector::noteUse(const MachineOperand& operand, double weight) {
    if (operand.kind == MachineOperandKind::VirtualRegister) {
        result_.spillWeights.at(static_cast<std::size_t>(operand.virtualRegister)) += weight;
    }
}

MachineInstruction& FunctionSelector::append(int blockId, MachineOpcode opcode, int definition,
                                             SourceLocation loc) {
    MachineInstruction instruction;
    instruction.loc = loc;
    instruction.opcode = opcode;
    instruction.definition = definition;
    block(blockId).instructions.push_back(std::move(instruction));
    return block(blockId).instructions.back();
}

MachineOperand FunctionSelector::materializeAddress(const AddressAlias& address, int blockId,
                                                    SourceLocation loc) {
    if (address.index.kind != MachineOperandKind::Invalid) {
        MachineOperand base = materializeAddress({address.base, 0, {}, -1}, blockId, loc);
        int extended = newVirtual(MachineValueClass::Gpr64);
        MachineInstruction& extend =
            append(blockId, MachineOpcode::SignExtend32To64, extended, loc);
        extend.operands = {address.index};
        noteUse(address.index);
        MachineOperand extendedOperand;
        extendedOperand.kind = MachineOperandKind::VirtualRegister;
        extendedOperand.valueClass = MachineValueClass::Gpr64;
        extendedOperand.virtualRegister = extended;
        int next = newVirtual(MachineValueClass::Gpr64);
        MachineInstruction& add = append(blockId, MachineOpcode::AddShift64, next, loc);
        add.operands = {base, extendedOperand};
        add.immediate = address.indexShift;
        noteUse(base);
        noteUse(extendedOperand);
        MachineOperand result;
        result.kind = MachineOperandKind::VirtualRegister;
        result.valueClass = MachineValueClass::Gpr64;
        result.virtualRegister = next;
        if (address.offset == 0) return result;
        return materializeAddress({result, address.offset, {}, -1}, blockId, loc);
    }
    if (address.base.kind == MachineOperandKind::VirtualRegister && address.offset == 0) {
        noteUse(address.base);
        return address.base;
    }
    int destination = newVirtual(MachineValueClass::Gpr64);
    MachineInstruction* instruction = nullptr;
    if (address.base.kind == MachineOperandKind::StackObject) {
        instruction = &append(blockId, MachineOpcode::FrameAddress, destination, loc);
        instruction->address = {address.base, address.offset};
    } else if (address.base.kind == MachineOperandKind::Symbol) {
        instruction = &append(blockId, MachineOpcode::GlobalAddress, destination, loc);
        instruction->symbol = address.base.symbol;
        instruction->immediate = address.offset;
    } else {
        instruction = &append(blockId, MachineOpcode::Add64, destination, loc);
        instruction->operands = {address.base};
        MachineOperand offset;
        offset.kind = MachineOperandKind::IntegerImmediate;
        offset.valueClass = MachineValueClass::Gpr64;
        offset.integer = address.offset;
        instruction->operands.push_back(offset);
        noteUse(address.base);
    }
    MachineOperand result;
    result.kind = MachineOperandKind::VirtualRegister;
    result.valueClass = MachineValueClass::Gpr64;
    result.virtualRegister = destination;
    return result;
}

AddressAlias FunctionSelector::addressOf(const CfgValue& value) {
    auto found = addresses_.find(value.name);
    if (found != addresses_.end()) return found->second;
    return {rawOperand(value), 0, {}, -1};
}

MachineOperand FunctionSelector::operand(const CfgValue& value, int blockId, bool materializePointer,
                                         SourceLocation loc) {
    if (value.type == "ptr") {
        AddressAlias address = addressOf(value);
        if (materializePointer) return materializeAddress(address, blockId, loc);
        return address.base;
    }
    MachineOperand result = rawOperand(value);
    noteUse(result);
    return result;
}

void FunctionSelector::createBlocks() {
    result_.blocks.reserve(cfg_.blocks.size() + 16);
    for (const auto& cfgBlock : cfg_.blocks) {
        MachineBlock machineBlock;
        machineBlock.id = static_cast<int>(cfgBlock->id);
        machineBlock.name = cfgBlock->name;
        result_.blocks.push_back(std::move(machineBlock));
    }
    for (const auto& successor : cfg_.blocks) {
        if (successor->phis.empty()) continue;
        for (std::size_t predecessor : successor->predecessors) {
            MachineBlock edge;
            edge.id = static_cast<int>(result_.blocks.size());
            edge.name = "phi.edge." + std::to_string(predecessor) + "." +
                        std::to_string(successor->id);
            edgeBlocks_[edgeKey(static_cast<int>(predecessor), static_cast<int>(successor->id))] =
                edge.id;
            result_.blocks.push_back(std::move(edge));
        }
    }
}

void FunctionSelector::collectStackObjects() {
    for (const CfgInstruction& instruction : cfg_.entryPrologue) {
        if (instruction.opcode != "alloca") continue;
        MachineStackObject object;
        object.size = typeSize(instruction.objectType);
        object.alignment = instruction.objectType.isArray() ? 16 : valueSize(valueClass(instruction.resultValue.type));
        object.alignment = std::min<std::size_t>(object.alignment, 16);
        int id = static_cast<int>(result_.stackObjects.size());
        result_.stackObjects.push_back(object);
        MachineOperand base;
        base.kind = MachineOperandKind::StackObject;
        base.valueClass = MachineValueClass::Gpr64;
        base.stackObject = id;
        addresses_[instruction.resultValue.name] = {base, 0, {}, -1};
    }
}

void FunctionSelector::collectGlobalBases() {
    std::set<std::string> symbols;
    auto collect = [&](const CfgInstruction& instruction) {
        for (const CfgValue& operand : instruction.operands) {
            if (operand.type == "ptr" && !operand.name.empty() && operand.name.front() == '@') {
                symbols.insert(operand.name);
            }
        }
    };
    for (const CfgInstruction& instruction : cfg_.entryPrologue) collect(instruction);
    for (const auto& cfgBlock : cfg_.blocks) {
        for (const CfgInstruction& instruction : cfgBlock->instructions) collect(instruction);
    }
    for (const std::string& symbol : symbols) {
        int destination = newVirtual(MachineValueClass::Gpr64);
        MachineInstruction& instruction = append(0, MachineOpcode::GlobalAddress, destination);
        instruction.symbol = symbol;
        MachineOperand operand;
        operand.kind = MachineOperandKind::VirtualRegister;
        operand.valueClass = MachineValueClass::Gpr64;
        operand.virtualRegister = destination;
        addresses_[symbol] = {operand, 0, {}, -1};
    }
}

std::size_t FunctionSelector::alignTo(std::size_t value, std::size_t alignment) const {
    return (value + alignment - 1) / alignment * alignment;
}

void FunctionSelector::selectParameters() {
    int nextGpr = 0;
    int nextFpr = 0;
    std::size_t stackOffset = 0;
    for (const CfgParameter& parameter : cfg_.params) {
        MachineValueClass cls = valueClass(parameter.value.type);
        bool simd = cls == MachineValueClass::Fpr32 || cls == MachineValueClass::Fpr64 ||
                    cls == MachineValueClass::Vec64 || cls == MachineValueClass::Vec128;
        int& nextRegister = simd ? nextFpr : nextGpr;
        int destination = virtualFor(parameter.value);
        if (nextRegister < 8) {
            MachineInstruction& instruction =
                append(0, MachineOpcode::ParameterRegister, destination, cfg_.loc);
            instruction.abiRegister = nextRegister++;
        } else {
            std::size_t size = valueSize(cls);
            std::size_t alignment =
                target_ == AArch64Target::AppleSilicon ? size : std::max<std::size_t>(8, size);
            stackOffset = alignTo(stackOffset, alignment);
            MachineInstruction& instruction =
                append(0, MachineOpcode::ParameterStack, destination, cfg_.loc);
            instruction.immediate = static_cast<std::int64_t>(stackOffset);
            stackOffset += target_ == AArch64Target::AppleSilicon
                               ? size
                               : std::max<std::size_t>(8, size);
        }
    }
}

}  // namespace mc::isel_detail
