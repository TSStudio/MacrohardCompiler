#include "mir_range_analysis.h"

#include "mir_pass_support.h"

#include <algorithm>
#include <limits>
#include <optional>
#include <set>
#include <unordered_set>

namespace mc::mir_detail {
namespace {

using FunctionRanges = std::unordered_map<std::string, IntegerRange>;

struct FunctionSummary {
    std::vector<IntegerRange> parameters;
    IntegerRange returned;
};

struct ModularMultiplySummary {
    std::size_t multiplicand = 0;
    std::size_t multiplier = 0;
    std::int64_t modulus = 0;
};

using ModularMultiplySummaries =
    std::unordered_map<std::string, ModularMultiplySummary>;

struct FlowState {
    MirScalarRanges scalars;
    bool reachable = true;
};

struct AnalysisContext {
    const std::unordered_map<std::string, std::int64_t>& constants;
    const std::unordered_map<std::string, FunctionSummary>& summaries;
    std::unordered_map<std::string, std::vector<IntegerRange>>* incoming = nullptr;
    IntegerRange returned = IntegerRange::empty();
    FlowState* breaks = nullptr;
    FlowState* continues = nullptr;
    bool annotate = false;
    const std::unordered_set<std::string>* mutableGlobals = nullptr;
    const ModularMultiplySummaries* modularMultiply = nullptr;
    unsigned loopDepth = 0;
};

bool isIntegerType(const Type& type) {
    return type.isScalar() &&
           (type.scalar == ScalarKind::Int || type.scalar == ScalarKind::Int64);
}

bool sameRange(const IntegerRange& lhs, const IntegerRange& rhs) {
    return lhs.kind == rhs.kind && lhs.bits == rhs.bits &&
           (!lhs.isBounded() ||
            (lhs.lower == rhs.lower && lhs.upper == rhs.upper));
}

IntegerRange rangeForScalar(const MirScalarRanges& scalars,
                            const std::string& name, unsigned bits) {
    const auto found = scalars.find(name);
    return found == scalars.end() ? IntegerRange::top(bits) : found->second;
}

IntegerRange castRange(const IntegerRange& source, const MirExpr& expression) {
    const unsigned destinationBits = mirIntegerBitWidth(expression.type);
    if (source.isEmpty()) return IntegerRange::empty(destinationBits);
    if (expression.op == "sext") {
        if (source.isTop()) {
            return IntegerRange::bounded(destinationBits,
                                         integerTypeMinimum(source.bits),
                                         integerTypeMaximum(source.bits));
        }
        return IntegerRange::bounded(destinationBits, source.lower, source.upper);
    }
    if (expression.op == "zext") {
        if (source.isBounded() && source.lower >= 0) {
            return IntegerRange::bounded(destinationBits, source.lower,
                                         source.upper);
        }
        if (source.bits < 64) {
            const std::uint64_t maximum =
                source.bits == 1 ? 1U : (std::uint64_t{1} << source.bits) - 1;
            return IntegerRange::bounded(destinationBits, 0,
                                         static_cast<std::int64_t>(maximum));
        }
        return IntegerRange::top(destinationBits);
    }
    if (expression.op == "trunc") {
        const IntegerRange destination = IntegerRange::top(destinationBits);
        const IntegerRange fitting = intersectIntegerRanges(
            source, IntegerRange::bounded(source.bits,
                                          integerTypeMinimum(destinationBits),
                                          integerTypeMaximum(destinationBits)));
        if (!fitting.isEmpty() && sameRange(fitting, source)) {
            return source.isTop()
                       ? destination
                       : IntegerRange::bounded(destinationBits, source.lower,
                                               source.upper);
        }
        return destination;
    }
    return IntegerRange::top(destinationBits);
}

void setRangeMetadata(MirExpr& expression, const IntegerRange& range) {
    expression.metadata.erase("range_lower");
    expression.metadata.erase("range_upper");
    expression.metadata.erase("range_bits");
    expression.metadata.erase("proven_nonnegative");
    expression.metadata.erase("proven_nonzero");
    if (range.isEmpty() || range.isTop()) return;
    expression.metadata["range_lower"] = std::to_string(range.lower);
    expression.metadata["range_upper"] = std::to_string(range.upper);
    expression.metadata["range_bits"] = std::to_string(range.bits);
    if (range.isNonnegative()) {
        expression.metadata["proven_nonnegative"] = "true";
    }
    if (range.excludes(0)) expression.metadata["proven_nonzero"] = "true";
}

IntegerRange evaluateExpression(MirExpr& expression, FlowState& state,
                                AnalysisContext& context);
FlowState joinStates(const FlowState& lhs, const FlowState& rhs);
void refineCondition(MirExpr& condition, bool truth, FlowState& state,
                     AnalysisContext& context);

void recordIncomingCall(const MirExpr& expression,
                        const std::vector<IntegerRange>& operands,
                        AnalysisContext& context) {
    if (!context.incoming) return;
    const auto found = context.incoming->find(expression.callee);
    if (found == context.incoming->end()) return;
    const std::size_t count = std::min(found->second.size(), operands.size());
    for (std::size_t index = 0; index < count; ++index) {
        found->second[index] =
            joinIntegerRanges(found->second[index], operands[index]);
    }
}

IntegerRange evaluateBinary(MirExpr& expression, const IntegerRange& lhs,
                            const IntegerRange& rhs) {
    const unsigned bits = mirIntegerBitWidth(expression.type);
    if (expression.op == "+") return addIntegerRanges(lhs, rhs);
    if (expression.op == "-") return subtractIntegerRanges(lhs, rhs);
    if (expression.op == "*") return multiplyIntegerRanges(lhs, rhs);
    if (expression.op == "/") return divideIntegerRanges(lhs, rhs);
    if (expression.op == "%") return remainderIntegerRanges(lhs, rhs);
    if (expression.op == "<<") return shiftLeftIntegerRange(lhs, rhs);
    if (expression.op == ">>") return shiftRightIntegerRange(lhs, rhs);
    if (expression.op == "&") return bitAndIntegerRanges(lhs, rhs);
    if (expression.op == "|") return bitOrIntegerRanges(lhs, rhs);
    if (expression.op == "^") return bitXorIntegerRanges(lhs, rhs);
    if (expression.op == "==" || expression.op == "!=" ||
        expression.op == "<" || expression.op == "<=" ||
        expression.op == ">" || expression.op == ">=") {
        const std::optional<bool> result =
            compareIntegerRanges(expression.op, lhs, rhs);
        return result ? IntegerRange::constant(bits, *result ? 1 : 0)
                      : IntegerRange::bounded(bits, 0, 1);
    }
    if (expression.op == "&&" || expression.op == "||") {
        if (lhs.isConstant() && rhs.isConstant()) {
            const bool lhsValue = lhs.lower != 0;
            const bool rhsValue = rhs.lower != 0;
            const bool result = expression.op == "&&" ? lhsValue && rhsValue
                                                      : lhsValue || rhsValue;
            return IntegerRange::constant(bits, result ? 1 : 0);
        }
        if (expression.op == "&&" &&
            ((lhs.isConstant() && lhs.lower == 0) ||
             (rhs.isConstant() && rhs.lower == 0))) {
            return IntegerRange::constant(bits, 0);
        }
        if (expression.op == "||" &&
            ((lhs.isConstant() && lhs.lower != 0) ||
             (rhs.isConstant() && rhs.lower != 0))) {
            return IntegerRange::constant(bits, 1);
        }
        return IntegerRange::bounded(bits, 0, 1);
    }
    return IntegerRange::top(bits);
}

IntegerRange rangeForMinMaxSelect(MirExpr& expression,
                                  const IntegerRange& lhs,
                                  const IntegerRange& rhs) {
    if (expression.operands.size() != 3 ||
        expression.operands[0]->kind != MirExprKind::Binary ||
        expression.operands[0]->operands.size() != 2 || lhs.isEmpty() ||
        rhs.isEmpty() || lhs.bits != rhs.bits) {
        return IntegerRange::empty(mirIntegerBitWidth(expression.type));
    }
    const MirExpr& condition = *expression.operands[0];
    const MirExpr& comparedLhs = *condition.operands[0];
    const MirExpr& comparedRhs = *condition.operands[1];
    const bool branchesKeepOrder =
        sameVectorExpr(*expression.operands[1], comparedLhs) &&
        sameVectorExpr(*expression.operands[2], comparedRhs);
    const bool branchesReverseOrder =
        sameVectorExpr(*expression.operands[1], comparedRhs) &&
        sameVectorExpr(*expression.operands[2], comparedLhs);
    bool maximum = false;
    bool minimum = false;
    if (condition.op == "<" || condition.op == "<=") {
        maximum = branchesReverseOrder;
        minimum = branchesKeepOrder;
    } else if (condition.op == ">" || condition.op == ">=") {
        maximum = branchesKeepOrder;
        minimum = branchesReverseOrder;
    }
    if (!maximum && !minimum) {
        return IntegerRange::empty(mirIntegerBitWidth(expression.type));
    }

    const std::int64_t lhsLower =
        lhs.isTop() ? integerTypeMinimum(lhs.bits) : lhs.lower;
    const std::int64_t lhsUpper =
        lhs.isTop() ? integerTypeMaximum(lhs.bits) : lhs.upper;
    const std::int64_t rhsLower =
        rhs.isTop() ? integerTypeMinimum(rhs.bits) : rhs.lower;
    const std::int64_t rhsUpper =
        rhs.isTop() ? integerTypeMaximum(rhs.bits) : rhs.upper;
    std::int64_t lower = maximum ? std::max(lhsLower, rhsLower)
                                 : std::min(lhsLower, rhsLower);
    std::int64_t upper = maximum ? std::max(lhsUpper, rhsUpper)
                                 : std::min(lhsUpper, rhsUpper);

    auto complementaryConstant = [](const MirExpr& candidate,
                                    const MirExpr& input,
                                    std::int64_t& constant) {
        if (candidate.kind != MirExprKind::Binary || candidate.op != "-" ||
            candidate.operands.size() != 2 ||
            !isScalarConst(*candidate.operands[0]) ||
            !sameVectorExpr(*candidate.operands[1], input)) {
            return false;
        }
        constant = intValue(*candidate.operands[0]);
        return true;
    };
    std::int64_t complement = 0;
    if (complementaryConstant(comparedRhs, comparedLhs, complement) ||
        complementaryConstant(comparedLhs, comparedRhs, complement)) {
        const std::int64_t floorHalf = complement >= 0
                                           ? complement / 2
                                           : -((-complement + 1) / 2);
        if (maximum) lower = std::max(lower, floorHalf + (complement & 1));
        if (minimum) upper = std::min(upper, floorHalf);
    }
    return IntegerRange::bounded(lhs.bits, lower, upper);
}

IntegerRange evaluateExpression(MirExpr& expression, FlowState& state,
                                AnalysisContext& context) {
    const unsigned bits = mirIntegerBitWidth(expression.type);
    if (expression.address) {
        for (MirExprPtr& index : expression.address->indices) {
            evaluateExpression(*index, state, context);
        }
    }
    if (expression.kind == MirExprKind::Call) {
        std::vector<IntegerRange> operands;
        operands.reserve(expression.operands.size());
        for (MirExprPtr& operand : expression.operands) {
            operands.push_back(evaluateExpression(*operand, state, context));
        }
        recordIncomingCall(expression, operands, context);

        IntegerRange result = IntegerRange::top(bits);
        if (isIntegerType(expression.type)) {
            const auto summary = context.summaries.find(expression.callee);
            if (summary != context.summaries.end()) {
                result = summary->second.returned;
            }
            if (context.modularMultiply) {
                const auto transfer =
                    context.modularMultiply->find(expression.callee);
                if (transfer != context.modularMultiply->end() &&
                    transfer->second.multiplicand < operands.size() &&
                    transfer->second.multiplier < operands.size() &&
                    operands[transfer->second.multiplicand].isNonnegative() &&
                    operands[transfer->second.multiplier].isNonnegative() &&
                    transfer->second.modulus > 0 &&
                    transfer->second.modulus <= integerTypeMaximum(bits)) {
                    result = IntegerRange::bounded(
                        bits, 0, transfer->second.modulus - 1);
                }
            }
        }
        if (context.mutableGlobals) {
            for (const std::string& global : *context.mutableGlobals) {
                state.scalars.erase(global);
            }
        }
        if (context.annotate && isIntegerType(expression.type)) {
            setRangeMetadata(expression, result);
        }
        return result;
    }
    if (!isIntegerType(expression.type)) {
        for (MirExprPtr& operand : expression.operands) {
            evaluateExpression(*operand, state, context);
        }
        return IntegerRange::top(bits);
    }

    IntegerRange result = IntegerRange::top(bits);
    if (isScalarConst(expression)) {
        result = IntegerRange::constant(bits, intValue(expression));
    } else if (expression.kind == MirExprKind::Load && expression.address &&
               expression.address->indices.empty()) {
        const auto constant = context.constants.find(expression.address->name);
        result = constant != context.constants.end()
                     ? IntegerRange::constant(bits, constant->second)
                     : rangeForScalar(state.scalars, expression.address->name,
                                      bits);
    } else if (expression.kind == MirExprKind::Unary &&
               expression.operands.size() == 1) {
        IntegerRange operand =
            evaluateExpression(*expression.operands[0], state, context);
        if (expression.op == "+") {
            result = operand;
        } else if (expression.op == "-") {
            result = negateIntegerRange(operand);
        } else if (expression.op == "!") {
            if (operand.isConstant()) {
                result = IntegerRange::constant(bits, operand.lower == 0 ? 1 : 0);
            } else if (operand.excludes(0)) {
                result = IntegerRange::constant(bits, 0);
            } else {
                result = IntegerRange::bounded(bits, 0, 1);
            }
        }
    } else if (expression.kind == MirExprKind::Cast &&
               expression.operands.size() == 1) {
        result = castRange(
            evaluateExpression(*expression.operands[0], state, context),
            expression);
    } else if (expression.kind == MirExprKind::Binary &&
               expression.operands.size() == 2) {
        IntegerRange lhs =
            evaluateExpression(*expression.operands[0], state, context);
        IntegerRange rhs =
            evaluateExpression(*expression.operands[1], state, context);
        result = evaluateBinary(expression, lhs, rhs);
    } else if (expression.kind == MirExprKind::Select &&
               expression.operands.size() == 3) {
        IntegerRange condition =
            evaluateExpression(*expression.operands[0], state, context);
        FlowState thenState = state;
        FlowState elseState = state;
        refineCondition(*expression.operands[0], true, thenState, context);
        refineCondition(*expression.operands[0], false, elseState, context);
        IntegerRange thenRange =
            thenState.reachable
                ? evaluateExpression(*expression.operands[1], thenState, context)
                : IntegerRange::empty(bits);
        IntegerRange elseRange =
            elseState.reachable
                ? evaluateExpression(*expression.operands[2], elseState, context)
                : IntegerRange::empty(bits);
        state = joinStates(thenState, elseState);
        if (condition.isConstant()) {
            result = condition.lower != 0 ? thenRange : elseRange;
        } else {
            IntegerRange minMax =
                rangeForMinMaxSelect(expression, thenRange, elseRange);
            result = minMax.isEmpty() ? joinIntegerRanges(thenRange, elseRange)
                                      : minMax;
        }
    } else if (expression.kind == MirExprKind::WideMulMod &&
               expression.operands.size() == 3) {
        IntegerRange lhs =
            evaluateExpression(*expression.operands[0], state, context);
        IntegerRange rhs =
            evaluateExpression(*expression.operands[1], state, context);
        IntegerRange modulus =
            evaluateExpression(*expression.operands[2], state, context);
        if (modulus.isConstant() && modulus.lower != 0) {
            const std::int64_t absolute =
                modulus.lower == std::numeric_limits<std::int64_t>::min()
                    ? std::numeric_limits<std::int64_t>::max()
                    : std::abs(modulus.lower);
            const std::int64_t lower = lhs.isNonnegative() && rhs.isNonnegative() &&
                                               modulus.lower > 0
                                           ? 0
                                           : -absolute + 1;
            result = IntegerRange::bounded(bits, lower, absolute - 1);
        }
    } else if (expression.kind == MirExprKind::CountTrailingZeros) {
        for (MirExprPtr& operand : expression.operands) {
            evaluateExpression(*operand, state, context);
        }
        result = IntegerRange::bounded(bits, 0, bits);
    } else {
        for (MirExprPtr& operand : expression.operands) {
            evaluateExpression(*operand, state, context);
        }
    }

    if (!context.annotate) {
        const IntegerRange annotated = integerRangeFromMetadata(expression);
        if (annotated.isBounded() && annotated.bits == result.bits) {
            const IntegerRange refined =
                intersectIntegerRanges(result, annotated);
            if (!refined.isEmpty()) result = refined;
        }
    }
    if (context.annotate) setRangeMetadata(expression, result);
    return result;
}

FlowState joinStates(const FlowState& lhs, const FlowState& rhs) {
    if (!lhs.reachable) return rhs;
    if (!rhs.reachable) return lhs;
    FlowState result;
    std::set<std::string> names;
    for (const auto& [name, range] : lhs.scalars) {
        (void)range;
        names.insert(name);
    }
    for (const auto& [name, range] : rhs.scalars) {
        (void)range;
        names.insert(name);
    }
    for (const std::string& name : names) {
        const auto lhsRange = lhs.scalars.find(name);
        const auto rhsRange = rhs.scalars.find(name);
        if (lhsRange == lhs.scalars.end() || rhsRange == rhs.scalars.end()) {
            const unsigned bits = lhsRange != lhs.scalars.end()
                                      ? lhsRange->second.bits
                                      : rhsRange->second.bits;
            result.scalars[name] = IntegerRange::top(bits);
        } else {
            result.scalars[name] =
                joinIntegerRanges(lhsRange->second, rhsRange->second);
        }
    }
    return result;
}

bool sameState(const FlowState& lhs, const FlowState& rhs) {
    if (lhs.reachable != rhs.reachable || lhs.scalars.size() != rhs.scalars.size()) {
        return false;
    }
    for (const auto& [name, range] : lhs.scalars) {
        const auto found = rhs.scalars.find(name);
        if (found == rhs.scalars.end() || !sameRange(range, found->second)) {
            return false;
        }
    }
    return true;
}

IntegerRange strictBound(unsigned bits, std::int64_t lower,
                         std::int64_t upper) {
    return IntegerRange::bounded(bits, lower, upper);
}

void refineScalar(FlowState& state, const std::string& name,
                  const IntegerRange& constraint) {
    if (!state.reachable) return;
    const IntegerRange current = rangeForScalar(state.scalars, name,
                                                constraint.bits);
    const IntegerRange refined = intersectIntegerRanges(current, constraint);
    if (refined.isEmpty()) {
        state.reachable = false;
        return;
    }
    state.scalars[name] = refined;
}

std::string reversedPredicate(const std::string& predicate) {
    if (predicate == "<") return ">";
    if (predicate == "<=") return ">=";
    if (predicate == ">") return "<";
    if (predicate == ">=") return "<=";
    return predicate;
}

std::string negatedPredicate(const std::string& predicate) {
    if (predicate == "==") return "!=";
    if (predicate == "!=") return "==";
    if (predicate == "<") return ">=";
    if (predicate == "<=") return ">";
    if (predicate == ">") return "<=";
    if (predicate == ">=") return "<";
    return predicate;
}

void refineCondition(MirExpr& condition, bool truth, FlowState& state,
                     AnalysisContext& context) {
    if (!state.reachable) return;
    if (condition.kind == MirExprKind::Unary && condition.op == "!" &&
        condition.operands.size() == 1) {
        refineCondition(*condition.operands[0], !truth, state, context);
        return;
    }
    if (condition.kind == MirExprKind::Binary &&
        condition.operands.size() == 2 &&
        ((condition.op == "&&" && truth) ||
         (condition.op == "||" && !truth))) {
        refineCondition(*condition.operands[0], truth, state, context);
        refineCondition(*condition.operands[1], truth, state, context);
        return;
    }

    const std::string* name = nullptr;
    MirExpr* boundExpression = nullptr;
    std::string predicate = condition.op;
    if (condition.kind == MirExprKind::Binary &&
        condition.operands.size() == 2) {
        name = scalarLoadName(condition.operands[0].get());
        boundExpression = condition.operands[1].get();
        if (!name) {
            name = scalarLoadName(condition.operands[1].get());
            boundExpression = condition.operands[0].get();
            predicate = reversedPredicate(predicate);
        }
    }
    if (!name || !boundExpression) {
        const std::string* scalar = scalarLoadName(&condition);
        if (!scalar) return;
        const unsigned bits = mirIntegerBitWidth(condition.type);
        if (!truth) {
            refineScalar(state, *scalar, IntegerRange::constant(bits, 0));
            return;
        }
        IntegerRange current = rangeForScalar(state.scalars, *scalar, bits);
        if (current.isBounded() && current.lower == 0 && current.upper > 0) {
            refineScalar(state, *scalar,
                         IntegerRange::bounded(bits, 1, current.upper));
        } else if (current.isBounded() && current.upper == 0 && current.lower < 0) {
            refineScalar(state, *scalar,
                         IntegerRange::bounded(bits, current.lower, -1));
        } else if (current.isConstant() && current.lower == 0) {
            state.reachable = false;
        }
        return;
    }

    if (!truth) predicate = negatedPredicate(predicate);
    const IntegerRange bound =
        evaluateExpression(*boundExpression, state, context);
    if (bound.isEmpty()) {
        state.reachable = false;
        return;
    }
    const unsigned bits = bound.bits;
    const std::int64_t minimum = integerTypeMinimum(bits);
    const std::int64_t maximum = integerTypeMaximum(bits);
    const std::int64_t lower = bound.isTop() ? minimum : bound.lower;
    const std::int64_t upper = bound.isTop() ? maximum : bound.upper;
    if (predicate == "==" && bound.isConstant()) {
        refineScalar(state, *name, bound);
    } else if (predicate == "!=" && bound.isConstant()) {
        IntegerRange current = rangeForScalar(state.scalars, *name, bits);
        if (current.isConstant() && current.lower == bound.lower) {
            state.reachable = false;
        } else if (current.isBounded() && current.lower == bound.lower) {
            refineScalar(state, *name,
                         IntegerRange::bounded(bits, current.lower + 1,
                                               current.upper));
        } else if (current.isBounded() && current.upper == bound.lower) {
            refineScalar(state, *name,
                         IntegerRange::bounded(bits, current.lower,
                                               current.upper - 1));
        }
    } else if (predicate == "<") {
        if (upper == minimum) {
            state.reachable = false;
            return;
        }
        refineScalar(state, *name,
                     strictBound(bits, minimum, upper - 1));
    } else if (predicate == "<=") {
        refineScalar(state, *name, strictBound(bits, minimum, upper));
    } else if (predicate == ">") {
        if (lower == maximum) {
            state.reachable = false;
            return;
        }
        refineScalar(state, *name,
                     strictBound(bits, lower + 1, maximum));
    } else if (predicate == ">=") {
        refineScalar(state, *name, strictBound(bits, lower, maximum));
    }
}

void analyzeInit(MirInit& init, FlowState& state, AnalysisContext& context) {
    if (init.expr) evaluateExpression(*init.expr, state, context);
    for (MirInitPtr& child : init.children) analyzeInit(*child, state, context);
}

void analyzeStatement(MirStmt& statement, FlowState& state,
                      AnalysisContext& context);

void analyzeAddress(MirAddress* address, FlowState& state,
                    AnalysisContext& context) {
    if (!address) return;
    for (MirExprPtr& index : address->indices) {
        evaluateExpression(*index, state, context);
    }
}

void analyzeBlock(MirStmt& block, FlowState& state, AnalysisContext& context) {
    MirScalarRanges shadowed;
    std::set<std::string> declared;
    for (MirStmtPtr& child : block.statements) {
        if (!state.reachable) break;
        if (child->kind == MirStmtKind::Local &&
            declared.insert(child->local.name).second) {
            const auto outer = state.scalars.find(child->local.name);
            if (outer != state.scalars.end()) {
                shadowed.emplace(child->local.name, outer->second);
            }
        }
        analyzeStatement(*child, state, context);
    }
    for (const std::string& name : declared) {
        const auto outer = shadowed.find(name);
        if (outer == shadowed.end()) {
            state.scalars.erase(name);
        } else {
            state.scalars[name] = outer->second;
        }
    }
}

FlowState widenLoopState(const FlowState& previous, const FlowState& next) {
    if (!previous.reachable) return next;
    FlowState widened = next;
    for (auto& [name, range] : widened.scalars) {
        const auto old = previous.scalars.find(name);
        if (old == previous.scalars.end() || old->second.isEmpty() ||
            range.isEmpty() || range.isTop()) {
            continue;
        }
        const std::int64_t oldLower =
            old->second.isTop() ? integerTypeMinimum(range.bits)
                                : old->second.lower;
        const std::int64_t oldUpper =
            old->second.isTop() ? integerTypeMaximum(range.bits)
                                : old->second.upper;
        std::int64_t lower = range.lower;
        std::int64_t upper = range.upper;
        if (lower < oldLower) {
            lower = lower >= 0 ? 0 : integerTypeMinimum(range.bits);
        }
        if (upper > oldUpper) {
            upper = upper <= 0 ? 0 : integerTypeMaximum(range.bits);
        }
        range = IntegerRange::bounded(range.bits, lower, upper);
    }
    return widened;
}

void forgetScalarRanges(FlowState& state) {
    for (auto& [name, range] : state.scalars) {
        (void)name;
        range = IntegerRange::top(range.bits);
    }
}

void analyzeDeepLoopConservatively(MirStmt& statement, FlowState& state,
                                   AnalysisContext& context) {
    FlowState bodyState = state;
    forgetScalarRanges(bodyState);
    evaluateExpression(*statement.condition, bodyState, context);
    refineCondition(*statement.condition, true, bodyState, context);

    FlowState breaks;
    breaks.reachable = false;
    FlowState continues;
    continues.reachable = false;
    FlowState* savedBreaks = context.breaks;
    FlowState* savedContinues = context.continues;
    context.breaks = &breaks;
    context.continues = &continues;
    if (statement.body && bodyState.reachable) {
        analyzeStatement(*statement.body, bodyState, context);
    }
    context.breaks = savedBreaks;
    context.continues = savedContinues;

    FlowState exit = state;
    forgetScalarRanges(exit);
    evaluateExpression(*statement.condition, exit, context);
    refineCondition(*statement.condition, false, exit, context);
    if (breaks.reachable) forgetScalarRanges(breaks);
    state = joinStates(exit, breaks);
}

void analyzeWhile(MirStmt& statement, FlowState& state,
                  AnalysisContext& context) {
    constexpr int kIterationLimits[] = {16, 8, 4};
    if (context.loopDepth >= std::size(kIterationLimits)) {
        ++context.loopDepth;
        analyzeDeepLoopConservatively(statement, state, context);
        --context.loopDepth;
        return;
    }
    const std::size_t depthIndex =
        std::min<std::size_t>(context.loopDepth,
                              std::size(kIterationLimits) - 1);
    const int iterationLimit = kIterationLimits[depthIndex];
    ++context.loopDepth;
    FlowState entry = state;
    FlowState header = entry;
    FlowState breaks;
    breaks.reachable = false;
    for (int iteration = 0; iteration < iterationLimit; ++iteration) {
        FlowState bodyState = header;
        evaluateExpression(*statement.condition, bodyState, context);
        refineCondition(*statement.condition, true, bodyState, context);

        FlowState continues;
        continues.reachable = false;
        FlowState* savedBreaks = context.breaks;
        FlowState* savedContinues = context.continues;
        context.breaks = &breaks;
        context.continues = &continues;
        if (statement.body && bodyState.reachable) {
            analyzeStatement(*statement.body, bodyState, context);
        }
        context.breaks = savedBreaks;
        context.continues = savedContinues;
        bodyState = joinStates(bodyState, continues);
        FlowState next = joinStates(entry, bodyState);
        if (iteration >= 4 || iteration + 1 == iterationLimit) {
            next = widenLoopState(header, next);
        }
        if (sameState(header, next)) {
            header = std::move(next);
            break;
        }
        header = std::move(next);
    }
    FlowState exit = header;
    evaluateExpression(*statement.condition, exit, context);
    refineCondition(*statement.condition, false, exit, context);
    state = joinStates(exit, breaks);
    --context.loopDepth;
}

void analyzeStatement(MirStmt& statement, FlowState& state,
                      AnalysisContext& context) {
    if (!state.reachable) return;
    if (statement.local.init) analyzeInit(*statement.local.init, state, context);
    analyzeAddress(statement.address.get(), state, context);
    analyzeAddress(statement.sourceAddress.get(), state, context);
    analyzeAddress(statement.coefficientAddress.get(), state, context);
    if (statement.expr) evaluateExpression(*statement.expr, state, context);
    if (statement.secondaryExpr) {
        evaluateExpression(*statement.secondaryExpr, state, context);
    }
    if (statement.condition && statement.kind != MirStmtKind::While) {
        evaluateExpression(*statement.condition, state, context);
    }
    for (MirExprPtr& operand : statement.operands) {
        evaluateExpression(*operand, state, context);
    }

    if (statement.kind == MirStmtKind::Local &&
        isIntegerType(statement.local.type)) {
        IntegerRange range = mirIntegerTypeRange(statement.local.type);
        if (statement.local.init && statement.local.init->kind == MirInitKind::Expr &&
            statement.local.init->expr) {
            range = integerRangeFromMetadata(*statement.local.init->expr);
            if (range.isEmpty()) {
                range = evaluateExpression(*statement.local.init->expr, state, context);
            }
        }
        state.scalars[statement.local.name] = range;
    } else if (statement.kind == MirStmtKind::Store && statement.address &&
               statement.address->indices.empty() && statement.expr &&
               isIntegerType(statement.address->type)) {
        state.scalars[statement.address->name] =
            evaluateExpression(*statement.expr, state, context);
    } else if (statement.kind == MirStmtKind::If && statement.condition) {
        FlowState thenState = state;
        FlowState elseState = state;
        refineCondition(*statement.condition, true, thenState, context);
        refineCondition(*statement.condition, false, elseState, context);
        if (statement.thenStmt && thenState.reachable) {
            analyzeStatement(*statement.thenStmt, thenState, context);
        }
        if (statement.elseStmt && elseState.reachable) {
            analyzeStatement(*statement.elseStmt, elseState, context);
        }
        state = joinStates(thenState, elseState);
    } else if (statement.kind == MirStmtKind::While && statement.condition) {
        analyzeWhile(statement, state, context);
    } else if (statement.kind == MirStmtKind::Block) {
        analyzeBlock(statement, state, context);
    } else if (statement.kind == MirStmtKind::Return) {
        if (statement.expr) {
            context.returned = joinIntegerRanges(
                context.returned,
                evaluateExpression(*statement.expr, state, context));
        }
        state.reachable = false;
    } else if (statement.kind == MirStmtKind::Break) {
        if (context.breaks) *context.breaks = joinStates(*context.breaks, state);
        state.reachable = false;
    } else if (statement.kind == MirStmtKind::Continue) {
        if (context.continues) {
            *context.continues = joinStates(*context.continues, state);
        }
        state.reachable = false;
    }
}

void collectCallsExpression(const MirExpr* expression,
                            std::unordered_set<std::string>& calls) {
    if (!expression) return;
    if (expression->kind == MirExprKind::Call) calls.insert(expression->callee);
    if (expression->address) {
        for (const MirExprPtr& index : expression->address->indices) {
            collectCallsExpression(index.get(), calls);
        }
    }
    for (const MirExprPtr& operand : expression->operands) {
        collectCallsExpression(operand.get(), calls);
    }
}

void collectCallsInitializer(const MirInit* initializer,
                             std::unordered_set<std::string>& calls) {
    if (!initializer) return;
    collectCallsExpression(initializer->expr.get(), calls);
    for (const MirInitPtr& child : initializer->children) {
        collectCallsInitializer(child.get(), calls);
    }
}

void collectCallsStatement(const MirStmt* statement,
                           std::unordered_set<std::string>& calls) {
    if (!statement) return;
    collectCallsInitializer(statement->local.init.get(), calls);
    auto collectAddress = [&](const MirAddress* address) {
        if (!address) return;
        for (const MirExprPtr& index : address->indices) {
            collectCallsExpression(index.get(), calls);
        }
    };
    collectAddress(statement->address.get());
    collectAddress(statement->sourceAddress.get());
    collectAddress(statement->coefficientAddress.get());
    collectCallsExpression(statement->expr.get(), calls);
    collectCallsExpression(statement->secondaryExpr.get(), calls);
    collectCallsExpression(statement->condition.get(), calls);
    for (const MirExprPtr& operand : statement->operands) {
        collectCallsExpression(operand.get(), calls);
    }
    collectCallsStatement(statement->thenStmt.get(), calls);
    collectCallsStatement(statement->elseStmt.get(), calls);
    collectCallsStatement(statement->body.get(), calls);
    for (const MirStmtPtr& child : statement->statements) {
        collectCallsStatement(child.get(), calls);
    }
}

std::unordered_set<std::string> reachableFunctions(const MirModule& module) {
    std::unordered_map<std::string, std::unordered_set<std::string>> graph;
    std::vector<std::string> worklist;
    for (const MirFunction& function : module.functions) {
        collectCallsStatement(function.body.get(), graph[function.name]);
        if (function.entryPoint) worklist.push_back(function.name);
    }
    std::unordered_set<std::string> reachable;
    while (!worklist.empty()) {
        std::string name = std::move(worklist.back());
        worklist.pop_back();
        if (!reachable.insert(name).second) continue;
        for (const std::string& callee : graph[name]) {
            if (graph.find(callee) != graph.end()) worklist.push_back(callee);
        }
    }
    return reachable;
}

std::unordered_map<std::string, std::int64_t> integerConstants(
    const MirModule& module) {
    std::unordered_map<std::string, std::int64_t> result;
    for (const MirDecl& global : module.globals) {
        if (global.isConst && isIntegerType(global.type) && global.init &&
            global.init->kind == MirInitKind::Expr && global.init->expr &&
            isScalarConst(*global.init->expr)) {
            result[global.name] = intValue(*global.init->expr);
        }
    }
    return result;
}

ModularMultiplySummaries modularMultiplySummaries(
    const MirModule& module,
    const std::unordered_map<std::string, std::int64_t>& constants) {
    ModularMultiplySummaries result;
    for (const MirFunction& function : module.functions) {
        const auto multiplicand =
            function.metadata.find("modular_multiplicand_index");
        const auto multiplier =
            function.metadata.find("modular_multiplier_index");
        const auto modulus = function.metadata.find("modular_modulus");
        if (function.metadata.count("modular_multiply_proof") == 0 ||
            multiplicand == function.metadata.end() ||
            multiplier == function.metadata.end() ||
            modulus == function.metadata.end()) {
            continue;
        }
        std::int64_t multiplicandIndex = 0;
        std::int64_t multiplierIndex = 0;
        const auto modulusValue = constants.find(modulus->second);
        if (!parseExactInt(multiplicand->second, multiplicandIndex) ||
            !parseExactInt(multiplier->second, multiplierIndex) ||
            multiplicandIndex < 0 || multiplierIndex < 0 ||
            modulusValue == constants.end() || modulusValue->second <= 0) {
            continue;
        }
        result[function.name] = {
            static_cast<std::size_t>(multiplicandIndex),
            static_cast<std::size_t>(multiplierIndex), modulusValue->second};
    }
    return result;
}

std::unordered_set<std::string> mutableIntegerGlobals(
    const MirModule& module) {
    std::unordered_set<std::string> result;
    for (const MirDecl& global : module.globals) {
        if (!global.isConst && isIntegerType(global.type)) {
            result.insert(global.name);
        }
    }
    return result;
}

FlowState initialFunctionState(const MirFunction& function,
                               const FunctionSummary& summary) {
    FlowState state;
    for (std::size_t index = 0; index < function.params.size(); ++index) {
        if (!isIntegerType(function.params[index].type)) continue;
        IntegerRange range = index < summary.parameters.size()
                                 ? summary.parameters[index]
                                 : mirIntegerTypeRange(function.params[index].type);
        if (range.isEmpty()) range = mirIntegerTypeRange(function.params[index].type);
        state.scalars[function.params[index].name] = range;
    }
    return state;
}

bool hasUndiscoveredIntegerParameter(const MirFunction& function,
                                     const FunctionSummary& summary) {
    for (std::size_t index = 0; index < function.params.size(); ++index) {
        if (isIntegerType(function.params[index].type) &&
            (index >= summary.parameters.size() ||
             summary.parameters[index].isEmpty())) {
            return true;
        }
    }
    return false;
}

IntegerRange widenedSummary(const IntegerRange& previous,
                            const IntegerRange& next) {
    if (previous.isEmpty()) return next;
    if (next.isEmpty() || next.isTop() || previous.isTop()) return next;
    std::int64_t lower = next.lower;
    std::int64_t upper = next.upper;
    if (lower < previous.lower) {
        lower = lower >= 0 ? 0 : integerTypeMinimum(next.bits);
    }
    if (upper > previous.upper) {
        upper = upper <= 0 ? 0 : integerTypeMaximum(next.bits);
    }
    return IntegerRange::bounded(next.bits, lower, upper);
}

void clearRangeMetadataExpression(MirExpr* expression) {
    if (!expression) return;
    expression->metadata.erase("range_lower");
    expression->metadata.erase("range_upper");
    expression->metadata.erase("range_bits");
    expression->metadata.erase("proven_nonnegative");
    expression->metadata.erase("proven_nonzero");
    if (expression->address) {
        for (MirExprPtr& index : expression->address->indices) {
            clearRangeMetadataExpression(index.get());
        }
    }
    for (MirExprPtr& operand : expression->operands) {
        clearRangeMetadataExpression(operand.get());
    }
}

void clearRangeMetadataInitializer(MirInit* initializer) {
    if (!initializer) return;
    clearRangeMetadataExpression(initializer->expr.get());
    for (MirInitPtr& child : initializer->children) {
        clearRangeMetadataInitializer(child.get());
    }
}

void clearRangeMetadataStatement(MirStmt* statement) {
    if (!statement) return;
    clearRangeMetadataInitializer(statement->local.init.get());
    auto clearAddress = [](MirAddress* address) {
        if (!address) return;
        for (MirExprPtr& index : address->indices) {
            clearRangeMetadataExpression(index.get());
        }
    };
    clearAddress(statement->address.get());
    clearAddress(statement->sourceAddress.get());
    clearAddress(statement->coefficientAddress.get());
    clearRangeMetadataExpression(statement->expr.get());
    clearRangeMetadataExpression(statement->secondaryExpr.get());
    clearRangeMetadataExpression(statement->condition.get());
    for (MirExprPtr& operand : statement->operands) {
        clearRangeMetadataExpression(operand.get());
    }
    clearRangeMetadataStatement(statement->thenStmt.get());
    clearRangeMetadataStatement(statement->elseStmt.get());
    clearRangeMetadataStatement(statement->body.get());
    for (MirStmtPtr& child : statement->statements) {
        clearRangeMetadataStatement(child.get());
    }
}

}  // namespace

unsigned mirIntegerBitWidth(const Type& type) {
    if (type.scalar == ScalarKind::Int64) return 64;
    return 32;
}

IntegerRange mirIntegerTypeRange(const Type& type) {
    return isIntegerType(type) ? IntegerRange::top(mirIntegerBitWidth(type))
                               : IntegerRange::empty(mirIntegerBitWidth(type));
}

IntegerRange integerRangeFromMetadata(const MirExpr& expression) {
    const auto lower = expression.metadata.find("range_lower");
    const auto upper = expression.metadata.find("range_upper");
    if (lower == expression.metadata.end() ||
        upper == expression.metadata.end()) {
        return IntegerRange::empty(mirIntegerBitWidth(expression.type));
    }
    std::int64_t lowerValue = 0;
    std::int64_t upperValue = 0;
    if (!parseExactInt(lower->second, lowerValue) ||
        !parseExactInt(upper->second, upperValue)) {
        return IntegerRange::empty(mirIntegerBitWidth(expression.type));
    }
    unsigned bits = mirIntegerBitWidth(expression.type);
    const auto encodedBits = expression.metadata.find("range_bits");
    if (encodedBits != expression.metadata.end()) {
        std::int64_t parsedBits = 0;
        if (parseExactInt(encodedBits->second, parsedBits) &&
            (parsedBits == 1 || parsedBits == 32 || parsedBits == 64)) {
            bits = static_cast<unsigned>(parsedBits);
        }
    }
    return IntegerRange::bounded(bits, lowerValue, upperValue);
}

IntegerRange integerRangeOf(const MirExpr& expression,
                            const MirScalarRanges& scalars) {
    const std::unordered_map<std::string, std::int64_t> constants;
    const std::unordered_map<std::string, FunctionSummary> summaries;
    AnalysisContext context{constants, summaries};
    FlowState state{scalars, true};
    return evaluateExpression(const_cast<MirExpr&>(expression), state, context);
}

IntegerRange integerRangeOf(const MirExpr& expression) {
    IntegerRange metadata = integerRangeFromMetadata(expression);
    if (!metadata.isEmpty()) return metadata;
    return integerRangeOf(expression, {});
}

bool annotateMirIntegerRanges(MirModule& module) {
    clearMirIntegerRanges(module);

    const auto constants = integerConstants(module);
    const auto modularMultiply = modularMultiplySummaries(module, constants);
    const auto mutableGlobals = mutableIntegerGlobals(module);
    const auto reachable = reachableFunctions(module);
    std::unordered_map<std::string, FunctionSummary> summaries;
    for (const MirFunction& function : module.functions) {
        FunctionSummary summary;
        summary.parameters.reserve(function.params.size());
        for (const ParameterInfo& parameter : function.params) {
            summary.parameters.push_back(isIntegerType(parameter.type)
                                             ? IntegerRange::empty(
                                                   mirIntegerBitWidth(parameter.type))
                                             : IntegerRange::empty());
        }
        summary.returned = isIntegerType(function.returnType)
                               ? IntegerRange::empty(
                                     mirIntegerBitWidth(function.returnType))
                               : IntegerRange::empty();
        if (function.entryPoint || reachable.find(function.name) == reachable.end()) {
            for (std::size_t index = 0; index < function.params.size(); ++index) {
                if (isIntegerType(function.params[index].type)) {
                    summary.parameters[index] =
                        mirIntegerTypeRange(function.params[index].type);
                }
            }
        }
        summaries[function.name] = std::move(summary);
    }

    for (int iteration = 0; iteration < 20; ++iteration) {
        std::unordered_map<std::string, std::vector<IntegerRange>> incoming;
        for (const MirFunction& function : module.functions) {
            incoming[function.name] = summaries[function.name].parameters;
        }
        for (MirFunction& function : module.functions) {
            if (reachable.find(function.name) == reachable.end()) continue;
            if (!function.entryPoint && hasUndiscoveredIntegerParameter(
                                            function, summaries[function.name])) {
                continue;
            }
            FlowState state = initialFunctionState(function, summaries[function.name]);
            AnalysisContext context{constants, summaries, &incoming};
            context.mutableGlobals = &mutableGlobals;
            context.modularMultiply = &modularMultiply;
            if (function.body) analyzeStatement(*function.body, state, context);
        }
        bool changed = false;
        for (MirFunction& function : module.functions) {
            FunctionSummary& summary = summaries[function.name];
            for (std::size_t index = 0; index < summary.parameters.size(); ++index) {
                IntegerRange next = incoming[function.name][index];
                if (iteration >= 6) next = widenedSummary(summary.parameters[index], next);
                if (!sameRange(summary.parameters[index], next)) {
                    summary.parameters[index] = next;
                    changed = true;
                }
            }
        }
        if (!changed) break;
    }

    for (int iteration = 0; iteration < 20; ++iteration) {
        bool changed = false;
        for (MirFunction& function : module.functions) {
            if (reachable.find(function.name) == reachable.end()) continue;
            if (!function.entryPoint && hasUndiscoveredIntegerParameter(
                                            function, summaries[function.name])) {
                continue;
            }
            FlowState state = initialFunctionState(function, summaries[function.name]);
            AnalysisContext context{constants, summaries};
            context.mutableGlobals = &mutableGlobals;
            context.modularMultiply = &modularMultiply;
            if (function.body) analyzeStatement(*function.body, state, context);
            IntegerRange next = joinIntegerRanges(summaries[function.name].returned,
                                                  context.returned);
            if (iteration >= 6) {
                next = widenedSummary(summaries[function.name].returned, next);
            }
            if (!sameRange(summaries[function.name].returned, next)) {
                summaries[function.name].returned = next;
                changed = true;
            }
        }
        if (!changed) break;
    }

    bool annotated = false;
    for (MirFunction& function : module.functions) {
        FunctionSummary& summary = summaries[function.name];
        for (std::size_t index = 0; index < function.params.size(); ++index) {
            if (!isIntegerType(function.params[index].type)) continue;
            IntegerRange range = summary.parameters[index];
            if (range.isEmpty()) range = mirIntegerTypeRange(function.params[index].type);
            if (range.isBounded()) {
                function.metadata["range_parameter_" + std::to_string(index) +
                                  "_lower"] = std::to_string(range.lower);
                function.metadata["range_parameter_" + std::to_string(index) +
                                  "_upper"] = std::to_string(range.upper);
                if (range.isNonnegative()) {
                    function.metadata["nonnegative_parameter_" +
                                      std::to_string(index)] = "true";
                }
                annotated = true;
            }
        }
        if (summary.returned.isBounded()) {
            function.metadata["range_return_lower"] =
                std::to_string(summary.returned.lower);
            function.metadata["range_return_upper"] =
                std::to_string(summary.returned.upper);
            if (summary.returned.isNonnegative()) {
                function.metadata["nonnegative_return"] = "true";
            }
            annotated = true;
        }
        FlowState state = initialFunctionState(function, summary);
        AnalysisContext context{constants, summaries, nullptr,
                                IntegerRange::empty(), nullptr, nullptr, true};
        context.mutableGlobals = &mutableGlobals;
        context.modularMultiply = &modularMultiply;
        if (function.body) analyzeStatement(*function.body, state, context);
    }
    return annotated;
}

void clearMirIntegerRanges(MirModule& module) {
    for (MirFunction& function : module.functions) {
        clearRangeMetadataStatement(function.body.get());
        for (auto iterator = function.metadata.begin();
             iterator != function.metadata.end();) {
            if (iterator->first.rfind("range_parameter_", 0) == 0 ||
                iterator->first.rfind("range_return_", 0) == 0 ||
                iterator->first.rfind("nonnegative_parameter_", 0) == 0 ||
                iterator->first == "nonnegative_return") {
                iterator = function.metadata.erase(iterator);
            } else {
                ++iterator;
            }
        }
    }
}

}  // namespace mc::mir_detail
