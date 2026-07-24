#include "cfg_optimization_internal.h"

namespace mc::cfg_opt_detail {
void countValue(const CfgValue& value, std::unordered_map<std::string, std::size_t>& uses) {
  if (isNamedValue(value)) ++uses[value.name];
}

bool runDce(CfgFunction& function) {
  bool anyChanged = false;
  bool changed = true;
  while (changed) {
    changed = false;
    std::unordered_map<std::string, std::size_t> uses;
    for (const auto& block : function.blocks) {
      for (const CfgPhi& phi : block->phis)
        for (const CfgPhiIncoming& incoming : phi.incoming) countValue(incoming.value, uses);
      for (const CfgInstruction& instruction : block->instructions)
        for (const CfgValue& operand : instruction.operands) countValue(operand, uses);
      countValue(block->terminator.condition, uses);
      countValue(block->terminator.returnValue, uses);
    }
    for (auto& block : function.blocks) {
      auto phiEnd = std::remove_if(block->phis.begin(), block->phis.end(), [&](const CfgPhi& phi) {
        return uses[phi.result.name] == 0;
      });
      changed |= phiEnd != block->phis.end();
      block->phis.erase(phiEnd, block->phis.end());
      auto instructionEnd =
          std::remove_if(block->instructions.begin(), block->instructions.end(),
                         [&](const CfgInstruction& instruction) {
                           return instruction.resultValue.valid() && isPure(instruction) &&
                                  uses[instruction.resultValue.name] == 0;
                         });
      changed |= instructionEnd != block->instructions.end();
      block->instructions.erase(instructionEnd, block->instructions.end());
    }
    anyChanged |= changed;
  }
  return anyChanged;
}

Dominators computeDominators(const CfgFunction& function) {
  std::size_t count = function.blocks.size();
  std::size_t words = (count + 63) / 64;
  Dominators dom(count, std::vector<std::uint64_t>(words, ~0ULL));
  if (count % 64 != 0) dom[0].back() = (1ULL << (count % 64)) - 1;
  std::fill(dom[0].begin(), dom[0].end(), 0);
  dom[0][0] = 1;
  bool changed = true;
  while (changed) {
    changed = false;
    for (std::size_t block = 1; block < count; ++block) {
      std::vector<std::uint64_t> next(words, ~0ULL);
      const auto& predecessors = function.blocks[block]->predecessors;
      if (predecessors.empty()) std::fill(next.begin(), next.end(), 0);
      for (std::size_t predecessor : predecessors) {
        for (std::size_t word = 0; word < words; ++word) next[word] &= dom[predecessor][word];
      }
      next[block / 64] |= 1ULL << (block % 64);
      if (next != dom[block]) {
        dom[block] = std::move(next);
        changed = true;
      }
    }
  }
  return dom;
}

bool dominates(const Dominators& dom, std::size_t dominator, std::size_t block) {
  return (dom[block][dominator / 64] & (1ULL << (dominator % 64))) != 0;
}

std::string freshValueName(const CfgFunction& function, const std::string& prefix);

std::vector<std::size_t> computeImmediateDominators(const CfgFunction& function,
                                                    const Dominators& dom) {
  std::vector<std::size_t> idom(function.blocks.size(), 0);
  for (std::size_t block = 1; block < function.blocks.size(); ++block) {
    std::optional<std::size_t> candidate;
    for (std::size_t dominator = 0; dominator < function.blocks.size(); ++dominator) {
      if (dominator == block || !dominates(dom, dominator, block)) continue;
      if (!candidate || dominates(dom, *candidate, dominator)) candidate = dominator;
    }
    idom[block] = candidate.value_or(0);
  }
  return idom;
}

std::vector<std::vector<std::size_t>> dominatorTree(const CfgFunction& function,
                                                    const std::vector<std::size_t>& idom) {
  std::vector<std::vector<std::size_t>> children(function.blocks.size());
  for (std::size_t block = 1; block < function.blocks.size(); ++block) {
    children[idom[block]].push_back(block);
  }
  return children;
}

std::vector<std::unordered_set<std::size_t>> dominanceFrontiers(
    const CfgFunction& function, const std::vector<std::size_t>& idom) {
  std::vector<std::unordered_set<std::size_t>> frontiers(function.blocks.size());
  for (const auto& block : function.blocks) {
    if (block->predecessors.size() < 2) continue;
    for (std::size_t predecessor : block->predecessors) {
      std::size_t runner = predecessor;
      while (runner != idom[block->id]) {
        frontiers[runner].insert(block->id);
        if (runner == idom[runner]) break;
        runner = idom[runner];
      }
    }
  }
  return frontiers;
}


}  // namespace mc::cfg_opt_detail
