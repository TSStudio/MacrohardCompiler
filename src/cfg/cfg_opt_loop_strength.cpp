#include "cfg_optimization_internal.h"

namespace mc::cfg_opt_detail {
bool runInductionStrengthReduction(CfgFunction& function) {
  bool changed = false;
  std::unordered_map<std::string, CfgValue> replacements;
  for (CfgLoopInfo& loop : function.loops) {
    if (!loop.hasPreheader || loop.inductionValue.empty()) continue;

    std::size_t insidePredecessors = 0;
    for (std::size_t predecessor : function.blocks[loop.header]->predecessors) {
      if (std::find(loop.blocks.begin(), loop.blocks.end(), predecessor) != loop.blocks.end()) {
        ++insidePredecessors;
      }
    }
    if (insidePredecessors != 1) continue;

    for (std::size_t blockId : loop.blocks) {
      auto& instructions = function.blocks[blockId]->instructions;
      for (auto instruction = instructions.begin(); instruction != instructions.end();) {
        if (instruction->opcode != "mul" || instruction->resultValue.type != "i32" ||
            instruction->operands.size() != 2) {
          ++instruction;
          continue;
        }
        int constantIndex = -1;
        if (instruction->operands[0].name == loop.inductionValue &&
            isConstant(instruction->operands[1])) {
          constantIndex = 1;
        } else if (instruction->operands[1].name == loop.inductionValue &&
                   isConstant(instruction->operands[0])) {
          constantIndex = 0;
        }
        if (constantIndex < 0) {
          ++instruction;
          continue;
        }
        std::int32_t multiplier = intConstant(instruction->operands[constantIndex]);
        if (multiplier == 0 || multiplier == 1 || multiplier == -1) {
          ++instruction;
          continue;
        }

        CfgValue initial;
        if (isConstant(loop.initialValue)) {
          initial = intValue("i32", wrappingProduct(intConstant(loop.initialValue), multiplier));
        } else if (isNamedValue(loop.initialValue)) {
          initial = {"i32", freshValueName(function, "sr.init")};
          CfgInstruction init;
          init.loc = instruction->loc;
          init.opcode = "mul";
          init.result = initial.name;
          init.resultValue = initial;
          init.operands = {loop.initialValue, {"i32", std::to_string(multiplier)}};
          function.blocks[loop.preheader]->instructions.push_back(std::move(init));
        } else {
          ++instruction;
          continue;
        }

        SourceLocation location = instruction->loc;
        std::string replacedValue = instruction->resultValue.name;
        CfgValue derived{"i32", freshValueName(function, "sr")};
        CfgValue updateValue{"i32", freshValueName(function, "sr.next")};
        CfgPhi phi;
        phi.loc = location;
        phi.result = derived;
        phi.incoming.push_back({initial, loop.preheader});
        phi.incoming.push_back({updateValue, loop.latch});
        function.blocks[loop.header]->phis.push_back(std::move(phi));

        CfgInstruction update;
        update.loc = location;
        update.opcode = "add";
        update.result = updateValue.name;
        update.resultValue = updateValue;
        update.operands = {
            derived, {"i32", std::to_string(wrappingProduct(loop.step, multiplier))}};
        replacements[replacedValue] = derived;
        loop.derivedInductions.push_back(derived.name);
        instruction = instructions.erase(instruction);
        bool updateInvalidatesIterator = blockId == loop.latch;
        function.blocks[loop.latch]->instructions.push_back(std::move(update));
        if (updateInvalidatesIterator) instruction = instructions.begin();
        changed = true;
      }
    }
  }
  if (changed) rewriteFunction(function, replacements);
  return changed;
}

[[maybe_unused]] bool runInvariantSignedDivisionStrengthReduction(CfgFunction& function) {
  std::unordered_map<std::string, std::size_t> definitionBlock;
  for (const auto& block : function.blocks) {
    for (const CfgPhi& phi : block->phis) definitionBlock[phi.result.name] = block->id;
    for (const CfgInstruction& instruction : block->instructions) {
      if (instruction.resultValue.valid()) definitionBlock[instruction.resultValue.name] = block->id;
    }
  }
  bool changed = false;
  for (CfgLoopInfo& loop : function.loops) {
    if (!loop.hasPreheader) continue;
    std::unordered_set<std::size_t> loopBlocks(loop.blocks.begin(), loop.blocks.end());
    std::unordered_map<std::string, std::pair<CfgValue, CfgValue>> prepared;
    for (std::size_t blockId : loop.blocks) {
      for (CfgInstruction& instruction : function.blocks[blockId]->instructions) {
        if (instruction.opcode != "sdiv" || instruction.operands.size() != 2 ||
            instruction.resultValue.type != "i32" || isConstant(instruction.operands[1])) {
          continue;
        }
        const CfgValue divisor = instruction.operands[1];
        auto definition = definitionBlock.find(divisor.name);
        if (definition != definitionBlock.end() &&
            loopBlocks.find(definition->second) != loopBlocks.end()) {
          continue;
        }
        auto found = prepared.find(divisor.name);
        if (found == prepared.end()) {
          CfgValue absolute{"i64", freshValueName(function, "div.abs")};
          CfgInstruction prepareAbsolute;
          prepareAbsolute.loc = instruction.loc;
          prepareAbsolute.opcode = "prepare_sdiv_abs";
          prepareAbsolute.result = absolute.name;
          prepareAbsolute.resultValue = absolute;
          prepareAbsolute.operands = {divisor};
          CfgValue reciprocal{"i64", freshValueName(function, "div.recip")};
          CfgInstruction prepareReciprocal;
          prepareReciprocal.loc = instruction.loc;
          prepareReciprocal.opcode = "prepare_sdiv_reciprocal";
          prepareReciprocal.result = reciprocal.name;
          prepareReciprocal.resultValue = reciprocal;
          prepareReciprocal.operands = {absolute};
          function.blocks[loop.preheader]->instructions.push_back(std::move(prepareAbsolute));
          function.blocks[loop.preheader]->instructions.push_back(std::move(prepareReciprocal));
          found = prepared.emplace(divisor.name, std::make_pair(absolute, reciprocal)).first;
        }
        instruction.opcode = "fast_sdiv_invariant";
        instruction.operands.push_back(found->second.first);
        instruction.operands.push_back(found->second.second);
        changed = true;
      }
    }
  }
  return changed;
}

bool runPointerInductionStrengthReduction(CfgFunction& function) {
  bool changed = false;
  std::unordered_map<std::string, CfgValue> replacements;
  std::unordered_map<std::string, std::size_t> definitionBlocks;
  for (const auto& block : function.blocks) {
    for (const CfgPhi& phi : block->phis) definitionBlocks[phi.result.name] = block->id;
    for (const CfgInstruction& instruction : block->instructions) {
      if (instruction.resultValue.valid()) {
        definitionBlocks[instruction.resultValue.name] = block->id;
      }
    }
  }
  std::unordered_map<std::string, CfgInstruction> definitions;
  std::unordered_map<std::string, std::unordered_set<std::size_t>> useBlocks;
  for (const auto& block : function.blocks) {
    for (const CfgPhi& phi : block->phis) {
      for (const CfgPhiIncoming& incoming : phi.incoming) {
        if (isNamedValue(incoming.value)) useBlocks[incoming.value.name].insert(block->id);
      }
    }
    for (const CfgInstruction& instruction : block->instructions) {
      if (instruction.resultValue.valid()) {
        definitions[instruction.resultValue.name] = instruction;
      }
      for (const CfgValue& operand : instruction.operands) {
        if (isNamedValue(operand)) useBlocks[operand.name].insert(block->id);
      }
    }
    if (isNamedValue(block->terminator.condition)) {
      useBlocks[block->terminator.condition.name].insert(block->id);
    }
    if (isNamedValue(block->terminator.returnValue)) {
      useBlocks[block->terminator.returnValue.name].insert(block->id);
    }
  }

  for (CfgLoopInfo& loop : function.loops) {
    if (!loop.hasPreheader || loop.inductionValue.empty() || loop.step == 0 ||
        !loop.initialValue.valid()) {
      continue;
    }
    std::unordered_set<std::size_t> loopBlocks(loop.blocks.begin(), loop.blocks.end());
    struct Candidate {
      CfgValue base;
      SourceLocation loc;
      std::int64_t elementStep = 0;
      std::int32_t indexOffset = 0;
      Type objectType;
      bool flag = false;
      std::vector<std::pair<std::size_t, std::string>> occurrences;
    };
    std::vector<Candidate> candidates;
    for (std::size_t blockId : loop.blocks) {
      for (const CfgInstruction& instruction : function.blocks[blockId]->instructions) {
        if (instruction.opcode != "getelementptr" || instruction.operands.size() != 2 ||
            !instruction.resultValue.valid() ||
            instruction.resultValue.name.rfind("%ptriv", 0) == 0) {
          continue;
        }
        std::int32_t indexOffset = 0;
        const CfgValue& index = instruction.operands[1];
        if (index.name != loop.inductionValue) {
          auto definition = definitions.find(index.name);
          if (definition == definitions.end() ||
              (definition->second.opcode != "add" &&
               definition->second.opcode != "sub") ||
              definition->second.operands.size() != 2) {
            continue;
          }
          const CfgInstruction& affine = definition->second;
          if (affine.operands[0].name == loop.inductionValue &&
              isConstant(affine.operands[1])) {
            indexOffset = intConstant(affine.operands[1]);
            if (affine.opcode == "sub") indexOffset = -indexOffset;
          } else if (affine.opcode == "add" &&
                     affine.operands[1].name == loop.inductionValue &&
                     isConstant(affine.operands[0])) {
            indexOffset = intConstant(affine.operands[0]);
          } else {
            continue;
          }
        }
        CfgValue base = resolveValue(instruction.operands[0], replacements);
        auto baseDefinition = definitionBlocks.find(base.name);
        if (baseDefinition != definitionBlocks.end() &&
            loopBlocks.find(baseDefinition->second) != loopBlocks.end()) {
          continue;
        }
        std::int64_t stride = 4;
        if (instruction.flag) {
          stride = cfgTypeSize(instruction.objectType);
        } else if (!instruction.objectType.dims.empty()) {
          for (std::size_t i = 1; i < instruction.objectType.dims.size(); ++i) {
            stride *= instruction.objectType.dims[i];
          }
        }
        std::int64_t byteStep = stride * loop.step;
        if (byteStep % 4 != 0) continue;
        const std::int64_t elementStep = byteStep / 4;
        const bool startsAtZero = isConstant(loop.initialValue) &&
                                  intConstant(loop.initialValue) == 0;
        if (std::abs(elementStep) == 1 &&
            (!startsAtZero || indexOffset != 0)) {
          continue;
        }
        if (!startsAtZero || indexOffset != 0) {
          const auto uses = useBlocks.find(instruction.resultValue.name);
          if (uses == useBlocks.end() || uses->second.size() != 1 ||
              *uses->second.begin() != blockId) {
            continue;
          }
        }
        auto existing = candidates.end();
        if (!startsAtZero || indexOffset != 0) {
          existing = std::find_if(candidates.begin(), candidates.end(),
                                  [&](const Candidate& candidate) {
            return sameValue(candidate.base, base) &&
                   candidate.elementStep == elementStep &&
                   candidate.indexOffset == indexOffset &&
                   candidate.objectType.str() == instruction.objectType.str() &&
                   candidate.flag == instruction.flag;
          });
        }
        if (existing == candidates.end()) {
          Candidate candidate;
          candidate.base = base;
          candidate.loc = instruction.loc;
          candidate.elementStep = elementStep;
          candidate.indexOffset = indexOffset;
          candidate.objectType = instruction.objectType;
          candidate.flag = instruction.flag;
          candidate.occurrences.push_back({blockId, instruction.resultValue.name});
          candidates.push_back(std::move(candidate));
        } else {
          existing->occurrences.push_back({blockId, instruction.resultValue.name});
        }
      }
    }

    for (const Candidate& candidate : candidates) {
      bool removed = false;
      for (const auto& occurrence : candidate.occurrences) {
        const std::size_t blockId = occurrence.first;
        const std::string& result = occurrence.second;
        auto& instructions = function.blocks[blockId]->instructions;
        auto original = std::find_if(instructions.begin(), instructions.end(),
                                     [&](const CfgInstruction& instruction) {
          return instruction.resultValue.name == result;
        });
        if (original != instructions.end()) {
          instructions.erase(original);
          removed = true;
        }
      }
      if (!removed) continue;

      CfgValue initialIndex = loop.initialValue;
      if (candidate.indexOffset != 0) {
        if (isConstant(initialIndex)) {
          initialIndex = intValue(
              "i32", static_cast<std::int32_t>(
                         static_cast<std::uint32_t>(intConstant(initialIndex)) +
                         static_cast<std::uint32_t>(candidate.indexOffset)));
        } else {
          CfgValue adjusted{"i32", freshValueName(function, "ptriv.index")};
          CfgInstruction add;
          add.loc = candidate.loc;
          add.opcode = "add";
          add.result = adjusted.name;
          add.resultValue = adjusted;
          add.operands = {initialIndex,
                          {"i32", std::to_string(candidate.indexOffset)}};
          function.blocks[loop.preheader]->instructions.push_back(std::move(add));
          initialIndex = adjusted;
        }
      }

      CfgValue initialPointer = candidate.base;
      if (!isConstant(initialIndex) || intConstant(initialIndex) != 0) {
        initialPointer = {"ptr", freshValueName(function, "ptriv.init")};
        CfgInstruction init;
        init.loc = candidate.loc;
        init.opcode = "getelementptr";
        init.result = initialPointer.name;
        init.resultValue = initialPointer;
        init.operands = {candidate.base, initialIndex};
        init.objectType = candidate.objectType;
        init.flag = candidate.flag;
        function.blocks[loop.preheader]->instructions.push_back(std::move(init));
      }

      CfgValue pointer{"ptr", freshValueName(function, "ptriv")};
      CfgValue updated{"ptr", freshValueName(function, "ptriv.next")};
      CfgPhi phi;
      phi.loc = candidate.loc;
      phi.result = pointer;
      phi.incoming = {{initialPointer, loop.preheader}, {updated, loop.latch}};
      function.blocks[loop.header]->phis.push_back(std::move(phi));

      CfgInstruction update;
      update.loc = candidate.loc;
      update.opcode = "getelementptr";
      update.result = updated.name;
      update.resultValue = updated;
      update.operands = {pointer, {"i32", std::to_string(candidate.elementStep)}};
      update.objectType = Type::intType();
      update.flag = true;
      update.llvmText = updated.name + " = getelementptr inbounds i32, ptr " +
                        pointer.name + ", i32 " + std::to_string(candidate.elementStep);
      function.blocks[loop.latch]->instructions.push_back(std::move(update));

      for (const auto& occurrence : candidate.occurrences) {
        replacements[occurrence.second] = pointer;
      }
      loop.derivedInductions.push_back(pointer.name);
      changed = true;
    }
  }
  if (changed) rewriteFunction(function, replacements);
  return changed;
}


}  // namespace mc::cfg_opt_detail
