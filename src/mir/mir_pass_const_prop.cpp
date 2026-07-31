#include "mir_pass_support.h"

namespace mc::mir_detail {

using ConstEnv = std::unordered_map<std::string, MirExprPtr>;

ConstEnv cloneEnv(const ConstEnv& env) {
    ConstEnv result;
    for (const auto& item : env) {
        result[item.first] = cloneMirExpr(*item.second);
    }
    return result;
}

bool exprIsPlainConst(const MirExprPtr& expr) {
    return expr && isScalarConst(*expr);
}

bool propagateExpr(MirExprPtr& expr, ConstEnv& env);

bool propagateAddress(MirAddress& address, ConstEnv& env) {
    bool changed = false;
    for (auto& index : address.indices) {
        changed |= propagateExpr(index, env);
    }
    return changed;
}

bool propagateExpr(MirExprPtr& expr, ConstEnv& env) {
    if (!expr) {
        return false;
    }
    bool changed = false;
    if (expr->kind == MirExprKind::Load && expr->address && expr->address->indices.empty()) {
        auto found = env.find(expr->address->name);
        if (found != env.end()) {
            // replace the load expression with the constant value from the environment
            expr = cloneMirExpr(*found->second);
            return true;
        }
    }
    if (expr->address) {
        changed |= propagateAddress(*expr->address, env);
    }
    for (auto& operand : expr->operands) {
        changed |= propagateExpr(operand, env);
    }
    return changed;
}

void killForCall(ConstEnv& env) {
    env.clear();
}

bool propagateInit(MirInit& init, ConstEnv& env) {
    bool changed = false;
    if (init.expr) {
        changed |= propagateExpr(init.expr, env);
        if (exprHasSideEffects(*init.expr)) {
            // if the init expression has side effects, we cannot propagate any constants across it
            killForCall(env);
        }
    }
    for (auto& child : init.children) {
        changed |= propagateInit(*child, env);
    }
    return changed;
}

bool propagateBlock(MirStmt& block, ConstEnv& env);

bool propagateImmutableInit(MirInit& init, ConstEnv& constants) {
    bool changed = false;
    if (init.expr) changed |= propagateExpr(init.expr, constants);
    for (MirInitPtr& child : init.children) {
        changed |= propagateImmutableInit(*child, constants);
    }
    return changed;
}

bool propagateImmutableStmt(MirStmt& stmt, ConstEnv& constants) {
    bool changed = false;
    if (stmt.local.init) {
        changed |= propagateImmutableInit(*stmt.local.init, constants);
    }
    if (stmt.address) changed |= propagateAddress(*stmt.address, constants);
    if (stmt.expr) changed |= propagateExpr(stmt.expr, constants);
    if (stmt.condition) changed |= propagateExpr(stmt.condition, constants);
    if (stmt.thenStmt) changed |= propagateImmutableStmt(*stmt.thenStmt, constants);
    if (stmt.elseStmt) changed |= propagateImmutableStmt(*stmt.elseStmt, constants);
    if (stmt.body) changed |= propagateImmutableStmt(*stmt.body, constants);
    for (MirStmtPtr& child : stmt.statements) {
        changed |= propagateImmutableStmt(*child, constants);
    }
    return changed;
}

bool propagateStmt(MirStmt& stmt, ConstEnv& env) {
    bool changed = false;
    switch (stmt.kind) {
        case MirStmtKind::Local:
            if (stmt.local.init) {
                changed |= propagateInit(*stmt.local.init, env);
            }
            if (stmt.local.type.isScalar() && stmt.local.init && stmt.local.init->expr &&
                exprIsPlainConst(stmt.local.init->expr)) {
                env[stmt.local.name] = cloneMirExpr(*stmt.local.init->expr);  // add the local variable to the environment if it is a scalar and initialized with a constant expression
            } else {
                env.erase(stmt.local.name);  // remove the local variable from the environment if it is not a scalar or not initialized with a constant expression
            }
            break;
        case MirStmtKind::Store:
            // stmt.address : the address being stored to
            // stmt.expr : the expression being stored
            if (stmt.address) {
                // propagate the address and its indices
                changed |= propagateAddress(*stmt.address, env);
            }
            if (stmt.expr) {
                // propagate the expression
                changed |= propagateExpr(stmt.expr, env);
            }
            if (stmt.address && stmt.address->indices.empty() && stmt.expr && exprIsPlainConst(stmt.expr)) {
                // if the store is to a scalar variable and the expression is a constant, add it to the environment
                env[stmt.address->name] = cloneMirExpr(*stmt.expr);
            } else if (stmt.address) {
                env.erase(stmt.address->name);
            } else {
                killForCall(env);
                // if the store is to an unknown address, we cannot propagate any constants across it
            }
            break;
        case MirStmtKind::Eval:
        case MirStmtKind::Return:
            if (stmt.expr) {
                changed |= propagateExpr(stmt.expr, env);
                if (exprHasSideEffects(*stmt.expr)) {
                    // if the expression has side effects, we cannot propagate any constants across it
                    killForCall(env);
                }
            }
            break;
        case MirStmtKind::VectorMulAdd:
        case MirStmtKind::VectorFill:
        case MirStmtKind::VectorAxpy:
        case MirStmtKind::VectorDivAdd:
        case MirStmtKind::ParallelFor:
            killForCall(env);
            break;
        case MirStmtKind::If: {
            if (stmt.condition) {
                changed |= propagateExpr(stmt.condition, env);
            }
            ConstEnv thenEnv = cloneEnv(env);
            ConstEnv elseEnv = cloneEnv(env);
            if (stmt.thenStmt) {
                changed |= propagateStmt(*stmt.thenStmt, thenEnv);
            }
            if (stmt.elseStmt) {
                changed |= propagateStmt(*stmt.elseStmt, elseEnv);
            }
            killForCall(env);
            break;
        }
        case MirStmtKind::While: {
            std::set<std::string> loopReads;
            std::set<std::string> loopWrites;
            if (stmt.body) {
                collectStmtReadsWrites(*stmt.body, loopReads, loopWrites);
            }
            for (const std::string& written : loopWrites) {
                env.erase(written);
            }
            if (stmt.body && stmtHasCall(*stmt.body)) {
                killForCall(env);
            }
            if (stmt.condition) {
                changed |= propagateExpr(stmt.condition, env);
            }
            if (stmt.body) {
                ConstEnv bodyEnv = cloneEnv(env);
                changed |= propagateStmt(*stmt.body, bodyEnv);
            }
            break;
        }
        case MirStmtKind::Block:
            changed |= propagateBlock(stmt, env);
            break;
        case MirStmtKind::Nop:
        case MirStmtKind::Break:
        case MirStmtKind::Continue:
            break;
    }
    return changed;
}

bool propagateBlock(MirStmt& block, ConstEnv& env) {
    bool changed = false;
    ConstEnv shadowed;
    std::set<std::string> newlyDeclared;
    for (auto& stmt : block.statements) {
        if (stmt->kind == MirStmtKind::Local &&
            newlyDeclared.insert(stmt->local.name).second) {
            auto outer = env.find(stmt->local.name);
            if (outer != env.end()) shadowed[stmt->local.name] = cloneMirExpr(*outer->second);
        }
        changed |= propagateStmt(*stmt, env);
    }
    for (const std::string& name : newlyDeclared) {
        auto outer = shadowed.find(name);
        if (outer == shadowed.end())
            env.erase(name);
        else
            env[name] = std::move(outer->second);
    }
    return changed;
}

class ConstPropPass final : public MirPass {
public:
    std::string name() const override { return "const-prop"; }

