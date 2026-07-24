#include "machine_optimization_internal.h"

#include <algorithm>
#include <iterator>
#include <unordered_set>
#include <utility>

namespace mc::machine_opt_detail {

void simplifyMachineControlFlow(MachineFunction& function) {
  auto forwardedTarget = [&](int target) {
    std::unordered_set<int> visited;
    while (target >= 0 && static_cast<std::size_t>(target) < function.blocks.size() &&
           visited.insert(target).second) {
      const MachineBlock& block = function.blocks[static_cast<std::size_t>(target)];
      if (!block.instructions.empty() ||
          block.terminator.kind != MachineTerminatorKind::Branch ||
          block.terminator.target == target) {
        break;
      }
      target = block.terminator.target;
    }
    return target;
  };

  for (MachineBlock& block : function.blocks) {
    switch (block.terminator.kind) {
      case MachineTerminatorKind::Branch:
        block.terminator.target = forwardedTarget(block.terminator.target);
        break;
      case MachineTerminatorKind::CondBranch:
      case MachineTerminatorKind::CompareBranch:
      case MachineTerminatorKind::TestBitBranch:
        block.terminator.trueTarget = forwardedTarget(block.terminator.trueTarget);
        block.terminator.falseTarget = forwardedTarget(block.terminator.falseTarget);
        break;
      case MachineTerminatorKind::Return:
      case MachineTerminatorKind::Unreachable:
        break;
    }
    rebuildMachineSuccessors(block);
  }

  for (;;) {
    std::vector<std::vector<int>> predecessors(function.blocks.size());
    for (const MachineBlock& block : function.blocks) {
      if (block.terminator.kind == MachineTerminatorKind::Unreachable) continue;
      for (int successor : block.successors) {
        if (successor >= 0 && static_cast<std::size_t>(successor) < predecessors.size()) {
          predecessors[static_cast<std::size_t>(successor)].push_back(block.id);
        }
      }
    }

    bool merged = false;
    for (MachineBlock& block : function.blocks) {
      if (block.terminator.kind != MachineTerminatorKind::Branch) continue;
      const int targetId = block.terminator.target;
      if (targetId < 0 || targetId == block.id ||
          static_cast<std::size_t>(targetId) >= function.blocks.size() ||
          predecessors[static_cast<std::size_t>(targetId)].size() != 1) {
        continue;
      }
      MachineBlock& target = function.blocks[static_cast<std::size_t>(targetId)];
      if (target.terminator.kind == MachineTerminatorKind::Unreachable) continue;
      block.instructions.insert(block.instructions.end(),
                                std::make_move_iterator(target.instructions.begin()),
                                std::make_move_iterator(target.instructions.end()));
      target.instructions.clear();
      block.terminator = target.terminator;
      rebuildMachineSuccessors(block);
      target.terminator = {};
      target.terminator.kind = MachineTerminatorKind::Unreachable;
      target.successors.clear();
      merged = true;
      break;
    }
    if (!merged) break;
  }

  std::vector<bool> reachable(function.blocks.size(), false);
  std::vector<int> work;
  if (!function.blocks.empty()) work.push_back(0);
  while (!work.empty()) {
    int id = work.back();
    work.pop_back();
    if (id < 0 || static_cast<std::size_t>(id) >= reachable.size() || reachable[id]) continue;
    reachable[id] = true;
    for (int successor : function.blocks[static_cast<std::size_t>(id)].successors) {
      work.push_back(successor);
    }
  }

  std::vector<int> mapping(function.blocks.size(), -1);
  std::vector<MachineBlock> compact;
  compact.reserve(function.blocks.size());
  for (std::size_t old = 0; old < function.blocks.size(); ++old) {
    if (!reachable[old]) continue;
    mapping[old] = static_cast<int>(compact.size());
    compact.push_back(std::move(function.blocks[old]));
  }
  for (MachineBlock& block : compact) {
    block.id = mapping[static_cast<std::size_t>(block.id)];
    if (block.terminator.kind == MachineTerminatorKind::Branch) {
      block.terminator.target = mapping[static_cast<std::size_t>(block.terminator.target)];
    } else if (block.terminator.kind == MachineTerminatorKind::CondBranch ||
               block.terminator.kind == MachineTerminatorKind::CompareBranch ||
               block.terminator.kind == MachineTerminatorKind::TestBitBranch) {
      block.terminator.trueTarget =
          mapping[static_cast<std::size_t>(block.terminator.trueTarget)];
      block.terminator.falseTarget =
          mapping[static_cast<std::size_t>(block.terminator.falseTarget)];
    }
    rebuildMachineSuccessors(block);
  }
  function.blocks = std::move(compact);
}

}  // namespace mc::machine_opt_detail
