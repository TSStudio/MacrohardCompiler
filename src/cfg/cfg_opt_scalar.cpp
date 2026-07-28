#include "cfg_optimization_internal.h"

namespace mc::cfg_opt_detail {
bool reassociateConstantAdds(CfgFunction& function) {
  std::unordered_map<std::string, std::size_t> uses;
  for (const auto& block : function.blocks) {
    for (const CfgPhi& phi : block->phis) {
      for (const CfgPhiIncoming& incoming : phi.incoming) countValue(incoming.value, uses);
    }
    for (const CfgInstruction& instruction : block->instructions) {
      for (const CfgValue& operand : instruction.operands) countValue(operand, uses);
    }
    countValue(block->terminator.condition, uses);
    countValue(block->terminator.returnValue, uses);
  }

  bool changed = false;
  for (auto& block : function.blocks) {
    std::unordered_map<std::string, CfgInstruction*> definitions;
    for (CfgInstruction& instruction : block->instructions) {
      if (instruction.opcode == "add" && instruction.resultValue.type == "i32" &&
          instruction.operands.size() == 2) {
        int constantIndex = isConstant(instruction.operands[1]) ? 1
                            : isConstant(instruction.operands[0]) ? 0
                                                                  : -1;
        if (constantIndex >= 0) {
          const CfgValue& chained = instruction.operands[1 - constantIndex];
          auto found = definitions.find(chained.name);
          if (found != definitions.end() && uses[chained.name] == 1) {
            CfgInstruction& producer = *found->second;
            if (producer.opcode == "add" && producer.resultValue.type == "i32" &&
                producer.operands.size() == 2) {
              int producerConstantIndex =
                  isConstant(producer.operands[1]) ? 1
                  : isConstant(producer.operands[0]) ? 0
                                                     : -1;
              if (producerConstantIndex < 0) continue;
              const std::uint32_t lhs = static_cast<std::uint32_t>(
                  intConstant(producer.operands[producerConstantIndex]));
              const std::uint32_t rhs = static_cast<std::uint32_t>(
                  intConstant(instruction.operands[constantIndex]));
              instruction.operands = {
                  producer.operands[1 - producerConstantIndex],
                  {"i32", std::to_string(static_cast<std::int32_t>(lhs + rhs))}};
              changed = true;
            }
          }
        }
      }
      if (instruction.resultValue.valid()) {
        definitions[instruction.resultValue.name] = &instruction;
      }
    }
  }
  return changed;
}

bool runAlgebraicSimplify(CfgFunction& function) {
  std::unordered_map<std::string, CfgValue> replacements;
  bool changed = reassociateConstantAdds(function);
  for (auto& block : function.blocks) {
    for (CfgInstruction& instruction : block->instructions) {
      if (instruction.opcode != "select" || instruction.resultValue.type != "i32" ||
          instruction.operands.size() != 3 || instruction.operands[0].type != "i1" ||
          !isConstant(instruction.operands[1]) ||
          !isConstant(instruction.operands[2]) ||
          intConstant(instruction.operands[1]) != 1 ||
          intConstant(instruction.operands[2]) != 0) {
        continue;
      }
      instruction.opcode = "zext";
      instruction.operands = {instruction.operands[0]};
      changed = true;
    }
  }
  std::unordered_map<std::string, CfgValue> booleanSources;
  for (const auto& block : function.blocks) {
    for (const CfgInstruction& instruction : block->instructions) {
      if (instruction.opcode == "zext" && instruction.resultValue.type == "i32" &&
          instruction.operands.size() == 1 && instruction.operands[0].type == "i1") {
        booleanSources[instruction.resultValue.name] = instruction.operands[0];
      }
    }
  }
  std::unordered_map<std::string, std::pair<CfgValue, CfgValue>> booleanAndSelects;
  for (const auto& block : function.blocks) {
    for (const CfgInstruction& instruction : block->instructions) {
      if (instruction.opcode != "select" || instruction.resultValue.type != "i32" ||
          instruction.operands.size() != 3 || instruction.operands[0].type != "i1" ||
          !isConstant(instruction.operands[2]) ||
          intConstant(instruction.operands[2]) != 0) {
        continue;
      }
      auto source = booleanSources.find(instruction.operands[1].name);
      if (source != booleanSources.end()) {
        booleanAndSelects[instruction.resultValue.name] =
            {instruction.operands[0], source->second};
      }
    }
  }
  for (auto& block : function.blocks) {
    auto& instructions = block->instructions;
    instructions.erase(
        std::remove_if(instructions.begin(), instructions.end(),
                       [&](CfgInstruction& instruction) {
                         if (instruction.opcode != "icmp" || instruction.symbol != "ne" ||
                             instruction.resultValue.type != "i1" ||
                             instruction.operands.size() != 2) {
                           return false;
                         }
                         const CfgValue* converted = nullptr;
                         if (isConstant(instruction.operands[1]) &&
                             intConstant(instruction.operands[1]) == 0) {
                           auto found = booleanSources.find(instruction.operands[0].name);
                           if (found != booleanSources.end()) converted = &found->second;
                         } else if (isConstant(instruction.operands[0]) &&
                                    intConstant(instruction.operands[0]) == 0) {
                           auto found = booleanSources.find(instruction.operands[1].name);
                           if (found != booleanSources.end()) converted = &found->second;
                         }
                         if (!converted) {
                           const CfgValue& selected =
                               isConstant(instruction.operands[1])
                                   ? instruction.operands[0]
                                   : instruction.operands[1];
                           auto conjunction = booleanAndSelects.find(selected.name);
                           if (conjunction == booleanAndSelects.end()) return false;
                           instruction.opcode = "and";
                           instruction.symbol.clear();
                           instruction.operands = {conjunction->second.first,
                                                   conjunction->second.second};
                           changed = true;
                           return false;
                         }
                         replacements[instruction.resultValue.name] = *converted;
                         changed = true;
                         return true;
                       }),
        instructions.end());
  }
  for (auto& block : function.blocks) {
    auto& instructions = block->instructions;
    instructions.erase(std::remove_if(instructions.begin(), instructions.end(),
                                      [&](const CfgInstruction& instruction) {
      if (!instruction.resultValue.valid() || instruction.operands.size() != 2 ||
          instruction.resultValue.type != "i32") return false;
      const CfgValue& lhs = instruction.operands[0];
      const CfgValue& rhs = instruction.operands[1];
      auto isInt = [](const CfgValue& value, std::int32_t expected) {
        return isConstant(value) && value.type != "float" && value.type != "double" &&
               intConstant(value) == expected;
      };
      CfgValue replacement;
      if ((instruction.opcode == "add" || instruction.opcode == "sub") && isInt(rhs, 0))
        replacement = lhs;
      else if (instruction.opcode == "add" && isInt(lhs, 0))
        replacement = rhs;
      else if ((instruction.opcode == "mul" || instruction.opcode == "sdiv") && isInt(rhs, 1))
        replacement = lhs;
      else if (instruction.opcode == "mul" && isInt(lhs, 1))
        replacement = rhs;
      else if (instruction.opcode == "mul" && (isInt(lhs, 0) || isInt(rhs, 0)))
        replacement = {"i32", "0"};
      else if (instruction.opcode == "shl" && isInt(rhs, 0))
        replacement = lhs;
      if (!replacement.valid()) return false;
      replacements[instruction.resultValue.name] = replacement;
      changed = true;
      return true;
    }), instructions.end());
  }
  if (changed) rewriteFunction(function, replacements);
  return changed;
}

bool runStrengthReduction(CfgFunction& function) {
  bool changed = false;
  for (auto& block : function.blocks) {
    for (CfgInstruction& instruction : block->instructions) {
      if (instruction.opcode == "sub" && instruction.resultValue.type == "i32" &&
          instruction.operands.size() == 2 && isConstant(instruction.operands[0]) &&
          intConstant(instruction.operands[0]) == std::numeric_limits<std::int32_t>::max() &&
          !isConstant(instruction.operands[1])) {
        // In two's-complement i32 arithmetic, INT_MAX - x flips the low 31 bits of x.
        instruction.opcode = "xor";
        std::swap(instruction.operands[0], instruction.operands[1]);
        changed = true;
        continue;
      }
      if (instruction.opcode != "mul" || instruction.resultValue.type != "i32" ||
          instruction.operands.size() != 2) continue;
      int constantIndex = isConstant(instruction.operands[1]) ? 1
                          : isConstant(instruction.operands[0]) ? 0
                                                                : -1;
      if (constantIndex < 0) continue;
      std::uint32_t multiplier =
          static_cast<std::uint32_t>(intConstant(instruction.operands[constantIndex]));
      if (multiplier == 0 || (multiplier & (multiplier - 1)) != 0) continue;
      int shift = 0;
      while (multiplier > 1) {
        multiplier >>= 1;
        ++shift;
      }
      CfgValue value = instruction.operands[1 - constantIndex];
      instruction.opcode = "shl";
      instruction.operands = {value, {"i32", std::to_string(shift)}};
      changed = true;
    }
  }
  return changed;
}

void countValue(const CfgValue& value, std::unordered_map<std::string, std::size_t>& uses);

bool runRemainderTestSimplify(CfgFunction& function) {
  std::unordered_map<std::string, std::size_t> uses;
  std::unordered_map<std::string, std::size_t> zeroTests;
  for (const auto& block : function.blocks) {
    for (const CfgPhi& phi : block->phis) {
      for (const CfgPhiIncoming& incoming : phi.incoming) countValue(incoming.value, uses);
    }
    for (const CfgInstruction& instruction : block->instructions) {
      for (const CfgValue& operand : instruction.operands) countValue(operand, uses);
      if (instruction.opcode != "icmp" ||
          (instruction.symbol != "eq" && instruction.symbol != "ne") ||
          instruction.operands.size() != 2) {
        continue;
      }
      if (isNamedValue(instruction.operands[0]) && isConstant(instruction.operands[1]) &&
          intConstant(instruction.operands[1]) == 0) {
        ++zeroTests[instruction.operands[0].name];
      }
      if (isNamedValue(instruction.operands[1]) && isConstant(instruction.operands[0]) &&
          intConstant(instruction.operands[0]) == 0) {
        ++zeroTests[instruction.operands[1].name];
      }
    }
    countValue(block->terminator.condition, uses);
    countValue(block->terminator.returnValue, uses);
  }

  bool changed = false;
  for (auto& block : function.blocks) {
    for (CfgInstruction& instruction : block->instructions) {
      if (instruction.opcode != "srem" || instruction.operands.size() != 2 ||
          !isConstant(instruction.operands[1])) {
        continue;
      }
      std::int32_t divisor = intConstant(instruction.operands[1]);
      if (divisor <= 0 || (divisor & (divisor - 1)) != 0 ||
          uses[instruction.resultValue.name] == 0 ||
          uses[instruction.resultValue.name] != zeroTests[instruction.resultValue.name]) {
        continue;
      }
      instruction.opcode = "and";
      instruction.operands[1].name = std::to_string(divisor - 1);
      changed = true;
    }
  }
  return changed;
}

std::string expressionKey(const CfgInstruction& instruction) {
  if (!isPure(instruction) || instruction.opcode == "load" || instruction.opcode == "alloca")
    return {};
  std::vector<std::string> operands;
  for (const CfgValue& value : instruction.operands) operands.push_back(value.type + ":" + value.name);
  if (instruction.opcode == "add" || instruction.opcode == "mul" || instruction.opcode == "fadd" ||
      instruction.opcode == "fmul" || instruction.opcode == "xor") {
    std::sort(operands.begin(), operands.end());
  }
  std::ostringstream key;
  key << instruction.opcode << '|' << instruction.resultValue.type << '|' << instruction.symbol
      << '|' << instruction.objectType.str() << '|' << instruction.flag;
  for (const std::string& operand : operands) key << '|' << operand;
  return key.str();
}

bool runLocalCse(CfgFunction& function) {
  bool changed = false;
  std::unordered_map<std::string, CfgValue> replacements;
  for (auto& block : function.blocks) {
    std::unordered_map<std::string, CfgValue> available;
    auto& instructions = block->instructions;
    instructions.erase(std::remove_if(instructions.begin(), instructions.end(),
                                      [&](const CfgInstruction& instruction) {
      if (!instruction.resultValue.valid()) return false;
      std::string key = expressionKey(instruction);
      if (key.empty()) return false;
      auto found = available.find(key);
      if (found == available.end()) {
        available[key] = instruction.resultValue;
        return false;
      }
      replacements[instruction.resultValue.name] = found->second;
      changed = true;
      return true;
    }), instructions.end());
  }
  if (changed) rewriteFunction(function, replacements);
  return changed;
}


}  // namespace mc::cfg_opt_detail
