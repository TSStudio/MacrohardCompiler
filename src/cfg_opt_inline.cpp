#include "cfg_optimization_internal.h"

namespace mc::cfg_opt_detail {
bool blockExecutesInCycle(const CfgFunction& function, std::size_t start) {
  if (start >= function.blocks.size()) return false;
  std::vector<std::size_t> work = function.blocks[start]->successors;
  std::unordered_set<std::size_t> visited;
  while (!work.empty()) {
    std::size_t block = work.back();
    work.pop_back();
    if (block == start) return true;
    if (block >= function.blocks.size() || !visited.insert(block).second) continue;
    for (std::size_t successor : function.blocks[block]->successors) {
      work.push_back(successor);
    }
  }
  return false;
}

bool isInlineableLeaf(const CfgFunction& function) {
  if (!function.entryPrologue.empty() || function.blocks.empty() ||
      function.blocks.size() > 12) {
    return false;
  }
  for (const CfgParameter& parameter : function.params) {
    if (parameter.value.type == "ptr") return false;
  }
  std::size_t instructionCount = 0;
  for (const auto& block : function.blocks) {
    instructionCount += block->instructions.size() + block->phis.size();
    for (const CfgInstruction& instruction : block->instructions) {
      if (instruction.opcode == "call" || instruction.opcode == "alloca" ||
          instructionClobbersMemory(instruction) ||
          instruction.opcode == "repeat_div_rem_pow2") {
        return false;
      }
    }
  }
  return instructionCount <= 96;
}

std::string inlineValueName(const std::string& callee, std::size_t callId,
                            const std::string& original) {
  std::string suffix = original;
  if (!suffix.empty() && suffix.front() == '%') suffix.erase(suffix.begin());
  for (char& ch : suffix) {
    if (!(std::isalnum(static_cast<unsigned char>(ch)) || ch == '.')) ch = '_';
  }
  return "%inl." + callee + "." + std::to_string(callId) + "." + suffix;
}

CfgValue remapInlineValue(
    CfgValue value, const std::unordered_map<std::string, CfgValue>& values) {
  if (!isNamedValue(value)) return value;
  auto found = values.find(value.name);
  return found == values.end() ? value : found->second;
}

bool inlineCallSite(CfgFunction& caller, std::size_t blockId, std::size_t instructionIndex,
                    const CfgFunction& callee, std::size_t callId) {
  if (blockId >= caller.blocks.size() || callee.blocks.empty()) return false;
  CfgBlock& callBlock = *caller.blocks[blockId];
  if (instructionIndex >= callBlock.instructions.size()) return false;
  CfgInstruction call = callBlock.instructions[instructionIndex];
  if (call.opcode != "call" || call.operands.size() != callee.params.size()) return false;

  std::unordered_map<std::string, CfgValue> values;
  for (std::size_t i = 0; i < callee.params.size(); ++i) {
    values[callee.params[i].value.name] = call.operands[i];
  }
  for (const auto& block : callee.blocks) {
    for (const CfgPhi& phi : block->phis) {
      values[phi.result.name] =
          {phi.result.type, inlineValueName(callee.name, callId, phi.result.name)};
    }
    for (const CfgInstruction& instruction : block->instructions) {
      if (instruction.resultValue.valid()) {
        values[instruction.resultValue.name] =
            {instruction.resultValue.type,
             inlineValueName(callee.name, callId, instruction.resultValue.name)};
      }
    }
  }

  std::vector<CfgInstruction> trailing(
      std::make_move_iterator(callBlock.instructions.begin() +
                              static_cast<std::ptrdiff_t>(instructionIndex + 1)),
      std::make_move_iterator(callBlock.instructions.end()));
  callBlock.instructions.erase(callBlock.instructions.begin() +
                                   static_cast<std::ptrdiff_t>(instructionIndex),
                               callBlock.instructions.end());
  CfgTerminator continuationTerminator = callBlock.terminator;
  const std::size_t cloneBase = caller.blocks.size();
  const std::size_t continuationId = cloneBase + callee.blocks.size();

  for (const auto& source : callee.blocks) {
    auto clone = std::make_unique<CfgBlock>();
    clone->id = cloneBase + source->id;
    clone->name = "inline." + callee.name + "." + std::to_string(callId) + "." +
                  source->name;
    clone->sealed = true;
    for (const CfgPhi& sourcePhi : source->phis) {
      CfgPhi phi = sourcePhi;
      phi.result = values.at(sourcePhi.result.name);
      phi.incoming.clear();
      for (const CfgPhiIncoming& incoming : sourcePhi.incoming) {
        phi.incoming.push_back(
            {remapInlineValue(incoming.value, values), cloneBase + incoming.predecessor});
      }
      clone->phis.push_back(std::move(phi));
    }
    for (const CfgInstruction& sourceInstruction : source->instructions) {
      CfgInstruction instruction = sourceInstruction;
      if (instruction.resultValue.valid()) {
        instruction.resultValue = values.at(sourceInstruction.resultValue.name);
        instruction.result = instruction.resultValue.name;
      }
      for (CfgValue& operand : instruction.operands) {
        operand = remapInlineValue(operand, values);
      }
      clone->instructions.push_back(std::move(instruction));
    }
    clone->terminator = source->terminator;
    clone->terminator.condition =
        remapInlineValue(clone->terminator.condition, values);
    clone->terminator.returnValue =
        remapInlineValue(clone->terminator.returnValue, values);
    if (clone->terminator.kind == CfgTerminatorKind::Branch) {
      clone->terminator.target += cloneBase;
    } else if (clone->terminator.kind == CfgTerminatorKind::CondBranch) {
      clone->terminator.trueTarget += cloneBase;
      clone->terminator.falseTarget += cloneBase;
    }
    caller.blocks.push_back(std::move(clone));
  }

  auto continuation = std::make_unique<CfgBlock>();
  continuation->id = continuationId;
  continuation->name = "inline.continue." + callee.name + "." + std::to_string(callId);
  continuation->sealed = true;
  continuation->instructions = std::move(trailing);
  continuation->terminator = continuationTerminator;

  CfgPhi resultPhi;
  if (call.resultValue.valid()) {
    resultPhi.loc = call.loc;
    resultPhi.result = call.resultValue;
  }
  for (std::size_t old = 0; old < callee.blocks.size(); ++old) {
    CfgBlock& clone = *caller.blocks[cloneBase + old];
    if (clone.terminator.kind != CfgTerminatorKind::Return) continue;
    if (call.resultValue.valid()) {
      if (!clone.terminator.returnValue.valid()) return false;
      resultPhi.incoming.push_back({clone.terminator.returnValue, clone.id});
    }
    clone.terminator.kind = CfgTerminatorKind::Branch;
    clone.terminator.target = continuationId;
    clone.terminator.returnValue = {};
  }
  if (call.resultValue.valid()) {
    if (resultPhi.incoming.empty()) return false;
    continuation->phis.push_back(std::move(resultPhi));
  }

  for (auto& block : caller.blocks) {
    for (CfgPhi& phi : block->phis) {
      for (CfgPhiIncoming& incoming : phi.incoming) {
        if (incoming.predecessor == blockId) incoming.predecessor = continuationId;
      }
    }
  }
  caller.blocks.push_back(std::move(continuation));
  callBlock.terminator = {};
  callBlock.terminator.kind = CfgTerminatorKind::Branch;
  callBlock.terminator.loc = call.loc;
  callBlock.terminator.target = cloneBase;
  caller.loops.clear();
  rebuildEdges(caller);
  return true;
}

bool runHotLeafInlining(CfgModule& module) {
  std::unordered_map<std::string, const CfgFunction*> candidates;
  for (const CfgFunction& function : module.functions) {
    if (function.name != "main" && isInlineableLeaf(function)) {
      candidates[function.name] = &function;
    }
  }

  bool changed = false;
  std::size_t callId = 0;
  for (CfgFunction& caller : module.functions) {
    std::size_t inlinedInstructions = 0;
    for (;;) {
      bool inlined = false;
      for (std::size_t blockId = 0; blockId < caller.blocks.size() && !inlined; ++blockId) {
        if (!blockExecutesInCycle(caller, blockId)) continue;
        for (std::size_t index = 0; index < caller.blocks[blockId]->instructions.size(); ++index) {
          const CfgInstruction& instruction = caller.blocks[blockId]->instructions[index];
          if (instruction.opcode != "call" || instruction.symbol == caller.name) continue;
          auto candidate = candidates.find(instruction.symbol);
          if (candidate == candidates.end()) continue;
          std::size_t cost = 0;
          for (const auto& block : candidate->second->blocks) {
            cost += block->instructions.size() + block->phis.size();
          }
          if (inlinedInstructions + cost > 240) continue;
          if (inlineCallSite(caller, blockId, index, *candidate->second, callId++)) {
            inlinedInstructions += cost;
            changed = inlined = true;
            break;
          }
        }
      }
      if (!inlined) break;
    }
  }
  return changed;
}

bool isConstantArgumentInlineCandidate(const CfgFunction& function,
                                       std::size_t& instructionCount) {
  if (!function.entryPrologue.empty() || function.blocks.empty() ||
      function.blocks.size() > 80) {
    return false;
  }
  for (const CfgParameter& parameter : function.params) {
    if (parameter.value.type == "ptr") return false;
  }
  instructionCount = 0;
  for (const auto& block : function.blocks) {
    instructionCount += block->instructions.size() + block->phis.size();
    for (const CfgInstruction& instruction : block->instructions) {
      if (instruction.opcode == "alloca" || instruction.opcode == "parallel_for" ||
          instruction.opcode == "repeat_div_rem_pow2" ||
          instruction.opcode.rfind("vector_", 0) == 0) {
        return false;
      }
    }
  }
  return instructionCount <= 360;
}

bool isTinyClosedRegion(const CfgFunction& function, std::size_t instructionCount) {
  if (!function.entryPrologue.empty() || function.blocks.size() > 12 ||
      instructionCount > 48) {
    return false;
  }
  for (const auto& block : function.blocks) {
    for (const CfgInstruction& instruction : block->instructions) {
      if (instruction.opcode == "call" || instruction.opcode == "alloca" ||
          instruction.opcode == "parallel_for" ||
          instruction.opcode == "repeat_div_rem_pow2" ||
          instruction.opcode.rfind("vector_", 0) == 0) {
        return false;
      }
    }
  }
  return true;
}

bool callGraphReaches(
    const std::string& start, const std::string& target,
    const std::unordered_map<std::string, std::unordered_set<std::string>>& calls) {
  std::vector<std::string> work = {start};
  std::unordered_set<std::string> visited;
  while (!work.empty()) {
    std::string function = std::move(work.back());
    work.pop_back();
    if (function == target) return true;
    if (!visited.insert(function).second) continue;
    auto found = calls.find(function);
    if (found == calls.end()) continue;
    work.insert(work.end(), found->second.begin(), found->second.end());
  }
  return false;
}

bool runHotConstantArgumentInlining(CfgModule& module) {
  struct Candidate {
    const CfgFunction* function = nullptr;
    std::size_t cost = 0;
    bool tinyClosedRegion = false;
  };
  std::unordered_map<std::string, Candidate> candidates;
  std::unordered_map<std::string, std::unordered_set<std::string>> calls;
  for (const CfgFunction& function : module.functions) {
    std::size_t cost = 0;
    if (function.name != "main" && isConstantArgumentInlineCandidate(function, cost)) {
      candidates[function.name] = {&function, cost,
                                   isTinyClosedRegion(function, cost)};
    }
    for (const auto& block : function.blocks) {
      for (const CfgInstruction& instruction : block->instructions) {
        if (instruction.opcode == "call") calls[function.name].insert(instruction.symbol);
      }
    }
  }

  bool changed = false;
  std::size_t callId = 0;
  for (CfgFunction& caller : module.functions) {
    std::size_t inlinedInstructions = 0;
    std::size_t inlinedSites = 0;
    for (;;) {
      bool inlined = false;
      for (std::size_t blockId = 0; blockId < caller.blocks.size() && !inlined; ++blockId) {
        if (!blockExecutesInCycle(caller, blockId)) continue;
        for (std::size_t index = 0; index < caller.blocks[blockId]->instructions.size(); ++index) {
          const CfgInstruction& instruction = caller.blocks[blockId]->instructions[index];
          if (instruction.opcode != "call" || instruction.symbol == caller.name) {
            continue;
          }
          auto candidate = candidates.find(instruction.symbol);
          if (candidate == candidates.end()) continue;
          const bool hasConstantArgument =
              std::any_of(instruction.operands.begin(), instruction.operands.end(),
                          [](const CfgValue& operand) { return isConstant(operand); });
          if ((!hasConstantArgument && !candidate->second.tinyClosedRegion) ||
              callGraphReaches(instruction.symbol, caller.name, calls) ||
              inlinedInstructions + candidate->second.cost > 900 || inlinedSites >= 4) {
            continue;
          }
          if (inlineCallSite(caller, blockId, index, *candidate->second.function, callId++)) {
            inlinedInstructions += candidate->second.cost;
            ++inlinedSites;
            changed = inlined = true;
            break;
          }
        }
      }
      if (!inlined) break;
    }
  }
  return changed;
}


}  // namespace mc::cfg_opt_detail
