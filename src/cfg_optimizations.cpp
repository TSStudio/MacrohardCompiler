#include "cfg_optimizations.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <functional>
#include <iomanip>
#include <iterator>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace mc {

namespace {

using Dominators = std::vector<std::vector<std::uint64_t>>;

Dominators computeDominators(const CfgFunction& function);
bool dominates(const Dominators& dom, std::size_t dominator, std::size_t block);

bool isNamedValue(const CfgValue& value) {
  return !value.name.empty() && value.name.front() == '%';
}

bool isConstant(const CfgValue& value) {
  return value.valid() && !value.name.empty() && value.name.front() != '%' &&
         value.name.front() != '@' && value.name != "undef";
}

std::int64_t intConstant(const CfgValue& value) {
  return std::stoll(value.name, nullptr, 10);
}

double doubleFromBits(std::uint64_t bits) {
  double value = 0.0;
  std::memcpy(&value, &bits, sizeof(value));
  return value;
}

double floatConstant(const CfgValue& value) {
  std::uint64_t bits = std::stoull(value.name.substr(2), nullptr, 16);
  return doubleFromBits(bits);
}

std::string floatText(double value) {
  float rounded = static_cast<float>(value);
  double widened = static_cast<double>(rounded);
  std::uint64_t bits = 0;
  std::memcpy(&bits, &widened, sizeof(bits));
  std::ostringstream out;
  out << "0x" << std::uppercase << std::hex << std::setw(16) << std::setfill('0') << bits;
  return out.str();
}

std::string doubleText(double value) {
  std::uint64_t bits = 0;
  std::memcpy(&bits, &value, sizeof(bits));
  std::ostringstream out;
  out << "0x" << std::uppercase << std::hex << std::setw(16) << std::setfill('0') << bits;
  return out.str();
}

CfgValue intValue(const std::string& type, std::int64_t value) {
  return {type, std::to_string(value)};
}

std::int64_t signed64Bits(std::uint64_t bits) {
  return bits <= static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())
             ? static_cast<std::int64_t>(bits)
             : -1 - static_cast<std::int64_t>(~bits);
}

CfgValue floatValue(const std::string& type, double value) {
  return {type, type == "double" ? doubleText(value) : floatText(value)};
}

bool constantTruth(const CfgValue& value) {
  return value.type == "float" || value.type == "double" ? floatConstant(value) != 0.0
                                                          : intConstant(value) != 0;
}

bool isPure(const CfgInstruction& instruction) {
  return (instruction.opcode != "call" || instruction.pureCall) &&
         instruction.opcode != "store" &&
         instruction.opcode != "memset" &&
         instruction.opcode != "parallel_for" &&
         instruction.opcode != "vector_muladd_i32" &&
         instruction.opcode != "vector_dot_row_i32" &&
         instruction.opcode != "vector_fill2_i32" &&
         instruction.opcode != "vector_iota_fill_i32" &&
         instruction.opcode != "vector_axpy_i32" &&
         instruction.opcode != "vector_axpy_f32" &&
         instruction.opcode != "vector_affine_i32" &&
         instruction.opcode != "vector_conditional_dot_i32" &&
         instruction.opcode != "vector_conditional_dot_row_i32" &&
         instruction.opcode != "vector_divadd_f32";
}

bool isHoistable(const CfgInstruction& instruction) {
  return isPure(instruction) && instruction.opcode != "call" && instruction.opcode != "load" &&
         instruction.opcode != "alloca" &&
         instruction.opcode != "sdiv" && instruction.opcode != "srem";
}

bool instructionClobbersMemory(const CfgInstruction& instruction);

std::int64_t cfgTypeSize(const Type& type) {
  std::int64_t size = 4;
  for (std::int64_t dimension : type.dims) size *= dimension;
  return size;
}

CfgValue resolveValue(CfgValue value, const std::unordered_map<std::string, CfgValue>& replacements) {
  std::unordered_set<std::string> visited;
  while (isNamedValue(value)) {
    auto found = replacements.find(value.name);
    if (found == replacements.end() || !visited.insert(value.name).second) break;
    value = found->second;
  }
  return value;
}

void rewriteFunction(CfgFunction& function,
                     const std::unordered_map<std::string, CfgValue>& replacements) {
  auto rewrite = [&](CfgValue& value) { value = resolveValue(value, replacements); };
  for (auto& block : function.blocks) {
    for (CfgPhi& phi : block->phis) {
      for (CfgPhiIncoming& incoming : phi.incoming) rewrite(incoming.value);
    }
    for (CfgInstruction& instruction : block->instructions) {
      for (CfgValue& operand : instruction.operands) rewrite(operand);
    }
    rewrite(block->terminator.condition);
    rewrite(block->terminator.returnValue);
  }
}

