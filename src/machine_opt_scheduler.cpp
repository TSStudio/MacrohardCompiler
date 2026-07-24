#include "machine_optimization_internal.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <unordered_set>

namespace mc::machine_opt_detail {

bool definitionConflictsWithUses(const MachineFunction& function, int definition,
                                 const std::vector<int>& uses) {
  return std::any_of(uses.begin(), uses.end(), [&](int use) {
    return sameAllocatedRegister(function, definition, use);
  });
}

bool hasSpilledOperand(const MachineFunction& function,
                       const MachineInstruction& instruction) {
  if (instruction.definition >= 0 &&
      function.allocation[static_cast<std::size_t>(instruction.definition)].spilled) {
    return true;
  }
  for (int use : instructionUses(instruction)) {
    if (function.allocation[static_cast<std::size_t>(use)].spilled) return true;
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
  std::vector<std::vector<bool>> dependency(count, std::vector<bool>(count, false));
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
      bool registerDependency =
          definitionConflictsWithUses(function, original[earlier].definition, uses[later]) ||
          definitionConflictsWithUses(function, original[later].definition, uses[earlier]) ||
          sameAllocatedRegister(function, original[earlier].definition,
                                original[later].definition);
      bool orderedMemory =
          ((isLoad(original[earlier]) || isStore(original[earlier])) &&
           (isLoad(original[later]) || isStore(original[later])) &&
           (isStore(original[earlier]) || isStore(original[later])));
      if (registerDependency || orderedMemory || isMemoryBarrier(original[earlier]) ||
          isMemoryBarrier(original[later])) {
        addDependency(earlier, later);
      }
    }
  }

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
    double bestScore = -std::numeric_limits<double>::infinity();
    for (std::size_t candidate = 0; candidate < count; ++candidate) {
      if (scheduled[candidate] || indegree[candidate] != 0) continue;

      double score = static_cast<double>(criticalPath[candidate]) * 2.0;
      score -= std::abs(static_cast<double>(candidate) -
                        static_cast<double>(order.size())) *
               0.35;
      if (!order.empty()) {
        std::size_t previous = order.back();
        if (!dependency[previous][candidate]) {
          score += static_cast<double>(
              std::min(36, instructionLatency(original[previous]) * 12));
        }
        if (complementaryIssueClasses(issueClass(original[previous]),
                                      issueClass(original[candidate]))) {
          score += 18.0;
        }
        bool pairableMemory =
            areAdjacentMemoryOperations(original[previous], original[candidate]);
        if (pairableMemory) {
          score += 80.0;
        } else if (isLoad(original[previous]) && isLoad(original[candidate])) {
          score -= 42.0;
        }
      }

      if (isLoad(original[candidate])) {
        bool hasIndependentFiller = false;
        for (std::size_t filler = 0; filler < count; ++filler) {
          if (filler == candidate || scheduled[filler] || indegree[filler] != 0 ||
              isLoad(original[filler])) {
            continue;
          }
          if (!dependency[candidate][filler] && !dependency[filler][candidate]) {
            hasIndependentFiller = true;
            break;
          }
        }
        if (hasIndependentFiller) score += 64.0;
        const std::size_t recentLoads = std::min<std::size_t>(order.size(), 3);
        for (std::size_t distance = 2; distance <= recentLoads; ++distance) {
          if (isLoad(original[order[order.size() - distance]])) score -= 8.0;
        }
      }

      const std::size_t recentCount = std::min<std::size_t>(order.size(), 6);
      for (std::size_t distance = 1; distance <= recentCount; ++distance) {
        std::size_t producer = order[order.size() - distance];
        if (!dependency[producer][candidate]) continue;
        int separation = requiredSeparation(original[producer]);
        if (static_cast<int>(distance) <= separation) {
          score -= static_cast<double>(separation + 1 - distance) * 28.0;
        }
      }

      if (score > bestScore || (score == bestScore && candidate < best)) {
        best = candidate;
        bestScore = score;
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

}  // namespace mc::machine_opt_detail
