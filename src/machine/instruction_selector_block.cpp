#include "instruction_selector_internal.h"

#include <algorithm>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>

namespace mc::isel_detail {

int FunctionSelector::targetFor(int predecessor, std::size_t successor) const {
    auto found = edgeBlocks_.find(edgeKey(predecessor, static_cast<int>(successor)));
    return found == edgeBlocks_.end() ? static_cast<int>(successor) : found->second;
}

std::size_t FunctionSelector::cfgUseCount(const std::string& name) const {
    std::size_t count = 0;
    auto countValue = [&](const CfgValue& value) {
        if (value.name == name) ++count;
    };
    for (const auto& cfgBlock : cfg_.blocks) {
        for (const CfgPhi& phi : cfgBlock->phis) {
            for (const CfgPhiIncoming& incoming : phi.incoming) countValue(incoming.value);
        }
        for (const CfgInstruction& instruction : cfgBlock->instructions) {
            for (const CfgValue& value : instruction.operands) countValue(value);
        }
        countValue(cfgBlock->terminator.condition);
        countValue(cfgBlock->terminator.returnValue);
    }
    return count;
}

void FunctionSelector::selectBlock(const CfgBlock& cfgBlock) {
    int blockId = static_cast<int>(cfgBlock.id);
    if (cfgBlock.id == 0) {
        for (const CfgInstruction& instruction : cfg_.entryPrologue) {
            selectInstruction(instruction, blockId);
        }
    }
    const CfgInstruction* fusedComparison = nullptr;
    const CfgInstruction* fusedBitTest = nullptr;
    std::unordered_map<const CfgInstruction*, std::size_t> instructionIndices;
    for (std::size_t index = 0; index < cfgBlock.instructions.size(); ++index) {
        instructionIndices[&cfgBlock.instructions[index]] = index;
    }
    auto crossesInstrumentationBarrier =
        [&](const CfgInstruction* producer, const CfgInstruction* consumer) {
            const auto producerIndex = instructionIndices.find(producer);
            const auto consumerIndex = instructionIndices.find(consumer);
            if (producerIndex == instructionIndices.end() ||
                consumerIndex == instructionIndices.end() ||
                producerIndex->second >= consumerIndex->second) {
                return true;
            }
            for (std::size_t index = producerIndex->second + 1;
                 index < consumerIndex->second; ++index) {
                if (cfgBlock.instructions[index].instrumentationBarrier) {
                    return true;
                }
            }
            return false;
        };
    if (cfgBlock.terminator.kind == CfgTerminatorKind::CondBranch &&
        !cfgBlock.instructions.empty()) {
        const CfgInstruction& candidate = cfgBlock.instructions.back();
        if ((candidate.opcode == "icmp" || candidate.opcode == "fcmp") &&
            candidate.resultValue.name == cfgBlock.terminator.condition.name) {
            fusedComparison = &candidate;
            if (candidate.opcode == "icmp" &&
                (candidate.symbol == "eq" || candidate.symbol == "ne") &&
                candidate.operands.size() == 2 && cfgBlock.instructions.size() >= 2) {
                const CfgInstruction& mask = cfgBlock.instructions[cfgBlock.instructions.size() - 2];
                const CfgValue* tested = nullptr;
                if (isIntegerConstant(candidate.operands[1]) &&
                    integerConstant(candidate.operands[1]) == 0 &&
                    candidate.operands[0].name == mask.resultValue.name) {
                    tested = &candidate.operands[0];
                } else if (isIntegerConstant(candidate.operands[0]) &&
                           integerConstant(candidate.operands[0]) == 0 &&
                           candidate.operands[1].name == mask.resultValue.name) {
                    tested = &candidate.operands[1];
                }
                (void)tested;
                if (tested && mask.opcode == "and" && mask.operands.size() == 2 &&
                    cfgUseCount(mask.resultValue.name) == 1) {
                    int constantIndex = isIntegerConstant(mask.operands[1])   ? 1
                                        : isIntegerConstant(mask.operands[0]) ? 0
                                                                              : -1;
                    if (constantIndex >= 0 && isPowerOfTwo(integerConstant(mask.operands[constantIndex]))) {
                        fusedBitTest = &mask;
                    }
                }
            }
        }
    }
    std::unordered_map<const CfgInstruction*, const CfgInstruction*> fusedMultiplyAdds;
    std::unordered_map<const CfgInstruction*, const CfgInstruction*> fusedShiftAdds;
    std::unordered_set<const CfgInstruction*> fusedMultiplySubtracts;
    std::unordered_set<const CfgInstruction*> fusedMultiplies;
    std::unordered_set<const CfgInstruction*> fusedShifts;
    std::unordered_map<std::string, const CfgInstruction*> blockDefinitions;
    for (const CfgInstruction& instruction : cfgBlock.instructions) {
        if (instruction.resultValue.valid()) {
            blockDefinitions[instruction.resultValue.name] = &instruction;
        }
    }
    std::unordered_map<const CfgInstruction*, const CfgInstruction*> fusedSelectComparisons;
    std::unordered_set<const CfgInstruction*> comparisonsUsedBySelect;
    for (const CfgInstruction& select : cfgBlock.instructions) {
        if (select.opcode != "select" || select.operands.size() != 3 ||
            cfgUseCount(select.operands[0].name) != 1) {
            continue;
        }
        auto comparison = std::find_if(
            cfgBlock.instructions.begin(), cfgBlock.instructions.end(),
            [&](const CfgInstruction& candidate) {
                return (candidate.opcode == "icmp" || candidate.opcode == "fcmp") &&
                       candidate.resultValue.name == select.operands[0].name;
            });
        if (comparison == cfgBlock.instructions.end() ||
            comparison->opcode != "icmp" ||
            crossesInstrumentationBarrier(&*comparison, &select)) {
            continue;
        }
        fusedSelectComparisons[&select] = &*comparison;
        comparisonsUsedBySelect.insert(&*comparison);
    }
    for (const CfgInstruction& add : cfgBlock.instructions) {
        if (add.operands.size() != 2) continue;
        const CfgInstruction* producer = nullptr;
        for (const CfgValue& operandValue : add.operands) {
            auto found = blockDefinitions.find(operandValue.name);
            if (found == blockDefinitions.end() || found->second == &add ||
                found->second->operands.size() != 2) {
                continue;
            }
            const CfgInstruction* candidate = found->second;
            const bool fixedIntegerVectorMultiply =
                candidate->opcode == "mul" &&
                isFixedVectorType(candidate->resultValue.type) &&
                fixedVectorElementType(candidate->resultValue.type) == "i32";
            const bool fusibleMultiply =
                candidate->opcode == "mul" &&
                (candidate->resultValue.type == "i32" ||
                 fixedIntegerVectorMultiply);
            const bool fusibleShift =
                candidate->opcode == "shl" && add.opcode == "add" &&
                candidate->resultValue.type == "i32" &&
                isIntegerConstant(candidate->operands[1]) &&
                integerConstant(candidate->operands[1]) >= 0 &&
                integerConstant(candidate->operands[1]) < 32;
            if (fusibleMultiply || fusibleShift) {
                producer = candidate;
                break;
            }
        }
        if (!producer || producer->operands.size() != 2 ||
            crossesInstrumentationBarrier(producer, &add)) {
            continue;
        }
        bool addPattern = add.opcode == "add" &&
                          (add.operands[0].name == producer->resultValue.name ||
                           add.operands[1].name == producer->resultValue.name);
        bool subtractPattern =
            add.opcode == "sub" && add.operands[1].name == producer->resultValue.name;
        const bool fixedIntegerVectorAdd =
            isFixedVectorType(add.resultValue.type) &&
            fixedVectorElementType(add.resultValue.type) == "i32";
        if ((!addPattern && !subtractPattern) ||
            (add.resultValue.type != "i32" && !fixedIntegerVectorAdd) ||
            (fixedIntegerVectorAdd && subtractPattern) ||
            cfgUseCount(producer->resultValue.name) != 1) {
            continue;
        }
        if (producer->opcode == "mul" &&
            (producer->resultValue.type == "i32" ||
             fixedIntegerVectorAdd)) {
            fusedMultiplyAdds[&add] = producer;
            if (subtractPattern) fusedMultiplySubtracts.insert(&add);
            fusedMultiplies.insert(producer);
        } else if (producer->opcode == "shl" && addPattern &&
                   isIntegerConstant(producer->operands[1])) {
            const std::int64_t shift = integerConstant(producer->operands[1]);
            if (shift >= 0 && shift < 32) {
                fusedShiftAdds[&add] = producer;
                fusedShifts.insert(producer);
            }
        }
    }
    for (const CfgInstruction& instruction : cfgBlock.instructions) {
        if (&instruction == fusedComparison || &instruction == fusedBitTest) continue;
        if (comparisonsUsedBySelect.find(&instruction) != comparisonsUsedBySelect.end()) continue;
        if (fusedMultiplies.find(&instruction) != fusedMultiplies.end()) continue;
        if (fusedShifts.find(&instruction) != fusedShifts.end()) continue;
        auto selectComparison = fusedSelectComparisons.find(&instruction);
        if (selectComparison != fusedSelectComparisons.end()) {
            selectSelect(instruction, selectComparison->second, blockId);
            continue;
        }
        auto fused = fusedMultiplyAdds.find(&instruction);
        if (fused != fusedMultiplyAdds.end()) {
            selectMulAdd(*fused->second, instruction, blockId,
                         fusedMultiplySubtracts.find(&instruction) != fusedMultiplySubtracts.end());
            continue;
        }
        auto shifted = fusedShiftAdds.find(&instruction);
        if (shifted != fusedShiftAdds.end()) {
            const CfgInstruction& shift = *shifted->second;
            const CfgValue& base = instruction.operands[0].name == shift.resultValue.name
                                       ? instruction.operands[1]
                                       : instruction.operands[0];
            MachineInstruction& selected =
                append(blockId, MachineOpcode::AddShift32, definitionFor(instruction),
                       instruction.loc);
            selected.operands = {operand(base, blockId, true, instruction.loc),
                                 operand(shift.operands[0], blockId, true, instruction.loc)};
            selected.immediate = integerConstant(shift.operands[1]);
            noteUse(selected.operands[0]);
            noteUse(selected.operands[1]);
            continue;
        }
        selectInstruction(instruction, blockId);
    }

    const CfgTerminator& cfgTerminator = cfgBlock.terminator;
    MachineTerminator& term = block(blockId).terminator;
    term.loc = cfgTerminator.loc;
    switch (cfgTerminator.kind) {
        case CfgTerminatorKind::Branch:
            term.kind = MachineTerminatorKind::Branch;
            term.target = targetFor(blockId, cfgTerminator.target);
            block(blockId).successors = {term.target};
            return;
        case CfgTerminatorKind::CondBranch:
            if (fusedComparison) {
                if (fusedBitTest) {
                    term.kind = MachineTerminatorKind::TestBitBranch;
                    term.predicate = fusedComparison->symbol;
                    int constantIndex = isIntegerConstant(fusedBitTest->operands[1]) ? 1 : 0;
                    term.condition = operand(fusedBitTest->operands[1 - constantIndex], blockId, true,
                                             fusedBitTest->loc);
                    term.bitIndex = log2Exact(integerConstant(fusedBitTest->operands[constantIndex]));
                } else {
                    term.kind = MachineTerminatorKind::CompareBranch;
                    term.floatingCompare = fusedComparison->opcode == "fcmp";
                    term.predicate = fusedComparison->symbol;
                    for (const CfgValue& value : fusedComparison->operands) {
                        term.compareOperands.push_back(
                            operand(value, blockId, true, fusedComparison->loc));
                    }
                }
            } else {
                term.kind = MachineTerminatorKind::CondBranch;
                term.condition = operand(cfgTerminator.condition, blockId, true, cfgTerminator.loc);
            }
            term.trueTarget = targetFor(blockId, cfgTerminator.trueTarget);
            term.falseTarget = targetFor(blockId, cfgTerminator.falseTarget);
            block(blockId).successors = {term.trueTarget, term.falseTarget};
            return;
        case CfgTerminatorKind::Return:
            term.kind = MachineTerminatorKind::Return;
            if (cfgTerminator.returnValue.valid()) {
                term.returnValue = operand(cfgTerminator.returnValue, blockId, true, cfgTerminator.loc);
            }
            return;
        case CfgTerminatorKind::Unreachable:
            term.kind = MachineTerminatorKind::Unreachable;
            return;
        case CfgTerminatorKind::None:
            break;
    }
    throw std::runtime_error("unterminated CFG block reached instruction selection");
}

}  // namespace mc::isel_detail
