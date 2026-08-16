#include "mir_pass_support.h"

namespace mc::mir_detail {

void collectLocalArrayObjects(const MirStmt& stmt, std::set<std::string>& objects) {
    if (stmt.kind == MirStmtKind::Local && stmt.local.type.isArray()) {
        objects.insert(stmt.local.name);
    }
    if (stmt.thenStmt) collectLocalArrayObjects(*stmt.thenStmt, objects);
    if (stmt.elseStmt) collectLocalArrayObjects(*stmt.elseStmt, objects);
    if (stmt.body) collectLocalArrayObjects(*stmt.body, objects);
    for (const MirStmtPtr& child : stmt.statements) {
        collectLocalArrayObjects(*child, objects);
    }
}

void collectCallExpressions(const MirExpr* expr, std::vector<const MirExpr*>& calls) {
    if (!expr) return;
    if (expr->kind == MirExprKind::Call) calls.push_back(expr);
    if (expr->address) {
        for (const MirExprPtr& index : expr->address->indices) {
            collectCallExpressions(index.get(), calls);
        }
    }
    for (const MirExprPtr& operand : expr->operands) {
        collectCallExpressions(operand.get(), calls);
    }
}

void collectCallExpressions(const MirInit& init, std::vector<const MirExpr*>& calls) {
    collectCallExpressions(init.expr.get(), calls);
    for (const MirInitPtr& child : init.children) {
        collectCallExpressions(*child, calls);
    }
}

void collectCallExpressions(const MirStmt& stmt, std::vector<const MirExpr*>& calls) {
    if (stmt.local.init) collectCallExpressions(*stmt.local.init, calls);
    collectCallExpressions(stmt.expr.get(), calls);
    collectCallExpressions(stmt.secondaryExpr.get(), calls);
    collectCallExpressions(stmt.condition.get(), calls);
    for (const MirExprPtr& operand : stmt.operands) {
        collectCallExpressions(operand.get(), calls);
    }
    auto collectAddress = [&](const std::unique_ptr<MirAddress>& address) {
        if (!address) return;
        for (const MirExprPtr& index : address->indices) {
            collectCallExpressions(index.get(), calls);
        }
    };
    collectAddress(stmt.address);
    collectAddress(stmt.sourceAddress);
    collectAddress(stmt.coefficientAddress);
    if (stmt.thenStmt) collectCallExpressions(*stmt.thenStmt, calls);
    if (stmt.elseStmt) collectCallExpressions(*stmt.elseStmt, calls);
    if (stmt.body) collectCallExpressions(*stmt.body, calls);
    for (const MirStmtPtr& child : stmt.statements) {
        collectCallExpressions(*child, calls);
    }
}

bool stmtCallsOnlyPureScalarFunctions(
    const MirStmt& stmt,
    const std::unordered_map<std::string, bool>& pureFunctions) {
    std::vector<const MirExpr*> calls;
    collectCallExpressions(stmt, calls);
    return std::all_of(calls.begin(), calls.end(), [&](const MirExpr* call) {
        const auto found = pureFunctions.find(call->callee);
        return found != pureFunctions.end() && found->second;
    });
}

std::unordered_map<std::string, std::set<std::string>>
computeDistinctArrayParameterPairs(const MirModule& module) {
    struct CallerInfo {
        std::set<std::string> concreteArrays;
        std::vector<const MirExpr*> calls;
    };
    std::set<std::string> globalArrays;
    for (const MirDecl& global : module.globals) {
        if (global.type.isArray()) globalArrays.insert(global.name);
    }
    std::vector<CallerInfo> callers(module.functions.size());
    for (std::size_t index = 0; index < module.functions.size(); ++index) {
        callers[index].concreteArrays = globalArrays;
        if (module.functions[index].body) {
            collectLocalArrayObjects(*module.functions[index].body,
                                     callers[index].concreteArrays);
            collectCallExpressions(*module.functions[index].body, callers[index].calls);
        }
    }

    std::unordered_map<std::string, std::set<std::string>> result;
    for (const MirFunction& target : module.functions) {
        std::vector<std::size_t> arrayParameters;
        std::set<std::string> parameterNames;
        for (std::size_t index = 0; index < target.params.size(); ++index) {
            parameterNames.insert(target.params[index].name);
            if (target.params[index].type.isArray()) arrayParameters.push_back(index);
        }
        std::set<std::string> candidates;
        for (std::size_t lhs = 0; lhs < arrayParameters.size(); ++lhs) {
            for (std::size_t rhs = lhs + 1; rhs < arrayParameters.size(); ++rhs) {
                candidates.insert(parallelAliasPair(target.params[arrayParameters[lhs]].name,
                                                    target.params[arrayParameters[rhs]].name));
            }
        }
        for (const std::size_t parameter : arrayParameters) {
            for (const std::string& global : globalArrays) {
                // A parameter shadows an identically named global in this function.
                // Keeping both in the same name-based alias domain would also collide
                // with a distinct parameter-pair fact such as (A, B).
                if (parameterNames.count(global) != 0) continue;
                candidates.insert(
                    parallelAliasPair(target.params[parameter].name, global));
            }
        }
        bool sawCall = false;
        for (const CallerInfo& caller : callers) {
            for (const MirExpr* call : caller.calls) {
                if (call->callee != target.name || call->operands.size() != target.params.size()) {
                    continue;
                }
                sawCall = true;
                for (std::size_t lhs = 0; lhs < arrayParameters.size(); ++lhs) {
                    for (std::size_t rhs = lhs + 1; rhs < arrayParameters.size(); ++rhs) {
                        const std::size_t lhsIndex = arrayParameters[lhs];
                        const std::size_t rhsIndex = arrayParameters[rhs];
                        const MirExpr& lhsExpr = *call->operands[lhsIndex];
                        const MirExpr& rhsExpr = *call->operands[rhsIndex];
                        const bool directObjects =
                            lhsExpr.kind == MirExprKind::Address && lhsExpr.address &&
                            lhsExpr.address->indices.empty() && rhsExpr.kind == MirExprKind::Address &&
                            rhsExpr.address && rhsExpr.address->indices.empty() &&
                            lhsExpr.address->name != rhsExpr.address->name &&
                            caller.concreteArrays.find(lhsExpr.address->name) !=
                                caller.concreteArrays.end() &&
                            caller.concreteArrays.find(rhsExpr.address->name) !=
                                caller.concreteArrays.end();
                        if (!directObjects) {
                            candidates.erase(parallelAliasPair(target.params[lhsIndex].name,
                                                               target.params[rhsIndex].name));
                        }
                    }
                }
                for (const std::size_t parameter : arrayParameters) {
                    const MirExpr& argument = *call->operands[parameter];
                    for (const std::string& global : globalArrays) {
                        if (parameterNames.count(global) != 0) continue;
                        const bool distinctConcreteObject =
                            argument.kind == MirExprKind::Address && argument.address &&
                            argument.address->indices.empty() &&
                            argument.address->name != global &&
                            caller.concreteArrays.find(argument.address->name) !=
                                caller.concreteArrays.end();
                        if (!distinctConcreteObject) {
                            candidates.erase(
                                parallelAliasPair(target.params[parameter].name, global));
                        }
                    }
                }
            }
        }
        if (sawCall) result[target.name] = std::move(candidates);
    }
    return result;
}

bool canonicalZeroBasedUnitLoop(const MirStmt& loop, std::string& induction) {
    const auto canonical = loop.metadata.find("canonical");
    const auto bound = loop.metadata.find("bound_op");
    const auto step = loop.metadata.find("step");
    const auto lower = loop.metadata.find("lower");
    const auto inductionName = loop.metadata.find("induction");
    if (loop.kind != MirStmtKind::While || !loop.body ||
        loop.body->kind != MirStmtKind::Block ||
        canonical == loop.metadata.end() || bound == loop.metadata.end() ||
        step == loop.metadata.end() || lower == loop.metadata.end() ||
        inductionName == loop.metadata.end() || canonical->second != "true" ||
        bound->second != "<" || step->second != "1" || lower->second != "0") {
        return false;
    }
    induction = inductionName->second;
    return !induction.empty();
}

bool scalarZeroStore(const MirStmt& stmt, const std::string& name) {
    return stmt.kind == MirStmtKind::Store && isScalarAddressOf(stmt.address.get(), name) &&
           stmt.expr && isScalarConst(*stmt.expr) && intValue(*stmt.expr) == 0;
}

bool scalarZeroDefinition(const MirStmt& stmt, const std::string& name) {
    if (scalarZeroStore(stmt, name)) return true;
    return stmt.kind == MirStmtKind::Local && stmt.local.name == name &&
           stmt.local.init && stmt.local.init->kind == MirInitKind::Expr &&
           stmt.local.init->expr && isScalarConst(*stmt.local.init->expr) &&
           intValue(*stmt.local.init->expr) == 0;
}

}  // namespace mc::mir_detail
