#include "mir_pass_modular_domain.h"

#include <limits>

namespace mc::mir_detail::modular_domain {
namespace {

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

bool hasOnlyProvenScalarFallbackCalls(const MirStmt& statement) {
    std::vector<const MirExpr*> calls;
    collectCallExpressions(statement, calls);
    return std::all_of(calls.begin(), calls.end(), [](const MirExpr* call) {
        const auto inlined = call->metadata.find("modular_fastpath_inlined");
        const auto guarded = call->metadata.find("base_guarded");
        return call->type.isScalar() &&
               inlined != call->metadata.end() && inlined->second == "true" &&
               guarded != call->metadata.end() && guarded->second == "true" &&
               std::all_of(call->operands.begin(), call->operands.end(),
                           [](const MirExprPtr& operand) {
                               return operand->type.isScalar() &&
                                      !exprHasSideEffects(*operand);
                           });
    });
}

bool matchInductionLoop(const MirStmt& loop, const std::string& extent,
                        std::string& induction) {
    if (loop.kind != MirStmtKind::While || !loop.condition || !loop.body ||
        loop.body->kind != MirStmtKind::Block ||
        !hasOnlyProvenScalarFallbackCalls(loop)) {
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
    return updates == 1 && scalarStoreCount(loop, induction) == 1;
}

MirExprPtr lowerIndex(SourceLocation location, const Proof& proof,
                      const std::string& induction) {
    return makeBinaryExpr(
        location, "+",
        makeScalarLoad(location, proof.offset, Type::intType()),
        makeScalarLoad(location, induction, Type::intType()));
}

MirExprPtr upperIndex(SourceLocation location, const Proof& proof,
                      const std::string& induction) {
    return makeBinaryExpr(location, "+", lowerIndex(location, proof, induction),
                          extentHalf(location, proof.extent));
}

bool isCoveredArrayLoad(const MirExpr& expression, const Proof& proof,
                        const std::string& induction) {
    if (expression.kind != MirExprKind::Load || !expression.address ||
        expression.address->name != proof.array ||
        expression.address->indices.size() != 1) {
        return false;
    }
    MirExprPtr expectedLower = lowerIndex(expression.loc, proof, induction);
    MirExprPtr expectedUpper = upperIndex(expression.loc, proof, induction);
    return sameVectorExpr(*expression.address->indices[0], *expectedLower) ||
           sameVectorExpr(*expression.address->indices[0], *expectedUpper);
}

bool intervalForExpression(
    const MirExpr& expression,
    const std::unordered_map<std::string, Interval>& scalarRanges,
    const std::unordered_map<std::string, std::int64_t>& constants,
    Interval& result) {
    MirScalarRanges facts;
    for (const auto& [name, range] : scalarRanges) {
        facts[name] = IntegerRange::bounded(32, range.lower, range.upper);
    }
    for (const auto& [name, value] : constants) {
        facts[name] = IntegerRange::constant(32, value);
    }
    auto rangeWithFacts = [&](const MirExpr& operand) {
        const IntegerRange derived = integerRangeOf(operand, facts);
        const IntegerRange annotated = integerRangeOf(operand);
        if (annotated.isEmpty() || annotated.isTop()) return derived;
        if (derived.isEmpty() || derived.isTop()) return annotated;
        return intersectIntegerRanges(derived, annotated);
    };
    if (expression.kind == MirExprKind::Select &&
        expression.operands.size() == 3 &&
        expression.metadata.find("modular_fastpath") !=
            expression.metadata.end() &&
        expression.metadata.at("modular_fastpath") ==
            "proven_versioned_inline") {
        const MirExpr& fast = *expression.operands[1];
        const MirExpr& fallback = *expression.operands[2];
        const auto modulusMetadata =
            expression.metadata.find("modular_fastpath_modulus");
        const auto inlined =
            fallback.metadata.find("modular_fastpath_inlined");
        const auto guarded = fallback.metadata.find("base_guarded");
        const auto negativeDomain =
            fallback.metadata.find("modular_negative_domain");
        std::int64_t modulus = 0;
        if (modulusMetadata != expression.metadata.end() &&
            parseExactInt(modulusMetadata->second, modulus) && modulus > 0 &&
            fast.kind == MirExprKind::WideMulMod &&
            fast.operands.size() == 3) {
            const bool exactCallFallback =
                fallback.kind == MirExprKind::Call &&
                inlined != fallback.metadata.end() &&
                inlined->second == "true" && guarded != fallback.metadata.end() &&
                guarded->second == "true";
            const bool provenZeroFallback =
                isScalarConst(fallback) && intValue(fallback) == 0 &&
                negativeDomain != fallback.metadata.end() &&
                negativeDomain->second ==
                    "proved_zero_by_truncating_halving";
            if (!exactCallFallback && !provenZeroFallback) return false;
            const IntegerRange multiplicandRange =
                rangeWithFacts(*fast.operands[0]);
            const IntegerRange multiplierRange = rangeWithFacts(*fast.operands[1]);
            const bool nonnegative = multiplicandRange.isNonnegative() &&
                                     multiplierRange.isNonnegative();
            const bool canonicalOperands =
                multiplicandRange.isBounded() && multiplierRange.isBounded() &&
                multiplicandRange.lower >= 0 &&
                multiplicandRange.upper < modulus && multiplierRange.lower >= 0 &&
                multiplierRange.upper < modulus;
            result = ((provenZeroFallback && nonnegative) ||
                      (exactCallFallback && canonicalOperands))
                         ? Interval{0, modulus - 1}
                         : Interval{-modulus + 1, modulus - 1};
            return true;
        }
    }
    if (expression.kind == MirExprKind::Binary &&
        expression.operands.size() == 2) {
        Interval lhsInterval;
        Interval rhsInterval;
        if (intervalForExpression(*expression.operands[0], scalarRanges,
                                  constants, lhsInterval) &&
            intervalForExpression(*expression.operands[1], scalarRanges,
                                  constants, rhsInterval)) {
            const IntegerRange lhs = IntegerRange::bounded(
                32, lhsInterval.lower, lhsInterval.upper);
            const IntegerRange rhs = IntegerRange::bounded(
                32, rhsInterval.lower, rhsInterval.upper);
            IntegerRange combined = IntegerRange::top(32);
            if (expression.op == "+")
                combined = addIntegerRanges(lhs, rhs);
            else if (expression.op == "-")
                combined = subtractIntegerRanges(lhs, rhs);
            else if (expression.op == "*")
                combined = multiplyIntegerRanges(lhs, rhs);
            else if (expression.op == "/")
                combined = divideIntegerRanges(lhs, rhs);
            else if (expression.op == "%")
                combined = remainderIntegerRanges(lhs, rhs);
            else if (expression.op == "<<")
                combined = shiftLeftIntegerRange(lhs, rhs);
            else if (expression.op == ">>")
                combined = shiftRightIntegerRange(lhs, rhs);
            else if (expression.op == "&")
                combined = bitAndIntegerRanges(lhs, rhs);
            else if (expression.op == "|")
                combined = bitOrIntegerRanges(lhs, rhs);
            else if (expression.op == "^")
                combined = bitXorIntegerRanges(lhs, rhs);
            if (combined.isBounded()) {
                result = {combined.lower, combined.upper};
                return true;
            }
        }
    }
    const IntegerRange range = rangeWithFacts(expression);
    if (!range.isBounded()) return false;
    result = {range.lower, range.upper};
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
        expression = makeScalarLoad(location, temporary, Type::intType());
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

bool materializeRepeatedLoopExpression(MirStmt& loop, const Proof& proof,
                                       std::set<std::string>& names,
                                       std::size_t& nextTemporary) {
    if (!loop.body || loop.body->kind != MirStmtKind::Block) return false;
    std::vector<const MirExpr*> roots;
    std::size_t firstStore = loop.body->statements.size();
    for (std::size_t index = 0; index < loop.body->statements.size(); ++index) {
        const MirStmt& statement = *loop.body->statements[index];
        if (statement.kind != MirStmtKind::Store || !statement.address ||
            statement.address->name != proof.array ||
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
        temporary =
            "__macrohard_loop_pure_cse_" + std::to_string(nextTemporary++);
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
    loop.body->statements.insert(
        loop.body->statements.begin() +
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
    if (interval.lower >= modulus) interval.lower -= modulus;
    interval.upper = std::max(modulus - 1, interval.upper - modulus);
}

void updateLowerBound(Interval& interval, std::int64_t modulus) {
    interval.lower = std::min(-modulus + 1, interval.lower + modulus);
    if (interval.upper <= -modulus) interval.upper += modulus;
}

bool reduceRemainderStore(
    MirStmtPtr& statement, const Proof& proof, const std::string& induction,
    std::unordered_map<std::string, Interval>& ranges,
    const std::unordered_map<std::string, std::int64_t>& constants,
    std::set<std::string>& names, std::size_t& nextTemporary) {
    if (!statement || statement->kind != MirStmtKind::Store ||
        !statement->address || statement->address->name != proof.array ||
        statement->address->indices.size() != 1 || !statement->expr ||
        statement->expr->kind != MirExprKind::Binary ||
        statement->expr->op != "%" || statement->expr->operands.size() != 2 ||
        constantValue(*statement->expr->operands[1], constants) !=
            proof.modulus) {
        return false;
    }
    MirExprPtr expectedLower = lowerIndex(statement->loc, proof, induction);
    MirExprPtr expectedUpper = upperIndex(statement->loc, proof, induction);
    if (!sameVectorExpr(*statement->address->indices[0], *expectedLower) &&
        !sameVectorExpr(*statement->address->indices[0], *expectedUpper)) {
        return false;
    }

    Interval interval;
    if (!intervalForExpression(*statement->expr->operands[0], ranges,
                               constants, interval) ||
        interval.lower <= -4 * proof.modulus ||
        interval.upper >= 4 * proof.modulus) {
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
    while (remaining.upper >= proof.modulus) {
        const std::string next = freshTemporary();
        MirExprPtr reduced = makeUpperCorrection(
            location, makeScalarLoad(location, current, Type::intType()),
            proof.modulus);
        block->statements.push_back(makeInitializedScalarLocal(
            location, next, Type::intType(), std::move(reduced)));
        current = next;
        updateUpperBound(remaining, proof.modulus);
    }
    while (remaining.lower <= -proof.modulus) {
        const std::string next = freshTemporary();
        MirExprPtr reduced = makeLowerCorrection(
            location, makeScalarLoad(location, current, Type::intType()),
            proof.modulus);
        block->statements.push_back(makeInitializedScalarLocal(
            location, next, Type::intType(), std::move(reduced)));
        current = next;
        updateLowerBound(remaining, proof.modulus);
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

bool transformProvenLoop(
    MirStmtPtr& loop, const Proof& proof,
    const std::unordered_map<std::string, std::int64_t>& constants,
    std::set<std::string>& names, std::size_t& nextTemporary) {
    if (proof.accessPattern != "paired_contiguous_halves" ||
        proof.versionGuard != "positive_power_of_two_extent") {
        return false;
    }
    std::string induction;
    if (!loop || !matchInductionLoop(*loop, proof.extent, induction) ||
        !loop->body || loop->body->kind != MirStmtKind::Block) {
        return false;
    }
    std::set<std::string> loopReads;
    std::set<std::string> loopWrites;
    collectStmtReadsWrites(*loop, loopReads, loopWrites);
    if (loopWrites.count(proof.offset) != 0 ||
        loopWrites.count(proof.extent) != 0) {
        return false;
    }

    static constexpr const char* kConsumedProofMetadata[] = {
        "modular_domain_proof",
        "modular_domain_access_pattern",
        "modular_domain_version_guard",
        "modular_domain_array",
        "modular_domain_offset",
        "modular_domain_extent",
        "modular_domain_modulus",
    };
    auto clearConsumedProof = [](MirStmt& statement) {
        for (const char* key : kConsumedProofMetadata) {
            statement.metadata.erase(key);
        }
    };

    MirStmtPtr fast = cloneMirStmt(*loop);
    clearConsumedProof(*fast);
    materializeRepeatedLoopExpression(*fast, proof, names, nextTemporary);

    std::set<std::string> modularScalarGuards;
    std::function<void(const MirExpr&)> collectModularScalarGuards =
        [&](const MirExpr& expression) {
            const auto kind = expression.metadata.find("modular_fastpath");
            const auto encodedModulus =
                expression.metadata.find("modular_fastpath_modulus");
            if (expression.kind == MirExprKind::Select &&
                expression.operands.size() == 3 &&
                kind != expression.metadata.end() &&
                kind->second == "proven_versioned_inline" &&
                encodedModulus != expression.metadata.end()) {
                std::int64_t modulus = 0;
                if (parseExactInt(encodedModulus->second, modulus) &&
                    modulus == proof.modulus) {
                    const MirExpr& fast = *expression.operands[1];
                    const auto collectOperand = [&](std::size_t operandIndex) {
                        if (fast.kind != MirExprKind::WideMulMod ||
                            operandIndex >= fast.operands.size())
                            return;
                        const std::string* name =
                            scalarLoadName(fast.operands[operandIndex].get());
                        if (name) modularScalarGuards.insert(*name);
                    };
                    collectOperand(0);
                    collectOperand(1);
                }
            }
            for (const MirExprPtr& operand : expression.operands) {
                collectModularScalarGuards(*operand);
            }
        };
    std::function<void(const MirStmt&)> collectModularScalarGuardsInStmt =
        [&](const MirStmt& statement) {
            if (statement.local.init && statement.local.init->expr) {
                collectModularScalarGuards(*statement.local.init->expr);
            }
            if (statement.expr) collectModularScalarGuards(*statement.expr);
            if (statement.secondaryExpr) {
                collectModularScalarGuards(*statement.secondaryExpr);
            }
            if (statement.condition) {
                collectModularScalarGuards(*statement.condition);
            }
            if (statement.thenStmt) {
                collectModularScalarGuardsInStmt(*statement.thenStmt);
            }
            if (statement.elseStmt) {
                collectModularScalarGuardsInStmt(*statement.elseStmt);
            }
            if (statement.body) collectModularScalarGuardsInStmt(*statement.body);
            for (const MirStmtPtr& child : statement.statements) {
                collectModularScalarGuardsInStmt(*child);
            }
        };
    collectModularScalarGuardsInStmt(*fast->body);

    auto collectRanges = [&](const Interval& arrayRange,
                             bool assumeModularScalarsNonnegative,
                             std::vector<std::string>* arrayLocals = nullptr) {
        std::unordered_map<std::string, Interval> ranges;
        if (assumeModularScalarsNonnegative) {
            for (const std::string& name : modularScalarGuards) {
                ranges[name] = {0, std::numeric_limits<std::int32_t>::max()};
            }
        }
        for (MirStmtPtr& statement : fast->body->statements) {
            if (statement->kind != MirStmtKind::Local ||
                !statement->local.type.isScalar() || !statement->local.init ||
                statement->local.init->kind != MirInitKind::Expr ||
                !statement->local.init->expr) {
                continue;
            }
            if (isCoveredArrayLoad(*statement->local.init->expr, proof,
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
            statement.address->name == proof.array &&
            !statement.address->indices.empty()) {
            targetIndices.push_back(index);
        }
    }
    if (targetIndices.size() < 2) return false;
    for (std::size_t index = 1; index < targetIndices.size(); ++index) {
        if (targetIndices[index] != targetIndices.front() + index) return false;
    }

    std::vector<std::string> arrayLocals;
    auto signedRanges = collectRanges(
        {-proof.modulus + 1, proof.modulus - 1}, false, &arrayLocals);
    auto canonicalRanges = collectRanges({0, proof.modulus - 1}, true);
    if (arrayLocals.empty()) return false;

    auto signedBlock = std::make_unique<MirStmt>();
    signedBlock->kind = MirStmtKind::Block;
    signedBlock->loc = fast->loc;
    signedBlock->metadata["recursive_modular_domain"] = "signed";
    auto canonicalBlock = std::make_unique<MirStmt>();
    canonicalBlock->kind = MirStmtKind::Block;
    canonicalBlock->loc = fast->loc;
    canonicalBlock->metadata["recursive_modular_domain"] = "nonnegative";

    std::size_t canonicalTransformed = 0;
    for (std::size_t index : targetIndices) {
        MirStmtPtr signedStore = cloneMirStmt(*fast->body->statements[index]);
        MirStmtPtr canonicalStore = cloneMirStmt(*fast->body->statements[index]);
        reduceRemainderStore(signedStore, proof, induction, signedRanges,
                             constants, names, nextTemporary);
        canonicalTransformed += reduceRemainderStore(
            canonicalStore, proof, induction, canonicalRanges, constants, names,
            nextTemporary);
        signedBlock->statements.push_back(std::move(signedStore));
        canonicalBlock->statements.push_back(std::move(canonicalStore));
    }
    if (canonicalTransformed != targetIndices.size()) return false;

    std::set<std::string> nonnegativeNames(arrayLocals.begin(),
                                           arrayLocals.end());
    nonnegativeNames.insert(modularScalarGuards.begin(),
                            modularScalarGuards.end());
    MirExprPtr nonnegative;
    for (const std::string& local : nonnegativeNames) {
        MirExprPtr check = makeBinaryExpr(
            fast->loc, ">=", makeScalarLoad(fast->loc, local, Type::intType()),
            makeIntConst(fast->loc, 0));
        nonnegative = nonnegative
                          ? makeBinaryExpr(fast->loc, "&&",
                                           std::move(nonnegative),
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
    fast->body->statements.erase(
        fast->body->statements.begin() +
            static_cast<std::ptrdiff_t>(firstTarget),
        fast->body->statements.begin() +
            static_cast<std::ptrdiff_t>(afterTargets));
    fast->body->statements.insert(
        fast->body->statements.begin() +
            static_cast<std::ptrdiff_t>(firstTarget),
        std::move(domainVersion));

    const SourceLocation location = loop->loc;
    MirExprPtr extent =
        makeScalarLoad(location, proof.extent, Type::intType());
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
    clearConsumedProof(*loop);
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
    version->condition = makeBinaryExpr(
        location, "&&", std::move(positiveSize), std::move(powerOfTwo));
    version->thenStmt = makeVersionArm(std::move(fast));
    version->elseStmt = makeVersionArm(std::move(fallback));
    version->metadata["recursive_modular_range"] =
        "power_of_two_recursive_coverage";
    version->metadata["recursive_modular_modulus"] =
        std::to_string(proof.modulus);
    version->metadata["modular_domain_consumer"] =
        "bounded-remainder-reduce";
    loop = std::move(version);
    return true;
}

bool reduceAttachedInStatement(
    MirStmtPtr& statement,
    const std::unordered_map<std::string, std::int64_t>& constants,
    std::set<std::string>& names, std::size_t& nextTemporary) {
    if (!statement) return false;
    if (std::optional<Proof> proof = attachedProof(*statement)) {
        return transformProvenLoop(statement, *proof, constants, names,
                                   nextTemporary);
    }
    bool changed = false;
    changed |= reduceAttachedInStatement(statement->thenStmt, constants, names,
                                         nextTemporary);
    changed |= reduceAttachedInStatement(statement->elseStmt, constants, names,
                                         nextTemporary);
    changed |= reduceAttachedInStatement(statement->body, constants, names,
                                         nextTemporary);
    for (MirStmtPtr& child : statement->statements) {
        changed |= reduceAttachedInStatement(child, constants, names,
                                             nextTemporary);
    }
    return changed;
}

class BoundedRemainderReducePass final : public MirPass {
public:
    std::string name() const override { return "bounded-remainder-reduce"; }

    bool run(MirModule& module) override {
        auto constants = collectIntegerConstants(module);
        auto names = collectModuleNames(module);
        std::size_t nextTemporary = 0;
        return reduceAttachedDomains(module, constants, names, nextTemporary);
    }
};

}  // namespace

std::unordered_map<std::string, std::int64_t> collectIntegerConstants(
    const MirModule& module) {
    std::unordered_map<std::string, std::int64_t> constants;
    for (const MirDecl& global : module.globals) {
        if (global.isConst && global.type.isScalar() && global.init &&
            global.init->kind == MirInitKind::Expr && global.init->expr &&
            isScalarConst(*global.init->expr)) {
            constants[global.name] = intValue(*global.init->expr);
        }
    }
    return constants;
}

std::set<std::string> collectModuleNames(const MirModule& module) {
    std::set<std::string> names;
    for (const MirDecl& global : module.globals) names.insert(global.name);
    for (const MirFunction& function : module.functions) {
        names.insert(function.name);
        for (const ParameterInfo& parameter : function.params) {
            names.insert(parameter.name);
        }
        if (function.body) collectDeclaredNames(*function.body, names);
    }
    return names;
}

void attachProof(MirStmt& loop, const Proof& proof) {
    loop.metadata["modular_domain_proof"] = proof.producer;
    loop.metadata["modular_domain_access_pattern"] = proof.accessPattern;
    loop.metadata["modular_domain_version_guard"] = proof.versionGuard;
    loop.metadata["modular_domain_array"] = proof.array;
    loop.metadata["modular_domain_offset"] = proof.offset;
    loop.metadata["modular_domain_extent"] = proof.extent;
    loop.metadata["modular_domain_modulus"] = std::to_string(proof.modulus);
}

std::optional<Proof> attachedProof(const MirStmt& loop) {
    auto producer = loop.metadata.find("modular_domain_proof");
    auto accessPattern = loop.metadata.find("modular_domain_access_pattern");
    auto versionGuard = loop.metadata.find("modular_domain_version_guard");
    auto array = loop.metadata.find("modular_domain_array");
    auto offset = loop.metadata.find("modular_domain_offset");
    auto extent = loop.metadata.find("modular_domain_extent");
    auto modulus = loop.metadata.find("modular_domain_modulus");
    if (producer == loop.metadata.end() ||
        accessPattern == loop.metadata.end() ||
        versionGuard == loop.metadata.end() || array == loop.metadata.end() ||
        offset == loop.metadata.end() || extent == loop.metadata.end() ||
        modulus == loop.metadata.end()) {
        return std::nullopt;
    }
    std::int64_t value = 0;
    if (!parseExactInt(modulus->second, value) || value <= 0 ||
        value > std::numeric_limits<std::int32_t>::max()) {
        return std::nullopt;
    }
    return Proof{producer->second, accessPattern->second, versionGuard->second,
                 array->second, offset->second, extent->second, value};
}

bool canReduceLoop(
    const MirStmt& loop, const Proof& proof,
    const std::unordered_map<std::string, std::int64_t>& constants,
    const std::set<std::string>& names, std::size_t nextTemporary) {
    MirStmtPtr candidate = cloneMirStmt(loop);
    std::set<std::string> trialNames = names;
    return transformProvenLoop(candidate, proof, constants, trialNames,
                               nextTemporary);
}

bool reduceAttachedDomains(
    MirModule& module,
    const std::unordered_map<std::string, std::int64_t>& constants,
    std::set<std::string>& names, std::size_t& nextTemporary) {
    bool changed = false;
    for (MirFunction& function : module.functions) {
        const bool functionChanged = reduceAttachedInStatement(
            function.body, constants, names, nextTemporary);
        if (functionChanged) {
            function.metadata["recursive_modular_range"] =
                "signed_remainder_postcondition";
            function.metadata["modular_domain_consumer"] =
                "bounded-remainder-reduce";
        }
        changed |= functionChanged;
    }
    return changed;
}

MC_DEFINE_MIR_PASS_FACTORY(BoundedRemainderReducePass)

}  // namespace mc::mir_detail::modular_domain

namespace mc::mir_detail {

std::unique_ptr<MirPass> createBoundedRemainderReducePass() {
    return modular_domain::createBoundedRemainderReducePass();
}

}  // namespace mc::mir_detail
