#include "mir_pass_sparse_array.h"

namespace mc::mir_detail {
namespace {

bool canonicalZeroUnitLoop(const MirStmt& loop, std::string& induction,
                           const MirExpr*& upper) {
    if (loop.kind != MirStmtKind::While || !loop.body ||
        loop.body->kind != MirStmtKind::Block ||
        loop.metadata.find("canonical") == loop.metadata.end() ||
        loop.metadata.at("canonical") != "true" ||
        loop.metadata.at("lower") != "0" || loop.metadata.at("step") != "1" ||
        !loop.condition || loop.condition->kind != MirExprKind::Binary ||
        loop.condition->op != "<" || loop.condition->operands.size() != 2) {
        return false;
    }
    const std::string* name = scalarLoadName(loop.condition->operands[0].get());
    if (!name || exprHasSideEffects(*loop.condition->operands[1])) return false;
    induction = *name;
    upper = loop.condition->operands[1].get();
    return true;
}

bool exactUnitStep(const MirStmt& stmt, const std::string& induction) {
    std::string step;
    return stmt.kind == MirStmtKind::Store &&
           isScalarAddressOf(stmt.address.get(), induction) &&
           matchStepExpr(stmt.expr.get(), induction, step) && step == "1";
}

bool pureScalarLocal(const MirStmt& stmt) {
    return stmt.kind == MirStmtKind::Local && stmt.local.type.isScalar() &&
           stmt.local.init && stmt.local.init->kind == MirInitKind::Expr &&
           stmt.local.init->expr && !exprHasSideEffects(*stmt.local.init->expr);
}

bool expressionUsesOnly(const MirExpr& expr,
                        const std::set<std::string>& allowed) {
    if (expr.kind == MirExprKind::Call) return false;
    if (expr.address) {
        if (!expr.address->indices.empty() ||
            allowed.find(expr.address->name) == allowed.end()) {
            return false;
        }
    }
    for (const MirExprPtr& operand : expr.operands) {
        if (!expressionUsesOnly(*operand, allowed)) return false;
    }
    return true;
}

bool unwrapContinueGuard(const MirStmt& stmt, const std::string& induction,
                         MirExprPtr& activeCondition) {
    if (stmt.kind != MirStmtKind::If || stmt.elseStmt || !stmt.condition ||
        !stmt.thenStmt || exprHasSideEffects(*stmt.condition)) {
        return false;
    }
    const MirStmt* body = stmt.thenStmt.get();
    if (body->kind != MirStmtKind::Block) return false;
    bool step = false;
    bool continued = false;
    for (const MirStmtPtr& child : body->statements) {
        if (exactUnitStep(*child, induction) && !step) {
            step = true;
        } else if (child->kind == MirStmtKind::Continue && !continued) {
            continued = true;
        } else if (child->kind != MirStmtKind::Nop) {
            return false;
        }
    }
    if (!step || !continued) return false;
    auto negated = std::make_unique<MirExpr>();
    negated->kind = MirExprKind::Unary;
    negated->loc = stmt.condition->loc;
    negated->type = Type::intType();
    negated->op = "!";
    negated->operands.push_back(cloneMirExpr(*stmt.condition));
    activeCondition = std::move(negated);
    return true;
}

bool matchMulTerm(const MirExpr& expr, const std::string& major,
                  const MirExpr*& stride) {
    if (expr.kind != MirExprKind::Binary || expr.op != "*" ||
        expr.operands.size() != 2) {
        return false;
    }
    if (isLoadOf(expr.operands[0].get(), major)) {
        stride = expr.operands[1].get();
        return true;
    }
    if (isLoadOf(expr.operands[1].get(), major)) {
        stride = expr.operands[0].get();
        return true;
    }
    return false;
}

bool mixedRadixLinearization(const MirExpr& expr, const std::string& major,
                             const std::string& minor,
                             const MirExpr& expectedStride) {
    if (expr.kind != MirExprKind::Binary || expr.op != "+" ||
        expr.operands.size() != 2) {
        return false;
    }
    const MirExpr* stride = nullptr;
    bool matched =
        isLoadOf(expr.operands[0].get(), minor) &&
        matchMulTerm(*expr.operands[1], major, stride);
    matched = matched ||
              (isLoadOf(expr.operands[1].get(), minor) &&
               matchMulTerm(*expr.operands[0], major, stride));
    return matched && stride && sameVectorExpr(*stride, expectedStride);
}

const MirExpr* resolvedLocalValue(
    const MirExpr* expr,
    const std::unordered_map<std::string, const MirExpr*>& locals) {
    std::set<std::string> visited;
    while (expr) {
        const std::string* name = scalarLoadName(expr);
        if (!name || !visited.insert(*name).second) break;
        auto found = locals.find(*name);
        if (found == locals.end()) break;
        expr = found->second;
    }
    return expr;
}

bool summarizeInnerBody(const MirStmt& body, const std::string& array,
                        const std::string& outer, const std::string& inner,
                        const MirExpr& outerExtent, MirExprPtr& active,
                        MirExprPtr& source) {
    if (body.kind != MirStmtKind::Block) return false;
    std::unordered_map<std::string, const MirExpr*> locals;
    const MirStmt* copy = nullptr;
    int latchCount = 0;
    for (const MirStmtPtr& child : body.statements) {
        if (exactUnitStep(*child, inner)) {
            ++latchCount;
            continue;
        }
        if (pureScalarLocal(*child)) {
            locals[child->local.name] = child->local.init->expr.get();
            continue;
        }
        MirExprPtr guard;
        if (unwrapContinueGuard(*child, inner, guard)) {
            if (active) return false;
            active = std::move(guard);
            continue;
        }
        if (child->kind == MirStmtKind::Store && child->address &&
            child->address->name == array && child->address->indices.size() == 1) {
            if (copy) return false;
            copy = child.get();
            continue;
        }
        if (child->kind != MirStmtKind::Nop) return false;
    }
    if (!copy || latchCount != 1 || !copy->expr ||
        !mixedRadixLinearization(*copy->address->indices[0], inner, outer,
                                 outerExtent)) {
        return false;
    }
    const MirExpr* value = resolvedLocalValue(copy->expr.get(), locals);
    if (!value || value->kind != MirExprKind::Load || !value->address ||
        value->address->name != array || value->address->indices.size() != 1) {
        return false;
    }
    source = cloneMirExpr(*value->address->indices[0]);
    if (!active) active = makeIntConst(body.loc, 1);
    return true;
}

bool summarizeOuterBody(const MirStmt& body, const std::string& array,
                        const std::string& outer, const MirExpr& outerExtent,
                        std::string& inner, MirExprPtr& innerExtent,
                        MirExprPtr& active, MirExprPtr& source) {
    if (body.kind != MirStmtKind::Block) return false;
    const MirStmt* innerLoop = nullptr;
    std::size_t innerLoopIndex = 0;
    std::vector<std::pair<std::size_t, std::string>> zeroStores;
    int outerLatch = 0;
    for (std::size_t index = 0; index < body.statements.size(); ++index) {
        const MirStmtPtr& child = body.statements[index];
        if (exactUnitStep(*child, outer)) {
            ++outerLatch;
            continue;
        }
        const MirExpr* upper = nullptr;
        std::string candidate;
        if (canonicalZeroUnitLoop(*child, candidate, upper)) {
            if (innerLoop) return false;
            innerLoop = child.get();
            innerLoopIndex = index;
            inner = candidate;
            innerExtent = cloneMirExpr(*upper);
            continue;
        }
        if (child->kind == MirStmtKind::Store &&
            child->address && child->address->indices.empty() &&
            child->expr && isZero(*child->expr)) {
            zeroStores.push_back({index, child->address->name});
            continue;
        }
        if (pureScalarLocal(*child) || child->kind == MirStmtKind::Nop) continue;
        return false;
    }
    if (!innerLoop || outerLatch != 1 || zeroStores.size() != 1 ||
        zeroStores.front().second != inner ||
        zeroStores.front().first >= innerLoopIndex) {
        return false;
    }
    return summarizeInnerBody(*innerLoop->body, array, outer, inner, outerExtent,
                              active, source);
}

bool summarizeInitializerStmt(
    const MirStmt& stmt, const std::string& array, const std::string& induction,
    MirExprPtr& value, std::unordered_map<std::string, MirExprPtr>& locals,
    int& arrayStores, int& latchStores, bool latchAllowed) {
    if (stmt.kind == MirStmtKind::Block) {
        for (const MirStmtPtr& child : stmt.statements) {
            if (!summarizeInitializerStmt(*child, array, induction, value, locals,
                                          arrayStores, latchStores, latchAllowed)) {
                return false;
            }
        }
        return true;
    }
    if (exactUnitStep(stmt, induction)) {
        if (!latchAllowed) return false;
        ++latchStores;
        return true;
    }
    if (pureScalarLocal(stmt)) {
        locals[stmt.local.name] = substituteExpr(*stmt.local.init->expr, locals);
        return true;
    }
    if (stmt.kind == MirStmtKind::Store && stmt.address &&
        stmt.address->name == array && stmt.address->indices.size() == 1 &&
        isLoadOf(stmt.address->indices[0].get(), induction) && stmt.expr &&
        !exprHasSideEffects(*stmt.expr)) {
        value = substituteExpr(*stmt.expr, locals);
        ++arrayStores;
        return true;
    }
    if (stmt.kind == MirStmtKind::If && stmt.condition && stmt.thenStmt &&
        !exprHasSideEffects(*stmt.condition)) {
        auto cloneLocals = [](const std::unordered_map<std::string, MirExprPtr>& source) {
            std::unordered_map<std::string, MirExprPtr> result;
            for (const auto& item : source) {
                result[item.first] = cloneMirExpr(*item.second);
            }
            return result;
        };
        MirExprPtr before = cloneMirExpr(*value);
        MirExprPtr thenValue = cloneMirExpr(*value);
        auto thenLocals = cloneLocals(locals);
        if (!summarizeInitializerStmt(*stmt.thenStmt, array, induction, thenValue,
                                      thenLocals, arrayStores, latchStores, false)) {
            return false;
        }
        MirExprPtr elseValue = cloneMirExpr(*before);
        if (stmt.elseStmt) {
            auto elseLocals = cloneLocals(locals);
            if (!summarizeInitializerStmt(*stmt.elseStmt, array, induction, elseValue,
                                          elseLocals, arrayStores, latchStores, false)) {
                return false;
            }
        }
        auto selected = std::make_unique<MirExpr>();
        selected->kind = MirExprKind::Select;
        selected->loc = stmt.loc;
        selected->type = Type::intType();
        selected->operands.push_back(substituteExpr(*stmt.condition, locals));
        selected->operands.push_back(std::move(thenValue));
        selected->operands.push_back(std::move(elseValue));
        value = std::move(selected);
        return true;
    }
    return stmt.kind == MirStmtKind::Nop;
}

bool proveInitializer(const MirStmt& loop, const std::string& array,
                      std::size_t index, PointwiseInitializerProof& proof) {
    const MirExpr* upper = nullptr;
    std::string induction;
    if (!canonicalZeroUnitLoop(loop, induction, upper)) return false;
    MirExprPtr value = makeIntConst(loop.loc, 0);
    std::unordered_map<std::string, MirExprPtr> locals;
    int arrayStores = 0;
    int latchStores = 0;
    if (!summarizeInitializerStmt(*loop.body, array, induction, value, locals,
                                  arrayStores, latchStores, true) ||
        arrayStores == 0 || latchStores != 1) {
        return false;
    }
    std::set<std::string> allowed = {induction};
    if (!expressionUsesOnly(*value, allowed)) return false;
    proof.statementIndex = index;
    proof.induction = induction;
    proof.upper = cloneMirExpr(*upper);
    proof.value = std::move(value);
    return true;
}

bool expressionReferencesArray(const MirExpr* expr, const std::string& array) {
    if (!expr) return false;
    if (expr->address && expr->address->name == array) return true;
    if (expr->address) {
        for (const MirExprPtr& index : expr->address->indices) {
            if (expressionReferencesArray(index.get(), array)) return true;
        }
    }
    for (const MirExprPtr& operand : expr->operands) {
        if (expressionReferencesArray(operand.get(), array)) return true;
    }
    return false;
}

bool addressReferencesArray(const MirAddress* address,
                            const std::string& array) {
    if (!address) return false;
    if (address->name == array) return true;
    for (const MirExprPtr& index : address->indices) {
        if (expressionReferencesArray(index.get(), array)) return true;
    }
    return false;
}

bool initializerReferencesArray(const MirInit* init,
                                const std::string& array) {
    if (!init) return false;
    if (expressionReferencesArray(init->expr.get(), array)) return true;
    for (const MirInitPtr& child : init->children) {
        if (initializerReferencesArray(child.get(), array)) return true;
    }
    return false;
}

bool statementReferencesArray(const MirStmt& stmt, const std::string& array) {
    if (addressReferencesArray(stmt.address.get(), array) ||
        addressReferencesArray(stmt.sourceAddress.get(), array) ||
        addressReferencesArray(stmt.coefficientAddress.get(), array) ||
        expressionReferencesArray(stmt.expr.get(), array) ||
        expressionReferencesArray(stmt.secondaryExpr.get(), array) ||
        expressionReferencesArray(stmt.condition.get(), array)) {
        return true;
    }
    if (initializerReferencesArray(stmt.local.init.get(), array)) return true;
    for (const MirExprPtr& operand : stmt.operands) {
        if (expressionReferencesArray(operand.get(), array)) return true;
    }
    if (stmt.thenStmt && statementReferencesArray(*stmt.thenStmt, array)) return true;
    if (stmt.elseStmt && statementReferencesArray(*stmt.elseStmt, array)) return true;
    if (stmt.body && statementReferencesArray(*stmt.body, array)) return true;
    for (const MirStmtPtr& child : stmt.statements) {
        if (statementReferencesArray(*child, array)) return true;
    }
    return false;
}

bool findCallExpr(const MirStmt& stmt, const std::string& callee,
                  const MirExpr*& found) {
    auto inspect = [&](const MirExpr* expr, auto&& inspectRef) -> bool {
        if (!expr) return true;
        if (expr->kind == MirExprKind::Call && expr->callee == callee) {
            if (found) return false;
            found = expr;
        }
        if (expr->address) {
            for (const MirExprPtr& index : expr->address->indices) {
                if (!inspectRef(index.get(), inspectRef)) return false;
            }
        }
        for (const MirExprPtr& operand : expr->operands) {
            if (!inspectRef(operand.get(), inspectRef)) return false;
        }
        return true;
    };
    auto inspectAddress = [&](const MirAddress* address) {
        if (!address) return true;
        for (const MirExprPtr& index : address->indices) {
            if (!inspect(index.get(), inspect)) return false;
        }
        return true;
    };
    auto inspectInit = [&](const MirInit* init, auto&& self) -> bool {
        if (!init) return true;
        if (!inspect(init->expr.get(), inspect)) return false;
        for (const MirInitPtr& child : init->children) {
            if (!self(child.get(), self)) return false;
        }
        return true;
    };
    if (!inspectAddress(stmt.address.get()) ||
        !inspectAddress(stmt.sourceAddress.get()) ||
        !inspectAddress(stmt.coefficientAddress.get()) ||
        !inspect(stmt.expr.get(), inspect) ||
        !inspect(stmt.secondaryExpr.get(), inspect) ||
        !inspect(stmt.condition.get(), inspect) ||
        !inspectInit(stmt.local.init.get(), inspectInit)) {
        return false;
    }
    for (const MirExprPtr& operand : stmt.operands) {
        if (!inspect(operand.get(), inspect)) return false;
    }
    if (stmt.thenStmt && !findCallExpr(*stmt.thenStmt, callee, found)) return false;
    if (stmt.elseStmt && !findCallExpr(*stmt.elseStmt, callee, found)) return false;
    if (stmt.body && !findCallExpr(*stmt.body, callee, found)) return false;
    for (const MirStmtPtr& child : stmt.statements) {
        if (!findCallExpr(*child, callee, found)) return false;
    }
    return true;
}

bool proveCallLoop(const MirStmt& loop, const AffineCopyTransferProof& transfer,
                   const std::string& array, std::string& induction,
                   MirExprPtr& upper, std::vector<MirExprPtr>& operands) {
    const MirExpr* upperExpr = nullptr;
    if (!canonicalZeroUnitLoop(loop, induction, upperExpr) ||
        expressionReferencesArray(upperExpr, array)) {
        return false;
    }
    const MirExpr* call = nullptr;
    if (!findCallExpr(*loop.body, transfer.function->name, call) || !call ||
        call->operands.size() != transfer.function->params.size()) {
        return false;
    }
    for (const MirStmtPtr& child : loop.body->statements) {
        if (exactUnitStep(*child, induction)) continue;
        if (child->kind == MirStmtKind::Eval && child->expr.get() == call) continue;
        if (child->kind == MirStmtKind::Nop) continue;
        return false;
    }
    const MirExpr& arrayArg = *call->operands[transfer.arrayParameter];
    if (arrayArg.kind != MirExprKind::Address || !arrayArg.address ||
        arrayArg.address->name != array || !arrayArg.address->indices.empty()) {
        return false;
    }
    for (std::size_t index : transfer.scalarParameters) {
        if (exprHasSideEffects(*call->operands[index]) ||
            expressionReferencesArray(call->operands[index].get(), array)) {
            return false;
        }
    }
    std::set<std::string> upperReads;
    std::set<std::string> bodyReads;
    std::set<std::string> bodyWrites;
    collectExprReads(*upperExpr, upperReads);
    collectStmtReadsWrites(*loop.body, bodyReads, bodyWrites);
    for (const std::string& name : upperReads) {
        if (bodyWrites.find(name) != bodyWrites.end()) return false;
    }
    upper = cloneMirExpr(*upperExpr);
    for (const MirExprPtr& operand : call->operands) {
        operands.push_back(cloneMirExpr(*operand));
    }
    return true;
}

bool collectDemandLoads(const MirExpr* expr, const std::string& array,
                        const MirExpr*& demand, int& count) {
    if (!expr) return true;
    if (expr->address && expr->address->name == array) {
        if (expr->kind != MirExprKind::Load || expr->address->indices.size() != 1 ||
            addressHasSideEffects(*expr->address)) {
            return false;
        }
        if (demand && !sameVectorExpr(*demand, *expr->address->indices[0])) return false;
        demand = expr->address->indices[0].get();
        ++count;
    }
    if (expr->address) {
        for (const MirExprPtr& index : expr->address->indices) {
            if (!collectDemandLoads(index.get(), array, demand, count)) return false;
        }
    }
    for (const MirExprPtr& operand : expr->operands) {
        if (!collectDemandLoads(operand.get(), array, demand, count)) return false;
    }
    return true;
}

bool collectDemandStmt(const MirStmt& stmt, const std::string& array,
                       const MirExpr*& demand, int& count) {
    auto collectAddress = [&](const MirAddress* address) {
        if (!address) return true;
        if (address->name == array) return false;
        for (const MirExprPtr& index : address->indices) {
            if (!collectDemandLoads(index.get(), array, demand, count)) return false;
        }
        return true;
    };
    auto collectInit = [&](const MirInit* init, auto&& self) -> bool {
        if (!init) return true;
        if (!collectDemandLoads(init->expr.get(), array, demand, count)) return false;
        for (const MirInitPtr& child : init->children) {
            if (!self(child.get(), self)) return false;
        }
        return true;
    };
    if (!collectAddress(stmt.address.get()) ||
        !collectAddress(stmt.sourceAddress.get()) ||
        !collectAddress(stmt.coefficientAddress.get())) {
        return false;
    }
    if (!collectDemandLoads(stmt.expr.get(), array, demand, count) ||
        !collectDemandLoads(stmt.secondaryExpr.get(), array, demand, count) ||
        !collectDemandLoads(stmt.condition.get(), array, demand, count)) {
        return false;
    }
    if (!collectInit(stmt.local.init.get(), collectInit)) return false;
    for (const MirExprPtr& operand : stmt.operands) {
        if (!collectDemandLoads(operand.get(), array, demand, count)) return false;
    }
    if (stmt.thenStmt && !collectDemandStmt(*stmt.thenStmt, array, demand, count)) return false;
    if (stmt.elseStmt && !collectDemandStmt(*stmt.elseStmt, array, demand, count)) return false;
    if (stmt.body && !collectDemandStmt(*stmt.body, array, demand, count)) return false;
    for (const MirStmtPtr& child : stmt.statements) {
        if (!collectDemandStmt(*child, array, demand, count)) return false;
    }
    return true;
}

bool proveConsumerLoop(const MirStmt& loop, const std::string& array,
                       std::string& induction, MirExprPtr& upper,
                       MirExprPtr& demandIndex) {
    const MirExpr* upperExpr = nullptr;
    if (!canonicalZeroUnitLoop(loop, induction, upperExpr) ||
        expressionReferencesArray(upperExpr, array) || stmtHasCall(*loop.body)) {
        return false;
    }
    const MirExpr* demand = nullptr;
    int count = 0;
    if (!collectDemandStmt(*loop.body, array, demand, count) || count == 0 ||
        !demand || exprHasSideEffects(*demand)) {
        return false;
    }
    std::set<std::string> locals;
    collectDeclaredNames(*loop.body, locals);
    std::set<std::string> demandReads;
    std::set<std::string> bodyReads;
    std::set<std::string> bodyWrites;
    collectExprReads(*demand, demandReads);
    collectStmtReadsWrites(*loop.body, bodyReads, bodyWrites);
    bool latchSeen = false;
    for (const MirStmtPtr& child : loop.body->statements) {
        if (statementReferencesArray(*child, array) && latchSeen) return false;
        std::set<std::string> childReads;
        std::set<std::string> childWrites;
        collectStmtReadsWrites(*child, childReads, childWrites);
        if (childWrites.find(induction) == childWrites.end()) continue;
        if (latchSeen || !exactUnitStep(*child, induction)) return false;
        latchSeen = true;
    }
    if (!latchSeen) return false;
    for (const std::string& name : demandReads) {
        if (locals.find(name) != locals.end() ||
            (name != induction &&
             bodyWrites.find(name) != bodyWrites.end())) {
            return false;
        }
    }
    upper = cloneMirExpr(*upperExpr);
    demandIndex = cloneMirExpr(*demand);
    return true;
}

}  // namespace

bool proveAffineCopyTransfer(const MirFunction& function,
                             AffineCopyTransferProof& proof) {
    if (!function.body || function.body->kind != MirStmtKind::Block ||
        function.returnType.scalar != ScalarKind::Int) {
        return false;
    }
    std::size_t arrayCount = 0;
    std::string array;
    std::set<std::string> allowed;
    for (std::size_t index = 0; index < function.params.size(); ++index) {
        const ParameterInfo& parameter = function.params[index];
        if (parameter.type.isArray()) {
            proof.arrayParameter = index;
            array = parameter.name;
            ++arrayCount;
        } else if (parameter.type.scalar == ScalarKind::Int &&
                   parameter.type.dims.empty()) {
            proof.scalarParameters.push_back(index);
            allowed.insert(parameter.name);
        } else {
            return false;
        }
    }
    if (arrayCount != 1) return false;

    const MirStmt* outerLoop = nullptr;
    const MirExpr* outerUpper = nullptr;
    for (const MirStmtPtr& stmt : function.body->statements) {
        std::string candidate;
        const MirExpr* upper = nullptr;
        if (canonicalZeroUnitLoop(*stmt, candidate, upper)) {
            if (outerLoop) return false;
            outerLoop = stmt.get();
            proof.outerInduction = candidate;
            outerUpper = upper;
            continue;
        }
        if (pureScalarLocal(*stmt) && !outerLoop) {
            if (expressionReferencesArray(stmt->local.init->expr.get(), array)) return false;
            proof.scalarPrologue.push_back(cloneMirStmt(*stmt));
            allowed.insert(stmt->local.name);
            continue;
        }
        if (stmt->kind == MirStmtKind::Return && stmt->expr &&
            !exprHasSideEffects(*stmt->expr) &&
            !expressionReferencesArray(stmt->expr.get(), array)) {
            continue;
        }
        if (stmt->kind != MirStmtKind::Nop) return false;
    }
    if (!outerLoop || !outerUpper) return false;
    proof.outerExtent = cloneMirExpr(*outerUpper);
    if (!summarizeOuterBody(*outerLoop->body, array, proof.outerInduction,
                            *proof.outerExtent, proof.innerInduction,
                            proof.innerExtent, proof.activeCondition,
                            proof.sourceIndex)) {
        return false;
    }
    allowed.insert(proof.outerInduction);
    allowed.insert(proof.innerInduction);
    if (exprReadsName(proof.outerExtent.get(), proof.outerInduction) ||
        exprReadsName(proof.outerExtent.get(), proof.innerInduction) ||
        exprReadsName(proof.innerExtent.get(), proof.outerInduction) ||
        exprReadsName(proof.innerExtent.get(), proof.innerInduction) ||
        !expressionUsesOnly(*proof.outerExtent, allowed) ||
        !expressionUsesOnly(*proof.innerExtent, allowed) ||
        !expressionUsesOnly(*proof.activeCondition, allowed) ||
        !expressionUsesOnly(*proof.sourceIndex, allowed)) {
        return false;
    }
    proof.function = &function;
    return true;
}

bool findSparseArrayDemandProof(MirModule& module,
                                const AffineCopyTransferProof& transfer,
                                SparseArrayDemandProof& proof,
                                const std::unordered_map<std::string, bool>&
                                    pureFunctions) {
    for (MirDecl& global : module.globals) {
        if (global.init || global.type.scalar != ScalarKind::Int ||
            global.type.dims.size() != 1) {
            continue;
        }
        for (MirFunction& caller : module.functions) {
            if (&caller == transfer.function || !caller.body ||
                caller.body->kind != MirStmtKind::Block) {
                continue;
            }
            auto& statements = caller.body->statements;
            for (std::size_t initIndex = 0; initIndex < statements.size(); ++initIndex) {
                PointwiseInitializerProof initializer;
                if (!proveInitializer(*statements[initIndex], global.name, initIndex,
                                      initializer)) {
                    continue;
                }
                if (expressionReferencesArray(initializer.upper.get(), global.name)) {
                    continue;
                }
                for (std::size_t callIndex = initIndex + 1; callIndex < statements.size();
                     ++callIndex) {
                    std::string callIv;
                    MirExprPtr callUpper;
                    std::vector<MirExprPtr> operands;
                    if (!proveCallLoop(*statements[callIndex], transfer, global.name, callIv,
                                       callUpper, operands)) {
                        continue;
                    }
                    bool crossedEffectBarrier = false;
                    for (std::size_t index = initIndex + 1; index < callIndex; ++index) {
                        if (stmtHasCall(*statements[index]) &&
                            !stmtCallsOnlyPureScalarFunctions(*statements[index],
                                                              pureFunctions)) {
                            crossedEffectBarrier = true;
                            break;
                        }
                    }
                    if (crossedEffectBarrier) continue;
                    for (std::size_t consumerIndex = callIndex + 1;
                         consumerIndex < statements.size(); ++consumerIndex) {
                        std::string consumerIv;
                        MirExprPtr consumerUpper;
                        MirExprPtr demand;
                        if (!proveConsumerLoop(*statements[consumerIndex], global.name,
                                               consumerIv, consumerUpper, demand)) {
                            continue;
                        }
                        for (std::size_t index = callIndex + 1; index < consumerIndex;
                             ++index) {
                            if (stmtHasCall(*statements[index]) &&
                                !stmtCallsOnlyPureScalarFunctions(*statements[index],
                                                                  pureFunctions)) {
                                crossedEffectBarrier = true;
                                break;
                            }
                        }
                        if (crossedEffectBarrier) break;
                        bool otherUse = false;
                        for (std::size_t index = 0; index < statements.size(); ++index) {
                            if (index != initIndex && index != callIndex &&
                                index != consumerIndex &&
                                statementReferencesArray(*statements[index], global.name)) {
                                otherUse = true;
                            }
                        }
                        if (otherUse) continue;
                        for (const MirFunction& other : module.functions) {
                            if (&other == &caller || &other == transfer.function || !other.body) {
                                continue;
                            }
                            if (statementReferencesArray(*other.body, global.name)) {
                                otherUse = true;
                                break;
                            }
                        }
                        if (otherUse) continue;

                        std::set<std::string> stable;
                        collectExprReads(*initializer.upper, stable);
                        collectExprReads(*callUpper, stable);
                        collectExprReads(*consumerUpper, stable);
                        collectExprReads(*demand, stable);
                        for (std::size_t parameter : transfer.scalarParameters) {
                            collectExprReads(*operands[parameter], stable);
                        }
                        stable.erase(global.name);
                        stable.erase(callIv);
                        stable.erase(consumerIv);
                        for (std::size_t index = initIndex; index <= consumerIndex; ++index) {
                            std::set<std::string> reads;
                            std::set<std::string> writes;
                            collectStmtReadsWrites(*statements[index], reads, writes);
                            for (const std::string& name : stable) {
                                if (writes.find(name) != writes.end()) {
                                    otherUse = true;
                                    break;
                                }
                            }
                            if (otherUse) break;
                        }
                        if (otherUse) continue;
                        proof.caller = &caller;
                        proof.array = global.name;
                        proof.initializer = std::move(initializer);
                        proof.transfer.function = transfer.function;
                        proof.transfer.arrayParameter = transfer.arrayParameter;
                        proof.transfer.scalarParameters = transfer.scalarParameters;
                        for (const MirStmtPtr& stmt : transfer.scalarPrologue) {
                            proof.transfer.scalarPrologue.push_back(cloneMirStmt(*stmt));
                        }
                        proof.transfer.outerInduction = transfer.outerInduction;
                        proof.transfer.innerInduction = transfer.innerInduction;
                        proof.transfer.outerExtent = cloneMirExpr(*transfer.outerExtent);
                        proof.transfer.innerExtent = cloneMirExpr(*transfer.innerExtent);
                        proof.transfer.activeCondition =
                            cloneMirExpr(*transfer.activeCondition);
                        proof.transfer.sourceIndex = cloneMirExpr(*transfer.sourceIndex);
                        proof.callStatementIndex = callIndex;
                        proof.callInduction = callIv;
                        proof.callUpper = std::move(callUpper);
                        proof.callOperands = std::move(operands);
                        proof.consumerStatementIndex = consumerIndex;
                        proof.consumerInduction = consumerIv;
                        proof.consumerUpper = std::move(consumerUpper);
                        proof.demandIndex = std::move(demand);
                        return true;
                    }
                }
            }
        }
    }
    return false;
}

}  // namespace mc::mir_detail
