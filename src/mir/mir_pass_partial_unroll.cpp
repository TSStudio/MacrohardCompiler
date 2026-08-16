#include "mir_pass_support.h"

namespace mc::mir_detail {

bool partiallyUnrollStmt(MirStmt& stmt, const std::set<std::string>& globalScalars);

bool partiallyUnrollChildren(MirStmt& stmt,
                             const std::set<std::string>& globalScalars) {
    bool changed = false;
    if (stmt.thenStmt) changed |= partiallyUnrollStmt(*stmt.thenStmt, globalScalars);
    if (stmt.elseStmt) changed |= partiallyUnrollStmt(*stmt.elseStmt, globalScalars);
    if (stmt.body) changed |= partiallyUnrollStmt(*stmt.body, globalScalars);
    for (MirStmtPtr& child : stmt.statements) {
        changed |= partiallyUnrollStmt(*child, globalScalars);
    }
    return changed;
}

bool exprContainsIntegerDivision(const MirExpr* expr) {
    if (!expr) return false;
    if (expr->kind == MirExprKind::Binary && expr->op == "/" &&
        expr->type.scalar == ScalarKind::Int) {
        return true;
    }
    if (expr->address) {
        for (const MirExprPtr& index : expr->address->indices) {
            if (exprContainsIntegerDivision(index.get())) return true;
        }
    }
    for (const MirExprPtr& operand : expr->operands) {
        if (exprContainsIntegerDivision(operand.get())) return true;
    }
    return false;
}

bool stmtContainsIntegerDivision(const MirStmt& stmt) {
    if (exprContainsIntegerDivision(stmt.expr.get()) ||
        exprContainsIntegerDivision(stmt.secondaryExpr.get()) ||
        exprContainsIntegerDivision(stmt.condition.get())) {
        return true;
    }
    if (stmt.local.init && stmt.local.init->expr &&
        exprContainsIntegerDivision(stmt.local.init->expr.get())) {
        return true;
    }
    if (stmt.thenStmt && stmtContainsIntegerDivision(*stmt.thenStmt)) return true;
    if (stmt.elseStmt && stmtContainsIntegerDivision(*stmt.elseStmt)) return true;
    if (stmt.body && stmtContainsIntegerDivision(*stmt.body)) return true;
    for (const MirStmtPtr& child : stmt.statements) {
        if (stmtContainsIntegerDivision(*child)) return true;
    }
    return false;
}

bool exprContainsRuntimeIntegerDivision(const MirExpr* expr) {
    if (!expr) return false;
    if (expr->kind == MirExprKind::Binary && expr->op == "/" &&
        expr->type.scalar == ScalarKind::Int && expr->operands.size() == 2 &&
        !isScalarConst(*expr->operands[1])) {
        return true;
    }
    if (expr->address) {
        for (const MirExprPtr& index : expr->address->indices) {
            if (exprContainsRuntimeIntegerDivision(index.get())) return true;
        }
    }
    for (const MirExprPtr& operand : expr->operands) {
        if (exprContainsRuntimeIntegerDivision(operand.get())) return true;
    }
    return false;
}

bool stmtContainsRuntimeIntegerDivision(const MirStmt& stmt) {
    if (exprContainsRuntimeIntegerDivision(stmt.expr.get()) ||
        exprContainsRuntimeIntegerDivision(stmt.secondaryExpr.get()) ||
        exprContainsRuntimeIntegerDivision(stmt.condition.get())) {
        return true;
    }
    if (stmt.local.init && stmt.local.init->expr &&
        exprContainsRuntimeIntegerDivision(stmt.local.init->expr.get())) {
        return true;
    }
    if (stmt.thenStmt && stmtContainsRuntimeIntegerDivision(*stmt.thenStmt)) return true;
    if (stmt.elseStmt && stmtContainsRuntimeIntegerDivision(*stmt.elseStmt)) return true;
    if (stmt.body && stmtContainsRuntimeIntegerDivision(*stmt.body)) return true;
    for (const MirStmtPtr& child : stmt.statements) {
        if (stmtContainsRuntimeIntegerDivision(*child)) return true;
    }
    return false;
}

bool stmtContainsLoop(const MirStmt& stmt) {
    if (stmt.kind == MirStmtKind::While) return true;
    if (stmt.thenStmt && stmtContainsLoop(*stmt.thenStmt)) return true;
    if (stmt.elseStmt && stmtContainsLoop(*stmt.elseStmt)) return true;
    if (stmt.body && stmtContainsLoop(*stmt.body)) return true;
    for (const MirStmtPtr& child : stmt.statements) {
        if (stmtContainsLoop(*child)) return true;
    }
    return false;
}

bool exprHasIndexedMemoryAccess(const MirExpr* expr) {
    if (!expr) return false;
    if (expr->address && !expr->address->indices.empty()) return true;
    if (expr->address) {
        for (const MirExprPtr& index : expr->address->indices) {
            if (exprHasIndexedMemoryAccess(index.get())) return true;
        }
    }
    for (const MirExprPtr& operand : expr->operands) {
        if (exprHasIndexedMemoryAccess(operand.get())) return true;
    }
    return false;
}

bool stmtHasIndexedMemoryAccess(const MirStmt& stmt) {
    if ((stmt.address && !stmt.address->indices.empty()) ||
        (stmt.sourceAddress && !stmt.sourceAddress->indices.empty()) ||
        (stmt.coefficientAddress && !stmt.coefficientAddress->indices.empty()) ||
        exprHasIndexedMemoryAccess(stmt.expr.get()) ||
        exprHasIndexedMemoryAccess(stmt.secondaryExpr.get()) ||
        exprHasIndexedMemoryAccess(stmt.condition.get()) ||
        (stmt.local.init && stmt.local.init->expr &&
         exprHasIndexedMemoryAccess(stmt.local.init->expr.get()))) {
        return true;
    }
    if (stmt.thenStmt && stmtHasIndexedMemoryAccess(*stmt.thenStmt)) return true;
    if (stmt.elseStmt && stmtHasIndexedMemoryAccess(*stmt.elseStmt)) return true;
    if (stmt.body && stmtHasIndexedMemoryAccess(*stmt.body)) return true;
    for (const MirStmtPtr& child : stmt.statements) {
        if (stmtHasIndexedMemoryAccess(*child)) return true;
    }
    return false;
}

std::size_t countIndexedStores(const MirStmt& stmt) {
    std::size_t count = 0;
    if (stmt.kind == MirStmtKind::Store && stmt.address &&
        !stmt.address->indices.empty()) {
        ++count;
    }
    if (stmt.thenStmt) count += countIndexedStores(*stmt.thenStmt);
    if (stmt.elseStmt) count += countIndexedStores(*stmt.elseStmt);
    if (stmt.body) count += countIndexedStores(*stmt.body);
    for (const MirStmtPtr& child : stmt.statements) {
        count += countIndexedStores(*child);
    }
    return count;
}

bool stmtContainsSpecializedMemoryEffect(const MirStmt& stmt) {
    if (stmt.kind == MirStmtKind::VectorMulAdd ||
        stmt.kind == MirStmtKind::VectorFill ||
        stmt.kind == MirStmtKind::VectorAxpy ||
        stmt.kind == MirStmtKind::VectorDivAdd ||
        stmt.kind == MirStmtKind::ParallelFor) {
        return true;
    }
    if (stmt.thenStmt && stmtContainsSpecializedMemoryEffect(*stmt.thenStmt)) {
        return true;
    }
    if (stmt.elseStmt && stmtContainsSpecializedMemoryEffect(*stmt.elseStmt)) {
        return true;
    }
    if (stmt.body && stmtContainsSpecializedMemoryEffect(*stmt.body)) return true;
    for (const MirStmtPtr& child : stmt.statements) {
        if (stmtContainsSpecializedMemoryEffect(*child)) return true;
    }
    return false;
}

bool stmtContainsParallelCandidate(const MirStmt& stmt) {
    auto candidate = stmt.metadata.find("parallel_candidate");
    if (candidate != stmt.metadata.end() && candidate->second == "true") return true;
    if (stmt.thenStmt && stmtContainsParallelCandidate(*stmt.thenStmt)) return true;
    if (stmt.elseStmt && stmtContainsParallelCandidate(*stmt.elseStmt)) return true;
    if (stmt.body && stmtContainsParallelCandidate(*stmt.body)) return true;
    for (const MirStmtPtr& child : stmt.statements) {
        if (stmtContainsParallelCandidate(*child)) return true;
    }
    return false;
}

bool exprContainsFirstClassVector(const MirExpr* expression) {
    if (!expression) return false;
    if (expression->type.isVector()) return true;
    if (expression->address) {
        for (const MirExprPtr& index : expression->address->indices) {
            if (exprContainsFirstClassVector(index.get())) return true;
        }
    }
    for (const MirExprPtr& operand : expression->operands) {
        if (exprContainsFirstClassVector(operand.get())) return true;
    }
    return false;
}

bool stmtContainsFirstClassVector(const MirStmt& statement) {
    if (statement.local.type.isVector() ||
        (statement.local.init && statement.local.init->expr &&
         exprContainsFirstClassVector(statement.local.init->expr.get())) ||
        exprContainsFirstClassVector(statement.expr.get()) ||
        exprContainsFirstClassVector(statement.secondaryExpr.get()) ||
        exprContainsFirstClassVector(statement.condition.get())) {
        return true;
    }
    if (statement.thenStmt && stmtContainsFirstClassVector(*statement.thenStmt)) {
        return true;
    }
    if (statement.elseStmt && stmtContainsFirstClassVector(*statement.elseStmt)) {
        return true;
    }
    if (statement.body && stmtContainsFirstClassVector(*statement.body)) return true;
    for (const MirStmtPtr& child : statement.statements) {
        if (stmtContainsFirstClassVector(*child)) return true;
    }
    return false;
}

bool canUnrollReadOnlyIndexedLoop(const MirStmt& body) {
    // An indexed load is safe to duplicate when the loop contains no indexed
    // store or call that could mutate the loaded object between the copies.
    // This is intentionally a small, cost-bounded relaxation of the scalar
    // unroller: alias-unsafe and control-flow-heavy loops keep their tail form.
    return !stmtContainsFirstClassVector(body) && stmtHasIndexedMemoryAccess(body) &&
           countIndexedStores(body) == 0 &&
           !stmtContainsSpecializedMemoryEffect(body) &&
           !stmtHasCall(body) && !stmtHasBreakOrContinue(body) &&
           !stmtContainsLoop(body) && !stmtContainsParallelCandidate(body) &&
           statementCost(body) <= 48;
}

bool tryMainTailUnrollLoop(MirStmt& stmt, std::size_t factor,
                           const std::string& reason,
                           bool allowNestedLoops = false) {
    if ((!allowNestedLoops && stmtContainsLoop(*stmt.body)) || factor < 2 ||
        stmt.metadata["bound_op"] != "<" || stmt.metadata["step"] != "1" ||
        !stmt.condition || stmt.condition->kind != MirExprKind::Binary ||
        stmt.condition->op != "<" || stmt.condition->operands.size() != 2) {
        return false;
    }
    const std::string induction = stmt.metadata["induction"];
    if (!isLoadOf(stmt.condition->operands[0].get(), induction)) return false;
    std::int64_t lower = 0;
    if (!parseExactInt(stmt.metadata["lower"], lower) || lower < 0) return false;

    auto mainLoop = std::make_unique<MirStmt>(std::move(stmt));
    MirStmtPtr tailLoop = cloneMirStmt(*mainLoop);
    MirStmtPtr sourceBody = std::move(mainLoop->body);
    MirStmtPtr bodyTemplate = cloneMirStmt(*sourceBody);
    mainLoop->body = std::make_unique<MirStmt>();
    mainLoop->body->kind = MirStmtKind::Block;
    mainLoop->body->loc = mainLoop->loc;
    for (std::size_t iteration = 0; iteration < factor; ++iteration) {
        MirStmtPtr body =
            iteration == 0 ? std::move(sourceBody) : cloneMirStmt(*bodyTemplate);
        body->metadata["partial_unroll_iteration"] = std::to_string(iteration);
        mainLoop->body->statements.push_back(std::move(body));
    }

    MirExprPtr upper = cloneMirExpr(*mainLoop->condition->operands[1]);
    MirExprPtr mainUpper = makeBinaryExpr(
        mainLoop->loc, "-", cloneMirExpr(*upper),
        makeIntConst(mainLoop->loc, static_cast<std::int64_t>(factor)));
    mainLoop->condition = makeBinaryExpr(
        mainLoop->loc, "<=", makeScalarLoad(mainLoop->loc, induction, Type::intType()),
        std::move(mainUpper));
    const std::string label = std::to_string(factor) + "-" + reason;
    mainLoop->metadata["partial_unroll"] = label + "-main";
    tailLoop->metadata["partial_unroll"] = label + "-tail";

    auto guardedMain = std::make_unique<MirStmt>();
    guardedMain->kind = MirStmtKind::If;
    guardedMain->loc = mainLoop->loc;
    guardedMain->condition = makeBinaryExpr(
        mainLoop->loc, ">=", std::move(upper),
        makeIntConst(mainLoop->loc, static_cast<std::int64_t>(factor)));
    guardedMain->thenStmt = std::move(mainLoop);
    guardedMain->metadata["partial_unroll"] = label + "-entry-guard";

    MirStmt replacement;
    replacement.kind = MirStmtKind::Block;
    replacement.loc = tailLoop->loc;
    replacement.metadata["partial_unroll"] = label + "-main-tail";
    replacement.statements.push_back(std::move(guardedMain));
    replacement.statements.push_back(std::move(tailLoop));
    stmt = std::move(replacement);
    return true;
}

std::size_t partialUnrollExpressionCost(const MirExpr& expression) {
    std::size_t cost = 1;
    if (expression.kind == MirExprKind::WideMulMod) {
        cost = 12;
    } else if (expression.kind == MirExprKind::Call) {
        // Small direct callees are commonly inlined after MacroIR.  Charge enough
        // to avoid treating a call as a scalar leaf, while leaving expensive
        // arithmetic intrinsics and division as the dominant growth constraints.
        cost = 4;
    } else if (expression.kind == MirExprKind::ArithmeticRecurrence ||
               expression.kind == MirExprKind::VectorMapReduce) {
        cost = 8;
    } else if (expression.kind == MirExprKind::Select) {
        cost = 2;
    } else if (expression.kind == MirExprKind::Binary &&
               (expression.op == "/" || expression.op == "%")) {
        cost = 8;
    }
    if (expression.address) {
        for (const MirExprPtr& index : expression.address->indices) {
            cost += partialUnrollExpressionCost(*index);
        }
    }
    for (const MirExprPtr& operand : expression.operands) {
        cost += partialUnrollExpressionCost(*operand);
    }
    return cost;
}

std::size_t partialUnrollAddressCost(const MirAddress* address) {
    if (!address) return 0;
    std::size_t cost = 1;
    for (const MirExprPtr& index : address->indices) {
        cost += partialUnrollExpressionCost(*index);
    }
    return cost;
}

std::size_t partialUnrollInitCost(const MirInit* init) {
    if (!init) return 0;
    std::size_t cost =
        init->expr ? partialUnrollExpressionCost(*init->expr) : 0;
    for (const MirInitPtr& child : init->children) {
        cost += partialUnrollInitCost(child.get());
    }
    return cost;
}

std::size_t partialUnrollCost(const MirStmt& stmt) {
    std::size_t cost = 1 + partialUnrollAddressCost(stmt.address.get()) +
                       partialUnrollAddressCost(stmt.sourceAddress.get()) +
                       partialUnrollAddressCost(stmt.coefficientAddress.get()) +
                       partialUnrollInitCost(stmt.local.init.get());
    for (const MirExpr* expr :
         {stmt.expr.get(), stmt.secondaryExpr.get(), stmt.condition.get()}) {
        if (expr) cost += partialUnrollExpressionCost(*expr);
    }
    for (const MirExprPtr& operand : stmt.operands) {
        cost += partialUnrollExpressionCost(*operand);
    }
    if (stmt.thenStmt) cost += partialUnrollCost(*stmt.thenStmt);
    if (stmt.elseStmt) cost += partialUnrollCost(*stmt.elseStmt);
    if (stmt.body) cost += partialUnrollCost(*stmt.body);
    for (const MirStmtPtr& child : stmt.statements) {
        cost += partialUnrollCost(*child);
    }
    return cost;
}

bool fitsPartialUnrollGrowthBudget(const MirStmt& body, std::size_t factor,
                                   std::size_t budget = 128) {
    if (factor < 2) return false;
    const std::size_t cost = partialUnrollCost(body);
    return cost <= budget / (factor - 1);
}

bool hasStableLocalUpperBound(const MirStmt& loop,
                              const std::set<std::string>& globalScalars) {
    if (!loop.condition || loop.condition->kind != MirExprKind::Binary ||
        loop.condition->operands.size() != 2) {
        return false;
    }
    const MirExpr* upper = loop.condition->operands[1].get();
    if (isScalarConst(*upper)) return true;
    const std::string* upperName = scalarLoadName(upper);
    if (!upperName || globalScalars.find(*upperName) != globalScalars.end()) {
        return false;
    }
    std::set<std::string> reads;
    std::set<std::string> writes;
    collectStmtReadsWrites(*loop.body, reads, writes);
    return writes.find(*upperName) == writes.end();
}

MirStmtPtr makePartialUnrollGuard(const MirStmt& loop) {
    auto inverted = std::make_unique<MirExpr>();
    inverted->kind = MirExprKind::Unary;
    inverted->loc = loop.condition->loc;
    inverted->type = Type::intType();
    inverted->op = "!";
    inverted->operands.push_back(cloneMirExpr(*loop.condition));

    auto stop = std::make_unique<MirStmt>();
    stop->kind = MirStmtKind::Break;
    stop->loc = loop.loc;
    auto guard = std::make_unique<MirStmt>();
    guard->kind = MirStmtKind::If;
    guard->loc = loop.loc;
    guard->condition = std::move(inverted);
    guard->thenStmt = std::move(stop);
    guard->metadata["partial_unroll_guard"] = "true";
    return guard;
}

void countInductionIndexedLoads(const MirExpr* expr, const std::string& induction,
                                std::size_t& count) {
    if (!expr) return;
    if (expr->kind == MirExprKind::Load && expr->address &&
        !expr->address->indices.empty()) {
        for (const MirExprPtr& index : expr->address->indices) {
            if (exprReadsName(index.get(), induction)) {
                ++count;
                break;
            }
        }
    }
    if (expr->address) {
        for (const MirExprPtr& index : expr->address->indices) {
            countInductionIndexedLoads(index.get(), induction, count);
        }
    }
    for (const MirExprPtr& operand : expr->operands) {
        countInductionIndexedLoads(operand.get(), induction, count);
    }
}

bool analyzeOrderedRecurrenceBody(const MirStmt& stmt, const std::string& induction,
                                  std::size_t& indexedLoads) {
    if ((stmt.kind == MirStmtKind::Store && stmt.address &&
         !stmt.address->indices.empty()) ||
        stmt.kind == MirStmtKind::VectorMulAdd || stmt.kind == MirStmtKind::VectorFill ||
        stmt.kind == MirStmtKind::VectorAxpy || stmt.kind == MirStmtKind::VectorDivAdd ||
        stmt.kind == MirStmtKind::ParallelFor) {
        return false;
    }
    if (stmt.local.init && stmt.local.init->expr) {
        countInductionIndexedLoads(stmt.local.init->expr.get(), induction, indexedLoads);
    }
    countInductionIndexedLoads(stmt.expr.get(), induction, indexedLoads);
    countInductionIndexedLoads(stmt.secondaryExpr.get(), induction, indexedLoads);
    countInductionIndexedLoads(stmt.condition.get(), induction, indexedLoads);
    for (const MirExprPtr& operand : stmt.operands) {
        countInductionIndexedLoads(operand.get(), induction, indexedLoads);
    }
    if (stmt.thenStmt &&
        !analyzeOrderedRecurrenceBody(*stmt.thenStmt, induction, indexedLoads)) {
        return false;
    }
    if (stmt.elseStmt &&
        !analyzeOrderedRecurrenceBody(*stmt.elseStmt, induction, indexedLoads)) {
        return false;
    }
    if (stmt.body && !analyzeOrderedRecurrenceBody(*stmt.body, induction, indexedLoads)) {
        return false;
    }
    for (const MirStmtPtr& child : stmt.statements) {
        if (!analyzeOrderedRecurrenceBody(*child, induction, indexedLoads)) return false;
    }
    return true;
}

bool hasConditionalReplacementStore(const MirStmt& stmt, const std::string& accumulator,
                                    bool conditionReadsAccumulator) {
    if (stmt.kind == MirStmtKind::Store &&
        isScalarAddressOf(stmt.address.get(), accumulator)) {
        return conditionReadsAccumulator && stmt.expr &&
               !exprReadsName(stmt.expr.get(), accumulator);
    }
    bool found = false;
    if (stmt.kind == MirStmtKind::If && stmt.condition) {
        conditionReadsAccumulator |= exprReadsName(stmt.condition.get(), accumulator);
    }
    if (stmt.thenStmt) {
        found |= hasConditionalReplacementStore(*stmt.thenStmt, accumulator,
                                                conditionReadsAccumulator);
    }
    if (stmt.elseStmt) {
        found |= hasConditionalReplacementStore(*stmt.elseStmt, accumulator,
                                                conditionReadsAccumulator);
    }
    if (stmt.body) {
        found |= hasConditionalReplacementStore(*stmt.body, accumulator,
                                                conditionReadsAccumulator);
    }
    for (const MirStmtPtr& child : stmt.statements) {
        found |= hasConditionalReplacementStore(*child, accumulator,
                                                conditionReadsAccumulator);
    }
    return found;
}

bool orderedLoopBoundIsStable(const MirStmt& loop) {
    if (!loop.body || !loop.condition ||
        loop.condition->kind != MirExprKind::Binary ||
        loop.condition->operands.size() != 2) {
        return false;
    }
    std::set<std::string> boundReads;
    std::set<std::string> bodyReads;
    std::set<std::string> bodyWrites;
    collectExprReads(*loop.condition->operands[1], boundReads);
    collectStmtReadsWrites(*loop.body, bodyReads, bodyWrites);
    return std::none_of(boundReads.begin(), boundReads.end(),
                        [&](const std::string& name) {
                            return bodyWrites.count(name) != 0;
                        });
}

bool tryMainTailUnrollOrderedRecurrenceLoop(
    MirStmt& stmt, const std::set<std::string>& promotedMemoryCells) {
    if (stmt.metadata["bound_op"] != "<" || stmt.metadata["step"] != "1" ||
        !stmt.condition || stmt.condition->kind != MirExprKind::Binary ||
        stmt.condition->op != "<" || stmt.condition->operands.size() != 2) {
        return false;
    }
    if (!orderedLoopBoundIsStable(stmt)) return false;
    const std::string induction = stmt.metadata["induction"];
    if (!isLoadOf(stmt.condition->operands[0].get(), induction)) return false;

    std::set<std::string> reads;
    std::set<std::string> writes;
    collectStmtReadsWrites(*stmt.body, reads, writes);
    writes.erase(induction);
    if (writes.size() != 1 || reads.find(*writes.begin()) == reads.end() ||
        promotedMemoryCells.find(*writes.begin()) == promotedMemoryCells.end() ||
        scalarStoreCount(*stmt.body, *writes.begin()) != 1 ||
        !hasConditionalReplacementStore(*stmt.body, *writes.begin(), false)) {
        return false;
    }

    std::size_t indexedLoads = 0;
    if (!analyzeOrderedRecurrenceBody(*stmt.body, induction, indexedLoads) ||
        indexedLoads < 2) {
        return false;
    }

    auto mainLoop = std::make_unique<MirStmt>(std::move(stmt));
    MirStmtPtr tailLoop = cloneMirStmt(*mainLoop);
    MirStmtPtr first = std::move(mainLoop->body);
    MirStmtPtr second = cloneMirStmt(*first);
    first->metadata["partial_unroll_iteration"] = "0";
    second->metadata["partial_unroll_iteration"] = "1";
    mainLoop->body = std::make_unique<MirStmt>();
    mainLoop->body->kind = MirStmtKind::Block;
    mainLoop->body->loc = mainLoop->loc;
    mainLoop->body->statements.push_back(std::move(first));
    mainLoop->body->statements.push_back(std::move(second));

    MirExprPtr originalCondition = cloneMirExpr(*mainLoop->condition);
    MirExprPtr nextInduction = makeBinaryExpr(
        mainLoop->loc, "+", makeScalarLoad(mainLoop->loc, induction, Type::intType()),
        makeIntConst(mainLoop->loc, 1));
    MirExprPtr nextAvailable =
        makeBinaryExpr(mainLoop->loc, "<", std::move(nextInduction),
                       cloneMirExpr(*mainLoop->condition->operands[1]));
    mainLoop->condition = makeBinaryExpr(mainLoop->loc, "&&", std::move(originalCondition),
                                         std::move(nextAvailable));
    mainLoop->metadata["partial_unroll"] = "2-ordered-recurrence-main";
    tailLoop->metadata["partial_unroll"] = "2-ordered-recurrence-tail";

    MirStmt replacement;
    replacement.kind = MirStmtKind::Block;
    replacement.loc = mainLoop->loc;
    replacement.metadata["partial_unroll"] = "2-ordered-recurrence-main-tail";
    replacement.statements.push_back(std::move(mainLoop));
    replacement.statements.push_back(std::move(tailLoop));
    stmt = std::move(replacement);
    return true;
}

bool tryGuardedPartialUnrollFourWay(MirStmt& stmt) {
    if (stmtContainsLoop(*stmt.body) ||
        (stmt.metadata["canonical"] == "true" && stmt.metadata["step"] != "1")) {
        return false;
    }
    MirStmtPtr first = std::move(stmt.body);
    MirStmtPtr second = cloneMirStmt(*first);
    MirStmtPtr third = cloneMirStmt(*first);
    MirStmtPtr fourth = cloneMirStmt(*first);
    first->metadata["partial_unroll_iteration"] = "0";
    second->metadata["partial_unroll_iteration"] = "1";
    third->metadata["partial_unroll_iteration"] = "2";
    fourth->metadata["partial_unroll_iteration"] = "3";
    stmt.body = std::make_unique<MirStmt>();
    stmt.body->kind = MirStmtKind::Block;
    stmt.body->loc = stmt.loc;
    stmt.body->statements.push_back(std::move(first));
    stmt.body->statements.push_back(makePartialUnrollGuard(stmt));
    stmt.body->statements.push_back(std::move(second));
    stmt.body->statements.push_back(makePartialUnrollGuard(stmt));
    stmt.body->statements.push_back(std::move(third));
    stmt.body->statements.push_back(makePartialUnrollGuard(stmt));
    stmt.body->statements.push_back(std::move(fourth));
    stmt.metadata["partial_unroll"] = "4-guarded";
    return true;
}

void collectPromotedMemoryCellLocals(const MirStmt& stmt,
                                     std::set<std::string>& promotedMemoryCells) {
    if (stmt.kind == MirStmtKind::Local &&
        stmt.local.metadata.find("promoted_memory_cell") != stmt.local.metadata.end()) {
        promotedMemoryCells.insert(stmt.local.name);
    }
    if (stmt.thenStmt) collectPromotedMemoryCellLocals(*stmt.thenStmt, promotedMemoryCells);
    if (stmt.elseStmt) collectPromotedMemoryCellLocals(*stmt.elseStmt, promotedMemoryCells);
    if (stmt.body) collectPromotedMemoryCellLocals(*stmt.body, promotedMemoryCells);
    for (const MirStmtPtr& child : stmt.statements) {
        collectPromotedMemoryCellLocals(*child, promotedMemoryCells);
    }
}

bool unrollOrderedRecurrenceStmt(MirStmt& stmt,
                                 const std::set<std::string>& promotedMemoryCells) {
    bool changed = false;
    if (stmt.thenStmt) {
        changed |= unrollOrderedRecurrenceStmt(*stmt.thenStmt, promotedMemoryCells);
    }
    if (stmt.elseStmt) {
        changed |= unrollOrderedRecurrenceStmt(*stmt.elseStmt, promotedMemoryCells);
    }
    if (stmt.body) changed |= unrollOrderedRecurrenceStmt(*stmt.body, promotedMemoryCells);
    for (MirStmtPtr& child : stmt.statements) {
        changed |= unrollOrderedRecurrenceStmt(*child, promotedMemoryCells);
    }
    if (stmt.kind != MirStmtKind::While || !stmt.body ||
        stmt.body->kind != MirStmtKind::Block || stmt.metadata["canonical"] != "true" ||
        !stmt.metadata["partial_unroll"].empty() || stmtHasBreakOrContinue(*stmt.body) ||
        stmtHasCall(*stmt.body) || stmtContainsLoop(*stmt.body) ||
        statementCost(*stmt.body) > 32) {
        return changed;
    }
    const std::string induction = stmt.metadata["induction"];
    if (induction.empty() || scalarStoreCount(*stmt.body, induction) != 1 ||
        !stmt.condition || exprHasSideEffects(*stmt.condition) ||
        stmtContainsIntegerDivision(*stmt.body)) {
        return changed;
    }
    return tryMainTailUnrollOrderedRecurrenceLoop(stmt, promotedMemoryCells) || changed;
}

class OrderedRecurrenceUnrollPass final : public MirPass {
public:
    std::string name() const override { return "ordered-recurrence-unroll"; }
    bool run(MirModule& module) override {
        bool changed = false;
        for (MirFunction& function : module.functions) {
            if (!function.body) continue;
            std::set<std::string> promotedMemoryCells;
            collectPromotedMemoryCellLocals(*function.body, promotedMemoryCells);
            changed |= unrollOrderedRecurrenceStmt(*function.body, promotedMemoryCells);
        }
        return changed;
    }
};

bool partiallyUnrollStmt(MirStmt& stmt,
                         const std::set<std::string>& globalScalars) {
    auto parallelCandidate = stmt.metadata.find("parallel_candidate");
    if (parallelCandidate != stmt.metadata.end() &&
        parallelCandidate->second == "true") {
        return false;
    }
    bool changed = partiallyUnrollChildren(stmt, globalScalars);
    if (stmt.kind != MirStmtKind::While || !stmt.body ||
        stmt.body->kind != MirStmtKind::Block || stmt.metadata["canonical"] != "true" ||
        !stmt.metadata["partial_unroll"].empty() || stmtHasBreakOrContinue(*stmt.body) ||
        statementCost(*stmt.body) > 96) {
        return changed;
    }
    const std::string induction = stmt.metadata["induction"];
    if (induction.empty() || scalarStoreCount(*stmt.body, induction) != 1 || !stmt.condition ||
        exprHasSideEffects(*stmt.condition)) {
        return changed;
    }
    if (stmtContainsRuntimeIntegerDivision(*stmt.body) &&
        hasStableLocalUpperBound(stmt, globalScalars) &&
        fitsPartialUnrollGrowthBudget(*stmt.body, 4, 384)) {
        return tryMainTailUnrollLoop(stmt, 4, "division") || changed;
    }
    if (stmtHasCall(*stmt.body) &&
        hasStableLocalUpperBound(stmt, globalScalars) &&
        fitsPartialUnrollGrowthBudget(*stmt.body, 8)) {
        return tryMainTailUnrollLoop(stmt, 8, "ordered-call") || changed;
    }
    // A small direct call may remain in MacroIR when the backend has a cheaper
    // inline form.  For a streaming loop with one indexed store, a main/tail
    // expansion exposes independent iterations without duplicating a nested
    // algorithm or an unbounded memory pattern.
    if (stmtHasCall(*stmt.body) && countIndexedStores(*stmt.body) == 1 &&
        !stmtContainsLoop(*stmt.body) && hasStableLocalUpperBound(stmt, globalScalars) &&
        fitsPartialUnrollGrowthBudget(*stmt.body, 20, 512)) {
        return tryMainTailUnrollLoop(stmt, 20, "streaming-call") || changed;
    }
    if (canUnrollReadOnlyIndexedLoop(*stmt.body) &&
        hasStableLocalUpperBound(stmt, globalScalars) &&
        fitsPartialUnrollGrowthBudget(*stmt.body, 2, 256)) {
        return tryMainTailUnrollLoop(stmt, 2, "read-only-indexed") || changed;
    }
    if (stmtContainsIntegerDivision(*stmt.body) || stmtHasCall(*stmt.body)) {
        const std::size_t growthBudget =
            stmtContainsIntegerDivision(*stmt.body) ? 384 : 128;
        if (fitsPartialUnrollGrowthBudget(*stmt.body, 4, growthBudget)) {
            return tryGuardedPartialUnrollFourWay(stmt) || changed;
        }
        return changed;
    }
    if (stmtContainsLoop(*stmt.body) &&
        !stmtContainsSpecializedMemoryEffect(*stmt.body) &&
        !stmtContainsParallelCandidate(*stmt.body) &&
        hasStableLocalUpperBound(stmt, globalScalars) &&
        fitsPartialUnrollGrowthBudget(*stmt.body, 2)) {
        return tryMainTailUnrollLoop(stmt, 2, "nested-scalar", true) || changed;
    }
    if (statementCost(*stmt.body) <= 24 &&
        !stmtHasIndexedMemoryAccess(*stmt.body) &&
        hasStableLocalUpperBound(stmt, globalScalars) &&
        fitsPartialUnrollGrowthBudget(*stmt.body, 4)) {
        return tryMainTailUnrollLoop(stmt, 4, "scalar") || changed;
    }
    return changed;
}

class PartialUnrollPass final : public MirPass {
public:
    std::string name() const override { return "partial-unroll"; }
    bool run(MirModule& module) override {
        bool changed = false;
        std::set<std::string> globalScalars;
        for (const MirDecl& global : module.globals) {
            if (global.type.isScalar()) globalScalars.insert(global.name);
        }
        for (MirFunction& function : module.functions) {
            if (function.body) {
                changed |= partiallyUnrollStmt(*function.body, globalScalars);
            }
        }
        return changed;
    }
};

void substituteScalarExpressions(
    MirStmt& stmt, const std::unordered_map<std::string, MirExprPtr>& replacements) {
    if (stmt.local.init && stmt.local.init->expr) {
        stmt.local.init->expr = substituteExpr(*stmt.local.init->expr, replacements);
    }
    if (stmt.address) {
        for (MirExprPtr& index : stmt.address->indices) {
            index = substituteExpr(*index, replacements);
        }
    }
    if (stmt.expr) stmt.expr = substituteExpr(*stmt.expr, replacements);
    if (stmt.secondaryExpr) {
        stmt.secondaryExpr = substituteExpr(*stmt.secondaryExpr, replacements);
    }
    if (stmt.condition) stmt.condition = substituteExpr(*stmt.condition, replacements);
    if (stmt.thenStmt) substituteScalarExpressions(*stmt.thenStmt, replacements);
    if (stmt.elseStmt) substituteScalarExpressions(*stmt.elseStmt, replacements);
    if (stmt.body) substituteScalarExpressions(*stmt.body, replacements);
    for (MirStmtPtr& child : stmt.statements) {
        substituteScalarExpressions(*child, replacements);
    }
}

MC_DEFINE_MIR_PASS_FACTORY(OrderedRecurrenceUnrollPass)
MC_DEFINE_MIR_PASS_FACTORY(PartialUnrollPass)

}  // namespace mc::mir_detail
