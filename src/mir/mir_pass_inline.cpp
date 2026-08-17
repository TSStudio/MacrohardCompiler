#include "mir_pass_support.h"

namespace mc::mir_detail {

struct SimpleFunction {
    std::string name;
    std::vector<ParameterInfo> params;
    MirExprPtr returnExpr;
};

bool exprMentionsCallTo(const MirExpr& expr, const std::string& callee) {
    if (expr.kind == MirExprKind::Call && expr.callee == callee) {
        return true;
    }
    if (expr.address) {
        for (const auto& index : expr.address->indices) {
            if (exprMentionsCallTo(*index, callee)) {
                return true;
            }
        }
    }
    for (const auto& operand : expr.operands) {
        if (exprMentionsCallTo(*operand, callee)) {
            return true;
        }
    }
    return false;
}

MirExprPtr substituteExpr(const MirExpr& expr,
                          const std::unordered_map<std::string, MirExprPtr>& args);

bool exprContainsFloat(const MirExpr& expr) {
    if (expr.type.scalar == ScalarKind::Float) return true;
    if (expr.address) {
        for (const MirExprPtr& index : expr.address->indices) {
            if (exprContainsFloat(*index)) return true;
        }
    }
    for (const MirExprPtr& operand : expr.operands) {
        if (exprContainsFloat(*operand)) return true;
    }
    return false;
}

MirExprPtr conditionalReturnExpr(const MirStmt& stmt, const Type& returnType) {
    if (stmt.kind == MirStmtKind::Return && stmt.expr) return cloneMirExpr(*stmt.expr);
    if (stmt.kind == MirStmtKind::Block && stmt.statements.size() == 1) {
        return conditionalReturnExpr(*stmt.statements.front(), returnType);
    }
    if (returnType.scalar != ScalarKind::Int || stmt.kind != MirStmtKind::If || !stmt.condition ||
        !stmt.thenStmt || !stmt.elseStmt || exprContainsFloat(*stmt.condition) ||
        exprHasSideEffects(*stmt.condition)) {
        return nullptr;
    }
    MirExprPtr thenExpr = conditionalReturnExpr(*stmt.thenStmt, returnType);
    MirExprPtr elseExpr = conditionalReturnExpr(*stmt.elseStmt, returnType);
    if (!thenExpr || !elseExpr) return nullptr;
    auto result = std::make_unique<MirExpr>();
    result->kind = MirExprKind::Select;
    result->loc = stmt.loc;
    result->type = returnType;
    result->operands.push_back(cloneMirExpr(*stmt.condition));
    result->operands.push_back(std::move(thenExpr));
    result->operands.push_back(std::move(elseExpr));
    return result;
}

std::size_t expressionCost(const MirExpr& expr) {
    std::size_t result = 1;
    for (const MirExprPtr& operand : expr.operands) result += expressionCost(*operand);
    if (expr.address) {
        for (const MirExprPtr& index : expr.address->indices) result += expressionCost(*index);
    }
    return result;
}

MirExprPtr simpleFunctionExpr(const MirFunction& fn) {
    if (!fn.body || fn.body->kind != MirStmtKind::Block) return nullptr;
    if (fn.body->statements.size() == 1) {
        return conditionalReturnExpr(*fn.body->statements.front(), fn.returnType);
    }
    if (fn.returnType.scalar == ScalarKind::Int && !fn.body->statements.empty()) {
        MirExprPtr decision =
            conditionalReturnExpr(*fn.body->statements.back(), fn.returnType);
        if (decision) {
            bool chain = true;
            for (std::size_t i = fn.body->statements.size() - 1; i > 0; --i) {
                const MirStmt& stmt = *fn.body->statements[i - 1];
                if (stmt.kind != MirStmtKind::If || stmt.elseStmt || !stmt.condition ||
                    !stmt.thenStmt || exprHasSideEffects(*stmt.condition)) {
                    chain = false;
                    break;
                }
                MirExprPtr selected = conditionalReturnExpr(*stmt.thenStmt, fn.returnType);
                if (!selected) {
                    chain = false;
                    break;
                }
                auto next = std::make_unique<MirExpr>();
                next->kind = MirExprKind::Select;
                next->loc = stmt.loc;
                next->type = fn.returnType;
                next->operands.push_back(cloneMirExpr(*stmt.condition));
                next->operands.push_back(std::move(selected));
                next->operands.push_back(std::move(decision));
                decision = std::move(next);
            }
            if (chain) return decision;
        }
    }
    std::unordered_map<std::string, MirExprPtr> locals;
    for (std::size_t i = 0; i < fn.body->statements.size(); ++i) {
        const MirStmt& stmt = *fn.body->statements[i];
        if (stmt.kind == MirStmtKind::Local && stmt.local.type.isFirstClassValue() &&
            stmt.local.init && stmt.local.init->kind == MirInitKind::Expr &&
            stmt.local.init->expr &&
            (stmt.local.type.isScalar() ||
             stmt.local.init->expr->type == stmt.local.type) &&
            !exprHasSideEffects(*stmt.local.init->expr)) {
            locals[stmt.local.name] = substituteExpr(*stmt.local.init->expr, locals);
            continue;
        }
        if (i + 1 == fn.body->statements.size() && stmt.kind == MirStmtKind::Return && stmt.expr &&
            !exprHasSideEffects(*stmt.expr)) {
            return substituteExpr(*stmt.expr, locals);
        }
        return nullptr;
    }
    return nullptr;
}

std::unordered_map<std::string, SimpleFunction> collectSimpleFunctions(const MirModule& module) {
    std::unordered_map<std::string, SimpleFunction> result;
    for (const MirFunction& fn : module.functions) {
        if (fn.returnType.isVoid()) {
            continue;
        }
        bool hasArrayParam = false;
        for (const ParameterInfo& param : fn.params) {
            hasArrayParam = hasArrayParam || param.type.isArray();
        }
        if (hasArrayParam) {
            continue;
        }
        MirExprPtr ret = simpleFunctionExpr(fn);
        if (!ret || expressionCost(*ret) > 1024 || exprHasSideEffects(*ret) ||
            exprMentionsCallTo(*ret, fn.name)) {
            // if the function is too complex, has side effects, or calls itself, we don't consider it simple
            continue;
        }
        SimpleFunction simple;
        simple.name = fn.name;
        simple.params = fn.params;
        simple.returnExpr = std::move(ret);
        result.emplace(fn.name, std::move(simple));
    }
    return result;
}

std::unique_ptr<MirAddress> substituteAddress(
    const MirAddress& address, const std::unordered_map<std::string, MirExprPtr>& args) {
    auto result = std::make_unique<MirAddress>();
    result->loc = address.loc;
    result->name = address.name;
    result->type = address.type;
    result->metadata = address.metadata;
    for (const auto& index : address.indices) {
        result->indices.push_back(substituteExpr(*index, args));
    }
    return result;
}

MirExprPtr substituteExpr(const MirExpr& expr, const std::unordered_map<std::string, MirExprPtr>& args) {
    if (expr.kind == MirExprKind::Load && expr.address && expr.address->indices.empty()) {
        auto found = args.find(expr.address->name);
        if (found != args.end()) {
            return cloneMirExpr(*found->second);
        }
    }
    MirExprPtr result = cloneMirExpr(expr);
    if (result->address) {
        result->address = substituteAddress(*expr.address, args);
    }
    result->operands.clear();
    for (const auto& operand : expr.operands) {
        result->operands.push_back(substituteExpr(*operand, args));
    }
    return result;
}

bool stmtMentionsCallTo(const MirStmt& stmt, const std::string& callee) {
    std::function<bool(const MirInit&)> initMentions =
        [&](const MirInit& init) {
            if (init.expr && exprMentionsCallTo(*init.expr, callee)) return true;
            for (const MirInitPtr& child : init.children) {
                if (initMentions(*child)) return true;
            }
            return false;
        };
    auto addressMentions = [&](const std::unique_ptr<MirAddress>& address) {
        if (!address) return false;
        for (const MirExprPtr& index : address->indices) {
            if (exprMentionsCallTo(*index, callee)) return true;
        }
        return false;
    };
    if (stmt.local.init && initMentions(*stmt.local.init)) return true;
    if (addressMentions(stmt.address) || addressMentions(stmt.sourceAddress) ||
        addressMentions(stmt.coefficientAddress)) {
        return true;
    }
    if (stmt.expr && exprMentionsCallTo(*stmt.expr, callee)) return true;
    if (stmt.secondaryExpr &&
        exprMentionsCallTo(*stmt.secondaryExpr, callee)) {
        return true;
    }
    if (stmt.condition && exprMentionsCallTo(*stmt.condition, callee)) return true;
    for (const MirExprPtr& operand : stmt.operands) {
        if (exprMentionsCallTo(*operand, callee)) return true;
    }
    if (stmt.thenStmt && stmtMentionsCallTo(*stmt.thenStmt, callee)) return true;
    if (stmt.elseStmt && stmtMentionsCallTo(*stmt.elseStmt, callee)) return true;
    if (stmt.body && stmtMentionsCallTo(*stmt.body, callee)) return true;
    for (const MirStmtPtr& child : stmt.statements) {
        if (stmtMentionsCallTo(*child, callee)) return true;
    }
    return false;
}

void renameCallTarget(MirExprPtr& expr, const std::string& from,
                      const std::string& to) {
    if (!expr) return;
    if (expr->kind == MirExprKind::Call && expr->callee == from) {
        expr->callee = to;
    }
    if (expr->address) {
        for (MirExprPtr& index : expr->address->indices) {
            renameCallTarget(index, from, to);
        }
    }
    for (MirExprPtr& operand : expr->operands) {
        renameCallTarget(operand, from, to);
    }
}

void renameCallTarget(MirInit& init, const std::string& from,
                      const std::string& to) {
    renameCallTarget(init.expr, from, to);
    for (MirInitPtr& child : init.children) {
        renameCallTarget(*child, from, to);
    }
}

void renameCallTarget(MirStmt& stmt, const std::string& from,
                      const std::string& to) {
    if (stmt.local.init) renameCallTarget(*stmt.local.init, from, to);
    if (stmt.address) {
        for (MirExprPtr& index : stmt.address->indices) {
            renameCallTarget(index, from, to);
        }
    }
    if (stmt.sourceAddress) {
        for (MirExprPtr& index : stmt.sourceAddress->indices) {
            renameCallTarget(index, from, to);
        }
    }
    if (stmt.coefficientAddress) {
        for (MirExprPtr& index : stmt.coefficientAddress->indices) {
            renameCallTarget(index, from, to);
        }
    }
    renameCallTarget(stmt.expr, from, to);
    renameCallTarget(stmt.secondaryExpr, from, to);
    renameCallTarget(stmt.condition, from, to);
    for (MirExprPtr& operand : stmt.operands) {
        renameCallTarget(operand, from, to);
    }
    if (stmt.thenStmt) renameCallTarget(*stmt.thenStmt, from, to);
    if (stmt.elseStmt) renameCallTarget(*stmt.elseStmt, from, to);
    if (stmt.body) renameCallTarget(*stmt.body, from, to);
    for (MirStmtPtr& child : stmt.statements) {
        renameCallTarget(*child, from, to);
    }
}

const MirStmt* unwrapSingleStmt(const MirStmt* stmt) {
    while (stmt && stmt->kind == MirStmtKind::Block) {
        std::vector<const MirStmt*> statements;
        collectTransparentStatements(*stmt, statements);
        if (statements.size() != 1) break;
        stmt = statements.front();
    }
    return stmt;
}

bool removeLeadingSemanticStatement(MirStmt& body) {
    std::vector<MirStmt*> statements;
    collectTransparentStatements(body, statements);
    if (statements.empty()) return false;
    MirStmt* leading = statements.front();
    const SourceLocation loc = leading->loc;
    *leading = MirStmt{};
    leading->kind = MirStmtKind::Nop;
    leading->loc = loc;
    return true;
}

struct RecursiveBaseCase {
    std::vector<ParameterInfo> params;
    MirExprPtr condition;
    MirExprPtr result;
    bool returnsVoid = false;
};

MirExprPtr makeBinaryExpr(SourceLocation loc, const std::string& op, MirExprPtr lhs,
                          MirExprPtr rhs);

bool extractGuardedReturn(const MirStmt* stmt, bool returnsVoid,
                          MirExprPtr& condition, MirExprPtr& result) {
    stmt = unwrapSingleStmt(stmt);
    while (stmt && stmt->kind == MirStmtKind::If && stmt->condition && stmt->thenStmt &&
           !stmt->elseStmt && !exprHasSideEffects(*stmt->condition)) {
        MirExprPtr next = cloneMirExpr(*stmt->condition);
        condition = condition
                        ? makeBinaryExpr(stmt->loc, "&&", std::move(condition), std::move(next))
                        : std::move(next);
        stmt = unwrapSingleStmt(stmt->thenStmt.get());
    }
    if (!stmt || stmt->kind != MirStmtKind::Return ||
        (!returnsVoid && (!stmt->expr || exprHasSideEffects(*stmt->expr))) ||
        (returnsVoid && stmt->expr)) {
        return false;
    }
    if (stmt->expr) result = cloneMirExpr(*stmt->expr);
    return condition != nullptr;
}

bool exprReferencesAnyAddressBase(
    const MirExpr& expression,
    const std::unordered_set<std::string>& addressBases) {
    if (expression.address &&
        addressBases.find(expression.address->name) != addressBases.end()) {
        return true;
    }
    if (expression.address) {
        for (const MirExprPtr& index : expression.address->indices) {
            if (exprReferencesAnyAddressBase(*index, addressBases)) return true;
        }
    }
    for (const MirExprPtr& operand : expression.operands) {
        if (exprReferencesAnyAddressBase(*operand, addressBases)) return true;
    }
    return false;
}

std::unordered_map<std::string, RecursiveBaseCase> collectRecursiveBaseCases(
    const MirModule& module) {
    std::unordered_map<std::string, RecursiveBaseCase> result;
    for (const MirFunction& function : module.functions) {
        if (!function.body || !stmtMentionsCallTo(*function.body, function.name)) {
            continue;
        }
        std::vector<const MirStmt*> statements;
        collectTransparentStatements(*function.body, statements);
        if (statements.empty()) continue;
        RecursiveBaseCase base;
        base.params = function.params;
        base.returnsVoid = function.returnType.isVoid();
        if (!extractGuardedReturn(statements.front(),
                                  base.returnsVoid, base.condition, base.result)) {
            continue;
        }
        std::unordered_set<std::string> arrayParameters;
        for (const ParameterInfo& parameter : function.params) {
            if (parameter.type.isArray()) arrayParameters.insert(parameter.name);
        }
        // Scalar substitution cannot safely retarget an indexed access through
        // an arbitrary array argument. Array parameters are otherwise harmless:
        // when the base guard/result do not touch them, the guarded call and its
        // fast version receive exactly the same array values and aliases.
        if ((!arrayParameters.empty() &&
             exprReferencesAnyAddressBase(*base.condition, arrayParameters)) ||
            (base.result && !arrayParameters.empty() &&
             exprReferencesAnyAddressBase(*base.result, arrayParameters))) {
            continue;
        }
        result.emplace(function.name, std::move(base));
    }
    return result;
}

bool guardRecursiveExpr(
    MirExprPtr& expr,
    const std::unordered_map<std::string, RecursiveBaseCase>& baseCases,
    const std::unordered_map<std::string, std::string>& fastVersions,
    std::unordered_set<std::string>& usedFastVersions) {
    if (!expr) return false;
    bool changed = false;
    if (expr->address) {
        for (MirExprPtr& index : expr->address->indices) {
            changed |= guardRecursiveExpr(index, baseCases, fastVersions,
                                          usedFastVersions);
        }
    }
    for (MirExprPtr& operand : expr->operands) {
        changed |= guardRecursiveExpr(operand, baseCases, fastVersions,
                                      usedFastVersions);
    }
    if (expr->kind != MirExprKind::Call || expr->metadata["base_guarded"] == "true") {
        return changed;
    }
    auto found = baseCases.find(expr->callee);
    if (found == baseCases.end() || found->second.returnsVoid ||
        found->second.params.size() != expr->operands.size()) {
        return changed;
    }
    std::unordered_map<std::string, MirExprPtr> args;
    for (std::size_t i = 0; i < expr->operands.size(); ++i) {
        if (exprHasSideEffects(*expr->operands[i])) return changed;
        args[found->second.params[i].name] = cloneMirExpr(*expr->operands[i]);
    }
    MirExprPtr call = std::move(expr);
    call->metadata["base_guarded"] = "true";
    auto fast = fastVersions.find(call->callee);
    if (fast != fastVersions.end()) {
        usedFastVersions.insert(call->callee);
        call->metadata["base_original_callee"] = call->callee;
        call->callee = fast->second;
    }
    auto select = std::make_unique<MirExpr>();
    select->kind = MirExprKind::Select;
    select->loc = call->loc;
    select->type = call->type;
    select->metadata["recursive_base_inline"] = "true";
    select->operands.push_back(substituteExpr(*found->second.condition, args));
    select->operands.push_back(substituteExpr(*found->second.result, args));
    select->operands.push_back(std::move(call));
    expr = std::move(select);
    return true;
}

bool guardRecursiveInit(
    MirInit& init,
    const std::unordered_map<std::string, RecursiveBaseCase>& baseCases,
    const std::unordered_map<std::string, std::string>& fastVersions,
    std::unordered_set<std::string>& usedFastVersions) {
    bool changed =
        init.expr && guardRecursiveExpr(init.expr, baseCases, fastVersions,
                                        usedFastVersions);
    for (MirInitPtr& child : init.children) {
        changed |= guardRecursiveInit(*child, baseCases, fastVersions,
                                      usedFastVersions);
    }
    return changed;
}

MirExprPtr negateCondition(MirExprPtr condition) {
    auto negated = std::make_unique<MirExpr>();
    negated->kind = MirExprKind::Unary;
    negated->loc = condition->loc;
    negated->type = Type::intType();
    negated->op = "!";
    negated->operands.push_back(std::move(condition));
    return negated;
}

bool guardDiscardedRecursiveCall(
    MirStmt& stmt,
    const std::unordered_map<std::string, RecursiveBaseCase>& baseCases,
    const std::unordered_map<std::string, std::string>& fastVersions,
    std::unordered_set<std::string>& usedFastVersions) {
    if (stmt.kind != MirStmtKind::Eval || !stmt.expr ||
        stmt.expr->kind != MirExprKind::Call ||
        stmt.expr->metadata["base_guarded"] == "true") {
        return false;
    }
    auto found = baseCases.find(stmt.expr->callee);
    if (found == baseCases.end() ||
        found->second.params.size() != stmt.expr->operands.size()) {
        return false;
    }

    std::unordered_map<std::string, MirExprPtr> args;
    for (std::size_t i = 0; i < stmt.expr->operands.size(); ++i) {
        if (exprHasSideEffects(*stmt.expr->operands[i])) return false;
        args[found->second.params[i].name] =
            cloneMirExpr(*stmt.expr->operands[i]);
    }

    SourceLocation loc = stmt.loc;
    MirExprPtr guard =
        substituteExpr(*found->second.condition, args);
    auto call = std::make_unique<MirStmt>(std::move(stmt));
    call->expr->metadata["base_guarded"] = "true";
    auto fast = fastVersions.find(call->expr->callee);
    if (fast != fastVersions.end()) {
        usedFastVersions.insert(call->expr->callee);
        call->expr->metadata["base_original_callee"] = call->expr->callee;
        call->expr->callee = fast->second;
    }

    stmt = MirStmt{};
    stmt.kind = MirStmtKind::If;
    stmt.loc = loc;
    stmt.condition = negateCondition(std::move(guard));
    stmt.thenStmt = std::move(call);
    stmt.metadata["recursive_base_inline"] = "discarded-call-guard";
    return true;
}

/**
 * @details Guards recursive calls in a statement by inlining base cases.
 * @example int f(int n) { if (n == 0) return 1; return n * f(n - 1); } becomes int f(int n) { if (n == 0) return 1; int result; if (n == 0) { result = 1; } else { result = n * f(n - 1); } return result; }
 */
bool guardRecursiveStmt(
    MirStmt& stmt,
    const std::unordered_map<std::string, RecursiveBaseCase>& baseCases,
    const std::unordered_map<std::string, std::string>& fastVersions,
    std::unordered_set<std::string>& usedFastVersions) {
    if (guardDiscardedRecursiveCall(stmt, baseCases, fastVersions,
                                    usedFastVersions)) {
        return true;
    }
    bool changed = false;
    if (stmt.local.init) {
        changed |= guardRecursiveInit(*stmt.local.init, baseCases, fastVersions,
                                      usedFastVersions);
    }
    if (stmt.address) {
        for (MirExprPtr& index : stmt.address->indices) {
            changed |= guardRecursiveExpr(index, baseCases, fastVersions,
                                          usedFastVersions);
        }
    }
    // Leave return expressions untouched so the following tail-recursion pass can form backedges.
    if (stmt.expr && stmt.kind != MirStmtKind::Return) {
        changed |= guardRecursiveExpr(stmt.expr, baseCases, fastVersions,
                                      usedFastVersions);
    }
    if (stmt.condition) {
        changed |= guardRecursiveExpr(stmt.condition, baseCases, fastVersions,
                                      usedFastVersions);
    }
    if (stmt.thenStmt) {
        changed |= guardRecursiveStmt(*stmt.thenStmt, baseCases, fastVersions,
                                      usedFastVersions);
    }
    if (stmt.elseStmt) {
        changed |= guardRecursiveStmt(*stmt.elseStmt, baseCases, fastVersions,
                                      usedFastVersions);
    }
    if (stmt.body) {
        changed |= guardRecursiveStmt(*stmt.body, baseCases, fastVersions,
                                      usedFastVersions);
    }
    for (MirStmtPtr& child : stmt.statements) {
        changed |= guardRecursiveStmt(*child, baseCases, fastVersions,
                                      usedFastVersions);
    }
    return changed;
}

class RecursiveBaseInlinePass final : public MirPass {
public:
    std::string name() const override { return "recursive-base-inline"; }
    bool run(MirModule& module) override {
        auto baseCases = collectRecursiveBaseCases(module);
        std::unordered_set<std::string> names;
        std::unordered_map<std::string, MirFunction*> originals;
        for (MirFunction& function : module.functions) {
            names.insert(function.name);
            originals[function.name] = &function;
        }
        std::unordered_map<std::string, std::string> fastVersions;
        std::size_t nextVersion = 0;
        for (const MirFunction& function : module.functions) {
            if (baseCases.find(function.name) == baseCases.end()) continue;
            std::string version;
            do {
                version = "__macrohard_base_fast_" +
                          std::to_string(nextVersion++);
            } while (!names.insert(version).second);
            fastVersions.emplace(function.name, std::move(version));
        }

        bool changed = false;
        std::unordered_set<std::string> usedFastVersions;
        for (MirFunction& function : module.functions) {
            if (function.body) {
                changed |= guardRecursiveStmt(*function.body, baseCases, fastVersions,
                                              usedFastVersions);
            }
        }
        std::vector<MirFunction> generated;
        for (const MirFunction& function : module.functions) {
            const std::string& originalName = function.name;
            if (usedFastVersions.find(originalName) == usedFastVersions.end()) {
                continue;
            }
            auto original = originals.find(originalName);
            auto fastName = fastVersions.find(originalName);
            if (original == originals.end() || fastName == fastVersions.end() ||
                !original->second->body ||
                original->second->body->kind != MirStmtKind::Block) {
                continue;
            }
            bool hasOriginalCall = false;
            for (const MirFunction& caller : module.functions) {
                hasOriginalCall |= caller.body &&
                                   stmtMentionsCallTo(*caller.body, originalName);
            }
            if (!hasOriginalCall) {
                if (!removeLeadingSemanticStatement(*original->second->body)) continue;
                original->second->metadata["recursive_base_version"] =
                    "all-calls-guarded-entry";
                for (MirFunction& caller : module.functions) {
                    if (caller.body) {
                        renameCallTarget(*caller.body, fastName->second, originalName);
                    }
                }
                changed = true;
                continue;
            }
            MirFunction version;
            version.loc = original->second->loc;
            version.name = fastName->second;
            version.returnType = original->second->returnType;
            version.params = original->second->params;
            version.body = cloneMirStmt(*original->second->body);
            if (!removeLeadingSemanticStatement(*version.body)) continue;
            version.metadata = original->second->metadata;
            version.metadata["recursive_base_version"] = "guard-proven-entry";
            version.metadata["recursive_base_original"] = originalName;
            generated.push_back(std::move(version));
            changed = true;
        }
        for (MirFunction& version : generated) {
            module.functions.push_back(std::move(version));
        }
        return changed;
    }
};

bool inlineExprAtDepth(MirExprPtr& expr,
                       const std::unordered_map<std::string, SimpleFunction>& simple,
                       std::size_t depth) {
    if (!expr) {
        return false;
    }
    if (depth >= 96) return false;
    bool changed = false;
    if (expr->address) {
        for (auto& index : expr->address->indices) {
            changed |= inlineExprAtDepth(index, simple, depth + 1);
        }
    }
    for (auto& operand : expr->operands) {
        changed |= inlineExprAtDepth(operand, simple, depth + 1);
    }
    if (expr->kind != MirExprKind::Call) {
        return changed;
    }
    auto found = simple.find(expr->callee);
    if (found == simple.end() || found->second.params.size() != expr->operands.size()) {
        return changed;
    }
    for (std::size_t i = 0; i < expr->operands.size(); ++i) {
        const MirExpr& arg = *expr->operands[i];
        const Type& parameterType = found->second.params[i].type;
        if (exprHasSideEffects(arg) || arg.type != parameterType) {
            return changed;
        }
    }
    std::unordered_map<std::string, MirExprPtr> args;
    for (std::size_t i = 0; i < found->second.params.size(); ++i) {
        args[found->second.params[i].name] = cloneMirExpr(*expr->operands[i]);
    }
    expr = substituteExpr(*found->second.returnExpr, args);
    return true;
}

bool inlineExpr(MirExprPtr& expr, const std::unordered_map<std::string, SimpleFunction>& simple) {
    return inlineExprAtDepth(expr, simple, 0);
}

bool inlineInit(MirInit& init, const std::unordered_map<std::string, SimpleFunction>& simple) {
    bool changed = false;
    if (init.expr) {
        changed |= inlineExpr(init.expr, simple);
    }
    for (auto& child : init.children) {
        changed |= inlineInit(*child, simple);
    }
    return changed;
}

bool inlineStmt(MirStmt& stmt, const std::unordered_map<std::string, SimpleFunction>& simple) {
    bool changed = false;
    if (stmt.local.init) {
        changed |= inlineInit(*stmt.local.init, simple);
    }
    if (stmt.address) {
        for (auto& index : stmt.address->indices) {
            changed |= inlineExpr(index, simple);
        }
    }
    if (stmt.expr) {
        changed |= inlineExpr(stmt.expr, simple);
    }
    if (stmt.condition) {
        changed |= inlineExpr(stmt.condition, simple);
    }
    if (stmt.thenStmt) {
        changed |= inlineStmt(*stmt.thenStmt, simple);
    }
    if (stmt.elseStmt) {
        changed |= inlineStmt(*stmt.elseStmt, simple);
    }
    if (stmt.body) {
        changed |= inlineStmt(*stmt.body, simple);
    }
    for (auto& child : stmt.statements) {
        changed |= inlineStmt(*child, simple);
    }
    return changed;
}

class InlineSimplePass final : public MirPass {
public:
    std::string name() const override { return "inline-simple"; }

    bool run(MirModule& module) override {
        bool changed = false;
        for (int round = 0; round < 4; ++round) {
            auto simple = collectSimpleFunctions(module);
            bool roundChanged = false;
            for (MirFunction& fn : module.functions) {
                if (fn.body) {
                    roundChanged |= inlineStmt(*fn.body, simple);
                }
            }
            changed |= roundChanged;
            if (!roundChanged) break;
        }
        return changed;
    }
};

MC_DEFINE_MIR_PASS_FACTORY(RecursiveBaseInlinePass)
MC_DEFINE_MIR_PASS_FACTORY(InlineSimplePass)

}  // namespace mc::mir_detail