bool eliminateTrivialPhis(CfgFunction& function) {
  bool changed = false;
  for (;;) {
    std::unordered_map<std::string, CfgValue> replacements;
    for (auto& block : function.blocks) {
      auto& phis = block->phis;
      for (auto phi = phis.begin(); phi != phis.end();) {
        std::optional<CfgValue> unique;
        bool different = false;
        for (const CfgPhiIncoming& incoming : phi->incoming) {
          CfgValue value = resolveValue(incoming.value, replacements);
          if (value.name == phi->result.name) continue;
          if (!unique) {
            unique = value;
          } else if (unique->type != value.type || unique->name != value.name) {
            different = true;
            break;
          }
        }
        if (!different && unique) {
          replacements[phi->result.name] = *unique;
          phi = phis.erase(phi);
          changed = true;
        } else {
          ++phi;
        }
      }
    }
    if (replacements.empty()) break;
    rewriteFunction(function, replacements);
  }
  return changed;
}

std::optional<CfgValue> foldInstruction(const CfgInstruction& instruction,
                                        const std::vector<CfgValue>& operands) {
  if (!instruction.resultValue.valid()) return std::nullopt;
  if (instruction.opcode == "call") return std::nullopt;
  for (const CfgValue& operand : operands) {
    if (!isConstant(operand)) return std::nullopt;
  }
  if (instruction.opcode == "zext") return intValue("i32", intConstant(operands[0]));
  if (instruction.opcode == "sext") {
    return CfgValue{"i64", std::to_string(static_cast<std::int64_t>(
                               static_cast<std::int32_t>(intConstant(operands[0]))))};
  }
  if (instruction.opcode == "trunc") {
    return intValue("i32", static_cast<std::int32_t>(intConstant(operands[0])));
  }
  if (instruction.opcode == "sitofp") return floatValue("float", intConstant(operands[0]));
  if (instruction.opcode == "fptosi") {
    double value = floatConstant(operands[0]);
    if (!std::isfinite(value) || value < std::numeric_limits<std::int32_t>::min() ||
        value > std::numeric_limits<std::int32_t>::max()) {
      return std::nullopt;
    }
    return intValue("i32", static_cast<std::int32_t>(value));
  }
  if (instruction.opcode == "fpext") return floatValue("double", floatConstant(operands[0]));
  if (instruction.opcode == "fneg") return floatValue("float", -floatConstant(operands[0]));
  if (instruction.opcode == "select" && operands.size() == 3) {
    return constantTruth(operands[0]) ? operands[1] : operands[2];
  }

  if (instruction.opcode == "icmp") {
    std::int64_t lhs = intConstant(operands[0]);
    std::int64_t rhs = intConstant(operands[1]);
    if (operands[0].type != "i64") {
      lhs = static_cast<std::int32_t>(lhs);
      rhs = static_cast<std::int32_t>(rhs);
    }
    bool result = instruction.symbol == "eq"   ? lhs == rhs
                  : instruction.symbol == "ne" ? lhs != rhs
                  : instruction.symbol == "slt" ? lhs < rhs
                  : instruction.symbol == "sgt" ? lhs > rhs
                  : instruction.symbol == "sle" ? lhs <= rhs
                                                   : lhs >= rhs;
    return intValue("i1", result ? 1 : 0);
  }
  if (instruction.opcode == "fcmp") {
    double lhs = floatConstant(operands[0]);
    double rhs = floatConstant(operands[1]);
    bool unordered = std::isnan(lhs) || std::isnan(rhs);
    bool result = instruction.symbol == "oeq"   ? !unordered && lhs == rhs
                  : instruction.symbol == "une" ? unordered || lhs != rhs
                  : instruction.symbol == "olt" ? !unordered && lhs < rhs
                  : instruction.symbol == "ogt" ? !unordered && lhs > rhs
                  : instruction.symbol == "ole" ? !unordered && lhs <= rhs
                                                   : !unordered && lhs >= rhs;
    return intValue("i1", result ? 1 : 0);
  }

  bool floating = instruction.resultValue.type == "float";
  if (floating) {
    double lhs = floatConstant(operands[0]);
    double rhs = operands.size() > 1 ? floatConstant(operands[1]) : 0.0;
    if (instruction.opcode == "fadd") return floatValue("float", lhs + rhs);
    if (instruction.opcode == "fsub") return floatValue("float", lhs - rhs);
    if (instruction.opcode == "fmul") return floatValue("float", lhs * rhs);
    if (instruction.opcode == "fdiv") return floatValue("float", lhs / rhs);
    return std::nullopt;
  }

  if (instruction.resultValue.type == "i64") {
    const std::uint64_t lhs = static_cast<std::uint64_t>(intConstant(operands[0]));
    const std::uint64_t rhs =
        operands.size() > 1 ? static_cast<std::uint64_t>(intConstant(operands[1])) : 0;
    if (instruction.opcode == "add") return intValue("i64", signed64Bits(lhs + rhs));
    if (instruction.opcode == "sub") return intValue("i64", signed64Bits(lhs - rhs));
    if (instruction.opcode == "mul") return intValue("i64", signed64Bits(lhs * rhs));
    if (instruction.opcode == "xor") return intValue("i64", signed64Bits(lhs ^ rhs));
    if (instruction.opcode == "shl") {
      return intValue("i64", signed64Bits(lhs << (rhs & 63U)));
    }
    if (instruction.opcode == "sdiv" || instruction.opcode == "srem") {
      const std::int64_t signedLhs = signed64Bits(lhs);
      const std::int64_t signedRhs = signed64Bits(rhs);
      if (signedRhs == 0 ||
          (signedLhs == std::numeric_limits<std::int64_t>::min() && signedRhs == -1)) {
        return std::nullopt;
      }
      return intValue("i64", instruction.opcode == "sdiv" ? signedLhs / signedRhs
                                                            : signedLhs % signedRhs);
    }
    return std::nullopt;
  }

  std::uint32_t lhs = static_cast<std::uint32_t>(intConstant(operands[0]));
  std::uint32_t rhs = operands.size() > 1 ? static_cast<std::uint32_t>(intConstant(operands[1])) : 0;
  if (instruction.opcode == "add") return intValue(instruction.resultValue.type, lhs + rhs);
  if (instruction.opcode == "sub") return intValue(instruction.resultValue.type, lhs - rhs);
  if (instruction.opcode == "mul") return intValue(instruction.resultValue.type, lhs * rhs);
  if (instruction.opcode == "xor") return intValue(instruction.resultValue.type, lhs ^ rhs);
  if (instruction.opcode == "shl") return intValue(instruction.resultValue.type, lhs << (rhs & 31));
  if (instruction.opcode == "ashr") {
    return intValue(instruction.resultValue.type,
                    static_cast<std::int32_t>(lhs) >> (rhs & 31));
  }
  if (instruction.opcode == "sdiv" || instruction.opcode == "srem") {
    std::int32_t signedLhs = static_cast<std::int32_t>(lhs);
    std::int32_t signedRhs = static_cast<std::int32_t>(rhs);
    if (signedRhs == 0 || (signedLhs == std::numeric_limits<std::int32_t>::min() &&
                           signedRhs == -1)) {
      return std::nullopt;
    }
    return intValue(instruction.resultValue.type,
                    instruction.opcode == "sdiv" ? signedLhs / signedRhs
                                                  : signedLhs % signedRhs);
  }
  return std::nullopt;
}

