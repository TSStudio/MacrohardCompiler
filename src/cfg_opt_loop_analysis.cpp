#include "cfg_optimization_internal.h"

namespace mc::cfg_opt_detail {
std::unordered_set<std::size_t> naturalLoop(const CfgFunction& function, std::size_t header,
                                            std::size_t tail) {
  std::unordered_set<std::size_t> blocks = {header, tail};
  std::vector<std::size_t> work = {tail};
  while (!work.empty()) {
    std::size_t block = work.back();
    work.pop_back();
    for (std::size_t predecessor : function.blocks[block]->predecessors) {
      if (blocks.insert(predecessor).second && predecessor != header) work.push_back(predecessor);
    }
  }
  return blocks;
}

std::string freshValueName(const CfgFunction& function, const std::string& prefix) {
  std::unordered_set<std::string> names;
  for (const CfgParameter& parameter : function.params) names.insert(parameter.value.name);
  for (const CfgInstruction& instruction : function.entryPrologue) {
    if (instruction.resultValue.valid()) names.insert(instruction.resultValue.name);
  }
  for (const auto& block : function.blocks) {
    for (const CfgPhi& phi : block->phis) names.insert(phi.result.name);
    for (const CfgInstruction& instruction : block->instructions) {
      if (instruction.resultValue.valid()) names.insert(instruction.resultValue.name);
    }
  }
  for (std::size_t index = 0;; ++index) {
    std::string candidate = "%" + prefix + "." + std::to_string(index);
    if (names.find(candidate) == names.end()) return candidate;
  }
}

std::int32_t wrappingProduct(std::int64_t lhs, std::int64_t rhs) {
  std::uint32_t bits = static_cast<std::uint32_t>(lhs) * static_cast<std::uint32_t>(rhs);
  std::int32_t result = 0;
  std::memcpy(&result, &bits, sizeof(result));
  return result;
}

const CfgInstruction* findDefinition(const CfgFunction& function, const std::string& value) {
  for (const auto& block : function.blocks) {
    for (const CfgInstruction& instruction : block->instructions) {
      if (instruction.resultValue.name == value) return &instruction;
    }
  }
  return nullptr;
}

bool analyzeLoopsAndLicm(CfgFunction& function) {
  function.loops.clear();
  Dominators dom = computeDominators(function);
  std::unordered_map<std::string, std::size_t> definitionBlock;
  for (const auto& block : function.blocks) {
    for (const CfgPhi& phi : block->phis) definitionBlock[phi.result.name] = block->id;
    for (const CfgInstruction& instruction : block->instructions) {
      if (instruction.resultValue.valid()) {
        definitionBlock[instruction.resultValue.name] = block->id;
      }
    }
  }

  bool changed = false;
  std::set<std::pair<std::size_t, std::size_t>> backedges;
  for (const auto& block : function.blocks) {
    for (std::size_t successor : block->successors) {
      if (dominates(dom, successor, block->id)) backedges.insert({successor, block->id});
    }
  }
  for (const auto& edge : backedges) {
    std::size_t header = edge.first;
    std::size_t tail = edge.second;
    std::unordered_set<std::size_t> loop = naturalLoop(function, header, tail);
    CfgLoopInfo info;
    info.header = header;
    info.latch = tail;
    info.blocks.assign(loop.begin(), loop.end());
    std::sort(info.blocks.begin(), info.blocks.end());
    std::set<std::size_t> exits;
    for (std::size_t blockId : info.blocks) {
      for (std::size_t successor : function.blocks[blockId]->successors) {
        if (loop.find(successor) == loop.end()) exits.insert(successor);
      }
    }
    info.exits.assign(exits.begin(), exits.end());

    for (const CfgPhi& phi : function.blocks[header]->phis) {
      const CfgPhiIncoming* outside = nullptr;
      const CfgPhiIncoming* inside = nullptr;
      for (const CfgPhiIncoming& incoming : phi.incoming) {
        if (loop.find(incoming.predecessor) == loop.end())
          outside = &incoming;
        else if (incoming.predecessor == tail)
          inside = &incoming;
      }
      if (!outside || !inside || !isNamedValue(inside->value)) continue;
      const CfgInstruction* definition = findDefinition(function, inside->value.name);
      if (definition == nullptr) continue;
      const CfgInstruction& update = *definition;
      if ((update.opcode != "add" && update.opcode != "sub") || update.operands.size() != 2)
        continue;
      std::int64_t step = 0;
      if (update.operands[0].name == phi.result.name && isConstant(update.operands[1])) {
        step = intConstant(update.operands[1]);
        if (update.opcode == "sub") step = -step;
      } else if (update.opcode == "add" && update.operands[1].name == phi.result.name &&
                 isConstant(update.operands[0])) {
        step = intConstant(update.operands[0]);
      } else {
        continue;
      }
      info.inductionValue = phi.result.name;
      info.initialValue = outside->value;
      info.step = step;
      break;
    }
    for (const CfgPhi& phi : function.blocks[header]->phis) {
      if (phi.result.name.rfind("%sr.", 0) == 0) {
        info.derivedInductions.push_back(phi.result.name);
      }
    }
    std::vector<std::size_t> outsidePredecessors;
    for (std::size_t predecessor : function.blocks[header]->predecessors) {
      if (loop.find(predecessor) == loop.end()) outsidePredecessors.push_back(predecessor);
    }
    if (outsidePredecessors.size() != 1) {
      function.loops.push_back(std::move(info));
      continue;
    }
    std::size_t preheader = outsidePredecessors.front();
    if (function.blocks[preheader]->successors.size() != 1) {
      function.loops.push_back(std::move(info));
      continue;
    }
    info.preheader = preheader;
    info.hasPreheader = true;

    std::unordered_set<std::string> invariantValues;
    bool progress = true;
    while (progress) {
      progress = false;
      for (std::size_t blockId : info.blocks) {
        if (blockId == header) continue;
        auto& instructions = function.blocks[blockId]->instructions;
        for (auto it = instructions.begin(); it != instructions.end();) {
          if (!it->resultValue.valid() || !isHoistable(*it)) {
            ++it;
            continue;
          }
          bool invariant = true;
          for (const CfgValue& operand : it->operands) {
            if (!isNamedValue(operand)) continue;
            auto found = definitionBlock.find(operand.name);
            if (found != definitionBlock.end() && loop.find(found->second) != loop.end() &&
                invariantValues.find(operand.name) == invariantValues.end()) {
              invariant = false;
              break;
            }
          }
          if (!invariant) {
            ++it;
            continue;
          }
          invariantValues.insert(it->resultValue.name);
          definitionBlock[it->resultValue.name] = preheader;
          function.blocks[preheader]->instructions.push_back(std::move(*it));
          it = instructions.erase(it);
          progress = changed = true;
        }
      }
    }
    function.loops.push_back(std::move(info));
  }
  return changed;
}


}  // namespace mc::cfg_opt_detail
