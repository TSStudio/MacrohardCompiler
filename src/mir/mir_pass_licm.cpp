#include "mir_pass_support.h"

namespace mc::mir_detail {

namespace {

void collectLocalNameCounts(const MirStmt& statement,
                            std::unordered_map<std::string, std::size_t>& counts) {
    if (statement.kind == MirStmtKind::Local) ++counts[statement.local.name];
    if (statement.thenStmt) collectLocalNameCounts(*statement.thenStmt, counts);
    if (statement.elseStmt) collectLocalNameCounts(*statement.elseStmt, counts);
    if (statement.body) collectLocalNameCounts(*statement.body, counts);
    for (const MirStmtPtr& child : statement.statements) {
        collectLocalNameCounts(*child, counts);
    }
}

}  // namespace

MirExprPtr* firstGuaranteedExpression(MirStmt& body) {
    if (body.kind != MirStmtKind::Block || body.statements.empty()) return nullptr;
    MirStmt& first = *body.statements.front();
    if (first.kind == MirStmtKind::Local && first.local.init && first.local.init->expr) {
        return &first.local.init->expr;
    }
    if (first.kind == MirStmtKind::Store && first.expr && first.address) {
        for (const MirExprPtr& index : first.address->indices) {
            if (exprHasCall(*index)) return nullptr;
        }
        return &first.expr;
    }
    if (first.kind == MirStmtKind::Eval && first.expr) return &first.expr;
    return nullptr;
}

bool guardPureCallsInBlock(MirStmt& block,
                           const std::unordered_map<std::string, bool>& pureFunctions,
                           std::set<std::string>& usedNames, std::size_t& nextId);

bool guardPureCallsInStmt(MirStmt& stmt,
                          const std::unordered_map<std::string, bool>& pureFunctions,
                          std::set<std::string>& usedNames, std::size_t& nextId) {
    bool changed = false;
    if (stmt.kind == MirStmtKind::Block) {
        changed |= guardPureCallsInBlock(stmt, pureFunctions, usedNames, nextId);
    }
    if (stmt.thenStmt) {
        changed |= guardPureCallsInStmt(*stmt.thenStmt, pureFunctions, usedNames, nextId);
    }
    if (stmt.elseStmt) {
        changed |= guardPureCallsInStmt(*stmt.elseStmt, pureFunctions, usedNames, nextId);
    }
    if (stmt.body) changed |= guardPureCallsInStmt(*stmt.body, pureFunctions, usedNames, nextId);
    return changed;
}

bool guardPureCallsInBlock(MirStmt& block,
                           const std::unordered_map<std::string, bool>& pureFunctions,
                           std::set<std::string>& usedNames, std::size_t& nextId) {
    bool changed = false;
    for (MirStmtPtr& stmt : block.statements) {
        if (stmt->kind != MirStmtKind::While || !stmt->condition || !stmt->body ||
            exprHasCall(*stmt->condition) ||
            !stmtCallsOnlyPureScalarFunctions(*stmt->body, pureFunctions)) {
            changed |= guardPureCallsInStmt(*stmt, pureFunctions, usedNames, nextId);
            continue;
        }

        MirExprPtr* expression = firstGuaranteedExpression(*stmt->body);
        if (!expression) {
            changed |= guardPureCallsInStmt(*stmt, pureFunctions, usedNames, nextId);
            continue;
        }
        std::set<std::string> reads;
        std::set<std::string> writes;
        collectStmtReadsWrites(*stmt->body, reads, writes);
        std::string tempName;
        do {
            tempName = "__mc_pure_call_licm_" + std::to_string(nextId++);
        } while (usedNames.find(tempName) != usedNames.end());

        MirExprPtr extracted;
        if (!extractInvariantPureCall(*expression, writes, pureFunctions, tempName, extracted)) {
            changed |= guardPureCallsInStmt(*stmt, pureFunctions, usedNames, nextId);
            continue;
        }
        usedNames.insert(tempName);

        auto local = std::make_unique<MirStmt>();
        local->kind = MirStmtKind::Local;
        local->loc = extracted->loc;
        local->local.loc = extracted->loc;
        local->local.name = tempName;
        local->local.type = extracted->type;
        local->local.init = std::make_unique<MirInit>();
        local->local.init->kind = MirInitKind::Expr;
        local->local.init->loc = extracted->loc;
        local->local.init->expr = std::move(extracted);
        local->metadata["pure_call_licm"] = "guarded";

        auto guardedBody = std::make_unique<MirStmt>();
        guardedBody->kind = MirStmtKind::Block;
        guardedBody->loc = stmt->loc;
        guardedBody->statements.push_back(std::move(local));
        guardedBody->statements.push_back(std::move(stmt));

        auto guard = std::make_unique<MirStmt>();
        guard->kind = MirStmtKind::If;
        guard->loc = guardedBody->loc;
        guard->condition = cloneMirExpr(*guardedBody->statements.back()->condition);
        guard->thenStmt = std::move(guardedBody);
        guard->metadata["pure_call_licm"] = "zero_trip_guard";
        stmt = std::move(guard);
        changed = true;
    }
    return changed;
}

class PureCallLicmPass final : public MirPass {
public:
    std::string name() const override { return "pure-call-licm"; }

    bool run(MirModule& module) override {
        const std::unordered_map<std::string, bool> pureFunctions =
            analyzePureScalarFunctions(module);
        bool changed = false;
        for (MirFunction& function : module.functions) {
            if (!function.body) continue;
            std::set<std::string> usedNames;
            for (const ParameterInfo& parameter : function.params) usedNames.insert(parameter.name);
            collectFunctionLocalNames(*function.body, usedNames);
            std::size_t nextId = 0;
            changed |= guardPureCallsInBlock(*function.body, pureFunctions, usedNames, nextId);
        }
        return changed;
    }
};

class LicmLitePass final : public MirPass {
public:
    std::string name() const override { return "licm-lite"; }

    bool run(MirModule& module) override {
        bool changed = false;
        std::set<std::string> globalNames;
        for (const MirDecl& global : module.globals) {
            globalNames.insert(global.name);
        }
        for (MirFunction& fn : module.functions) {
            if (fn.body) {
                std::set<std::string> visibleNames = globalNames;
                for (const ParameterInfo& parameter : fn.params) {
                    visibleNames.insert(parameter.name);
                }
                std::set<std::string> localNames;
                collectDeclaredNames(*fn.body, localNames);
                std::unordered_map<std::string, std::size_t> localNameCounts;
                collectLocalNameCounts(*fn.body, localNameCounts);
                if (std::any_of(localNames.begin(), localNames.end(), [&](const std::string& name) {
                        return visibleNames.count(name) != 0 || localNameCounts[name] != 1;
                    })) {
                    continue;
                }
                changed |= hoistLoopLocalsInBlock(*fn.body);
            }
        }
        return changed;
    }
};

bool sameVectorExpr(const MirExpr& lhs, const MirExpr& rhs);

MC_DEFINE_MIR_PASS_FACTORY(PureCallLicmPass)
MC_DEFINE_MIR_PASS_FACTORY(LicmLitePass)

}  // namespace mc::mir_detail