enum class LatticeKind { Unknown, Constant, Overdefined };

struct LatticeValue {
  LatticeKind kind = LatticeKind::Unknown;
  CfgValue constant;
};

bool mergeLattice(LatticeValue& destination, const LatticeValue& source) {
  if (source.kind == LatticeKind::Unknown || destination.kind == LatticeKind::Overdefined) return false;
  if (destination.kind == LatticeKind::Unknown) {
    destination = source;
    return true;
  }
  if (source.kind == LatticeKind::Overdefined || destination.constant.type != source.constant.type ||
      destination.constant.name != source.constant.name) {
    destination.kind = LatticeKind::Overdefined;
    destination.constant = {};
    return true;
  }
  return false;
}

LatticeValue latticeFor(const CfgValue& value,
                        const std::unordered_map<std::string, LatticeValue>& values) {
  if (isConstant(value)) return {LatticeKind::Constant, value};
  if (!isNamedValue(value)) return {LatticeKind::Overdefined, {}};
  auto found = values.find(value.name);
  return found == values.end() ? LatticeValue{} : found->second;
}

bool rebuildEdges(CfgFunction& function) {
  bool changed = false;
  for (auto& block : function.blocks) {
    block->predecessors.clear();
    std::vector<std::size_t> successors;
    const CfgTerminator& term = block->terminator;
    if (term.kind == CfgTerminatorKind::Branch) successors.push_back(term.target);
    if (term.kind == CfgTerminatorKind::CondBranch) {
      successors.push_back(term.trueTarget);
      if (term.falseTarget != term.trueTarget) successors.push_back(term.falseTarget);
    }
    changed |= successors != block->successors;
    block->successors = std::move(successors);
  }
  for (const auto& block : function.blocks) {
    for (std::size_t successor : block->successors) {
      function.blocks.at(successor)->predecessors.push_back(block->id);
    }
  }
  for (auto& block : function.blocks) {
    std::unordered_set<std::size_t> predecessors(block->predecessors.begin(),
                                                 block->predecessors.end());
    for (CfgPhi& phi : block->phis) {
      phi.incoming.erase(std::remove_if(phi.incoming.begin(), phi.incoming.end(),
                                        [&](const CfgPhiIncoming& incoming) {
                                          return predecessors.find(incoming.predecessor) ==
                                                 predecessors.end();
                                        }),
                         phi.incoming.end());
    }
  }
  return changed;
}

