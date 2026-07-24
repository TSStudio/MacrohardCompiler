#include "machine_optimization_internal.h"

#include <algorithm>
#include <set>
#include <utility>

namespace mc::machine_opt_detail {

FlowInfo analyzeFlow(const MachineFunction& function) {
  const std::size_t count = function.blocks.size();
  FlowInfo result;
  result.predecessors.resize(count);
  result.dominators.assign(count, std::vector<bool>(count, true));
  result.liveIn.resize(count);
  result.liveOut.resize(count);
  for (const MachineBlock& block : function.blocks) {
    for (int successor : block.successors) {
      result.predecessors[static_cast<std::size_t>(successor)].push_back(block.id);
    }
  }

  if (count != 0) {
    std::fill(result.dominators[0].begin(), result.dominators[0].end(), false);
    result.dominators[0][0] = true;
  }
  bool changed = true;
  while (changed) {
    changed = false;
    for (std::size_t block = 1; block < count; ++block) {
      std::vector<bool> next(count, true);
      if (result.predecessors[block].empty()) {
        std::fill(next.begin(), next.end(), false);
      } else {
        for (int predecessor : result.predecessors[block]) {
          for (std::size_t bit = 0; bit < count; ++bit) {
            next[bit] = next[bit] &&
                        result.dominators[static_cast<std::size_t>(predecessor)][bit];
          }
        }
      }
      next[block] = true;
      if (next != result.dominators[block]) {
        result.dominators[block] = std::move(next);
        changed = true;
      }
    }
  }

  std::vector<std::unordered_set<int>> blockUse(count);
  std::vector<std::unordered_set<int>> blockDef(count);
  for (const MachineBlock& block : function.blocks) {
    auto& uses = blockUse[static_cast<std::size_t>(block.id)];
    auto& defs = blockDef[static_cast<std::size_t>(block.id)];
    for (const MachineInstruction& instruction : block.instructions) {
      for (int use : instructionUses(instruction)) {
        if (defs.find(use) == defs.end()) uses.insert(use);
      }
      if (instruction.definition >= 0) defs.insert(instruction.definition);
    }
    for (int use : terminatorUses(block.terminator)) {
      if (defs.find(use) == defs.end()) uses.insert(use);
    }
  }

  changed = true;
  while (changed) {
    changed = false;
    for (std::size_t reverse = count; reverse-- > 0;) {
      const MachineBlock& block = function.blocks[reverse];
      std::unordered_set<int> nextOut;
      for (int successor : block.successors) {
        const auto& successorIn = result.liveIn[static_cast<std::size_t>(successor)];
        nextOut.insert(successorIn.begin(), successorIn.end());
      }
      std::unordered_set<int> nextIn = blockUse[reverse];
      for (int value : nextOut) {
        if (blockDef[reverse].find(value) == blockDef[reverse].end()) nextIn.insert(value);
      }
      if (nextIn != result.liveIn[reverse] || nextOut != result.liveOut[reverse]) {
        result.liveIn[reverse] = std::move(nextIn);
        result.liveOut[reverse] = std::move(nextOut);
        changed = true;
      }
    }
  }
  return result;
}

std::vector<MachineLoop> findNaturalLoops(const MachineFunction& function,
                                          const FlowInfo& flow) {
  std::vector<MachineLoop> loops;
  for (const MachineBlock& tail : function.blocks) {
    for (int header : tail.successors) {
      if (!flow.dominators[static_cast<std::size_t>(tail.id)]
                           [static_cast<std::size_t>(header)]) {
        continue;
      }
      MachineLoop loop;
      loop.header = header;
      loop.latch = tail.id;
      loop.blocks = {header, tail.id};
      std::vector<int> work = {tail.id};
      while (!work.empty()) {
        int block = work.back();
        work.pop_back();
        for (int predecessor : flow.predecessors[static_cast<std::size_t>(block)]) {
          if (loop.blocks.insert(predecessor).second && predecessor != header) {
            work.push_back(predecessor);
          }
        }
      }

      std::vector<int> outsidePredecessors;
      for (int predecessor : flow.predecessors[static_cast<std::size_t>(header)]) {
        if (loop.blocks.find(predecessor) == loop.blocks.end()) {
          outsidePredecessors.push_back(predecessor);
        }
      }
      if (outsidePredecessors.size() == 1 &&
          function.blocks[static_cast<std::size_t>(outsidePredecessors[0])].successors.size() ==
              1) {
        loop.preheader = outsidePredecessors[0];
      }

      std::set<int> exits;
      for (int block : loop.blocks) {
        for (int successor : function.blocks[static_cast<std::size_t>(block)].successors) {
          if (loop.blocks.find(successor) == loop.blocks.end()) exits.insert(successor);
        }
      }
      if (exits.size() == 1) loop.exit = *exits.begin();
      loops.push_back(std::move(loop));
    }
  }
  std::sort(loops.begin(), loops.end(), [](const MachineLoop& lhs, const MachineLoop& rhs) {
    return lhs.blocks.size() < rhs.blocks.size();
  });
  return loops;
}

}  // namespace mc::machine_opt_detail
