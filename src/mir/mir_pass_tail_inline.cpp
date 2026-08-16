#include "mir_pass_support.h"

namespace mc::mir_detail {

struct TailInlineCandidate {
    const MirFunction* function = nullptr;
};

bool inlineTailCallExpr(
    MirExprPtr& expr,
    const std::unordered_map<std::string, TailInlineCandidate>& candidates,
    std::vector<MirStmtPtr>& prefix, std::size_t& unique, bool conditional = false,
    bool hoistBlocked = false) {
    if (!expr) return false;
    bool nextConditional = conditional || expr->kind == MirExprKind::Select ||
                           (expr->kind == MirExprKind::Binary &&
                            (expr->op == "&&" || expr->op == "||"));
    if (expr->kind != MirExprKind::Call) {
        bool priorSideEffect = hoistBlocked;
        if (expr->address) {
            for (MirExprPtr& index : expr->address->indices) {
                if (inlineTailCallExpr(index, candidates, prefix, unique,
                                       nextConditional, priorSideEffect)) {
                    return true;
                }
                priorSideEffect |= exprHasSideEffects(*index);
            }
        }
        for (MirExprPtr& operand : expr->operands) {
            if (inlineTailCallExpr(operand, candidates, prefix, unique,
                                   nextConditional, priorSideEffect)) {
                return true;
            }
            priorSideEffect |= exprHasSideEffects(*operand);
        }
        return false;
    }
    auto found = candidates.find(expr->callee);
    if (conditional || hoistBlocked || found == candidates.end() ||
        found->second.function->params.size() != expr->operands.size()) {
        return false;
    }
    for (const MirExprPtr& argument : expr->operands) {
        if (exprHasSideEffects(*argument)) return false;
    }

    const MirFunction& function = *found->second.function;
    SourceLocation loc = expr->loc;
    std::string stem = "__mc_tail_inline_" + function.name + "_" + std::to_string(unique++);
    std::string result = stem + "_result";
    prefix.push_back(makeInitializedScalarLocal(loc, result, function.returnType,
                                                makeIntConst(loc, 0)));
    std::unordered_map<std::string, std::string> renamed;
    std::vector<std::string> parameters;
    for (std::size_t i = 0; i < function.params.size(); ++i) {
        std::string name = stem + "_arg_" + std::to_string(i);
        renamed[function.params[i].name] = name;
        parameters.push_back(name);
        prefix.push_back(makeInitializedScalarLocal(
            loc, name, function.params[i].type, std::move(expr->operands[i])));
    }
    MirStmtPtr body = cloneMirStmt(*function.body);
    renameTailInlineStmt(*body, renamed);
    std::size_t temporary = 0;
    rewriteTailInlineReturns(body, function, parameters, result, temporary);
    auto loop = std::make_unique<MirStmt>();
    loop->kind = MirStmtKind::While;
    loop->loc = loc;
    loop->condition = makeIntConst(loc, 1);
    loop->body = std::move(body);
    loop->metadata["tail_call_inline"] = function.name;
    prefix.push_back(std::move(loop));
    expr = makeScalarLoad(loc, result, function.returnType);
    return true;
}

bool inlineTailCallsInBlock(
    MirStmt& block, const std::unordered_map<std::string, TailInlineCandidate>& candidates,
    std::size_t& unique) {
    if (block.kind != MirStmtKind::Block) return false;
    bool changed = false;
    std::vector<MirStmtPtr> next;
    for (MirStmtPtr& stmt : block.statements) {
        std::vector<MirStmtPtr> prefix;
        if (stmt->local.init && stmt->local.init->expr) {
            changed |= inlineTailCallExpr(stmt->local.init->expr, candidates, prefix, unique);
        }
        if (stmt->expr) {
            bool addressHasSideEffects = false;
            if (stmt->address) {
                for (const MirExprPtr& index : stmt->address->indices) {
                    addressHasSideEffects |= exprHasSideEffects(*index);
                }
            }
            changed |= inlineTailCallExpr(stmt->expr, candidates, prefix, unique,
                                          false, addressHasSideEffects);
        }
        if (stmt->condition && stmt->kind != MirStmtKind::While) {
            changed |= inlineTailCallExpr(stmt->condition, candidates, prefix, unique);
        }
        for (MirStmtPtr& inserted : prefix) next.push_back(std::move(inserted));
        if (stmt->thenStmt) changed |= inlineTailCallsInBlock(*stmt->thenStmt, candidates, unique);
        if (stmt->elseStmt) changed |= inlineTailCallsInBlock(*stmt->elseStmt, candidates, unique);
        if (stmt->body) changed |= inlineTailCallsInBlock(*stmt->body, candidates, unique);
        next.push_back(std::move(stmt));
    }
    block.statements = std::move(next);
    return changed;
}

class InlineTailRecursivePass final : public MirPass {
public:
    std::string name() const override { return "inline-tail-recursive"; }
    bool run(MirModule& module) override {
        std::unordered_map<std::string, TailInlineCandidate> candidates;
        for (const MirFunction& function : module.functions) {
            // for each function
            bool hasSelfCall = false;
            std::size_t statementCount = 0;
            bool hasArrayParameter =
                std::any_of(function.params.begin(), function.params.end(),
                            [](const ParameterInfo& parameter) { return parameter.type.isArray(); });
            if (function.returnType.scalar == ScalarKind::Int && function.returnType.dims.empty() &&
                !hasArrayParameter && function.body && stmtTerminates(*function.body) &&
                validateTailInlineStmt(*function.body, function.name, hasSelfCall, statementCount) &&
                hasSelfCall) {
                // if the function has a self-call in tail position, and all statements are valid for inlining, and the function returns an int scalar type, and it has no array parameters
                candidates[function.name] = {&function};
            }
        }
        bool changed = false;
        std::size_t unique = 0;
        for (MirFunction& function : module.functions) {
            auto self = candidates.find(function.name);
            if (self == candidates.end()) {
                if (function.body) changed |= inlineTailCallsInBlock(*function.body, candidates, unique);
                continue;
            }
            TailInlineCandidate saved = self->second;
            candidates.erase(self);
            if (function.body) changed |= inlineTailCallsInBlock(*function.body, candidates, unique);
            candidates.emplace(function.name, saved);
        }
        return changed;
    }
};

bool comparisonWithZeroForName(const MirExpr& expr, const std::string& op,
                               const std::unordered_set<std::string>& nonzero) {
    if (expr.kind != MirExprKind::Binary || expr.op != op || expr.operands.size() != 2) {
        return false;
    }
    const std::string* lhs = scalarLoadName(expr.operands[0].get());
    const std::string* rhs = scalarLoadName(expr.operands[1].get());
    return (lhs && nonzero.find(*lhs) != nonzero.end() &&
            isIntegerConstant(expr.operands[1].get(), 0)) ||
           (rhs && nonzero.find(*rhs) != nonzero.end() &&
            isIntegerConstant(expr.operands[0].get(), 0));
}

bool simplifyKnownNonzeroExpr(MirExprPtr& expr,
                              const std::unordered_set<std::string>& nonzero) {
    if (!expr) return false;
    bool changed = false;
    if (expr->address) {
        for (MirExprPtr& index : expr->address->indices) {
            changed |= simplifyKnownNonzeroExpr(index, nonzero);
        }
    }
    for (MirExprPtr& operand : expr->operands) {
        changed |= simplifyKnownNonzeroExpr(operand, nonzero);
    }
    if (comparisonWithZeroForName(*expr, "==", nonzero)) {
        expr = makeIntConst(expr->loc, 0);
        return true;
    }
    if (comparisonWithZeroForName(*expr, "!=", nonzero)) {
        expr = makeIntConst(expr->loc, 1);
        return true;
    }
    return changed;
}

void collectFalseNonzeroFacts(const MirExpr& expr,
                              const std::unordered_set<std::string>& parameters,
                              std::unordered_set<std::string>& nonzero) {
    // if is (exp1 || exp2), collect false nonzero facts from both sides, as if the whole expression is false, both sides must be false
    if (expr.kind == MirExprKind::Binary && expr.op == "||" && expr.operands.size() == 2) {
        collectFalseNonzeroFacts(*expr.operands[0], parameters, nonzero);
        collectFalseNonzeroFacts(*expr.operands[1], parameters, nonzero);
        return;
    }
    if (expr.kind != MirExprKind::Binary || expr.op != "==" || expr.operands.size() != 2) {
        return;
    }
    // now consider (exp == exp2), if one side is a load of a parameter and the other side is 0, then we can conclude that the parameter is nonzero
    const std::string* lhs = scalarLoadName(expr.operands[0].get());
    const std::string* rhs = scalarLoadName(expr.operands[1].get());
    if (lhs && parameters.find(*lhs) != parameters.end() &&
        isIntegerConstant(expr.operands[1].get(), 0)) {
        nonzero.insert(*lhs);
    }
    if (rhs && parameters.find(*rhs) != parameters.end() &&
        isIntegerConstant(expr.operands[0].get(), 0)) {
        nonzero.insert(*rhs);
    }
}

bool propagateNonzeroInStmt(MirStmt& stmt,
                            const std::unordered_set<std::string>& parameters,
                            std::unordered_set<std::string>& nonzero);

bool propagateNonzeroInBlock(MirStmt& block,
                             const std::unordered_set<std::string>& parameters,
                             std::unordered_set<std::string>& nonzero) {
    // nonzero: a set of parameter names that are known to be nonzero at the start of the block
    if (block.kind != MirStmtKind::Block) {
        // if the statement is not a block, propagate nonzero facts in the statement
        return propagateNonzeroInStmt(block, parameters, nonzero);
    }
    bool changed = false;
    std::unordered_set<std::string> shadowed;
    std::unordered_set<std::string> declared;
    for (MirStmtPtr& child : block.statements) {
        if (child->kind == MirStmtKind::Local &&
            declared.insert(child->local.name).second) {
            if (nonzero.erase(child->local.name) != 0) {
                shadowed.insert(child->local.name);
            }
        }
        changed |= propagateNonzeroInStmt(*child, parameters, nonzero);
        if (child->kind == MirStmtKind::If && child->condition && child->thenStmt &&
            !child->elseStmt && stmtTerminates(*child->thenStmt)) {
            collectFalseNonzeroFacts(*child->condition, parameters, nonzero);
        }
    }
    for (const std::string& name : declared) {
        nonzero.erase(name);
        if (shadowed.count(name) != 0) nonzero.insert(name);
    }
    return changed;
}

bool propagateNonzeroInStmt(MirStmt& stmt,
                            const std::unordered_set<std::string>& parameters,
                            std::unordered_set<std::string>& nonzero) {
    if (stmt.kind == MirStmtKind::Block) {
        return propagateNonzeroInBlock(stmt, parameters, nonzero);
    }
    bool changed = false;
    if (stmt.local.init && stmt.local.init->expr) {
        changed |= simplifyKnownNonzeroExpr(stmt.local.init->expr, nonzero);
    }
    if (stmt.address) {
        for (MirExprPtr& index : stmt.address->indices) {
            changed |= simplifyKnownNonzeroExpr(index, nonzero);
        }
    }
    changed |= simplifyKnownNonzeroExpr(stmt.expr, nonzero);
    changed |= simplifyKnownNonzeroExpr(stmt.condition, nonzero);

    if (stmt.thenStmt) {
        std::unordered_set<std::string> branchFacts = nonzero;
        changed |= propagateNonzeroInBlock(*stmt.thenStmt, parameters, branchFacts);
    }
    if (stmt.elseStmt) {
        std::unordered_set<std::string> branchFacts = nonzero;
        changed |= propagateNonzeroInBlock(*stmt.elseStmt, parameters, branchFacts);
    }
    if (stmt.body) {
        std::unordered_set<std::string> bodyFacts = nonzero;
        changed |= propagateNonzeroInBlock(*stmt.body, parameters, bodyFacts);
    }
    if (stmt.kind == MirStmtKind::Store && stmt.address && stmt.address->indices.empty()) {
        nonzero.erase(stmt.address->name);
    } else if ((stmt.kind == MirStmtKind::If || stmt.kind == MirStmtKind::While) &&
               !(stmt.kind == MirStmtKind::If && stmt.thenStmt && !stmt.elseStmt &&
                 stmtTerminates(*stmt.thenStmt))) {
        std::set<std::string> reads;
        std::set<std::string> writes;
        collectStmtReadsWrites(stmt, reads, writes);
        for (const std::string& name : writes) nonzero.erase(name);
    }
    return changed;
}

class NonzeroPropPass final : public MirPass {
public:
    std::string name() const override { return "nonzero-prop"; }
    bool run(MirModule& module) override {
        bool changed = false;
        for (MirFunction& function : module.functions) {
            std::unordered_set<std::string> parameters;
            for (const ParameterInfo& parameter : function.params) {
                if (parameter.type.scalar == ScalarKind::Int && parameter.type.dims.empty()) {
                    parameters.insert(parameter.name);
                }
            }
            std::unordered_set<std::string> nonzero;
            if (function.body) {
                changed |= propagateNonzeroInBlock(*function.body, parameters, nonzero);
            }
        }
        return changed;
    }
};

MC_DEFINE_MIR_PASS_FACTORY(InlineTailRecursivePass)
MC_DEFINE_MIR_PASS_FACTORY(NonzeroPropPass)

}  // namespace mc::mir_detail
