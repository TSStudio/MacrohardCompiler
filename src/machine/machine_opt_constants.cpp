#include "machine_optimization_internal.h"

#include <algorithm>
#include <cstdint>
#include <map>
#include <utility>

namespace mc::machine_opt_detail {
namespace {

int newVirtual(MachineFunction& function, double spillWeight) {
    const int result = static_cast<int>(function.virtualRegisters.size());
    function.virtualRegisters.push_back(MachineValueClass::Gpr32);
    function.spillWeights.push_back(spillWeight);
    return result;
}

MachineOperand immediateOperand(std::int64_t value) {
    MachineOperand result;
    result.kind = MachineOperandKind::IntegerImmediate;
    result.valueClass = MachineValueClass::Gpr32;
    result.integer = value;
    return result;
}

MachineOperand virtualOperand(int value) {
    MachineOperand result;
    result.kind = MachineOperandKind::VirtualRegister;
    result.valueClass = MachineValueClass::Gpr32;
    result.virtualRegister = value;
    return result;
}

bool needsRegister(std::int64_t value) {
    if (value == 0 || value == 1 || value == -1) return false;
    const std::uint64_t magnitude =
        value < 0 ? static_cast<std::uint64_t>(-(value + 1)) + 1U
                  : static_cast<std::uint64_t>(value);
    if ((magnitude & (magnitude - 1U)) == 0) return false;
    if (value > 1) {
        const std::uint64_t base = magnitude - 1U;
        if (base != 0 && (base & (base - 1U)) == 0) return false;
    }
    return true;
}

}  // namespace

bool materializeLoopMultiplyConstants(
    MachineFunction& function, const std::vector<MachineLoop>& loops) {
    bool changed = false;
    for (const MachineLoop& loop : loops) {
        if (loop.preheader < 0) continue;

        std::map<std::int64_t, std::pair<std::size_t, double>> candidates;
        for (int blockId : loop.blocks) {
            const MachineBlock& block =
                function.blocks.at(static_cast<std::size_t>(blockId));
            for (const MachineInstruction& instruction : block.instructions) {
                if (instruction.opcode != MachineOpcode::Mul32 ||
                    instruction.operands.size() != 2 ||
                    instruction.operands[1].kind != MachineOperandKind::IntegerImmediate ||
                    !needsRegister(instruction.operands[1].integer)) {
                    continue;
                }
                auto& candidate = candidates[instruction.operands[1].integer];
                ++candidate.first;
                if (instruction.definition >= 0 &&
                    static_cast<std::size_t>(instruction.definition) <
                        function.spillWeights.size()) {
                    candidate.second += function.spillWeights[static_cast<std::size_t>(instruction.definition)];
                }
            }
        }

        std::map<std::int64_t, int> materialized;
        MachineBlock& preheader =
            function.blocks.at(static_cast<std::size_t>(loop.preheader));
        for (const auto& [constant, countAndWeight] : candidates) {
            if (countAndWeight.first < 3) continue;
            const double weight = std::max(1.0, countAndWeight.second);
            const int value = newVirtual(function, weight);
            MachineInstruction copy;
            copy.loc = preheader.terminator.loc;
            copy.opcode = MachineOpcode::Copy;
            copy.definition = value;
            copy.operands = {immediateOperand(constant)};
            preheader.instructions.push_back(std::move(copy));
            materialized.emplace(constant, value);
        }
        if (materialized.empty()) continue;

        for (int blockId : loop.blocks) {
            MachineBlock& block =
                function.blocks.at(static_cast<std::size_t>(blockId));
            for (MachineInstruction& instruction : block.instructions) {
                if (instruction.opcode != MachineOpcode::Mul32 ||
                    instruction.operands.size() != 2 ||
                    instruction.operands[1].kind != MachineOperandKind::IntegerImmediate) {
                    continue;
                }
                auto found = materialized.find(instruction.operands[1].integer);
                if (found == materialized.end()) continue;
                instruction.operands[1] = virtualOperand(found->second);
                changed = true;
            }
        }
    }
    return changed;
}

}  // namespace mc::machine_opt_detail