bool runSccp(CfgFunction& function) {
  std::unordered_map<std::string, LatticeValue> values;
  for (const CfgParameter& parameter : function.params) {
    values[parameter.value.name].kind = LatticeKind::Overdefined;
  }
  for (const CfgInstruction& instruction : function.entryPrologue) {
    if (instruction.resultValue.valid()) values[instruction.resultValue.name].kind = LatticeKind::Overdefined;
  }
  std::vector<bool> executable(function.blocks.size(), false);
  executable[0] = true;

  bool progress = true;
  while (progress) {
    progress = false;
    for (const auto& block : function.blocks) {
      if (!executable[block->id]) continue;
      for (const CfgPhi& phi : block->phis) {
        LatticeValue merged;
        for (const CfgPhiIncoming& incoming : phi.incoming) {
          if (executable[incoming.predecessor]) {
            mergeLattice(merged, latticeFor(incoming.value, values));
          }
        }
        progress |= mergeLattice(values[phi.result.name], merged);
      }
      for (const CfgInstruction& instruction : block->instructions) {
        if (!instruction.resultValue.valid()) continue;
        LatticeValue result;
        std::vector<CfgValue> constants;
        bool unknown = false;
        bool overdefined = false;
        for (const CfgValue& operand : instruction.operands) {
          LatticeValue value = latticeFor(operand, values);
          unknown |= value.kind == LatticeKind::Unknown;
          overdefined |= value.kind == LatticeKind::Overdefined;
          if (value.kind == LatticeKind::Constant) constants.push_back(value.constant);
        }
        if (!isPure(instruction) || instruction.opcode == "load" ||
            instruction.opcode == "getelementptr" || instruction.opcode == "alloca") {
          result.kind = LatticeKind::Overdefined;
        } else if (overdefined) {
          result.kind = LatticeKind::Overdefined;
        } else if (!unknown && constants.size() == instruction.operands.size()) {
          std::optional<CfgValue> folded = foldInstruction(instruction, constants);
          if (folded) {
            result.kind = LatticeKind::Constant;
            result.constant = *folded;
          } else {
            result.kind = LatticeKind::Overdefined;
          }
        }
        progress |= mergeLattice(values[instruction.resultValue.name], result);
      }

      const CfgTerminator& term = block->terminator;
      if (term.kind == CfgTerminatorKind::Branch) {
        if (!executable[term.target]) executable[term.target] = progress = true;
      } else if (term.kind == CfgTerminatorKind::CondBranch) {
        LatticeValue condition = latticeFor(term.condition, values);
        if (condition.kind == LatticeKind::Constant) {
          std::size_t target = constantTruth(condition.constant) ? term.trueTarget : term.falseTarget;
          if (!executable[target]) executable[target] = progress = true;
        } else if (condition.kind == LatticeKind::Overdefined) {
          if (!executable[term.trueTarget]) executable[term.trueTarget] = progress = true;
          if (!executable[term.falseTarget]) executable[term.falseTarget] = progress = true;
        }
      }
    }
  }

  bool changed = false;
  std::unordered_map<std::string, CfgValue> replacements;
  for (const auto& item : values) {
    if (item.second.kind == LatticeKind::Constant) replacements[item.first] = item.second.constant;
  }
  rewriteFunction(function, replacements);

  for (auto& block : function.blocks) {
    if (!executable[block->id]) {
      changed |= !block->instructions.empty() || !block->phis.empty() ||
                 block->terminator.kind != CfgTerminatorKind::Unreachable;
      block->instructions.clear();
      block->phis.clear();
      block->terminator = {};
      block->terminator.kind = CfgTerminatorKind::Unreachable;
      continue;
    }
    block->phis.erase(std::remove_if(block->phis.begin(), block->phis.end(), [&](const CfgPhi& phi) {
                         return replacements.find(phi.result.name) != replacements.end();
                       }),
                       block->phis.end());
    block->instructions.erase(
        std::remove_if(block->instructions.begin(), block->instructions.end(),
                       [&](CfgInstruction& instruction) {
                         return instruction.resultValue.valid() && isPure(instruction) &&
                                replacements.find(instruction.resultValue.name) != replacements.end();
                       }),
        block->instructions.end());
    if (block->terminator.kind == CfgTerminatorKind::CondBranch &&
        isConstant(block->terminator.condition)) {
      std::size_t target = constantTruth(block->terminator.condition)
                               ? block->terminator.trueTarget
                               : block->terminator.falseTarget;
      block->terminator.kind = CfgTerminatorKind::Branch;
      block->terminator.target = target;
      block->terminator.condition = {};
      changed = true;
    }
  }
  changed |= !replacements.empty();
  changed |= rebuildEdges(function);
  return changed;
}

