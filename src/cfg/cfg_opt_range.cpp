#include "cfg_optimization_internal.h"

#include "integer_range.h"

namespace mc::cfg_opt_detail {
namespace {

using RangeMap = std::unordered_map<std::string, IntegerRange>;

bool integerType(const std::string& type) {
    return type == "i1" || type == "i32" || type == "i64";
}

unsigned typeBits(const std::string& type) {
    if (type == "i1") return 1;
    if (type == "i64") return 64;
    return 32;
}

bool sameRange(const IntegerRange& lhs, const IntegerRange& rhs) {
    return lhs.kind == rhs.kind && lhs.bits == rhs.bits &&
           (!lhs.isBounded() ||
            (lhs.lower == rhs.lower && lhs.upper == rhs.upper));
}

IntegerRange valueRange(const CfgValue& value, const RangeMap& ranges) {
    if (!integerType(value.type)) return IntegerRange::empty();
    if (isConstant(value)) {
        return IntegerRange::constant(typeBits(value.type), intConstant(value));
    }
    if (!isNamedValue(value)) return IntegerRange::top(typeBits(value.type));
    const auto found = ranges.find(value.name);
    return found == ranges.end() ? IntegerRange::empty(typeBits(value.type))
                                 : found->second;
}

IntegerRange castRange(const CfgInstruction& instruction,
                       const IntegerRange& source) {
    const unsigned bits = typeBits(instruction.resultValue.type);
    if (source.isEmpty()) return IntegerRange::empty(bits);
    if (instruction.opcode == "sext") {
        if (source.isTop()) {
            return IntegerRange::bounded(bits, integerTypeMinimum(source.bits),
                                         integerTypeMaximum(source.bits));
        }
        return IntegerRange::bounded(bits, source.lower, source.upper);
    }
    if (instruction.opcode == "zext") {
        if (source.isBounded() && source.lower >= 0) {
            return IntegerRange::bounded(bits, source.lower, source.upper);
        }
        if (source.bits < 64) {
            const std::uint64_t maximum =
                source.bits == 1 ? 1U : (std::uint64_t{1} << source.bits) - 1;
            return IntegerRange::bounded(bits, 0,
                                         static_cast<std::int64_t>(maximum));
        }
    }
    if (instruction.opcode == "trunc" && source.isBounded() &&
        source.lower >= integerTypeMinimum(bits) &&
        source.upper <= integerTypeMaximum(bits)) {
        return IntegerRange::bounded(bits, source.lower, source.upper);
    }
    return IntegerRange::top(bits);
}

IntegerRange instructionRange(const CfgInstruction& instruction,
                              const RangeMap& ranges) {
    if (!instruction.resultValue.valid() ||
        !integerType(instruction.resultValue.type)) {
        return IntegerRange::empty();
    }
    const unsigned bits = typeBits(instruction.resultValue.type);
    if (instruction.opcode == "load" || instruction.opcode == "call" ||
        instruction.opcode == "alloca" ||
        instruction.opcode == "getelementptr") {
        return IntegerRange::top(bits);
    }
    if ((instruction.opcode == "sext" || instruction.opcode == "zext" ||
         instruction.opcode == "trunc") &&
        instruction.operands.size() == 1) {
        return castRange(instruction,
                         valueRange(instruction.operands[0], ranges));
    }
    if (instruction.opcode == "select" && instruction.operands.size() == 3) {
        IntegerRange condition = valueRange(instruction.operands[0], ranges);
        IntegerRange thenRange = valueRange(instruction.operands[1], ranges);
        IntegerRange elseRange = valueRange(instruction.operands[2], ranges);
        if (condition.isConstant()) {
            return condition.lower != 0 ? thenRange : elseRange;
        }
        return joinIntegerRanges(thenRange, elseRange);
    }
    if (instruction.opcode == "icmp" && instruction.operands.size() == 2) {
        static const std::unordered_map<std::string, std::string> predicates = {
            {"eq", "=="}, {"ne", "!="}, {"slt", "<"}, {"sle", "<="}, {"sgt", ">"}, {"sge", ">="}};
        const auto predicate = predicates.find(instruction.symbol);
        if (predicate == predicates.end()) return IntegerRange::bounded(1, 0, 1);
        const std::optional<bool> result = compareIntegerRanges(
            predicate->second, valueRange(instruction.operands[0], ranges),
            valueRange(instruction.operands[1], ranges));
        return result ? IntegerRange::constant(1, *result ? 1 : 0)
                      : IntegerRange::bounded(1, 0, 1);
    }
    if (instruction.operands.size() != 2) return IntegerRange::top(bits);
    IntegerRange lhs = valueRange(instruction.operands[0], ranges);
    IntegerRange rhs = valueRange(instruction.operands[1], ranges);
    if (instruction.opcode == "add") return addIntegerRanges(lhs, rhs);
    if (instruction.opcode == "sub") return subtractIntegerRanges(lhs, rhs);
    if (instruction.opcode == "mul") return multiplyIntegerRanges(lhs, rhs);
    if (instruction.opcode == "sdiv") return divideIntegerRanges(lhs, rhs);
    if (instruction.opcode == "srem") return remainderIntegerRanges(lhs, rhs);
    if (instruction.opcode == "shl") return shiftLeftIntegerRange(lhs, rhs);
    if (instruction.opcode == "ashr") return shiftRightIntegerRange(lhs, rhs);
    if (instruction.opcode == "and") return bitAndIntegerRanges(lhs, rhs);
    if (instruction.opcode == "or") return bitOrIntegerRanges(lhs, rhs);
    if (instruction.opcode == "xor") return bitXorIntegerRanges(lhs, rhs);
    return IntegerRange::top(bits);
}

IntegerRange widenRange(const IntegerRange& previous,
                        const IntegerRange& next) {
    if (previous.isEmpty() || previous.isTop() || next.isEmpty() || next.isTop()) {
        return next;
    }
    const std::int64_t lower = next.lower < previous.lower
                                   ? integerTypeMinimum(next.bits)
                                   : next.lower;
    const std::int64_t upper = next.upper > previous.upper
                                   ? integerTypeMaximum(next.bits)
                                   : next.upper;
    return IntegerRange::bounded(next.bits, lower, upper);
}

RangeMap analyzeRanges(const CfgFunction& function) {
    RangeMap ranges;
    for (const CfgParameter& parameter : function.params) {
        if (integerType(parameter.value.type)) {
            ranges[parameter.value.name] =
                IntegerRange::top(typeBits(parameter.value.type));
        }
    }
    for (const CfgInstruction& instruction : function.entryPrologue) {
        if (instruction.resultValue.valid() &&
            integerType(instruction.resultValue.type)) {
            ranges[instruction.resultValue.name] =
                instructionRange(instruction, ranges);
        }
    }

    for (int iteration = 0; iteration < 16; ++iteration) {
        bool changed = false;
        for (const auto& block : function.blocks) {
            for (const CfgPhi& phi : block->phis) {
                if (!integerType(phi.result.type)) continue;
                IntegerRange merged = IntegerRange::empty(typeBits(phi.result.type));
                for (const CfgPhiIncoming& incoming : phi.incoming) {
                    merged = joinIntegerRanges(merged,
                                               valueRange(incoming.value, ranges));
                }
                const auto previous = ranges.find(phi.result.name);
                if (iteration >= 6 && previous != ranges.end()) {
                    merged = widenRange(previous->second, merged);
                }
                if (previous == ranges.end() ||
                    !sameRange(previous->second, merged)) {
                    ranges[phi.result.name] = merged;
                    changed = true;
                }
            }
            for (const CfgInstruction& instruction : block->instructions) {
                if (!instruction.resultValue.valid() ||
                    !integerType(instruction.resultValue.type)) {
                    continue;
                }
                IntegerRange next = instructionRange(instruction, ranges);
                const auto previous = ranges.find(instruction.resultValue.name);
                if (previous != ranges.end()) {
                    next = joinIntegerRanges(previous->second, next);
                    if (iteration >= 6) next = widenRange(previous->second, next);
                }
                if (previous == ranges.end() ||
                    !sameRange(previous->second, next)) {
                    ranges[instruction.resultValue.name] = next;
                    changed = true;
                }
            }
        }
        if (!changed) break;
    }
    return ranges;
}

bool powerOfTwo(std::int64_t value) {
    return value > 0 &&
           (static_cast<std::uint64_t>(value) &
            (static_cast<std::uint64_t>(value) - 1)) == 0;
}

}  // namespace

bool runRangePropagation(CfgFunction& function) {
    const RangeMap ranges = analyzeRanges(function);
    std::unordered_map<std::string, CfgValue> replacements;
    bool changed = false;
    for (auto& block : function.blocks) {
        for (CfgInstruction& instruction : block->instructions) {
            if (!instruction.resultValue.valid() ||
                !integerType(instruction.resultValue.type)) {
                continue;
            }
            if (instruction.operands.size() != 2 ||
                !isConstant(instruction.operands[1])) {
                continue;
            }
            const std::int64_t constant = intConstant(instruction.operands[1]);
            const IntegerRange operand = valueRange(instruction.operands[0], ranges);
            if (instruction.opcode == "srem" && constant != 0 &&
                operand.isBounded()) {
                if (constant == std::numeric_limits<std::int64_t>::min()) continue;
                const std::int64_t modulus = std::abs(constant);
                if (operand.lower > -modulus && operand.upper < modulus) {
                    replacements[instruction.resultValue.name] = instruction.operands[0];
                } else if (constant > 0 && operand.lower >= 0 &&
                           powerOfTwo(constant)) {
                    instruction.opcode = "and";
                    instruction.operands[1].name = std::to_string(constant - 1);
                    changed = true;
                }
            } else if (instruction.opcode == "sdiv" && constant > 0 &&
                       operand.isBounded() && operand.lower >= 0 &&
                       operand.upper < constant) {
                replacements[instruction.resultValue.name] =
                    intValue(instruction.resultValue.type, 0);
            } else if (instruction.opcode == "and" && constant >= 0 &&
                       constant != std::numeric_limits<std::int64_t>::max() &&
                       powerOfTwo(constant + 1) &&
                       operand.isBounded() && operand.lower >= 0 &&
                       operand.upper <= constant) {
                replacements[instruction.resultValue.name] = instruction.operands[0];
            }
        }
    }
    if (!replacements.empty()) {
        rewriteFunction(function, replacements);
        for (auto& block : function.blocks) {
            block->instructions.erase(
                std::remove_if(block->instructions.begin(),
                               block->instructions.end(),
                               [&](const CfgInstruction& instruction) {
                                   return instruction.resultValue.valid() &&
                                          isPure(instruction) &&
                                          replacements.find(
                                              instruction.resultValue.name) !=
                                              replacements.end();
                               }),
                block->instructions.end());
        }
        changed = true;
    }
    return changed;
}

}  // namespace mc::cfg_opt_detail
