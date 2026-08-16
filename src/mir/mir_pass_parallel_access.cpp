#include "mir_pass_support.h"

namespace mc::mir_detail {

void collectParallelScalarReads(const MirExpr* expr, std::set<std::string>& reads) {
    if (!expr) return;
    if (expr->kind == MirExprKind::Load && expr->address && expr->address->indices.empty()) {
        reads.insert(expr->address->name);
    }
    if (expr->address) {
        for (const MirExprPtr& index : expr->address->indices) {
            collectParallelScalarReads(index.get(), reads);
        }
    }
    for (const MirExprPtr& operand : expr->operands) {
        collectParallelScalarReads(operand.get(), reads);
    }
}

bool matchWrappingReduction(const MirStmt& stmt, std::string& name, std::string& op) {
    if (stmt.kind != MirStmtKind::Store || !stmt.address || !stmt.address->indices.empty() ||
        !stmt.expr || stmt.expr->type.scalar != ScalarKind::Int ||
        stmt.expr->kind != MirExprKind::Binary || stmt.expr->operands.size() != 2) {
        return false;
    }
    if (stmt.expr->op != "+" && stmt.expr->op != "^" && stmt.expr->op != "|" &&
        stmt.expr->op != "&") {
        return false;
    }
    name = stmt.address->name;
    const MirExpr* contribution = nullptr;
    if (isLoadOf(stmt.expr->operands[0].get(), name)) {
        contribution = stmt.expr->operands[1].get();
    } else if (isLoadOf(stmt.expr->operands[1].get(), name)) {
        contribution = stmt.expr->operands[0].get();
    } else {
        return false;
    }
    if (!contribution || exprReadsName(contribution, name) || exprHasSideEffects(*contribution)) {
        return false;
    }
    op = stmt.expr->op;
    return true;
}

bool exactPositiveModulus(const MirExpr& expression, std::int64_t& modulus) {
    if (isScalarConst(expression)) {
        modulus = intValue(expression);
    } else {
        const IntegerRange range = integerRangeOf(expression);
        if (!range.isBounded() || range.lower != range.upper) return false;
        modulus = range.lower;
    }
    return modulus > 0 &&
           modulus <= std::numeric_limits<std::int32_t>::max() / 2;
}

bool matchModularAddReduction(const MirStmt& stmt, std::string& name,
                              std::int64_t& modulus) {
    if (stmt.kind != MirStmtKind::Store || !stmt.address || !stmt.address->indices.empty() ||
        !stmt.expr || stmt.expr->type.scalar != ScalarKind::Int ||
        stmt.expr->kind != MirExprKind::Binary || stmt.expr->op != "%" ||
        stmt.expr->operands.size() != 2 ||
        !exactPositiveModulus(*stmt.expr->operands[1], modulus)) {
        return false;
    }
    name = stmt.address->name;
    const MirExpr& addition = *stmt.expr->operands[0];
    std::function<MirExprPtr(const MirExpr&, std::size_t&, bool&)> removeAccumulator =
        [&](const MirExpr& expr, std::size_t& occurrences, bool& valid) -> MirExprPtr {
        if (isLoadOf(&expr, name)) {
            ++occurrences;
            return nullptr;
        }
        if (expr.kind == MirExprKind::Binary && expr.op == "+" &&
            expr.operands.size() == 2) {
            MirExprPtr lhs = removeAccumulator(*expr.operands[0], occurrences, valid);
            MirExprPtr rhs = removeAccumulator(*expr.operands[1], occurrences, valid);
            if (!valid) return nullptr;
            if (!lhs) return rhs;
            if (!rhs) return lhs;
            return makeBinaryExpr(expr.loc, "+", std::move(lhs), std::move(rhs));
        }
        if (exprReadsName(&expr, name)) {
            valid = false;
            return nullptr;
        }
        return cloneMirExpr(expr);
    };
    std::size_t occurrences = 0;
    bool valid = true;
    MirExprPtr contribution = removeAccumulator(addition, occurrences, valid);
    // Call effects are checked separately by stmtCallsOnlyPureScalarFunctions().
    // Keeping reduction recognition structural lets a proven repeatable scalar
    // call participate without weakening the parallel safety gate.
    return valid && occurrences == 1 && contribution;
}

MirExprPtr modularReductionContribution(const MirStmt& stmt, const std::string& name,
                                        std::int64_t modulus) {
    std::string matchedName;
    std::int64_t matchedModulus = 0;
    if (!matchModularAddReduction(stmt, matchedName, matchedModulus) ||
        matchedName != name || matchedModulus != modulus) {
        return nullptr;
    }
    const MirExpr& addition = *stmt.expr->operands[0];
    std::function<MirExprPtr(const MirExpr&)> removeAccumulator =
        [&](const MirExpr& expr) -> MirExprPtr {
        if (isLoadOf(&expr, name)) return nullptr;
        if (expr.kind == MirExprKind::Binary && expr.op == "+" &&
            expr.operands.size() == 2) {
            MirExprPtr lhs = removeAccumulator(*expr.operands[0]);
            MirExprPtr rhs = removeAccumulator(*expr.operands[1]);
            if (!lhs) return rhs;
            if (!rhs) return lhs;
            return makeBinaryExpr(expr.loc, "+", std::move(lhs), std::move(rhs));
        }
        return cloneMirExpr(expr);
    };
    return removeAccumulator(addition);
}

bool integerExpressionRange(const MirExpr& expr, std::int64_t& lower,
                            std::int64_t& upper) {
    const IntegerRange range = integerRangeOf(expr);
    if (!range.isBounded()) return false;
    lower = range.lower;
    upper = range.upper;
    return true;
}

bool expressionCallsOnlyProvenPureFunctions(
    const MirExpr& expression,
    const std::unordered_map<std::string, bool>& pureFunctions) {
    if (expression.kind == MirExprKind::Call) {
        const auto callee = pureFunctions.find(expression.callee);
        if (callee == pureFunctions.end() || !callee->second) return false;
    }
    if (expression.address) {
        for (const MirExprPtr& index : expression.address->indices) {
            if (!expressionCallsOnlyProvenPureFunctions(*index,
                                                        pureFunctions)) {
                return false;
            }
        }
    }
    return std::all_of(
        expression.operands.begin(), expression.operands.end(),
        [&](const MirExprPtr& operand) {
            return expressionCallsOnlyProvenPureFunctions(*operand,
                                                          pureFunctions);
        });
}

void guardModularReductionStores(MirStmtPtr& stmt, const std::string& reduction,
                                 std::int64_t modulus, std::set<std::string>& usedNames,
                                 std::size_t& nextTemporary,
                                 bool useConditionalSubtract) {
    if (!stmt) return;
    MirExprPtr contribution = modularReductionContribution(*stmt, reduction, modulus);
    if (contribution) {
        SourceLocation loc = stmt->loc;
        std::string temporary;
        do {
            temporary = "__macrohard_modular_contribution_" +
                        std::to_string(nextTemporary++);
        } while (usedNames.find(temporary) != usedNames.end());
        usedNames.insert(temporary);

        MirStmtPtr original = std::move(stmt);
        MirExprPtr value = std::move(contribution);
        MirExprPtr sum = makeBinaryExpr(
            loc, "+", makeScalarLoad(loc, reduction, Type::intType()),
            makeScalarLoad(loc, temporary, Type::intType()));
        if (useConditionalSubtract) {
            auto reduced = std::make_unique<MirExpr>();
            reduced->kind = MirExprKind::Select;
            reduced->loc = loc;
            reduced->type = Type::intType();
            reduced->metadata["modular_add"] = "conditional_subtract";
            reduced->operands.push_back(makeBinaryExpr(
                loc, ">=", cloneMirExpr(*sum), makeIntConst(loc, modulus)));
            reduced->operands.push_back(makeBinaryExpr(
                loc, "-", cloneMirExpr(*sum), makeIntConst(loc, modulus)));
            reduced->operands.push_back(std::move(sum));
            original->expr = std::move(reduced);
        } else {
            original->expr->operands[0] = std::move(sum);
        }
        MirExprPtr invalid = makeBinaryExpr(
            loc, "||",
            makeBinaryExpr(loc, "<", makeScalarLoad(loc, reduction, Type::intType()),
                           makeIntConst(loc, 0)),
            makeBinaryExpr(
                loc, "||", makeBinaryExpr(loc, "<", makeScalarLoad(loc, temporary, Type::intType()), makeIntConst(loc, 0)),
                makeBinaryExpr(loc, ">=", makeScalarLoad(loc, temporary, Type::intType()),
                               makeIntConst(loc, modulus))));
        auto guarded = std::make_unique<MirStmt>();
        guarded->kind = MirStmtKind::If;
        guarded->loc = loc;
        guarded->condition = std::move(invalid);
        guarded->thenStmt = makeScalarStore(loc, reduction, Type::intType(),
                                            makeIntConst(loc, -1));
        guarded->elseStmt = std::move(original);
        guarded->metadata["modular_reduction_guard"] = "runtime_range";
        auto block = std::make_unique<MirStmt>();
        block->kind = MirStmtKind::Block;
        block->loc = loc;
        block->statements.push_back(makeInitializedScalarLocal(
            loc, temporary, Type::intType(), std::move(value)));
        block->statements.push_back(std::move(guarded));
        stmt = std::move(block);
        return;
    }
    guardModularReductionStores(stmt->thenStmt, reduction, modulus, usedNames, nextTemporary,
                                useConditionalSubtract);
    guardModularReductionStores(stmt->elseStmt, reduction, modulus, usedNames, nextTemporary,
                                useConditionalSubtract);
    guardModularReductionStores(stmt->body, reduction, modulus, usedNames, nextTemporary,
                                useConditionalSubtract);
    for (MirStmtPtr& child : stmt->statements) {
        guardModularReductionStores(child, reduction, modulus, usedNames, nextTemporary,
                                    useConditionalSubtract);
    }
}

bool strengthReduceSignedModularStores(MirStmtPtr& stmt,
                                       const std::string& reduction,
                                       std::int64_t modulus,
                                       const std::unordered_map<std::string, bool>&
                                           pureFunctions,
                                       std::set<std::string>& usedNames,
                                       std::size_t& nextTemporary) {
    if (!stmt) return false;
    MirExprPtr contribution = modularReductionContribution(*stmt, reduction, modulus);
    if (contribution) {
        if (!expressionCallsOnlyProvenPureFunctions(*contribution,
                                                    pureFunctions)) {
            return false;
        }
        std::int64_t contributionLower = 0;
        std::int64_t contributionUpper = 0;
        if (!integerExpressionRange(*contribution, contributionLower,
                                    contributionUpper)) {
            return false;
        }

        // C signed remainder keeps the dividend's sign.  When the old remainder is
        // in (-M, M), a range-bounded contribution permits replacing division with
        // one correction in either direction without canonicalizing negative values.
        const std::int64_t sumLower = -modulus + 1 + contributionLower;
        const std::int64_t sumUpper = modulus - 1 + contributionUpper;
        if (sumLower < std::numeric_limits<std::int32_t>::min() ||
            sumUpper > std::numeric_limits<std::int32_t>::max() ||
            sumLower <= -2 * modulus || sumUpper >= 2 * modulus) {
            return false;
        }

        auto freshName = [&](const std::string& stem) {
            std::string name;
            do {
                name = stem + std::to_string(nextTemporary++);
            } while (usedNames.find(name) != usedNames.end());
            usedNames.insert(name);
            return name;
        };
        const SourceLocation loc = stmt->loc;
        const std::string contributionName =
            freshName("__macrohard_modular_contribution_");
        const std::string sumName = freshName("__macrohard_modular_sum_");

        MirStmtPtr original = std::move(stmt);
        MirExprPtr sumValue = makeScalarLoad(loc, sumName, Type::intType());
        auto lowerCorrection = std::make_unique<MirExpr>();
        lowerCorrection->kind = MirExprKind::Select;
        lowerCorrection->loc = loc;
        lowerCorrection->type = Type::intType();
        lowerCorrection->metadata["modular_add"] = "signed_lower_correction";
        lowerCorrection->operands.push_back(makeBinaryExpr(
            loc, "<=", cloneMirExpr(*sumValue), makeIntConst(loc, -modulus)));
        lowerCorrection->operands.push_back(makeBinaryExpr(
            loc, "+", cloneMirExpr(*sumValue), makeIntConst(loc, modulus)));
        lowerCorrection->operands.push_back(cloneMirExpr(*sumValue));

        auto reduced = std::make_unique<MirExpr>();
        reduced->kind = MirExprKind::Select;
        reduced->loc = loc;
        reduced->type = Type::intType();
        reduced->metadata["modular_add"] = "signed_range_correction";
        reduced->metadata["contribution_range"] =
            std::to_string(contributionLower) + ":" +
            std::to_string(contributionUpper);
        reduced->operands.push_back(makeBinaryExpr(
            loc, ">=", cloneMirExpr(*sumValue), makeIntConst(loc, modulus)));
        reduced->operands.push_back(makeBinaryExpr(
            loc, "-", cloneMirExpr(*sumValue), makeIntConst(loc, modulus)));
        reduced->operands.push_back(std::move(lowerCorrection));
        original->expr = std::move(reduced);
        original->metadata["modular_add_strength_reduced"] =
            "signed_single_correction";

        auto block = std::make_unique<MirStmt>();
        block->kind = MirStmtKind::Block;
        block->loc = loc;
        block->metadata["modular_add_strength_reduced"] =
            "signed_single_correction";
        block->metadata["modular_reduction"] = reduction;
        block->metadata["modular_contribution"] = contributionName;
        block->metadata["modular_modulus"] = std::to_string(modulus);
        block->metadata["modular_contribution_lower"] =
            std::to_string(contributionLower);
        block->metadata["modular_contribution_upper"] =
            std::to_string(contributionUpper);
        block->statements.push_back(makeInitializedScalarLocal(
            loc, contributionName, Type::intType(), std::move(contribution)));
        block->statements.push_back(makeInitializedScalarLocal(
            loc, sumName, Type::intType(),
            makeBinaryExpr(
                loc, "+",
                makeScalarLoad(loc, reduction, Type::intType()),
                makeScalarLoad(loc, contributionName, Type::intType()))));
        block->statements.push_back(std::move(original));
        stmt = std::move(block);
        return true;
    }

    bool changed = false;
    changed |= strengthReduceSignedModularStores(
        stmt->thenStmt, reduction, modulus, pureFunctions, usedNames,
        nextTemporary);
    changed |= strengthReduceSignedModularStores(
        stmt->elseStmt, reduction, modulus, pureFunctions, usedNames,
        nextTemporary);
    changed |= strengthReduceSignedModularStores(
        stmt->body, reduction, modulus, pureFunctions, usedNames,
        nextTemporary);
    for (MirStmtPtr& child : stmt->statements) {
        changed |= strengthReduceSignedModularStores(
            child, reduction, modulus, pureFunctions, usedNames,
            nextTemporary);
    }
    return changed;
}

bool strengthReduceSignedModularReductions(
    MirStmtPtr& stmt,
    const std::unordered_map<std::string, bool>& pureFunctions,
    std::set<std::string>& usedNames,
    std::size_t& nextTemporary) {
    if (!stmt) return false;
    std::string reduction;
    std::int64_t modulus = 0;
    if (matchModularAddReduction(*stmt, reduction, modulus)) {
        return strengthReduceSignedModularStores(
            stmt, reduction, modulus, pureFunctions, usedNames,
            nextTemporary);
    }

    bool changed = false;
    changed |= strengthReduceSignedModularReductions(
        stmt->thenStmt, pureFunctions, usedNames, nextTemporary);
    changed |= strengthReduceSignedModularReductions(
        stmt->elseStmt, pureFunctions, usedNames, nextTemporary);
    changed |= strengthReduceSignedModularReductions(
        stmt->body, pureFunctions, usedNames, nextTemporary);
    for (MirStmtPtr& child : stmt->statements) {
        changed |= strengthReduceSignedModularReductions(
            child, pureFunctions, usedNames, nextTemporary);
    }
    return changed;
}

MirExprPtr* directRemainderTarget(MirStmt& stmt) {
    if (stmt.kind == MirStmtKind::Store ||
        stmt.kind == MirStmtKind::Return) {
        return &stmt.expr;
    }
    return nullptr;
}

MirExprPtr boundedRemainderCorrection(SourceLocation loc,
                                      const std::string& temporary,
                                      std::int64_t modulus) {
    MirExprPtr value =
        makeScalarLoad(loc, temporary, Type::intType());
    auto upper = std::make_unique<MirExpr>();
    upper->kind = MirExprKind::Select;
    upper->loc = loc;
    upper->type = Type::intType();
    upper->metadata["bounded_remainder"] = "upper_correction";
    upper->operands.push_back(makeBinaryExpr(
        loc, ">=", cloneMirExpr(*value), makeIntConst(loc, modulus)));
    upper->operands.push_back(makeBinaryExpr(
        loc, "-", cloneMirExpr(*value), makeIntConst(loc, modulus)));
    upper->operands.push_back(cloneMirExpr(*value));

    auto lower = std::make_unique<MirExpr>();
    lower->kind = MirExprKind::Select;
    lower->loc = loc;
    lower->type = Type::intType();
    lower->metadata["bounded_remainder"] = "signed_single_correction";
    lower->operands.push_back(makeBinaryExpr(
        loc, "<=", cloneMirExpr(*value), makeIntConst(loc, -modulus)));
    lower->operands.push_back(makeBinaryExpr(
        loc, "+", cloneMirExpr(*value), makeIntConst(loc, modulus)));
    lower->operands.push_back(std::move(upper));
    return lower;
}

bool strengthReduceDirectRemainder(MirStmtPtr& stmt,
                                   std::set<std::string>& usedNames,
                                   std::size_t& nextTemporary) {
    if (!stmt) return false;
    MirExprPtr* target = directRemainderTarget(*stmt);
    if (!target || !*target || (*target)->kind != MirExprKind::Binary ||
        (*target)->op != "%" || (*target)->operands.size() != 2 ||
        (*target)->type.scalar != ScalarKind::Int ||
        !(*target)->type.dims.empty() ||
        !isScalarConst(*(*target)->operands[1])) {
        return false;
    }
    const std::int64_t divisor = intValue(*(*target)->operands[1]);
    if (divisor == 0) return false;
    const std::int64_t modulus = std::abs(divisor);
    if (modulus <= 1 ||
        modulus > std::numeric_limits<std::int32_t>::max() / 2) {
        return false;
    }
    if (stmt->address) {
        for (const MirExprPtr& index : stmt->address->indices) {
            if (exprHasSideEffects(*index)) return false;
        }
    }

    std::int64_t lower = 0;
    std::int64_t upper = 0;
    const bool staticallyBounded =
        integerExpressionRange(*(*target)->operands[0], lower, upper) &&
        lower > -2 * modulus && upper < 2 * modulus;
    if (!staticallyBounded) return false;

    std::string temporary;
    do {
        temporary = "__macrohard_bounded_remainder_" +
                    std::to_string(nextTemporary++);
    } while (usedNames.find(temporary) != usedNames.end());
    usedNames.insert(temporary);

    const SourceLocation loc = (*target)->loc;
    MirExprPtr dividend = std::move((*target)->operands[0]);
    MirExprPtr corrected =
        boundedRemainderCorrection(loc, temporary, modulus);
    *target = std::move(corrected);
    (*target)->metadata["bounded_remainder_modulus"] =
        std::to_string(modulus);

    MirStmtPtr original = std::move(stmt);
    auto block = std::make_unique<MirStmt>();
    block->kind = MirStmtKind::Block;
    block->loc = loc;
    block->metadata["bounded_remainder_strength_reduced"] = "static";
    block->statements.push_back(makeInitializedScalarLocal(
        loc, temporary, Type::intType(), std::move(dividend)));
    block->statements.push_back(std::move(original));
    stmt = std::move(block);
    return true;
}

bool strengthReduceBoundedRemainders(MirStmtPtr& stmt,
                                     std::set<std::string>& usedNames,
                                     std::size_t& nextTemporary) {
    if (!stmt) return false;
    bool changed = false;
    changed |= strengthReduceBoundedRemainders(
        stmt->thenStmt, usedNames, nextTemporary);
    changed |= strengthReduceBoundedRemainders(
        stmt->elseStmt, usedNames, nextTemporary);
    changed |= strengthReduceBoundedRemainders(
        stmt->body, usedNames, nextTemporary);
    for (MirStmtPtr& child : stmt->statements) {
        changed |= strengthReduceBoundedRemainders(
            child, usedNames, nextTemporary);
    }
    changed |= strengthReduceDirectRemainder(
        stmt, usedNames, nextTemporary);
    return changed;
}

void collectParallelScalars(const MirStmt& stmt, ParallelScalarUse& scalars) {
    if (stmt.local.init && stmt.local.init->expr) {
        collectParallelScalarReads(stmt.local.init->expr.get(), scalars.reads);
    }
    collectParallelScalarReads(stmt.expr.get(), scalars.reads);
    collectParallelScalarReads(stmt.secondaryExpr.get(), scalars.reads);
    collectParallelScalarReads(stmt.condition.get(), scalars.reads);
    auto mode = stmt.metadata.find("mode");
    auto reduction = stmt.metadata.find("reduction");
    if (stmt.kind == MirStmtKind::VectorMulAdd &&
        mode != stmt.metadata.end() && mode->second == "dot-reduction-i32" &&
        reduction != stmt.metadata.end() && !reduction->second.empty()) {
        const std::string& name = reduction->second;
        scalars.reads.insert(name);
        scalars.writes.insert(name);
        ++scalars.storeCounts[name];
        ++scalars.reductionCounts[name];
        auto found = scalars.reductions.find(name);
        if (found != scalars.reductions.end() && found->second != "+") {
            scalars.invalidReduction = true;
        } else {
            // A subtracting dot product contributes a negative partial sum; the
            // enclosing i32 reduction still combines worker results with wrapping add.
            scalars.reductions[name] = "+";
        }
    }
    if (stmt.kind == MirStmtKind::Store && stmt.address && stmt.address->indices.empty()) {
        const std::string& name = stmt.address->name;
        scalars.writes.insert(name);
        ++scalars.storeCounts[name];
        std::string reductionName;
        std::string reductionOp;
        std::int64_t reductionModulus = 0;
        bool reduction = matchWrappingReduction(stmt, reductionName, reductionOp);
        if (!reduction &&
            matchModularAddReduction(stmt, reductionName, reductionModulus)) {
            reduction = true;
            reductionOp = "mod+";
        }
        if (reduction) {
            auto found = scalars.reductions.find(reductionName);
            if (found != scalars.reductions.end() && found->second != reductionOp) {
                scalars.invalidReduction = true;
            } else {
                scalars.reductions[reductionName] = reductionOp;
                if (reductionOp == "mod+") {
                    scalars.reductionModuli[reductionName] = reductionModulus;
                    MirExprPtr contribution =
                        modularReductionContribution(stmt, reductionName, reductionModulus);
                    std::int64_t lower = 0;
                    std::int64_t upper = 0;
                    bool safe = contribution && integerExpressionRange(*contribution, lower, upper) &&
                                lower >= 0 && upper < reductionModulus;
                    auto prior = scalars.nonnegativeModularContribution.find(reductionName);
                    scalars.nonnegativeModularContribution[reductionName] =
                        safe && (prior == scalars.nonnegativeModularContribution.end() || prior->second);
                }
                ++scalars.reductionCounts[reductionName];
            }
        }
    }
    if (stmt.thenStmt) collectParallelScalars(*stmt.thenStmt, scalars);
    if (stmt.elseStmt) collectParallelScalars(*stmt.elseStmt, scalars);
    if (stmt.body) collectParallelScalars(*stmt.body, scalars);
    for (const MirStmtPtr& child : stmt.statements) collectParallelScalars(*child, scalars);
}

void collectExposedReads(const MirExpr* expr, const std::set<std::string>& assigned,
                         std::set<std::string>& exposed) {
    std::set<std::string> reads;
    collectParallelScalarReads(expr, reads);
    for (const std::string& read : reads) {
        if (assigned.find(read) == assigned.end()) exposed.insert(read);
    }
}

void analyzePrivateAssignments(const MirStmt& stmt, std::set<std::string>& assigned,
                               std::set<std::string>& exposed) {
    if (stmt.local.init && stmt.local.init->expr) {
        collectExposedReads(stmt.local.init->expr.get(), assigned, exposed);
    }
    collectExposedReads(stmt.expr.get(), assigned, exposed);
    collectExposedReads(stmt.secondaryExpr.get(), assigned, exposed);
    collectExposedReads(stmt.condition.get(), assigned, exposed);
    if (stmt.kind == MirStmtKind::Local) {
        if (stmt.local.init) assigned.insert(stmt.local.name);
        return;
    }
    if (stmt.kind == MirStmtKind::Store && stmt.address && stmt.address->indices.empty()) {
        assigned.insert(stmt.address->name);
        return;
    }
    if (stmt.kind == MirStmtKind::Block) {
        for (const MirStmtPtr& child : stmt.statements) {
            analyzePrivateAssignments(*child, assigned, exposed);
        }
        return;
    }
    if (stmt.kind == MirStmtKind::If) {
        std::set<std::string> thenAssigned = assigned;
        std::set<std::string> elseAssigned = assigned;
        if (stmt.thenStmt) analyzePrivateAssignments(*stmt.thenStmt, thenAssigned, exposed);
        if (stmt.elseStmt) {
            analyzePrivateAssignments(*stmt.elseStmt, elseAssigned, exposed);
        }
        std::set<std::string> intersection;
        std::set_intersection(thenAssigned.begin(), thenAssigned.end(), elseAssigned.begin(),
                              elseAssigned.end(), std::inserter(intersection, intersection.end()));
        assigned = std::move(intersection);
        return;
    }
    if (stmt.kind == MirStmtKind::While) {
        std::set<std::string> loopAssigned = assigned;
        if (stmt.body) analyzePrivateAssignments(*stmt.body, loopAssigned, exposed);
        return;
    }
    if (stmt.thenStmt) analyzePrivateAssignments(*stmt.thenStmt, assigned, exposed);
    if (stmt.elseStmt) analyzePrivateAssignments(*stmt.elseStmt, assigned, exposed);
    if (stmt.body) analyzePrivateAssignments(*stmt.body, assigned, exposed);
    for (const MirStmtPtr& child : stmt.statements) {
        analyzePrivateAssignments(*child, assigned, exposed);
    }
}

void collectParallelExprAccesses(const MirExpr& expr, std::vector<ParallelAccess>& accesses) {
    if ((expr.kind == MirExprKind::Load || expr.kind == MirExprKind::Address) && expr.address) {
        accesses.push_back({expr.address.get(), false});
    }
    if (expr.address) {
        for (const MirExprPtr& index : expr.address->indices) {
            collectParallelExprAccesses(*index, accesses);
        }
    }
    for (const MirExprPtr& operand : expr.operands) {
        collectParallelExprAccesses(*operand, accesses);
    }
}

void collectParallelInitAccesses(const MirInit& init,
                                 std::vector<ParallelAccess>& accesses) {
    if (init.expr) collectParallelExprAccesses(*init.expr, accesses);
    for (const MirInitPtr& child : init.children) {
        collectParallelInitAccesses(*child, accesses);
    }
}

void collectParallelAddressIndexAccesses(
    const MirAddress* address, std::vector<ParallelAccess>& accesses) {
    if (!address) return;
    for (const MirExprPtr& index : address->indices) {
        collectParallelExprAccesses(*index, accesses);
    }
}

bool collectParallelStmtAccesses(const MirStmt& stmt,
                                 std::vector<ParallelAccess>& accesses) {
    // An already outlined parallel loop hides its worker's memory accesses.
    // Re-parallelizing an enclosing loop without an inter-worker effect summary
    // can both oversubscribe the runtime and miss loop-carried dependences.
    if (stmt.kind == MirStmtKind::ParallelFor) return false;
    if (stmt.kind == MirStmtKind::VectorMulAdd) {
        if (!stmt.address || !stmt.sourceAddress) return false;
        auto mode = stmt.metadata.find("mode");
        const bool dotReduction =
            mode != stmt.metadata.end() &&
            (mode->second == "dot-reduction-i32" ||
             mode->second == "conditional-dot-i32");
        if (!dotReduction && !stmt.coefficientAddress) return false;
        if (!dotReduction) {
            accesses.push_back({stmt.address.get(), true, &stmt});
        }
        accesses.push_back({stmt.address.get(), false, &stmt});
        accesses.push_back({stmt.sourceAddress.get(), false, &stmt});
        if (stmt.coefficientAddress) {
            accesses.push_back({stmt.coefficientAddress.get(), false, &stmt});
        }
        collectParallelAddressIndexAccesses(stmt.address.get(), accesses);
        collectParallelAddressIndexAccesses(stmt.sourceAddress.get(), accesses);
        collectParallelAddressIndexAccesses(stmt.coefficientAddress.get(), accesses);
        if (stmt.expr) collectParallelExprAccesses(*stmt.expr, accesses);
        if (stmt.secondaryExpr) {
            collectParallelExprAccesses(*stmt.secondaryExpr, accesses);
        }
        if (stmt.condition) collectParallelExprAccesses(*stmt.condition, accesses);
        for (const MirExprPtr& operand : stmt.operands) {
            collectParallelExprAccesses(*operand, accesses);
        }
        return true;
    }
    if (stmt.kind == MirStmtKind::VectorFill || stmt.kind == MirStmtKind::VectorAxpy ||
        stmt.kind == MirStmtKind::VectorDivAdd) {
        return false;
    }
    if (stmt.kind == MirStmtKind::Store) {
        if (!stmt.address) return false;
        if (!stmt.address->indices.empty()) {
            accesses.push_back({stmt.address.get(), true});
        }
        collectParallelAddressIndexAccesses(stmt.address.get(), accesses);
    }
    if (stmt.local.init) {
        collectParallelInitAccesses(*stmt.local.init, accesses);
    }
    if (stmt.expr) collectParallelExprAccesses(*stmt.expr, accesses);
    if (stmt.secondaryExpr) {
        collectParallelExprAccesses(*stmt.secondaryExpr, accesses);
    }
    if (stmt.condition) collectParallelExprAccesses(*stmt.condition, accesses);
    for (const MirExprPtr& operand : stmt.operands) {
        collectParallelExprAccesses(*operand, accesses);
    }
    if (stmt.thenStmt && !collectParallelStmtAccesses(*stmt.thenStmt, accesses)) {
        return false;
    }
    if (stmt.elseStmt && !collectParallelStmtAccesses(*stmt.elseStmt, accesses)) {
        return false;
    }
    if (stmt.body && !collectParallelStmtAccesses(*stmt.body, accesses)) {
        return false;
    }
    for (const MirStmtPtr& child : stmt.statements) {
        if (!collectParallelStmtAccesses(*child, accesses)) return false;
    }
    return true;
}

bool affineInductionIndex(const MirExpr& expr, const std::string& induction,
                          std::int64_t& coefficient, std::int64_t& offset) {
    const std::string* loaded = scalarLoadName(&expr);
    if (loaded && *loaded == induction) {
        coefficient = 1;
        offset = 0;
        return true;
    }
    if (isScalarConst(expr)) {
        coefficient = 0;
        offset = intValue(expr);
        return true;
    }
    if (expr.kind != MirExprKind::Binary || expr.operands.size() != 2 ||
        (expr.op != "+" && expr.op != "-")) {
        return false;
    }
    std::int64_t lhsCoefficient = 0;
    std::int64_t lhsOffset = 0;
    std::int64_t rhsCoefficient = 0;
    std::int64_t rhsOffset = 0;
    if (!affineInductionIndex(*expr.operands[0], induction, lhsCoefficient, lhsOffset) ||
        !affineInductionIndex(*expr.operands[1], induction, rhsCoefficient, rhsOffset)) {
        return false;
    }
    coefficient = expr.op == "+" ? lhsCoefficient + rhsCoefficient
                                 : lhsCoefficient - rhsCoefficient;
    offset = expr.op == "+" ? lhsOffset + rhsOffset : lhsOffset - rhsOffset;
    return coefficient >= -1 && coefficient <= 1;
}

}  // namespace mc::mir_detail