bool runAlgebraicSimplify(CfgFunction& function) {
  std::unordered_map<std::string, CfgValue> replacements;
  bool changed = false;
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

bool sameValue(const CfgValue& lhs, const CfgValue& rhs) {
  return lhs.type == rhs.type && lhs.name == rhs.name;
}

using PointerRoots = std::unordered_map<std::string, std::string>;

PointerRoots computePointerRoots(const CfgFunction& function) {
  PointerRoots roots;
  for (const CfgParameter& parameter : function.params) {
    if (parameter.value.type == "ptr") roots[parameter.value.name] = "external";
  }
  for (const CfgInstruction& instruction : function.entryPrologue) {
    if (instruction.opcode == "alloca" && instruction.resultValue.type == "ptr") {
      roots[instruction.resultValue.name] = "stack:" + instruction.resultValue.name;
    }
  }

  bool changed = true;
  while (changed) {
    changed = false;
    auto rootFor = [&](const CfgValue& value) -> std::string {
      if (value.type != "ptr") return {};
      if (!value.name.empty() && value.name.front() == '@') return "global:" + value.name;
      auto found = roots.find(value.name);
      return found == roots.end() ? std::string{} : found->second;
    };
    for (const auto& block : function.blocks) {
      for (const CfgPhi& phi : block->phis) {
        if (phi.result.type != "ptr" || roots.find(phi.result.name) != roots.end()) continue;
        std::string common;
        bool known = !phi.incoming.empty();
        for (const CfgPhiIncoming& incoming : phi.incoming) {
          std::string root = rootFor(incoming.value);
          if (root.empty() || (!common.empty() && root != common)) {
            known = false;
            break;
          }
          common = std::move(root);
        }
        if (known && !common.empty()) {
          roots[phi.result.name] = std::move(common);
          changed = true;
        }
      }
      for (const CfgInstruction& instruction : block->instructions) {
        if (instruction.opcode != "getelementptr" || instruction.resultValue.type != "ptr" ||
            instruction.operands.empty() ||
            roots.find(instruction.resultValue.name) != roots.end()) {
          continue;
        }
        std::string root = rootFor(instruction.operands.front());
        if (!root.empty()) {
          roots[instruction.resultValue.name] = std::move(root);
          changed = true;
        }
      }
    }
  }
  return roots;
}

std::string pointerRoot(const CfgValue& pointer, const PointerRoots& roots) {
  if (!pointer.name.empty() && pointer.name.front() == '@') return "global:" + pointer.name;
  auto found = roots.find(pointer.name);
  return found == roots.end() ? std::string{} : found->second;
}

bool pointersMayAlias(const CfgValue& lhs, const CfgValue& rhs, const PointerRoots& roots) {
  if (lhs.name == rhs.name) return true;
  std::string lhsRoot = pointerRoot(lhs, roots);
  std::string rhsRoot = pointerRoot(rhs, roots);
  if (lhsRoot.empty() || rhsRoot.empty()) return true;
  if (lhsRoot == rhsRoot) return true;
  bool lhsStack = lhsRoot.rfind("stack:", 0) == 0;
  bool rhsStack = rhsRoot.rfind("stack:", 0) == 0;
  if (lhsStack || rhsStack) return false;
  bool lhsGlobal = lhsRoot.rfind("global:", 0) == 0;
  bool rhsGlobal = rhsRoot.rfind("global:", 0) == 0;
  return !(lhsGlobal && rhsGlobal);
}

struct AffineI32 {
  std::uint32_t constant = 0;
  std::map<std::string, std::uint32_t> terms;
};

AffineI32 affineAtom(const std::string& name) {
  AffineI32 result;
  result.terms[name] = 1;
  return result;
}

void addAffineTerm(AffineI32& expression, const std::string& name,
                   std::uint32_t coefficient) {
  coefficient += expression.terms[name];
  if (coefficient == 0)
    expression.terms.erase(name);
  else
    expression.terms[name] = coefficient;
}

AffineI32 addAffine(AffineI32 lhs, const AffineI32& rhs, std::uint32_t scale = 1) {
  lhs.constant += rhs.constant * scale;
  for (const auto& [name, coefficient] : rhs.terms) {
    addAffineTerm(lhs, name, coefficient * scale);
  }
  return lhs;
}

AffineI32 scaleAffine(AffineI32 expression, std::uint32_t scale) {
  expression.constant *= scale;
  for (auto& [name, coefficient] : expression.terms) coefficient *= scale;
  for (auto term = expression.terms.begin(); term != expression.terms.end();) {
    if (term->second == 0)
      term = expression.terms.erase(term);
    else
      ++term;
  }
  return expression;
}

std::string affineKey(const AffineI32& expression) {
  std::ostringstream out;
  out << expression.constant;
  for (const auto& [name, coefficient] : expression.terms) {
    out << ';' << name.size() << ':' << name << ':' << coefficient;
  }
  return out.str();
}

struct PointerExpression {
  std::string root;
  AffineI32 byteOffset;
};

std::string pointerExpressionKey(const PointerExpression& expression) {
  return std::to_string(expression.root.size()) + ":" + expression.root + "|" +
         affineKey(expression.byteOffset);
}

std::optional<std::uint32_t> gepStride(const CfgInstruction& instruction) {
  std::int64_t stride = cfgTypeSize(instruction.objectType);
  if (!instruction.flag) {
    if (instruction.objectType.dims.empty() || instruction.objectType.dims.front() <= 0) {
      return std::nullopt;
    }
    stride /= instruction.objectType.dims.front();
  }
  if (stride < 0 || static_cast<std::uint64_t>(stride) >
                        std::numeric_limits<std::uint32_t>::max()) {
    return std::nullopt;
  }
  return static_cast<std::uint32_t>(stride);
}

bool runLocalMemoryForwarding(CfgFunction& function) {
  bool changed = false;
  PointerRoots roots = computePointerRoots(function);
  std::unordered_map<std::string, CfgValue> replacements;
  for (auto& block : function.blocks) {
    std::unordered_map<std::string, std::pair<CfgValue, CfgValue>> available;
    std::unordered_map<std::string, AffineI32> affineValues;
    std::unordered_map<std::string, PointerExpression> pointerExpressions;
    auto affineValue = [&](const CfgValue& value) {
      if (isConstant(value)) {
        AffineI32 result;
        result.constant = static_cast<std::uint32_t>(intConstant(value));
        return result;
      }
      auto found = affineValues.find(value.name);
      return found == affineValues.end() ? affineAtom(value.name) : found->second;
    };
    auto pointerExpression = [&](const CfgValue& pointer) {
      auto found = pointerExpressions.find(pointer.name);
      if (found != pointerExpressions.end()) return found->second;
      return PointerExpression{pointer.name, {}};
    };
    auto pointerKey = [&](const CfgValue& pointer) {
      return pointerExpressionKey(pointerExpression(pointer));
    };
    auto& instructions = block->instructions;
    for (auto instruction = instructions.begin(); instruction != instructions.end();) {
      for (CfgValue& operand : instruction->operands) {
        auto replacement = replacements.find(operand.name);
        if (replacement != replacements.end()) operand = replacement->second;
      }
      if (instruction->resultValue.type == "i32" && instruction->operands.size() == 2) {
        if (instruction->opcode == "add") {
          affineValues[instruction->resultValue.name] =
              addAffine(affineValue(instruction->operands[0]),
                        affineValue(instruction->operands[1]));
        } else if (instruction->opcode == "sub") {
          affineValues[instruction->resultValue.name] =
              addAffine(affineValue(instruction->operands[0]),
                        affineValue(instruction->operands[1]),
                        std::numeric_limits<std::uint32_t>::max());
        } else if (instruction->opcode == "mul") {
          if (isConstant(instruction->operands[0])) {
            affineValues[instruction->resultValue.name] =
                scaleAffine(affineValue(instruction->operands[1]),
                            static_cast<std::uint32_t>(intConstant(instruction->operands[0])));
          } else if (isConstant(instruction->operands[1])) {
            affineValues[instruction->resultValue.name] =
                scaleAffine(affineValue(instruction->operands[0]),
                            static_cast<std::uint32_t>(intConstant(instruction->operands[1])));
          }
        }
      }
      if (instruction->opcode == "getelementptr" && instruction->resultValue.type == "ptr" &&
          instruction->operands.size() == 2) {
        std::optional<std::uint32_t> stride = gepStride(*instruction);
        if (stride) {
          PointerExpression expression = pointerExpression(instruction->operands[0]);
          expression.byteOffset = addAffine(
              std::move(expression.byteOffset), affineValue(instruction->operands[1]), *stride);
          pointerExpressions[instruction->resultValue.name] = std::move(expression);
        }
      }
      if (instruction->opcode == "load" && instruction->operands.size() == 1) {
        const std::string pointer = pointerKey(instruction->operands[0]);
        auto found = available.find(pointer);
        if (found != available.end() &&
            found->second.second.type == instruction->resultValue.type) {
          replacements[instruction->resultValue.name] = found->second.second;
          instruction = instructions.erase(instruction);
          changed = true;
          continue;
        }
        available[pointer] = {instruction->operands[0], instruction->resultValue};
      } else if (instruction->opcode == "store" && instruction->operands.size() == 2) {
        const CfgValue stored = instruction->operands[0];
        const CfgValue pointer = instruction->operands[1];
        const std::string key = pointerKey(pointer);
        auto found = available.find(key);
        if (found != available.end() && sameValue(found->second.second, stored)) {
          instruction = instructions.erase(instruction);
          changed = true;
          continue;
        }
        for (auto value = available.begin(); value != available.end();) {
          if (pointersMayAlias(value->second.first, pointer, roots))
            value = available.erase(value);
          else
            ++value;
        }
        available[key] = {pointer, stored};
      } else if ((instruction->opcode == "call" && !instruction->pureCall) ||
                 instructionClobbersMemory(*instruction)) {
        available.clear();
      }
      ++instruction;
    }
  }
  if (changed) rewriteFunction(function, replacements);
  return changed;
}

bool instructionClobbersMemory(const CfgInstruction& instruction) {
  return instruction.opcode == "store" || instruction.opcode == "memset" ||
         instruction.opcode == "parallel_for" ||
         (instruction.opcode == "call" && !instruction.pureCall) ||
         instruction.opcode == "vector_muladd_i32" ||
         instruction.opcode == "vector_dot_row_i32" ||
         instruction.opcode == "vector_fill2_i32" ||
         instruction.opcode == "vector_iota_fill_i32" ||
         instruction.opcode == "vector_axpy_i32" ||
         instruction.opcode == "vector_axpy_f32" ||
         instruction.opcode == "vector_affine_i32" ||
         instruction.opcode == "vector_conditional_dot_i32" ||
         instruction.opcode == "vector_conditional_dot_row_i32" ||
         instruction.opcode == "vector_divadd_f32";
}

bool runSinglePredecessorCse(CfgFunction& function) {
  bool changed = false;
  const Dominators dominators = computeDominators(function);
  std::unordered_map<std::string, CfgValue> replacements;
  for (auto& block : function.blocks) {
    if (block->predecessors.size() != 1) continue;
    const std::size_t predecessorId = block->predecessors.front();
    if (predecessorId >= function.blocks.size() || predecessorId == block->id) continue;
    if (block->terminator.kind == CfgTerminatorKind::Branch &&
        block->terminator.target < function.blocks.size() &&
        dominates(dominators, block->terminator.target, block->id)) {
      continue;
    }

    std::unordered_map<std::string, CfgValue> expressions;
    std::unordered_map<std::string, CfgValue> loads;
    for (const CfgInstruction& source : function.blocks[predecessorId]->instructions) {
      CfgInstruction instruction = source;
      for (CfgValue& operand : instruction.operands) {
        operand = resolveValue(operand, replacements);
      }
      if (instructionClobbersMemory(instruction)) loads.clear();
      if (instruction.opcode == "load" && instruction.operands.size() == 1 &&
          instruction.resultValue.valid()) {
        loads[instruction.operands[0].name] = instruction.resultValue;
      }
      std::string key = expressionKey(instruction);
      if (!key.empty() && instruction.resultValue.valid()) {
        expressions[key] = instruction.resultValue;
      }
    }

    auto& instructions = block->instructions;
    for (auto instruction = instructions.begin(); instruction != instructions.end();) {
      for (CfgValue& operand : instruction->operands) {
        operand = resolveValue(operand, replacements);
      }
      if (instruction->opcode == "load" && instruction->operands.size() == 1) {
        auto found = loads.find(instruction->operands[0].name);
        if (found != loads.end() &&
            found->second.type == instruction->resultValue.type) {
          replacements[instruction->resultValue.name] = found->second;
          instruction = instructions.erase(instruction);
          changed = true;
          continue;
        }
      }

      std::string key = expressionKey(*instruction);
      if (!key.empty() && instruction->resultValue.valid()) {
        auto found = expressions.find(key);
        if (found != expressions.end()) {
          replacements[instruction->resultValue.name] = found->second;
          instruction = instructions.erase(instruction);
          changed = true;
          continue;
        }
        expressions[key] = instruction->resultValue;
      }
      if (instructionClobbersMemory(*instruction)) loads.clear();
      if (instruction->opcode == "load" && instruction->operands.size() == 1 &&
          instruction->resultValue.valid()) {
        loads[instruction->operands[0].name] = instruction->resultValue;
      }
      ++instruction;
    }
  }
  if (changed) rewriteFunction(function, replacements);
  return changed;
}

bool safeForSmallIfConversion(const CfgInstruction& instruction) {
  if (!instruction.resultValue.valid() || !isPure(instruction)) return false;
  static const std::unordered_set<std::string> safe = {
      "add", "sub", "mul", "and", "or", "xor", "shl", "ashr", "zext", "sext", "trunc",
      "sitofp", "fptosi", "fpext", "fneg", "fadd", "fsub", "fmul", "icmp", "fcmp",
      "getelementptr"};
  return safe.find(instruction.opcode) != safe.end();
}

bool runSmallDiamondIfConversion(CfgFunction& function) {
  bool anyChanged = false;
  for (;;) {
    bool changed = false;
    for (auto& headPointer : function.blocks) {
      CfgBlock& head = *headPointer;
      if (head.terminator.kind != CfgTerminatorKind::CondBranch) continue;
      const std::size_t trueId = head.terminator.trueTarget;
      const std::size_t falseId = head.terminator.falseTarget;
      if (trueId >= function.blocks.size() || falseId >= function.blocks.size() ||
          trueId == falseId) {
        continue;
      }

      std::size_t armId = trueId;
      std::size_t mergeId = falseId;
      bool armOnTrue = true;
      if (function.blocks[trueId]->terminator.kind != CfgTerminatorKind::Branch ||
          function.blocks[trueId]->terminator.target != falseId) {
        armId = falseId;
        mergeId = trueId;
        armOnTrue = false;
        if (function.blocks[falseId]->terminator.kind != CfgTerminatorKind::Branch ||
            function.blocks[falseId]->terminator.target != trueId) {
          continue;
        }
      }

      CfgBlock& arm = *function.blocks[armId];
      CfgBlock& merge = *function.blocks[mergeId];
      if (arm.predecessors.size() != 1 || arm.predecessors.front() != head.id ||
          merge.predecessors.size() != 2 || arm.phis.size() != 0 ||
          arm.instructions.size() > 4) {
        continue;
      }
      if (!std::all_of(arm.instructions.begin(), arm.instructions.end(),
                       safeForSmallIfConversion)) {
        continue;
      }

      struct IncomingPair {
        CfgPhi phi;
        CfgValue direct;
        CfgValue arm;
      };
      std::vector<IncomingPair> pairs;
      bool valid = !merge.phis.empty();
      for (const CfgPhi& phi : merge.phis) {
        std::optional<CfgValue> directValue;
        std::optional<CfgValue> armValue;
        for (const CfgPhiIncoming& incoming : phi.incoming) {
          if (incoming.predecessor == head.id)
            directValue = incoming.value;
          else if (incoming.predecessor == armId)
            armValue = incoming.value;
          else
            valid = false;
        }
        if (!directValue || !armValue) valid = false;
        if (directValue && armValue) {
          pairs.push_back({phi, *directValue, *armValue});
        }
      }
      if (!valid) continue;

      const CfgValue condition = head.terminator.condition;
      for (CfgInstruction& instruction : arm.instructions) {
        head.instructions.push_back(std::move(instruction));
      }
      arm.instructions.clear();
      for (const IncomingPair& pair : pairs) {
        CfgInstruction select;
        select.loc = pair.phi.loc;
        select.opcode = "select";
        select.result = pair.phi.result.name;
        select.resultValue = pair.phi.result;
        select.operands = armOnTrue
                              ? std::vector<CfgValue>{condition, pair.arm, pair.direct}
                              : std::vector<CfgValue>{condition, pair.direct, pair.arm};
        head.instructions.push_back(std::move(select));
      }
      merge.phis.clear();
      head.terminator.kind = CfgTerminatorKind::Branch;
      head.terminator.target = mergeId;
      head.terminator.condition = {};
      arm.terminator = {};
      arm.terminator.kind = CfgTerminatorKind::Unreachable;
      rebuildEdges(function);
      changed = anyChanged = true;
      break;
    }
    if (!changed) break;
  }
  return anyChanged;
}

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

void runEarlyScalarCleanup(CfgFunction& function) {
  for (int round = 0; round < 3; ++round) {
    bool changed = false;
    changed |= eliminateTrivialPhis(function);
    changed |= runSccp(function);
    changed |= runAlgebraicSimplify(function);
    changed |= runStrengthReduction(function);
    changed |= runRemainderTestSimplify(function);
    changed |= runLocalCse(function);
    changed |= runLocalMemoryForwarding(function);
    changed |= runSinglePredecessorCse(function);
    changed |= runSmallDiamondIfConversion(function);
    changed |= runDce(function);
    if (!changed) break;
  }
  rebuildEdges(function);
}

}  // namespace

