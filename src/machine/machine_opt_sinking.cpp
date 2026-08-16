#include "machine_optimization_internal.h"

#include <algorithm>
#include <cstddef>
#include <unordered_set>
#include <utility>

namespace mc::machine_opt_detail {

void sinkPureComputations(MachineFunction& function) {
  for (MachineBlock& block : function.blocks) {
    std::unordered_set<int> sunkDefinitions;
    bool changed = true;
    while (changed) {
      changed = false;
      const std::size_t count = block.instructions.size();
      const std::vector<int> blockTerminatorUses = terminatorUses(block.terminator);
      std::vector<std::size_t> lastUse(function.virtualRegisters.size(), 0);
      std::vector<bool> hasUse(function.virtualRegisters.size(), false);
      for (std::size_t index = 0; index < count; ++index) {
        for (int use : instructionUses(block.instructions[index])) {
          lastUse[static_cast<std::size_t>(use)] = index;
          hasUse[static_cast<std::size_t>(use)] = true;
        }
      }
      for (int use : blockTerminatorUses) {
        lastUse[static_cast<std::size_t>(use)] = count;
        hasUse[static_cast<std::size_t>(use)] = true;
      }

      std::size_t bestIndex = count;
      std::size_t bestUse = count;
      double bestBenefit = 0.0;
      for (std::size_t index = 0; index < count; ++index) {
        const MachineInstruction& instruction = block.instructions[index];
        if (!isSinkable(instruction) ||
            sunkDefinitions.count(instruction.definition) != 0 ||
            !hasUse[static_cast<std::size_t>(instruction.definition)]) {
          continue;
        }
        std::size_t firstUse = count + 1;
        for (std::size_t candidate = index + 1; candidate < count; ++candidate) {
          if (instructionUsesValue(block.instructions[candidate], instruction.definition)) {
            firstUse = candidate;
            break;
          }
        }
        if (firstUse == count + 1 &&
            std::find(blockTerminatorUses.begin(), blockTerminatorUses.end(),
                      instruction.definition) != blockTerminatorUses.end()) {
          firstUse = count;
        }
        if (firstUse <= index + 1 || firstUse > count) continue;

        bool crossesInstrumentationBarrier = false;
        int crossedCalls = 0;
        for (std::size_t between = index + 1; between < firstUse; ++between) {
          const MachineInstruction& crossed = block.instructions[between];
          if (crossed.opcode != MachineOpcode::Call) continue;
          crossesInstrumentationBarrier |= crossed.instrumentationBarrier;
          ++crossedCalls;
        }
        if (crossesInstrumentationBarrier) continue;

        double benefit =
            static_cast<double>(firstUse - index - 1 + crossedCalls * 4);
        std::unordered_set<int> operands;
        for (int operand : instructionUses(instruction)) operands.insert(operand);
        for (int operand : operands) {
          std::size_t oldLast = lastUse[static_cast<std::size_t>(operand)];
          if (oldLast < firstUse - 1) {
            benefit -= static_cast<double>(firstUse - 1 - oldLast);
          }
          for (std::size_t between = index + 1; between < firstUse; ++between) {
            if (block.instructions[between].opcode == MachineOpcode::Call &&
                oldLast < between) {
              benefit -= 4.0;
            }
          }
        }
        if (benefit > bestBenefit) {
          bestBenefit = benefit;
          bestIndex = index;
          bestUse = firstUse;
        }
      }

      if (bestIndex != count && bestBenefit >= 2.0) {
        const int definition = block.instructions[bestIndex].definition;
        MachineInstruction instruction = std::move(block.instructions[bestIndex]);
        block.instructions.erase(block.instructions.begin() +
                                 static_cast<std::ptrdiff_t>(bestIndex));
        block.instructions.insert(block.instructions.begin() +
                                      static_cast<std::ptrdiff_t>(bestUse - 1),
                                  std::move(instruction));
        sunkDefinitions.insert(definition);
        changed = true;
      }
    }
  }
}

}  // namespace mc::machine_opt_detail
