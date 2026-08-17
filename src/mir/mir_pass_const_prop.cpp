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
    if (!expr) return false;
    if (isScalarConst(*expr)) return true;
    if (!expr->type.isVector()) return false;
    if (expr->kind == MirExprKind::VectorSplat) {
        return expr->operands.size() == 1 &&
               isScalarConst(*expr->operands.front());
    }
    return expr->kind == MirExprKind::VectorConstruct &&
           expr->operands.size() == expr->type.vectorLanes &&
           std::all_of(expr->operands.begin(), expr->operands.end(),
                       [](const MirExprPtr& lane) {
                           return lane && isScalarConst(*lane);
                       });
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
            Type loadType = expr->type;
            expr = cloneMirExpr(*found->second);
            expr->metadata["const_prop"] =
                loadType.isVector() ? "exact-vector-value-v1" : "scalar-value-v1";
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

bool propagateStmt(MirStmt& stmt, ConstEnv& env) {
    bool changed = false;
    switch (stmt.kind) {
        case MirStmtKind::Local:
            if (stmt.local.init) {
                changed |= propagateInit(*stmt.local.init, env);
            }
            if (stmt.local.type.isFirstClassValue() && stmt.local.init &&
                stmt.local.init->expr &&
                (stmt.local.type.isScalar() ||
                 stmt.local.init->expr->type == stmt.local.type) &&
                exprIsPlainConst(stmt.local.init->expr)) {
                env[stmt.local.name] = cloneMirExpr(*stmt.local.init->expr);
            } else {
                env.erase(stmt.local.name);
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
            if ((stmt.address && addressHasSideEffects(*stmt.address)) ||
                (stmt.expr && exprHasSideEffects(*stmt.expr))) {
                killForCall(env);
            }
            if (stmt.address && stmt.address->indices.empty() && stmt.expr &&
                stmt.address->type.isFirstClassValue() &&
                (stmt.address->type.isScalar() ||
                 stmt.expr->type == stmt.address->type) &&
                exprIsPlainConst(stmt.expr)) {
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
                if (exprHasSideEffects(*stmt.condition)) killForCall(env);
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
                if (exprHasSideEffects(*stmt.condition)) killForCall(env);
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
            env.erase(stmt->local.name);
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
            if ((global.isConst || inferredImmutable) &&
                global.type.isFirstClassValue() && global.init && global.init->expr &&
                (global.type.isScalar() || global.init->expr->type == global.type) &&
                exprIsPlainConst(global.init->expr)) {
                globals[global.name] = cloneMirExpr(*global.init->expr);
                if (inferredImmutable) global.metadata["inferred_immutable"] = "true";
            }
        }

        bool changed = false;
        for (MirFunction& fn : module.functions) {
            if (fn.body) {
                ConstEnv env = cloneEnv(globals);
                for (const ParameterInfo& parameter : fn.params) {
                    env.erase(parameter.name);
                }
                changed |= propagateBlock(*fn.body, env);
            }
        }
        return changed;
    }
};

bool simplifyControlStmt(MirStmtPtr& stmt);

MC_DEFINE_MIR_PASS_FACTORY(ConstPropPass)

}  // namespace mc::mir_detail