void CfgOptimizationPipeline::run(CfgModule& module) {
  if (optLevel_ <= 0) return;
  propagateConstantScalarGlobals(module);
  runHotLeafInlining(module);
  runHotConstantArgumentInlining(module);
  for (CfgFunction& function : module.functions) runEarlyScalarCleanup(function);
  runHotConstantArgumentInlining(module);
  std::unordered_set<std::string> constantGlobals;
  for (const CfgGlobal& global : module.globals) {
    if (global.isConst) constantGlobals.insert("@" + global.name);
  }
  std::unordered_map<std::string, bool> pureFunctions;
  for (const CfgFunction& function : module.functions) pureFunctions[function.name] = true;
  bool purityChanged = true;
  while (purityChanged) {
    purityChanged = false;
    for (const CfgFunction& function : module.functions) {
      if (!pureFunctions[function.name]) continue;
      bool pure = true;
      for (const auto& block : function.blocks) {
        for (const CfgInstruction& instruction : block->instructions) {
          if (instructionClobbersMemory(instruction)) {
            pure = false;
            break;
          }
          if (instruction.opcode == "load" &&
              (instruction.operands.empty() ||
               constantGlobals.find(instruction.operands[0].name) == constantGlobals.end())) {
            pure = false;
            break;
          }
          if (instruction.opcode == "call") {
            auto callee = pureFunctions.find(instruction.symbol);
            if (callee == pureFunctions.end() || !callee->second) {
              pure = false;
              break;
            }
          }
        }
        if (!pure) break;
      }
      if (!pure) {
        pureFunctions[function.name] = false;
        purityChanged = true;
      }
    }
  }
  for (CfgFunction& function : module.functions) {
    for (auto& block : function.blocks) {
      for (CfgInstruction& instruction : block->instructions) {
        if (instruction.opcode == "call") {
          auto callee = pureFunctions.find(instruction.symbol);
          instruction.pureCall = callee != pureFunctions.end() && callee->second;
        }
      }
    }
  }
  runGlobalScalarLocalization(module);
  for (CfgFunction& function : module.functions) {
    for (int round = 0; round < 4; ++round) {
      bool changed = false;
      changed |= eliminateTrivialPhis(function);
      changed |= runSccp(function);
      changed |= runAlgebraicSimplify(function);
      changed |= runStrengthReduction(function);
      changed |= runRemainderTestSimplify(function);
      changed |= runLocalCse(function);
      changed |= runLocalMemoryForwarding(function);
      changed |= runSinglePredecessorCse(function);
      changed |= runSmallDiamondIfConversion(function);
      changed |= analyzeLoopsAndLicm(function);
      changed |= runPointerInductionStrengthReduction(function);
      changed |= runInductionStrengthReduction(function);
      changed |= runDce(function);
      if (!changed) break;
    }
    // Cortex-A53's pipelined SDIV is cheaper for the measured loop bodies than the
    // reciprocal sequence plus exact correction. Keep the transform available for
    // targets with a different division cost model, but do not enable it in A53 O1.
    rebuildEdges(function);
  }
}

}  // namespace mc
