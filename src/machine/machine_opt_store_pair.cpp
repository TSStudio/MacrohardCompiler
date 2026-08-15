#include "machine_optimization_internal.h"

#include <algorithm>
#include <cstddef>

namespace mc::machine_opt_detail {

void formAdjacentStorePairs(MachineFunction& function) {
    // Delay a store only across pure instructions.  The existing AArch64
    // emitter will turn the resulting adjacent pair into STP when encodable.
    // A short window keeps the extra live range bounded on register-poor cores.
    constexpr std::size_t kMaxGap = 24;
    const bool allocated = !function.allocation.empty();
    for (MachineBlock& block : function.blocks) {
        for (std::size_t first = 0; first < block.instructions.size(); ++first) {
            const MachineInstruction& firstStore = block.instructions[first];
            if (firstStore.opcode != MachineOpcode::Store32 &&
                firstStore.opcode != MachineOpcode::Store64 &&
                firstStore.opcode != MachineOpcode::StoreFloat32 &&
                firstStore.opcode != MachineOpcode::StoreFloat64) {
                continue;
            }
            if (firstStore.predicate == "indexed-sxtw") continue;

            const std::size_t limit =
                std::min(block.instructions.size(), first + kMaxGap + 1);
            for (std::size_t second = first + 1; second < limit; ++second) {
                const MachineInstruction& candidate = block.instructions[second];
                if (candidate.opcode != firstStore.opcode ||
                    candidate.predicate == "indexed-sxtw" ||
                    !sameOperand(firstStore.address.base, candidate.address.base) ||
                    !mayFormLoadStorePair(firstStore, candidate)) {
                    continue;
                }

                bool crossesMemory = false;
                for (std::size_t between = first + 1; between < second; ++between) {
                    const MachineInstruction& instruction = block.instructions[between];
                    if (isLoad(instruction) || isStore(instruction) ||
                        isMemoryBarrier(instruction)) {
                        crossesMemory = true;
                        break;
                    }
                    if (allocated && instruction.definition >= 0) {
                        for (int use : instructionUses(firstStore)) {
                            if (sameAllocatedRegister(function, instruction.definition, use)) {
                                crossesMemory = true;
                                break;
                            }
                        }
                        if (crossesMemory) break;
                    }
                }
                if (crossesMemory) continue;

                MachineInstruction delayed = std::move(block.instructions[first]);
                block.instructions.erase(block.instructions.begin() +
                                         static_cast<std::ptrdiff_t>(first));
                block.instructions.insert(block.instructions.begin() +
                                              static_cast<std::ptrdiff_t>(second - 1),
                                          std::move(delayed));
                // The pair now occupies [second - 1, second].  Do not reuse
                // either store in a second pair during this scan.
                first = second;
                break;
            }
        }
    }
}

}  // namespace mc::machine_opt_detail
