#include "cfg_optimization_internal.h"

namespace mc::cfg_opt_detail {

namespace {

bool isSccpConstant(const CfgValue& value) {
    return isConstant(value) ||
           (cfg_detail::parseLlvmFixedVectorType(value.type).has_value() &&
            value.name == "zeroinitializer");
}

bool isZeroConstant(const CfgValue& value) {
    if (!isSccpConstant(value)) return false;
    if (cfg_detail::parseLlvmFixedVectorType(value.type)) {
        return value.name == "zeroinitializer";
    }
    if (value.type == "float" || value.type == "double") {
        return floatConstant(value) == 0.0;
    }
    return intConstant(value) == 0;
}

CfgValue zeroValue(const std::string& type) {
    if (cfg_detail::parseLlvmFixedVectorType(type)) {
        return {type, "zeroinitializer"};
    }
    if (type == "float" || type == "double") return floatValue(type, 0.0);
    return intValue(type, 0);
}

}  // namespace

std::optional<CfgValue> foldInstruction(const CfgInstruction& instruction,
                                        const std::vector<CfgValue>& operands) {
    if (!instruction.resultValue.valid()) return std::nullopt;
    if (instruction.opcode == "call") return std::nullopt;
    for (const CfgValue& operand : operands) {
        if (!isSccpConstant(operand)) return std::nullopt;
    }
    if (instruction.opcode == "zext") return intValue("i32", intConstant(operands[0]));
    if (instruction.opcode == "sext") {
        return CfgValue{"i64", std::to_string(static_cast<std::int64_t>(
                                   static_cast<std::int32_t>(intConstant(operands[0]))))};
    }
    if (instruction.opcode == "trunc") {
        return intValue("i32", static_cast<std::int32_t>(intConstant(operands[0])));
    }
    if (instruction.opcode == "sitofp" && instruction.resultValue.type == "float") {
        return floatValue("float", intConstant(operands[0]));
    }
    if (instruction.opcode == "fptosi" && instruction.resultValue.type == "i32") {
        double value = floatConstant(operands[0]);
        if (!std::isfinite(value) || value < std::numeric_limits<std::int32_t>::min() ||
            value > std::numeric_limits<std::int32_t>::max()) {
            return std::nullopt;
        }
        return intValue("i32", static_cast<std::int32_t>(value));
    }
    if (instruction.opcode == "fpext" && instruction.resultValue.type == "double") {
        return floatValue("double", floatConstant(operands[0]));
    }
    if (instruction.opcode == "fneg" && instruction.resultValue.type == "float") {
        return floatValue("float", -floatConstant(operands[0]));
    }
    if (instruction.opcode == "select" && operands.size() == 3) {
        return constantTruth(operands[0]) ? operands[1] : operands[2];
    }
    if (instruction.opcode == "extractelement" && operands.size() == 1 &&
        isZeroConstant(operands[0])) {
        return zeroValue(instruction.resultValue.type);
    }

    const std::optional<cfg_detail::LlvmFixedVectorType> vectorType =
        cfg_detail::parseLlvmFixedVectorType(instruction.resultValue.type);
    if (vectorType) {
        if ((instruction.opcode == "sitofp" || instruction.opcode == "fptosi") &&
            operands.size() == 1 && isZeroConstant(operands[0])) {
            return zeroValue(instruction.resultValue.type);
        }
        if (instruction.opcode == "insertelement" && operands.size() == 2 &&
            isZeroConstant(operands[0]) && isZeroConstant(operands[1])) {
            return zeroValue(instruction.resultValue.type);
        }
        const bool bothZero = operands.size() == 2 && isZeroConstant(operands[0]) &&
                              isZeroConstant(operands[1]);
        if (bothZero &&
            (instruction.opcode == "add" || instruction.opcode == "sub" ||
             instruction.opcode == "mul" || instruction.opcode == "and" ||
             instruction.opcode == "or" || instruction.opcode == "xor")) {
            return zeroValue(instruction.resultValue.type);
        }
        return std::nullopt;
    }
    if (instruction.opcode == "fixed_vector_dot_i32" &&
        operands.size() == 2 && isZeroConstant(operands[0]) &&
        isZeroConstant(operands[1])) {
        return zeroValue(instruction.resultValue.type);
    }

    if (instruction.opcode == "icmp") {
        std::int64_t lhs = intConstant(operands[0]);
        std::int64_t rhs = intConstant(operands[1]);
        if (operands[0].type != "i64") {
            lhs = static_cast<std::int32_t>(lhs);
            rhs = static_cast<std::int32_t>(rhs);
        }
        bool result = instruction.symbol == "eq"    ? lhs == rhs
                      : instruction.symbol == "ne"  ? lhs != rhs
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

enum class LatticeKind { Unknown,
                         Constant,
                         Overdefined };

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
    if (isSccpConstant(value)) return {LatticeKind::Constant, value};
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

}  // namespace mc::cfg_opt_detail
