#include "cfg_optimization_internal.h"

namespace mc::cfg_opt_detail {
bool runtimeCallPreservesScalarGlobals(const std::string& name) {
  static const std::unordered_set<std::string> runtime = {
      "getint",          "getch",          "getfloat",       "getarray",
      "getfarray",       "putint",         "putch",          "putfloat",
      "putarray",        "putfarray",      "putf",           "_sysy_starttime",
      "_sysy_stoptime"};
  return runtime.find(name) != runtime.end();
}

using GlobalAccessSummary =
    std::unordered_map<std::string, std::unordered_set<std::string>>;

GlobalAccessSummary computeGlobalAccessSummary(const CfgModule& module) {
  GlobalAccessSummary accesses;
  std::unordered_set<std::string> definedFunctions;
  std::vector<std::string> scalarGlobals;
  for (const CfgFunction& function : module.functions) {
    definedFunctions.insert(function.name);
    accesses[function.name];
  }
  for (const CfgGlobal& global : module.globals) {
    if (!global.type.isArray() && !global.type.isVoid()) {
      scalarGlobals.push_back("@" + global.name);
    }
  }

  auto collectDirectAccesses = [&](const CfgFunction& function,
                                   const CfgInstruction& instruction) {
    for (std::size_t index = 0; index < instruction.operands.size(); ++index) {
      const std::string& operand = instruction.operands[index].name;
      if (std::find(scalarGlobals.begin(), scalarGlobals.end(), operand) ==
          scalarGlobals.end()) {
        continue;
      }
      accesses[function.name].insert(operand);
    }
  };
  for (const CfgFunction& function : module.functions) {
    for (const CfgInstruction& instruction : function.entryPrologue) {
      collectDirectAccesses(function, instruction);
    }
    for (const auto& block : function.blocks) {
      for (const CfgInstruction& instruction : block->instructions) {
        collectDirectAccesses(function, instruction);
      }
    }
  }

  bool changed = true;
  while (changed) {
    changed = false;
    for (const CfgFunction& function : module.functions) {
      auto propagateCall = [&](const CfgInstruction& instruction) {
        if (instruction.opcode != "call" ||
            runtimeCallPreservesScalarGlobals(instruction.symbol)) {
          return;
        }
        if (definedFunctions.find(instruction.symbol) == definedFunctions.end()) {
          for (const std::string& symbol : scalarGlobals) {
            changed |= accesses[function.name].insert(symbol).second;
          }
          return;
        }
        for (const std::string& symbol : accesses[instruction.symbol]) {
          changed |= accesses[function.name].insert(symbol).second;
        }
      };
      for (const CfgInstruction& instruction : function.entryPrologue) {
        propagateCall(instruction);
      }
      for (const auto& block : function.blocks) {
        for (const CfgInstruction& instruction : block->instructions) {
          propagateCall(instruction);
        }
      }
    }
  }
  return accesses;
}

bool callsMayAccessGlobal(const CfgFunction& function, const std::string& symbol,
                          const GlobalAccessSummary& accesses) {
  auto callAccesses = [&](const CfgInstruction& instruction) {
    if (instruction.opcode != "call" ||
        runtimeCallPreservesScalarGlobals(instruction.symbol)) {
      return false;
    }
    auto callee = accesses.find(instruction.symbol);
    return callee == accesses.end() ||
           callee->second.find(symbol) != callee->second.end();
  };
  if (std::any_of(function.entryPrologue.begin(), function.entryPrologue.end(),
                  callAccesses)) {
    return true;
  }
  for (const auto& block : function.blocks) {
    if (std::any_of(block->instructions.begin(), block->instructions.end(),
                    callAccesses)) {
      return true;
    }
  }
  return false;
}

bool directScalarGlobalUsesOnly(const CfgFunction& function, const std::string& symbol,
                                const std::string& valueType, std::size_t& loadCount,
                                std::size_t& storeCount,
                                std::unordered_set<std::size_t>& definitionBlocks) {
  loadCount = 0;
  storeCount = 0;
  for (const auto& block : function.blocks) {
    for (const CfgInstruction& instruction : block->instructions) {
      for (std::size_t index = 0; index < instruction.operands.size(); ++index) {
        if (instruction.operands[index].name != symbol) continue;
        if (instruction.opcode == "load" && index == 0 &&
            instruction.resultValue.type == valueType) {
          ++loadCount;
        } else if (instruction.opcode == "store" && index == 1 &&
                   instruction.operands[0].type == valueType) {
          ++storeCount;
          definitionBlocks.insert(block->id);
        } else {
          return false;
        }
      }
    }
  }
  return loadCount != 0 || storeCount != 0;
}

bool promoteDirectGlobal(CfgFunction& function, const std::string& symbol,
                         const std::string& valueType, bool callsMayAccess) {
  if (callsMayAccess) return false;
  std::size_t loadCount = 0;
  std::size_t storeCount = 0;
  std::unordered_set<std::size_t> definitionBlocks;
  if (!directScalarGlobalUsesOnly(function, symbol, valueType, loadCount, storeCount,
                                  definitionBlocks)) {
    return false;
  }

  Dominators dom = computeDominators(function);
  std::vector<std::size_t> idom = computeImmediateDominators(function, dom);
  std::vector<std::vector<std::size_t>> children = dominatorTree(function, idom);
  std::vector<std::unordered_set<std::size_t>> frontiers =
      dominanceFrontiers(function, idom);

  CfgValue initial{valueType, freshValueName(function, "global.init")};
  CfgInstruction initialLoad;
  initialLoad.loc = function.loc;
  initialLoad.opcode = "load";
  initialLoad.result = initial.name;
  initialLoad.resultValue = initial;
  initialLoad.operands = {{"ptr", symbol}};
  function.entryPrologue.push_back(std::move(initialLoad));
  definitionBlocks.insert(0);

  std::unordered_map<std::size_t, CfgValue> insertedPhis;
  std::vector<std::size_t> work(definitionBlocks.begin(), definitionBlocks.end());
  std::unordered_set<std::size_t> queued = definitionBlocks;
  while (!work.empty()) {
    std::size_t block = work.back();
    work.pop_back();
    for (std::size_t frontier : frontiers[block]) {
      if (insertedPhis.find(frontier) != insertedPhis.end()) continue;
      CfgValue value{valueType, freshValueName(function, "global.phi")};
      CfgPhi phi;
      phi.loc = function.loc;
      phi.result = value;
      function.blocks[frontier]->phis.push_back(std::move(phi));
      insertedPhis[frontier] = value;
      if (queued.insert(frontier).second) work.push_back(frontier);
    }
  }

  std::unordered_map<std::string, CfgValue> replacements;
  std::vector<CfgValue> values = {initial};
  std::function<void(std::size_t)> rename = [&](std::size_t blockId) {
    std::size_t oldSize = values.size();
    auto phi = insertedPhis.find(blockId);
    if (phi != insertedPhis.end()) values.push_back(phi->second);

    auto& instructions = function.blocks[blockId]->instructions;
    for (auto instruction = instructions.begin(); instruction != instructions.end();) {
      for (CfgValue& operand : instruction->operands) {
        operand = resolveValue(operand, replacements);
      }
      if (instruction->opcode == "load" && instruction->operands.size() == 1 &&
          instruction->operands[0].name == symbol) {
        replacements[instruction->resultValue.name] = values.back();
        instruction = instructions.erase(instruction);
        continue;
      }
      if (instruction->opcode == "store" && instruction->operands.size() == 2 &&
          instruction->operands[1].name == symbol) {
        values.push_back(resolveValue(instruction->operands[0], replacements));
        instruction = instructions.erase(instruction);
        continue;
      }
      ++instruction;
    }

    CfgValue outgoing = values.back();
    for (std::size_t successor : function.blocks[blockId]->successors) {
      auto successorPhi = insertedPhis.find(successor);
      if (successorPhi == insertedPhis.end()) continue;
      auto& phis = function.blocks[successor]->phis;
      auto target = std::find_if(phis.begin(), phis.end(), [&](const CfgPhi& candidate) {
        return candidate.result.name == successorPhi->second.name;
      });
      target->incoming.push_back({outgoing, blockId});
    }
    if (storeCount != 0 &&
        function.blocks[blockId]->terminator.kind == CfgTerminatorKind::Return) {
      CfgInstruction flush;
      flush.loc = function.blocks[blockId]->terminator.loc;
      flush.opcode = "store";
      flush.operands = {outgoing, {"ptr", symbol}};
      instructions.push_back(std::move(flush));
    }
    for (std::size_t child : children[blockId]) rename(child);
    values.resize(oldSize);
  };
  rename(0);
  rewriteFunction(function, replacements);
  (void)loadCount;
  return true;
}

bool functionReferencesGlobal(const CfgFunction& function, const std::string& symbol) {
  auto instructionReferences = [&](const CfgInstruction& instruction) {
    return std::any_of(instruction.operands.begin(), instruction.operands.end(),
                       [&](const CfgValue& operand) { return operand.name == symbol; });
  };
  if (std::any_of(function.entryPrologue.begin(), function.entryPrologue.end(),
                  instructionReferences)) {
    return true;
  }
  for (const auto& block : function.blocks) {
    if (std::any_of(block->instructions.begin(), block->instructions.end(),
                    instructionReferences)) {
      return true;
    }
  }
  return false;
}

bool runGlobalScalarLocalization(CfgModule& module) {
  bool changed = false;
  const GlobalAccessSummary accesses = computeGlobalAccessSummary(module);
  std::unordered_set<std::string> parallelWorkers;
  for (const CfgParallelRegion& region : module.parallelRegions) {
    parallelWorkers.insert(region.worker);
  }
  for (const CfgGlobal& global : module.globals) {
    if (global.isConst || global.type.isArray() || global.type.isVoid()) continue;
    const std::string symbol = "@" + global.name;
    std::vector<CfgFunction*> users;
    bool usedByParallelWorker = false;
    for (CfgFunction& function : module.functions) {
      if (!functionReferencesGlobal(function, symbol)) continue;
      users.push_back(&function);
      usedByParallelWorker |= parallelWorkers.find(function.name) != parallelWorkers.end();
    }
    std::string type = global.type.scalar == ScalarKind::Float ? "float" : "i32";
    for (CfgFunction* function : users) {
      if (usedByParallelWorker && users.size() > 1) {
        if (parallelWorkers.find(function->name) == parallelWorkers.end()) continue;
        std::size_t loadCount = 0;
        std::size_t storeCount = 0;
        std::unordered_set<std::size_t> definitionBlocks;
        if (!directScalarGlobalUsesOnly(*function, symbol, type, loadCount, storeCount,
                                        definitionBlocks) ||
            storeCount != 0) {
          continue;
        }
      }
      changed |= promoteDirectGlobal(*function, symbol, type,
                                     callsMayAccessGlobal(*function, symbol, accesses));
    }
  }
  return changed;
}

bool propagateConstantScalarGlobals(CfgModule& module) {
  std::unordered_map<std::string, CfgValue> constants;
  for (const CfgGlobal& global : module.globals) {
    if (!global.isConst || global.type.isArray() || global.type.isVoid() ||
        global.type.scalar != ScalarKind::Int || global.elementCount != 1) {
      continue;
    }
    const std::uint32_t bits = global.zeroInitialized ? 0U : global.initializer.front();
    constants["@" + global.name] =
        intValue("i32", static_cast<std::int32_t>(bits));
  }
  if (constants.empty()) return false;

  bool changed = false;
  for (CfgFunction& function : module.functions) {
    std::unordered_map<std::string, CfgValue> replacements;
    auto foldLoads = [&](std::vector<CfgInstruction>& instructions) {
      instructions.erase(
          std::remove_if(instructions.begin(), instructions.end(),
                         [&](const CfgInstruction& instruction) {
                           if (instruction.opcode != "load" ||
                               instruction.resultValue.type != "i32" ||
                               instruction.operands.size() != 1) {
                             return false;
                           }
                           auto found = constants.find(instruction.operands[0].name);
                           if (found == constants.end()) return false;
                           replacements[instruction.resultValue.name] = found->second;
                           changed = true;
                           return true;
                         }),
          instructions.end());
    };
    foldLoads(function.entryPrologue);
    for (auto& block : function.blocks) foldLoads(block->instructions);
    if (!replacements.empty()) rewriteFunction(function, replacements);
  }
  return changed;
}


}  // namespace mc::cfg_opt_detail
