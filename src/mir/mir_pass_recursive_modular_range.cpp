#include "mir_pass_support.h"

#include <limits>
#include <optional>

namespace mc::mir_detail {
namespace {

struct Interval {
    std::int64_t lower = 0;
    std::int64_t upper = 0;
};

struct RecursiveCoverage {
    std::string array;
    std::string offset;
    std::string extent;
    std::int64_t modulus = 0;
};

bool isScalarLoadNamed(const MirExpr& expression, const std::string& name) {
    return expression.kind == MirExprKind::Load && expression.address &&
           expression.address->indices.empty() && expression.address->name == name;
}

bool isIntegerConstant(const MirExpr& expression, std::int64_t value) {
    return isScalarConst(expression) && intValue(expression) == value;
}

std::optional<std::int64_t> constantValue(
    const MirExpr& expression,
    const std::unordered_map<std::string, std::int64_t>& constants) {
    if (isScalarConst(expression)) return intValue(expression);
    if (expression.kind == MirExprKind::Load && expression.address &&
        expression.address->indices.empty()) {
        auto found = constants.find(expression.address->name);
        if (found != constants.end()) return found->second;
    }
    return std::nullopt;
}

MirExprPtr extentHalf(SourceLocation location, const std::string& extent) {
    return makeBinaryExpr(location, "/",
                          makeScalarLoad(location, extent, Type::intType()),
                          makeIntConst(location, 2));
}

MirExprPtr offsetHalf(SourceLocation location, const std::string& offset,
                      const std::string& extent) {
    return makeBinaryExpr(
        location, "+", makeScalarLoad(location, offset, Type::intType()),
        extentHalf(location, extent));
}

bool isAddressValue(const MirExpr& expression, const std::string& name) {
    return expression.kind == MirExprKind::Address && expression.address &&
           expression.address->name == name && expression.address->indices.empty();
}

bool containsReturn(const MirStmt& statement) {
    if (statement.kind == MirStmtKind::Return) return true;
    if (statement.thenStmt && containsReturn(*statement.thenStmt)) return true;
    if (statement.elseStmt && containsReturn(*statement.elseStmt)) return true;
    if (statement.body && containsReturn(*statement.body)) return true;
    for (const MirStmtPtr& child : statement.statements) {
        if (containsReturn(*child)) return true;
    }
    return false;
}

bool hasUnitBaseCase(const MirFunction& function, const std::string& extent) {
    if (!function.body || function.body->kind != MirStmtKind::Block) return false;
    for (const MirStmtPtr& statement : function.body->statements) {
        if (statement->kind != MirStmtKind::If || !statement->condition ||
            !statement->thenStmt || !containsReturn(*statement->thenStmt)) {
            continue;
        }
        const MirExpr& condition = *statement->condition;
        if (condition.kind != MirExprKind::Binary || condition.op != "==" ||
            condition.operands.size() != 2) {
            continue;
        }
        if ((isScalarLoadNamed(*condition.operands[0], extent) &&
             isIntegerConstant(*condition.operands[1], 1)) ||
            (isScalarLoadNamed(*condition.operands[1], extent) &&
             isIntegerConstant(*condition.operands[0], 1))) {
            return true;
        }
    }
    return false;
}

const MirExpr* directCall(const MirStmt& statement,
                          const std::string& callee) {
    if (statement.kind != MirStmtKind::Eval || !statement.expr ||
        statement.expr->kind != MirExprKind::Call ||
        statement.expr->callee != callee) {
        return nullptr;
    }
    return statement.expr.get();
}

bool callMatchesHalf(const MirExpr& call, std::size_t arrayParameter,
                     std::size_t offsetParameter, std::size_t extentParameter,
                     const RecursiveCoverage& coverage, bool upperHalf) {
    if (call.operands.size() <=
        std::max({arrayParameter, offsetParameter, extentParameter})) {
        return false;
    }
    if (!isAddressValue(*call.operands[arrayParameter], coverage.array)) {
        return false;
    }
    MirExprPtr expectedExtent = extentHalf(call.loc, coverage.extent);
    if (!sameVectorExpr(*call.operands[extentParameter], *expectedExtent)) {
        return false;
    }
    MirExprPtr expectedOffset =
        upperHalf ? offsetHalf(call.loc, coverage.offset, coverage.extent)
                  : makeScalarLoad(call.loc, coverage.offset, Type::intType());
    return sameVectorExpr(*call.operands[offsetParameter], *expectedOffset);
}

bool noUnsafeStatementBetween(const MirStmt& statement,
                              const std::string& array) {
    if (statement.kind == MirStmtKind::Store && statement.address &&
        statement.address->name == array && !statement.address->indices.empty()) {
        return false;
    }
    auto addressHasEffects = [](const MirAddress* address) {
        return address &&
               std::any_of(address->indices.begin(), address->indices.end(),
                           [](const MirExprPtr& index) {
                               return exprHasSideEffects(*index);
                           });
    };
    if (addressHasEffects(statement.address.get()) ||
        addressHasEffects(statement.sourceAddress.get()) ||
        addressHasEffects(statement.coefficientAddress.get())) {
        return false;
    }
    if ((statement.expr && exprHasSideEffects(*statement.expr)) ||
        (statement.secondaryExpr &&
         exprHasSideEffects(*statement.secondaryExpr)) ||
        (statement.condition && exprHasSideEffects(*statement.condition)) ||
        (statement.local.init && statement.local.init->expr &&
         exprHasSideEffects(*statement.local.init->expr))) {
        return false;
    }
    if (statement.thenStmt &&
        !noUnsafeStatementBetween(*statement.thenStmt, array)) {
        return false;
    }
    if (statement.elseStmt &&
        !noUnsafeStatementBetween(*statement.elseStmt, array)) {
        return false;
    }
    if (statement.body &&
        !noUnsafeStatementBetween(*statement.body, array)) {
        return false;
    }
    return std::all_of(
        statement.statements.begin(), statement.statements.end(),
        [&](const MirStmtPtr& child) {
            return noUnsafeStatementBetween(*child, array);
        });
}

bool matchInductionLoop(const MirStmt& loop, const std::string& extent,
                        std::string& induction) {
    if (loop.kind != MirStmtKind::While || !loop.condition || !loop.body ||
        loop.body->kind != MirStmtKind::Block) {
        return false;
    }
    const MirExpr& condition = *loop.condition;
    if (condition.kind != MirExprKind::Binary || condition.op != "<" ||
        condition.operands.size() != 2 ||
        condition.operands[0]->kind != MirExprKind::Load ||
        !condition.operands[0]->address ||
        !condition.operands[0]->address->indices.empty()) {
        return false;
    }
    MirExprPtr expectedUpper = extentHalf(condition.loc, extent);
    if (!sameVectorExpr(*condition.operands[1], *expectedUpper)) return false;
    induction = condition.operands[0]->address->name;

    std::size_t updates = 0;
    for (const MirStmtPtr& statement : loop.body->statements) {
        if (statement->kind != MirStmtKind::Store || !statement->address ||
            statement->address->name != induction ||
            !statement->address->indices.empty() || !statement->expr ||
            statement->expr->kind != MirExprKind::Binary ||
            statement->expr->op != "+" ||
            statement->expr->operands.size() != 2) {
            continue;
        }
        const bool forward =
            isScalarLoadNamed(*statement->expr->operands[0], induction) &&
            isIntegerConstant(*statement->expr->operands[1], 1);
        const bool reverse =
            isScalarLoadNamed(*statement->expr->operands[1], induction) &&
            isIntegerConstant(*statement->expr->operands[0], 1);
        updates += forward || reverse;
    }
    return updates == 1;
}

MirExprPtr lowerIndex(SourceLocation location, const RecursiveCoverage& coverage,
                      const std::string& induction) {
    return makeBinaryExpr(
        location, "+",
        makeScalarLoad(location, coverage.offset, Type::intType()),
        makeScalarLoad(location, induction, Type::intType()));
}

MirExprPtr upperIndex(SourceLocation location, const RecursiveCoverage& coverage,
                      const std::string& induction) {
    return makeBinaryExpr(location, "+",
                          lowerIndex(location, coverage, induction),
                          extentHalf(location, coverage.extent));
}

bool isCoveredArrayLoad(const MirExpr& expression,
                        const RecursiveCoverage& coverage,
                        const std::string& induction) {
    if (expression.kind != MirExprKind::Load || !expression.address ||
        expression.address->name != coverage.array ||
        expression.address->indices.size() != 1) {
        return false;
    }
    MirExprPtr expectedLower = lowerIndex(expression.loc, coverage, induction);
    MirExprPtr expectedUpper = upperIndex(expression.loc, coverage, induction);
    return sameVectorExpr(*expression.address->indices[0], *expectedLower) ||
           sameVectorExpr(*expression.address->indices[0], *expectedUpper);
}

bool intervalForExpression(
    const MirExpr& expression,
    const std::unordered_map<std::string, Interval>& scalarRanges,
    const std::unordered_map<std::string, std::int64_t>& constants,
    Interval& result) {
    if (std::optional<std::int64_t> value =
            constantValue(expression, constants)) {
        result = {*value, *value};
        return true;
    }
    if (expression.kind == MirExprKind::Load && expression.address &&
        expression.address->indices.empty()) {
        auto found = scalarRanges.find(expression.address->name);
        if (found == scalarRanges.end()) return false;
        result = found->second;
        return true;
    }
    if (expression.kind == MirExprKind::WideMulMod &&
        expression.operands.size() == 3) {
        std::optional<std::int64_t> value =
            constantValue(*expression.operands[2], constants);
        if (!value) return false;
        const std::int64_t modulus = std::abs(*value);
        if (modulus == 0) return false;
        auto operandNonnegative = [&](const MirExpr& operand) {
            if (operand.metadata.find("proven_nonnegative") !=
                    operand.metadata.end() &&
                operand.metadata.at("proven_nonnegative") == "true") {
                return true;
            }
            Interval operandRange;
            return intervalForExpression(operand, scalarRanges, constants,
                                         operandRange) &&
                   operandRange.lower >= 0;
        };
        const bool nonnegative =
            *value > 0 && operandNonnegative(*expression.operands[0]) &&
            operandNonnegative(*expression.operands[1]);
        result = {nonnegative ? 0 : -modulus + 1, modulus - 1};
        return true;
    }
    if (expression.kind == MirExprKind::Select &&
        expression.operands.size() == 3) {
        Interval thenRange;
        Interval elseRange;
        if (!intervalForExpression(*expression.operands[1], scalarRanges,
                                   constants, thenRange) ||
            !intervalForExpression(*expression.operands[2], scalarRanges,
                                   constants, elseRange)) {
            return false;
        }
        result = {std::min(thenRange.lower, elseRange.lower),
                  std::max(thenRange.upper, elseRange.upper)};
        return true;
    }
    if (expression.kind != MirExprKind::Binary ||
        expression.operands.size() != 2) {
        return false;
    }
    if (expression.op == "%") {
        std::optional<std::int64_t> value =
            constantValue(*expression.operands[1], constants);
        if (!value) return false;
        const std::int64_t modulus = std::abs(*value);
        if (modulus == 0) return false;
        result = {-modulus + 1, modulus - 1};
        return true;
    }
    if (expression.op != "+" && expression.op != "-") return false;
    Interval lhs;
    Interval rhs;
    if (!intervalForExpression(*expression.operands[0], scalarRanges, constants,
                               lhs) ||
        !intervalForExpression(*expression.operands[1], scalarRanges, constants,
                               rhs)) {
        return false;
    }
    if (expression.op == "+") {
        result = {lhs.lower + rhs.lower, lhs.upper + rhs.upper};
    } else {
        result = {lhs.lower - rhs.upper, lhs.upper - rhs.lower};
    }
    // The source operation is still evaluated in i32 before correction.  Values
    // outside the i32 interval describe only executions where that source
    // operation already overflowed; they do not invalidate the range proof for
    // defined executions.
    return true;
}

bool expressionContainsIndexedLoad(const MirExpr& expression) {
    if (expression.kind == MirExprKind::Load && expression.address &&
        !expression.address->indices.empty()) {
        return true;
    }
    if (expression.address) {
        for (const MirExprPtr& index : expression.address->indices) {
            if (expressionContainsIndexedLoad(*index)) return true;
        }
    }
    for (const MirExprPtr& operand : expression.operands) {
        if (expressionContainsIndexedLoad(*operand)) return true;
    }
    return false;
}

bool expressionContainsWideMulMod(const MirExpr& expression) {
    if (expression.kind == MirExprKind::WideMulMod) return true;
    for (const MirExprPtr& operand : expression.operands) {
        if (expressionContainsWideMulMod(*operand)) return true;
    }
    return false;
}

std::size_t expressionSize(const MirExpr& expression) {
    std::size_t size = 1;
    for (const MirExprPtr& operand : expression.operands) {
        size += expressionSize(*operand);
    }
    return size;
}

std::size_t countEquivalentExpressions(const MirExpr& expression,
                                       const MirExpr& candidate) {
    std::size_t count = sameVectorExpr(expression, candidate) ? 1 : 0;
    for (const MirExprPtr& operand : expression.operands) {
        count += countEquivalentExpressions(*operand, candidate);
    }
    return count;
}

void chooseRepeatedPureExpression(
    const MirExpr& expression, const std::vector<const MirExpr*>& roots,
    const MirExpr*& best, std::size_t& bestSize) {
    if (expressionContainsWideMulMod(expression) &&
        !expressionContainsIndexedLoad(expression) &&
        !exprHasSideEffects(expression)) {
        std::size_t occurrences = 0;
        for (const MirExpr* root : roots) {
            occurrences += countEquivalentExpressions(*root, expression);
        }
        const std::size_t size = expressionSize(expression);
        if (occurrences >= 2 && size > bestSize) {
            best = &expression;
            bestSize = size;
        }
    }
    for (const MirExprPtr& operand : expression.operands) {
        chooseRepeatedPureExpression(*operand, roots, best, bestSize);
    }
}

void replaceEquivalentExpression(MirExprPtr& expression,
                                 const MirExpr& candidate,
                                 const std::string& temporary) {
    if (!expression) return;
    if (sameVectorExpr(*expression, candidate)) {
        SourceLocation location = expression->loc;
        expression =
            makeScalarLoad(location, temporary, Type::intType());
        expression->metadata["loop_pure_cse"] = "recursive_modular_range";
        return;
    }
    if (expression->address) {
        for (MirExprPtr& index : expression->address->indices) {
            replaceEquivalentExpression(index, candidate, temporary);
        }
    }
    for (MirExprPtr& operand : expression->operands) {
        replaceEquivalentExpression(operand, candidate, temporary);
    }
}

bool materializeRepeatedLoopExpression(MirStmt& loop,
                                       const RecursiveCoverage& coverage,
                                       std::set<std::string>& names,
                                       std::size_t& nextTemporary) {
    if (!loop.body || loop.body->kind != MirStmtKind::Block) return false;
    std::vector<const MirExpr*> roots;
    std::size_t firstStore = loop.body->statements.size();
    for (std::size_t index = 0; index < loop.body->statements.size(); ++index) {
        const MirStmt& statement = *loop.body->statements[index];
        if (statement.kind != MirStmtKind::Store || !statement.address ||
            statement.address->name != coverage.array ||
            statement.address->indices.empty() || !statement.expr ||
            statement.expr->kind != MirExprKind::Binary ||
            statement.expr->op != "%" || statement.expr->operands.size() != 2) {
            continue;
        }
        firstStore = std::min(firstStore, index);
        roots.push_back(statement.expr->operands[0].get());
    }
    if (roots.size() < 2) return false;

    const MirExpr* candidate = nullptr;
    std::size_t bestSize = 0;
    for (const MirExpr* root : roots) {
        chooseRepeatedPureExpression(*root, roots, candidate, bestSize);
    }
    if (!candidate || firstStore == loop.body->statements.size()) return false;

    std::string temporary;
    do {
        temporary = "__macrohard_loop_pure_cse_" +
                    std::to_string(nextTemporary++);
    } while (!names.insert(temporary).second);
    MirExprPtr pattern = cloneMirExpr(*candidate);
    MirExprPtr value = cloneMirExpr(*pattern);
    SourceLocation location = candidate->loc;
    for (MirStmtPtr& statement : loop.body->statements) {
        if (statement->expr) {
            replaceEquivalentExpression(statement->expr, *pattern, temporary);
        }
    }
    MirStmtPtr local = makeInitializedScalarLocal(
        location, temporary, Type::intType(), std::move(value));
    local->metadata["loop_pure_cse"] = "recursive_modular_range";
    loop.body->statements.insert(loop.body->statements.begin() +
                                     static_cast<std::ptrdiff_t>(firstStore),
                                 std::move(local));
    return true;
}

MirExprPtr makeUpperCorrection(SourceLocation location, MirExprPtr value,
                               std::int64_t modulus) {
    auto result = std::make_unique<MirExpr>();
    result->kind = MirExprKind::Select;
    result->loc = location;
    result->type = Type::intType();
    result->metadata["recursive_modular_range"] = "upper_correction";
    result->operands.push_back(makeBinaryExpr(
        location, ">=", cloneMirExpr(*value), makeIntConst(location, modulus)));
    result->operands.push_back(makeBinaryExpr(
        location, "-", cloneMirExpr(*value), makeIntConst(location, modulus)));
    result->operands.push_back(std::move(value));
    return result;
}

MirExprPtr makeLowerCorrection(SourceLocation location, MirExprPtr value,
                               std::int64_t modulus) {
    auto result = std::make_unique<MirExpr>();
    result->kind = MirExprKind::Select;
    result->loc = location;
    result->type = Type::intType();
    result->metadata["recursive_modular_range"] = "lower_correction";
    result->operands.push_back(makeBinaryExpr(
        location, "<=", cloneMirExpr(*value), makeIntConst(location, -modulus)));
    result->operands.push_back(makeBinaryExpr(
        location, "+", cloneMirExpr(*value), makeIntConst(location, modulus)));
    result->operands.push_back(std::move(value));
    return result;
}

void updateUpperBound(Interval& interval, std::int64_t modulus) {
    if (interval.lower >= modulus) {
        interval.lower -= modulus;
    }
    interval.upper = std::max(modulus - 1, interval.upper - modulus);
}

void updateLowerBound(Interval& interval, std::int64_t modulus) {
    interval.lower = std::min(-modulus + 1, interval.lower + modulus);
    if (interval.upper <= -modulus) {
        interval.upper += modulus;
    }
}

bool reduceRemainderStore(MirStmtPtr& statement,
                          const RecursiveCoverage& coverage,
                          const std::string& induction,
                          std::unordered_map<std::string, Interval>& ranges,
                          const std::unordered_map<std::string, std::int64_t>&
                              constants,
                          std::set<std::string>& names,
                          std::size_t& nextTemporary) {
    if (!statement || statement->kind != MirStmtKind::Store ||
        !statement->address ||
        statement->address->name != coverage.array ||
        statement->address->indices.size() != 1 || !statement->expr ||
        statement->expr->kind != MirExprKind::Binary ||
        statement->expr->op != "%" || statement->expr->operands.size() != 2 ||
        constantValue(*statement->expr->operands[1], constants) !=
            coverage.modulus) {
        return false;
    }
    MirExprPtr expectedLower = lowerIndex(statement->loc, coverage, induction);
    MirExprPtr expectedUpper = upperIndex(statement->loc, coverage, induction);
    if (!sameVectorExpr(*statement->address->indices[0], *expectedLower) &&
        !sameVectorExpr(*statement->address->indices[0], *expectedUpper)) {
        return false;
    }

    Interval interval;
    if (!intervalForExpression(*statement->expr->operands[0], ranges, constants,
                               interval) ||
        interval.lower <= -4 * coverage.modulus ||
        interval.upper >= 4 * coverage.modulus) {
        return false;
    }

    auto freshTemporary = [&]() {
        std::string name;
        do {
            name = "__macrohard_recursive_modular_value_" +
                   std::to_string(nextTemporary++);
        } while (!names.insert(name).second);
        return name;
    };
    const std::string temporary = freshTemporary();

    const SourceLocation location = statement->loc;
    MirExprPtr dividend = cloneMirExpr(*statement->expr->operands[0]);
    Interval remaining = interval;

    auto block = std::make_unique<MirStmt>();
    block->kind = MirStmtKind::Block;
    block->loc = location;
    block->metadata["recursive_modular_range"] = "signed_exact_correction";
    block->statements.push_back(makeInitializedScalarLocal(
        location, temporary, Type::intType(), std::move(dividend)));

    std::string current = temporary;
    while (remaining.upper >= coverage.modulus) {
        const std::string next = freshTemporary();
        MirExprPtr reduced = makeUpperCorrection(
            location, makeScalarLoad(location, current, Type::intType()),
            coverage.modulus);
        block->statements.push_back(makeInitializedScalarLocal(
            location, next, Type::intType(), std::move(reduced)));
        current = next;
        updateUpperBound(remaining, coverage.modulus);
    }
    while (remaining.lower <= -coverage.modulus) {
        const std::string next = freshTemporary();
        MirExprPtr reduced = makeLowerCorrection(
            location, makeScalarLoad(location, current, Type::intType()),
            coverage.modulus);
        block->statements.push_back(makeInitializedScalarLocal(
            location, next, Type::intType(), std::move(reduced)));
        current = next;
        updateLowerBound(remaining, coverage.modulus);
    }

    MirStmtPtr store = cloneMirStmt(*statement);
    store->expr = makeScalarLoad(location, current, Type::intType());
    store->metadata["recursive_modular_range"] = "signed_exact_correction";
    store->metadata["recursive_modular_input_range"] =
        std::to_string(interval.lower) + ":" + std::to_string(interval.upper);

    block->statements.push_back(std::move(store));
    statement = std::move(block);
    return true;
}

bool transformRecursiveLoop(MirStmtPtr& loop,
                            const RecursiveCoverage& coverage,
                            const std::unordered_map<std::string, std::int64_t>&
                                constants,
                            std::set<std::string>& names,
                            std::size_t& nextTemporary) {
    std::string induction;
    if (!loop || !matchInductionLoop(*loop, coverage.extent, induction) ||
        !loop->body || loop->body->kind != MirStmtKind::Block) {
        return false;
    }

    MirStmtPtr fast = cloneMirStmt(*loop);
    materializeRepeatedLoopExpression(*fast, coverage, names, nextTemporary);

    auto collectRanges =
        [&](const Interval& arrayRange,
            std::vector<std::string>* arrayLocals = nullptr) {
            std::unordered_map<std::string, Interval> ranges;
            for (MirStmtPtr& statement : fast->body->statements) {
                if (statement->kind != MirStmtKind::Local ||
                    !statement->local.type.isScalar() ||
                    !statement->local.init ||
                    statement->local.init->kind != MirInitKind::Expr ||
                    !statement->local.init->expr) {
                    continue;
                }
                if (isCoveredArrayLoad(*statement->local.init->expr, coverage,
                                       induction)) {
                    ranges[statement->local.name] = arrayRange;
                    if (arrayLocals) arrayLocals->push_back(statement->local.name);
                    continue;
                }
                Interval localRange;
                if (intervalForExpression(*statement->local.init->expr, ranges,
                                          constants, localRange)) {
                    ranges[statement->local.name] = localRange;
                }
            }
            return ranges;
        };

    std::vector<std::size_t> targetIndices;
    for (std::size_t index = 0; index < fast->body->statements.size(); ++index) {
        const MirStmt& statement = *fast->body->statements[index];
        if (statement.kind == MirStmtKind::Store && statement.address &&
            statement.address->name == coverage.array &&
            !statement.address->indices.empty()) {
            targetIndices.push_back(index);
        }
    }
    if (targetIndices.size() < 2) return false;
    for (std::size_t index = 1; index < targetIndices.size(); ++index) {
        if (targetIndices[index] != targetIndices.front() + index) return false;
    }

    std::vector<std::string> arrayLocals;
    auto signedRanges =
        collectRanges({-coverage.modulus + 1, coverage.modulus - 1},
                      &arrayLocals);
    auto canonicalRanges = collectRanges({0, coverage.modulus - 1});
    if (arrayLocals.empty()) return false;

    auto signedBlock = std::make_unique<MirStmt>();
    signedBlock->kind = MirStmtKind::Block;
    signedBlock->loc = fast->loc;
    signedBlock->metadata["recursive_modular_domain"] = "signed";
    auto canonicalBlock = std::make_unique<MirStmt>();
    canonicalBlock->kind = MirStmtKind::Block;
    canonicalBlock->loc = fast->loc;
    canonicalBlock->metadata["recursive_modular_domain"] = "nonnegative";

    std::size_t signedTransformed = 0;
    std::size_t canonicalTransformed = 0;
    for (std::size_t index : targetIndices) {
        MirStmtPtr signedStore = cloneMirStmt(*fast->body->statements[index]);
        MirStmtPtr canonicalStore = cloneMirStmt(*fast->body->statements[index]);
        signedTransformed += reduceRemainderStore(
            signedStore, coverage, induction, signedRanges, constants, names,
            nextTemporary);
        canonicalTransformed += reduceRemainderStore(
            canonicalStore, coverage, induction, canonicalRanges, constants, names,
            nextTemporary);
        signedBlock->statements.push_back(std::move(signedStore));
        canonicalBlock->statements.push_back(std::move(canonicalStore));
    }
    if (signedTransformed != targetIndices.size() ||
        canonicalTransformed != targetIndices.size()) {
        return false;
    }

    MirExprPtr nonnegative;
    for (const std::string& local : arrayLocals) {
        MirExprPtr check = makeBinaryExpr(
            fast->loc, ">=", makeScalarLoad(fast->loc, local, Type::intType()),
            makeIntConst(fast->loc, 0));
        nonnegative =
            nonnegative
                ? makeBinaryExpr(fast->loc, "&&", std::move(nonnegative),
                                 std::move(check))
                : std::move(check);
    }
    auto domainVersion = std::make_unique<MirStmt>();
    domainVersion->kind = MirStmtKind::If;
    domainVersion->loc = fast->loc;
    domainVersion->condition = std::move(nonnegative);
    domainVersion->thenStmt = std::move(canonicalBlock);
    domainVersion->elseStmt = std::move(signedBlock);
    domainVersion->metadata["recursive_modular_domain"] =
        "runtime_nonnegative_elements";

    const std::size_t firstTarget = targetIndices.front();
    const std::size_t afterTargets = targetIndices.back() + 1;
    fast->body->statements.erase(fast->body->statements.begin() +
                                     static_cast<std::ptrdiff_t>(firstTarget),
                                 fast->body->statements.begin() +
                                     static_cast<std::ptrdiff_t>(afterTargets));
    fast->body->statements.insert(
        fast->body->statements.begin() +
            static_cast<std::ptrdiff_t>(firstTarget),
        std::move(domainVersion));

    const SourceLocation location = loop->loc;
    MirExprPtr extent =
        makeScalarLoad(location, coverage.extent, Type::intType());
    MirExprPtr positiveSize = makeBinaryExpr(
        location, ">", cloneMirExpr(*extent), makeIntConst(location, 2));
    MirExprPtr predecessor = makeBinaryExpr(
        location, "-", cloneMirExpr(*extent), makeIntConst(location, 1));
    MirExprPtr powerOfTwo = makeBinaryExpr(
        location, "==",
        makeBinaryExpr(location, "&", cloneMirExpr(*extent),
                       std::move(predecessor)),
        makeIntConst(location, 0));

    const bool resetGeneratedInduction =
        loop->metadata["generated_induction_proof"] ==
        "zero_based_unit_stride";
    MirStmtPtr fallback = std::move(loop);
    auto makeVersionArm = [&](MirStmtPtr arm) {
        if (!resetGeneratedInduction) return arm;
        auto block = std::make_unique<MirStmt>();
        block->kind = MirStmtKind::Block;
        block->loc = location;
        block->metadata["generated_induction_proof"] =
            "zero_based_unit_stride";
        block->statements.push_back(makeScalarStore(
            location, induction, Type::intType(), makeIntConst(location, 0)));
        block->statements.push_back(std::move(arm));
        return block;
    };
    auto version = std::make_unique<MirStmt>();
    version->kind = MirStmtKind::If;
    version->loc = location;
    version->condition =
        makeBinaryExpr(location, "&&", std::move(positiveSize),
                       std::move(powerOfTwo));
    version->thenStmt = makeVersionArm(std::move(fast));
    version->elseStmt = makeVersionArm(std::move(fallback));
    version->metadata["recursive_modular_range"] =
        "power_of_two_recursive_coverage";
    version->metadata["recursive_modular_modulus"] =
        std::to_string(coverage.modulus);
    loop = std::move(version);
    return true;
}

bool transformCoveredLoopInStatement(
    MirStmtPtr& statement, RecursiveCoverage coverage,
    const std::unordered_map<std::string, std::int64_t>& constants,
    std::set<std::string>& names, std::size_t& nextTemporary) {
    if (!statement) return false;
    if (statement->kind == MirStmtKind::While && statement->body &&
        statement->body->kind == MirStmtKind::Block) {
        std::int64_t modulus = 0;
        bool consistent = true;
        for (const MirStmtPtr& child : statement->body->statements) {
            if (child->kind != MirStmtKind::Store || !child->address ||
                child->address->name != coverage.array ||
                child->address->indices.empty()) {
                continue;
            }
            if (!child->expr || child->expr->kind != MirExprKind::Binary ||
                child->expr->op != "%" || child->expr->operands.size() != 2) {
                consistent = false;
                break;
            }
            std::optional<std::int64_t> value =
                constantValue(*child->expr->operands[1], constants);
            if (!value || *value <= 0 ||
                *value > std::numeric_limits<std::int32_t>::max() ||
                (modulus != 0 && *value != modulus)) {
                consistent = false;
                break;
            }
            modulus = *value;
        }
        if (consistent && modulus != 0) {
            coverage.modulus = modulus;
            if (transformRecursiveLoop(statement, coverage, constants, names,
                                       nextTemporary)) {
                return true;
            }
        }
        return false;
    }
    if (statement->kind == MirStmtKind::Block) {
        for (MirStmtPtr& child : statement->statements) {
            if (transformCoveredLoopInStatement(child, coverage, constants,
                                                names, nextTemporary)) {
                return true;
            }
            if (!noUnsafeStatementBetween(*child, coverage.array)) return false;
        }
        return false;
    }
    if (statement->kind == MirStmtKind::If) {
        if (!statement->condition ||
            exprHasSideEffects(*statement->condition)) {
            return false;
        }
        if (transformCoveredLoopInStatement(statement->thenStmt, coverage,
                                            constants, names, nextTemporary)) {
            return true;
        }
        return transformCoveredLoopInStatement(
            statement->elseStmt, coverage, constants, names, nextTemporary);
    }
    return false;
}

bool findCoverageAndTransform(MirFunction& function,
                              const std::unordered_map<std::string,
                                                       std::int64_t>& constants,
                              std::set<std::string>& names,
                              std::size_t& nextTemporary) {
    if (!function.body || function.body->kind != MirStmtKind::Block) return false;
    for (std::size_t arrayParameter = 0;
         arrayParameter < function.params.size(); ++arrayParameter) {
        if (!function.params[arrayParameter].type.isArray()) continue;
        for (std::size_t extentParameter = 0;
             extentParameter < function.params.size(); ++extentParameter) {
            if (extentParameter == arrayParameter ||
                !function.params[extentParameter].type.isScalar()) {
                continue;
            }
            const std::string& extent = function.params[extentParameter].name;
            if (!hasUnitBaseCase(function, extent)) continue;
            for (std::size_t offsetParameter = 0;
                 offsetParameter < function.params.size(); ++offsetParameter) {
                if (offsetParameter == arrayParameter ||
                    offsetParameter == extentParameter ||
                    !function.params[offsetParameter].type.isScalar()) {
                    continue;
                }
                RecursiveCoverage coverage{function.params[arrayParameter].name,
                                           function.params[offsetParameter].name,
                                           extent, 0};
                std::size_t lowerCall = function.body->statements.size();
                std::size_t upperCall = function.body->statements.size();
                for (std::size_t index = 0;
                     index < function.body->statements.size(); ++index) {
                    const MirExpr* call =
                        directCall(*function.body->statements[index], function.name);
                    if (!call) continue;
                    if (callMatchesHalf(*call, arrayParameter, offsetParameter,
                                        extentParameter, coverage, false)) {
                        lowerCall = index;
                    }
                    if (callMatchesHalf(*call, arrayParameter, offsetParameter,
                                        extentParameter, coverage, true)) {
                        upperCall = index;
                    }
                }
                if (lowerCall == function.body->statements.size() ||
                    upperCall == function.body->statements.size()) {
                    continue;
                }
                const std::size_t lastCall = std::max(lowerCall, upperCall);
                for (std::size_t loopIndex = lastCall + 1;
                     loopIndex < function.body->statements.size(); ++loopIndex) {
                    bool safeGap = true;
                    for (std::size_t gap = lastCall + 1; gap < loopIndex; ++gap) {
                        safeGap &= noUnsafeStatementBetween(
                            *function.body->statements[gap], coverage.array);
                    }
                    if (!safeGap) break;

                    if (transformCoveredLoopInStatement(
                            function.body->statements[loopIndex], coverage,
                            constants, names, nextTemporary)) {
                        function.metadata["recursive_modular_range"] =
                            "signed_remainder_postcondition";
                        return true;
                    }
                }
            }
        }
    }
    return false;
}

class RecursiveModularRangePass final : public MirPass {
public:
    std::string name() const override { return "recursive-modular-range"; }

    bool run(MirModule& module) override {
        std::unordered_map<std::string, std::int64_t> constants;
        for (const MirDecl& global : module.globals) {
            if (global.isConst && global.type.isScalar() && global.init &&
                global.init->kind == MirInitKind::Expr && global.init->expr &&
                isScalarConst(*global.init->expr)) {
                constants[global.name] = intValue(*global.init->expr);
            }
        }
        std::set<std::string> names;
        for (const MirDecl& global : module.globals) names.insert(global.name);
        for (const MirFunction& function : module.functions) {
            names.insert(function.name);
            for (const ParameterInfo& parameter : function.params) {
                names.insert(parameter.name);
            }
            if (function.body) collectDeclaredNames(*function.body, names);
        }
        bool changed = false;
        std::size_t nextTemporary = 0;
        for (MirFunction& function : module.functions) {
            changed |= findCoverageAndTransform(function, constants, names,
                                                nextTemporary);
        }
        return changed;
    }
};

}  // namespace

MC_DEFINE_MIR_PASS_FACTORY(RecursiveModularRangePass)

}  // namespace mc::mir_detail