    bool run(MirModule& module) override {
        std::set<std::string> writtenNames;
        for (const MirFunction& function : module.functions) {
            if (!function.body) continue;
            std::set<std::string> reads;
            std::set<std::string> writes;
            collectStmtReadsWrites(*function.body, reads, writes);
            writtenNames.insert(writes.begin(), writes.end());
        }
        ConstEnv globals;
        for (MirDecl& global : module.globals) {
            bool inferredImmutable = !global.isConst &&
                                     writtenNames.find(global.name) == writtenNames.end();
            // inferred immutable globals are treated as const for the purposes of constant propagation, but they are not actually marked as const in the MIR.
            // which are globals never written
            if ((global.isConst || inferredImmutable) && global.type.isScalar() && global.init &&
                global.init->expr &&
                exprIsPlainConst(global.init->expr)) {
                globals[global.name] = cloneMirExpr(*global.init->expr);
                if (inferredImmutable) global.metadata["inferred_immutable"] = "true";
            }
        }

        bool changed = false;
        for (MirFunction& fn : module.functions) {
            if (fn.body) {
                changed |= propagateImmutableStmt(*fn.body, globals);  // propagate constants from globals into the function body
                ConstEnv env;
                changed |= propagateBlock(*fn.body, env);
                // propagate constants from the function body into itself
            }
        }
        return changed;
    }
};

bool simplifyControlStmt(MirStmtPtr& stmt);

MC_DEFINE_MIR_PASS_FACTORY(ConstPropPass)

}  // namespace mc::mir_detail
