#include "machine_optimization_internal.h"

#include <algorithm>
#include <cstdlib>
#include <unordered_map>
#include <unordered_set>

namespace mc::machine_opt_detail {

namespace {

struct SchedulePriority {
    int estimatedStallPenalty = 0;
    int criticalPath = 0;
    int issueCompatibility = 0;
    std::size_t originalDisplacement = 0;
    int pairFormationOpportunity = 0;
    std::size_t originalIndex = 0;
};

bool isBetterPriority(const SchedulePriority& candidate,
                      const SchedulePriority& current) {
    if (candidate.estimatedStallPenalty != current.estimatedStallPenalty) {
        return candidate.estimatedStallPenalty < current.estimatedStallPenalty;
    }
    if (candidate.criticalPath != current.criticalPath) {
        return candidate.criticalPath > current.criticalPath;
    }
    if (candidate.issueCompatibility != current.issueCompatibility) {
        return candidate.issueCompatibility > current.issueCompatibility;
    }
    if (candidate.originalDisplacement != current.originalDisplacement) {
        return candidate.originalDisplacement < current.originalDisplacement;
    }
    if (candidate.pairFormationOpportunity != current.pairFormationOpportunity) {
        return candidate.pairFormationOpportunity > current.pairFormationOpportunity;
    }
    return candidate.originalIndex < current.originalIndex;
}

bool directlyIndependent(const std::vector<std::vector<bool>>& dependency,
                         std::size_t lhs, std::size_t rhs) {
    return !dependency[lhs][rhs] && !dependency[rhs][lhs];
}

bool preAllocationSchedulable(const MachineInstruction& instruction) {
    return instruction.definition >= 0 && !isLoad(instruction) &&
           !isStore(instruction) && !isMemoryBarrier(instruction);
}

bool slowIntegerInstruction(const MachineInstruction& instruction) {
    switch (instruction.opcode) {
        case MachineOpcode::Mul32:
        case MachineOpcode::MulAdd32:
        case MachineOpcode::MulSub32:
        case MachineOpcode::SignedMulHigh32:
        case MachineOpcode::SignedDiv32:
        case MachineOpcode::SignedRem32:
        case MachineOpcode::Mul64:
        case MachineOpcode::SignedDiv64:
        case MachineOpcode::SignedRem64:
        case MachineOpcode::MulAddImmediate64:
            return true;
        default:
            return false;
    }
}

bool acceptableVirtualPressure(
    const MachineFunction& function, const MachineBlock& block,
    const std::vector<MachineInstruction>& proposed,
    const std::unordered_set<int>& liveIn,
    const std::unordered_set<int>& liveOut) {
    std::vector<int> remaining(function.virtualRegisters.size(), 0);
    for (const MachineInstruction& instruction : proposed) {
        for (int use : instructionUses(instruction)) {
            ++remaining[static_cast<std::size_t>(use)];
        }
    }
    for (int use : terminatorUses(block.terminator)) {
        ++remaining[static_cast<std::size_t>(use)];
    }
    for (int value : liveOut) ++remaining[static_cast<std::size_t>(value)];

    std::unordered_set<int> live = liveIn;
    std::size_t peakGpr = 0;
    std::size_t peakFpr = 0;
    auto updatePeak = [&]() {
        std::size_t gpr = 0;
        std::size_t fpr = 0;
        for (int value : live) {
            if (isGpr(function.virtualRegisters[static_cast<std::size_t>(value)])) {
                ++gpr;
            } else {
                ++fpr;
            }
        }
        peakGpr = std::max(peakGpr, gpr);
        peakFpr = std::max(peakFpr, fpr);
    };
    updatePeak();
    for (const MachineInstruction& instruction : proposed) {
        for (int use : instructionUses(instruction)) {
            int& count = remaining[static_cast<std::size_t>(use)];
            --count;
            if (count == 0) live.erase(use);
        }
        if (instruction.definition >= 0 &&
            remaining[static_cast<std::size_t>(instruction.definition)] > 0) {
            live.insert(instruction.definition);
        }
        updatePeak();
    }
    return peakGpr <= 20 && peakFpr <= 14;
}

bool scheduleVirtualRegion(MachineFunction& function, MachineBlock& block,
                           const std::unordered_set<int>& liveIn,
                           const std::unordered_set<int>& liveOut) {
    const std::size_t count = block.instructions.size();
    if (count < 20 || count > 512 ||
        std::count_if(block.instructions.begin(), block.instructions.end(),
                      slowIntegerInstruction) < 4 ||
        !std::all_of(block.instructions.begin(), block.instructions.end(),
                     preAllocationSchedulable)) {
        return false;
    }

    std::unordered_map<int, std::size_t> definitions;
    std::vector<std::vector<std::size_t>> successors(count);
    std::vector<int> indegree(count, 0);
    for (std::size_t index = 0; index < count; ++index) {
        int definition = block.instructions[index].definition;
        if (!definitions.emplace(definition, index).second) return false;
    }
    for (std::size_t later = 0; later < count; ++later) {
        std::unordered_set<std::size_t> dependencies;
        for (int use : instructionUses(block.instructions[later])) {
            auto found = definitions.find(use);
            if (found != definitions.end() && found->second < later) {
                dependencies.insert(found->second);
            }
        }
        for (std::size_t earlier : dependencies) {
            successors[earlier].push_back(later);
            ++indegree[later];
        }
    }

    std::vector<int> criticalPath(count, 1);
    for (std::size_t reverse = count; reverse-- > 0;) {
        int successorPath = 0;
        for (std::size_t successor : successors[reverse]) {
            successorPath = std::max(successorPath, criticalPath[successor]);
        }
        criticalPath[reverse] =
            instructionLatency(block.instructions[reverse]) + successorPath;
    }

    std::vector<bool> scheduled(count, false);
    std::vector<std::size_t> order;
    order.reserve(count);
    while (order.size() != count) {
        std::size_t best = count;
        for (std::size_t candidate = 0; candidate < count; ++candidate) {
            if (scheduled[candidate] || indegree[candidate] != 0) continue;
            if (best == count || criticalPath[candidate] > criticalPath[best] ||
                (criticalPath[candidate] == criticalPath[best] &&
                 candidate < best)) {
                best = candidate;
            }
        }
        if (best == count) return false;
        scheduled[best] = true;
        order.push_back(best);
        for (std::size_t successor : successors[best]) --indegree[successor];
    }
    if (std::is_sorted(order.begin(), order.end())) return false;

    std::vector<MachineInstruction> proposed;
    proposed.reserve(count);
    for (std::size_t index : order) {
        proposed.push_back(block.instructions[index]);
    }
    if (!acceptableVirtualPressure(function, block, proposed, liveIn, liveOut)) {
        return false;
    }
    block.instructions = std::move(proposed);
    return true;
}

}  // namespace

bool definitionConflictsWithUses(const MachineFunction& function, int definition,
                                 const std::vector<int>& uses) {
    if (definition < 0) return false;
    return std::any_of(uses.begin(), uses.end(), [&](int use) {
        return use >= 0 && sameAllocatedRegister(function, definition, use);
    });
}

bool hasSpilledOperand(const MachineFunction& function,
                       const MachineInstruction& instruction) {
    if (instruction.definition >= 0 &&
        function.allocation.at(
                               static_cast<std::size_t>(instruction.definition))
            .spilled) {
        return true;
    }
    for (int use : instructionUses(instruction)) {
        if (use < 0 ||
            function.allocation.at(static_cast<std::size_t>(use)).spilled) {
            return true;
        }
    }
    return false;
}

bool isSchedulingBarrier(const MachineFunction& function,
                         const MachineInstruction& instruction) {
    return isMemoryBarrier(instruction) || hasSpilledOperand(function, instruction);
}

void scheduleA53Region(const MachineFunction& function,
                       std::vector<MachineInstruction>& instructions, std::size_t begin,
                       std::size_t end) {
    const std::size_t count = end - begin;
    if (count < 2) return;

    std::vector<MachineInstruction> original;
    original.reserve(count);
    for (std::size_t index = begin; index < end; ++index) {
        original.push_back(instructions[index]);
    }

    std::vector<std::vector<int>> uses(count);
    for (std::size_t index = 0; index < count; ++index) {
        uses[index] = instructionUses(original[index]);
    }
    // Edges always follow original order, so this graph is a DAG.
    std::vector<std::vector<bool>> dependency(count,
                                              std::vector<bool>(count, false));
    std::vector<std::vector<bool>> latencyDependency(
        count, std::vector<bool>(count, false));
    std::vector<std::vector<std::size_t>> successors(count);
    std::vector<int> indegree(count, 0);
    auto addDependency = [&](std::size_t from, std::size_t to) {
        if (dependency[from][to]) return;
        dependency[from][to] = true;
        successors[from].push_back(to);
        ++indegree[to];
    };

    for (std::size_t earlier = 0; earlier < count; ++earlier) {
        for (std::size_t later = earlier + 1; later < count; ++later) {
            // Post-RA dependencies use physical locations, covering RAW, WAR and WAW.
            const bool rawDependency = definitionConflictsWithUses(
                function, original[earlier].definition, uses[later]);
            const bool registerDependency =
                rawDependency ||
                definitionConflictsWithUses(function, original[later].definition,
                                            uses[earlier]) ||
                (original[earlier].definition >= 0 &&
                 original[later].definition >= 0 &&
                 sameAllocatedRegister(function, original[earlier].definition,
                                       original[later].definition));
            // Without alias analysis, every store remains ordered with every memory access.
            bool orderedMemory =
                ((isLoad(original[earlier]) || isStore(original[earlier])) &&
                 (isLoad(original[later]) || isStore(original[later])) &&
                 (isStore(original[earlier]) || isStore(original[later])));
            if (registerDependency || orderedMemory || isMemoryBarrier(original[earlier]) ||
                isMemoryBarrier(original[later])) {
                addDependency(earlier, later);
            }
            latencyDependency[earlier][later] = rawDependency;
        }
    }

    // Reverse order is topological because all edges point forward.
    std::vector<int> criticalPath(count, 1);
    for (std::size_t reverse = count; reverse-- > 0;) {
        int successorPath = 0;
        for (std::size_t successor : successors[reverse]) {
            successorPath = std::max(successorPath, criticalPath[successor]);
        }
        criticalPath[reverse] = instructionLatency(original[reverse]) + successorPath;
    }

    std::vector<bool> scheduled(count, false);
    std::vector<std::size_t> order;
    order.reserve(count);
    while (order.size() != count) {
        std::size_t best = count;
        SchedulePriority bestPriority;
        for (std::size_t candidate = 0; candidate < count; ++candidate) {
            if (scheduled[candidate] || indegree[candidate] != 0) continue;

            SchedulePriority priority;
            priority.criticalPath = criticalPath[candidate];
            priority.originalDisplacement = static_cast<std::size_t>(
                std::llabs(static_cast<long long>(candidate) -
                           static_cast<long long>(order.size())));
            priority.originalIndex = candidate;

            if (!order.empty()) {
                const std::size_t previous = order.back();
                const bool independent = directlyIndependent(dependency, previous, candidate);
                const bool pairCandidate =
                    mayFormLoadStorePair(original[previous], original[candidate]);
                priority.pairFormationOpportunity = pairCandidate ? 1 : 0;

                // A non-load immediately after an independent load is an actual filler;
                // merely scheduling a load because a filler exists later is not enough.
                if (independent && isLoad(original[previous]) &&
                    !isLoad(original[candidate])) {
                    priority.issueCompatibility += 2;
                }
                if (independent &&
                    complementaryIssueClasses(issueClass(original[previous]),
                                              issueClass(original[candidate]))) {
                    ++priority.issueCompatibility;
                }
                if (isLoad(original[previous]) && isLoad(original[candidate]) &&
                    !pairCandidate) {
                    --priority.issueCompatibility;
                }
            }

            const std::size_t recentCount = std::min<std::size_t>(order.size(), 6);
            for (std::size_t distance = 1; distance <= recentCount; ++distance) {
                const std::size_t producer = order[order.size() - distance];
                if (!latencyDependency[producer][candidate]) continue;
                const int requiredGap =
                    estimatedRequiredInstructionGap(original[producer]);
                const int actualGap = static_cast<int>(distance) - 1;
                if (actualGap < requiredGap) {
                    // Instruction distance is only a conservative cycle proxy on a
                    // dual-issue core; it is not claimed to be an exact latency model.
                    priority.estimatedStallPenalty += requiredGap - actualGap;
                }
            }

            if (best == count || isBetterPriority(priority, bestPriority)) {
                best = candidate;
                bestPriority = priority;
            }
        }
        if (best == count) {
            // All dependencies point forward, so this is only a defensive fallback.
            for (std::size_t candidate = 0; candidate < count; ++candidate) {
                if (!scheduled[candidate]) {
                    best = candidate;
                    break;
                }
            }
        }
        scheduled[best] = true;
        order.push_back(best);
        for (std::size_t successor : successors[best]) --indegree[successor];
    }

    for (std::size_t index = 0; index < count; ++index) {
        instructions[begin + index] = original[order[index]];
    }
}

void scheduleLoopBlocks(MachineFunction& function, const std::vector<MachineLoop>& loops) {
    constexpr std::size_t kScheduleWindow = 16;
    std::unordered_set<int> loopBlocks;
    for (const MachineLoop& loop : loops) {
        loopBlocks.insert(loop.blocks.begin(), loop.blocks.end());
    }
    for (int blockId : loopBlocks) {
        MachineBlock& block = function.blocks[static_cast<std::size_t>(blockId)];
        auto& instructions = block.instructions;
        std::size_t regionBegin = 0;
        while (regionBegin < instructions.size()) {
            if (isSchedulingBarrier(function, instructions[regionBegin])) {
                ++regionBegin;
                continue;
            }
            std::size_t barrier = regionBegin;
            while (barrier < instructions.size() &&
                   !isSchedulingBarrier(function, instructions[barrier])) {
                ++barrier;
            }
            for (std::size_t window = regionBegin; window < barrier; window += kScheduleWindow) {
                scheduleA53Region(function, instructions, window,
                                  std::min(barrier, window + kScheduleWindow));
            }
            regionBegin = barrier;
        }
    }
}

void scheduleVirtualLoopBlocks(MachineFunction& function,
                               const std::vector<MachineLoop>& loops,
                               const FlowInfo& flow) {
    bool leaf = true;
    for (const MachineBlock& block : function.blocks) {
        for (const MachineInstruction& instruction : block.instructions) {
            if (instruction.opcode == MachineOpcode::Call ||
                instruction.opcode == MachineOpcode::ParallelFor) {
                leaf = false;
                break;
            }
        }
        if (!leaf) break;
    }
    if (!leaf) return;

    std::unordered_set<int> loopBlocks;
    for (const MachineLoop& loop : loops) {
        loopBlocks.insert(loop.blocks.begin(), loop.blocks.end());
    }
    for (int blockId : loopBlocks) {
        scheduleVirtualRegion(function,
                              function.blocks[static_cast<std::size_t>(blockId)],
                              flow.liveIn[static_cast<std::size_t>(blockId)],
                              flow.liveOut[static_cast<std::size_t>(blockId)]);
    }
}

}  // namespace mc::machine_opt_detail
