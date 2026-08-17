#include "mir_pass_support.h"

namespace mc::mir_detail {
namespace {

struct GlobalUseSummary {
    std::set<std::string> candidates;
    std::set<std::string> observed;
    std::set<std::string> unsafeStores;
    std::unordered_map<std::string, std::size_t> storeCounts;
};

void analyzeExpr(const MirExpr* expr, GlobalUseSummary& summary);

void analyzeAddressIndices(const MirAddress* address, GlobalUseSummary& summary) {
    if (!address) return;
    for (const MirExprPtr& index : address->indices) analyzeExpr(index.get(), summary);
}

void observeAddress(const MirAddress* address, GlobalUseSummary& summary) {
    if (!address) return;
    if (summary.candidates.count(address->name) != 0) {
        summary.observed.insert(address->name);
    }
    analyzeAddressIndices(address, summary);
}

void analyzeExpr(const MirExpr* expr, GlobalUseSummary& summary) {
    if (!expr) return;
    if (expr->kind == MirExprKind::Load) {
        observeAddress(expr->address.get(), summary);
    } else if (expr->kind == MirExprKind::Address) {
        // Taking an address may expose the object to a call or a later indirect access.
        observeAddress(expr->address.get(), summary);
    } else {
        analyzeAddressIndices(expr->address.get(), summary);
    }
    for (const MirExprPtr& operand : expr->operands) analyzeExpr(operand.get(), summary);
}

void analyzeInit(const MirInit* init, GlobalUseSummary& summary) {
    if (!init) return;
    analyzeExpr(init->expr.get(), summary);
    for (const MirInitPtr& child : init->children) analyzeInit(child.get(), summary);
}

void analyzeStmt(const MirStmt& stmt, GlobalUseSummary& summary) {
    if (stmt.kind == MirStmtKind::Store && stmt.address) {
        analyzeAddressIndices(stmt.address.get(), summary);
        if (summary.candidates.count(stmt.address->name) != 0) {
            ++summary.storeCounts[stmt.address->name];
            if (addressHasSideEffects(*stmt.address) ||
                (stmt.expr && exprHasSideEffects(*stmt.expr))) {
                summary.unsafeStores.insert(stmt.address->name);
            }
        }
    } else {
        // These addresses belong to compound memory operations. Treat them as observable
        // instead of trying to infer which operands each evolving pseudo instruction reads.
        observeAddress(stmt.address.get(), summary);
    }
    observeAddress(stmt.sourceAddress.get(), summary);
    observeAddress(stmt.coefficientAddress.get(), summary);

    analyzeInit(stmt.local.init.get(), summary);
    analyzeExpr(stmt.expr.get(), summary);
    analyzeExpr(stmt.secondaryExpr.get(), summary);
    analyzeExpr(stmt.condition.get(), summary);
    for (const MirExprPtr& operand : stmt.operands) analyzeExpr(operand.get(), summary);
    for (const ParameterInfo& capture : stmt.captures) {
        if (summary.candidates.count(capture.name) != 0) summary.observed.insert(capture.name);
    }

    if (stmt.thenStmt) analyzeStmt(*stmt.thenStmt, summary);
    if (stmt.elseStmt) analyzeStmt(*stmt.elseStmt, summary);
    if (stmt.body) analyzeStmt(*stmt.body, summary);
    for (const MirStmtPtr& child : stmt.statements) analyzeStmt(*child, summary);
}

bool eraseStores(MirStmtPtr& stmt, const std::set<std::string>& deadObjects) {
    if (!stmt) return false;
    bool changed = false;
    if (stmt->kind == MirStmtKind::Store && stmt->address &&
        deadObjects.count(stmt->address->name) != 0) {
        stmt = std::make_unique<MirStmt>();
        stmt->kind = MirStmtKind::Nop;
        return true;
    }
    changed |= eraseStores(stmt->thenStmt, deadObjects);
    changed |= eraseStores(stmt->elseStmt, deadObjects);
    changed |= eraseStores(stmt->body, deadObjects);
    for (MirStmtPtr& child : stmt->statements) changed |= eraseStores(child, deadObjects);
    return changed;
}

class DeadGlobalStorePass final : public MirPass {
public:
    std::string name() const override { return "dead-global-store"; }

    bool run(MirModule& module) override {
        GlobalUseSummary summary;
        for (const MirDecl& global : module.globals) {
            if (!global.isConst &&
                (global.type.isArray() || global.type.isVector())) {
                summary.candidates.insert(global.name);
            }
        }
        if (summary.candidates.empty()) return false;

        for (const MirFunction& function : module.functions) {
            for (const ParameterInfo& parameter : function.params) {
                if (summary.candidates.count(parameter.name) != 0) {
                    summary.observed.insert(parameter.name);
                }
            }
            if (function.body) {
                std::set<std::string> localNames;
                collectDeclaredNames(*function.body, localNames);
                for (const std::string& name : localNames) {
                    if (summary.candidates.count(name) != 0) {
                        summary.observed.insert(name);
                    }
                }
            }
            if (function.body) analyzeStmt(*function.body, summary);
        }

        std::set<std::string> deadObjects;
        for (const std::string& name : summary.candidates) {
            if (summary.storeCounts[name] != 0 && summary.observed.count(name) == 0 &&
                summary.unsafeStores.count(name) == 0) {
                deadObjects.insert(name);
            }
        }
        if (deadObjects.empty()) return false;

        for (MirFunction& function : module.functions) {
            eraseStores(function.body, deadObjects);
        }
        module.globals.erase(
            std::remove_if(module.globals.begin(), module.globals.end(),
                           [&](const MirDecl& global) {
                               return deadObjects.count(global.name) != 0;
                           }),
            module.globals.end());
        module.metadata["dead_global_store_count"] = std::to_string(deadObjects.size());
        return true;
    }
};

struct ScalarGlobalUse {
    std::set<std::string> owners;
    bool escaped = false;
    std::size_t directUses = 0;
};

void analyzePrivateGlobalExpr(
    const MirExpr* expr, const std::string& function,
    std::unordered_map<std::string, ScalarGlobalUse>& uses);

void analyzePrivateGlobalIndices(
    const MirAddress* address, const std::string& function,
    std::unordered_map<std::string, ScalarGlobalUse>& uses) {
    if (!address) return;
    for (const MirExprPtr& index : address->indices) {
        analyzePrivateGlobalExpr(index.get(), function, uses);
    }
}

void recordPrivateGlobalAddress(
    const MirAddress* address, const std::string& function, bool escapes,
    std::unordered_map<std::string, ScalarGlobalUse>& uses) {
    if (!address) return;
    auto found = uses.find(address->name);
    if (found != uses.end()) {
        found->second.owners.insert(function);
        found->second.escaped |= escapes || !address->indices.empty();
        if (!escapes && address->indices.empty()) ++found->second.directUses;
    }
    analyzePrivateGlobalIndices(address, function, uses);
}

void analyzePrivateGlobalExpr(
    const MirExpr* expr, const std::string& function,
    std::unordered_map<std::string, ScalarGlobalUse>& uses) {
    if (!expr) return;
    if (expr->kind == MirExprKind::Load) {
        recordPrivateGlobalAddress(expr->address.get(), function, false, uses);
    } else if (expr->address) {
        recordPrivateGlobalAddress(expr->address.get(), function, true, uses);
    }
    for (const MirExprPtr& operand : expr->operands) {
        analyzePrivateGlobalExpr(operand.get(), function, uses);
    }
}

void analyzePrivateGlobalInit(
    const MirInit* init, const std::string& function,
    std::unordered_map<std::string, ScalarGlobalUse>& uses) {
    if (!init) return;
    analyzePrivateGlobalExpr(init->expr.get(), function, uses);
    for (const MirInitPtr& child : init->children) {
        analyzePrivateGlobalInit(child.get(), function, uses);
    }
}

void analyzePrivateGlobalStmt(
    const MirStmt& stmt, const std::string& function,
    std::unordered_map<std::string, ScalarGlobalUse>& uses) {
    if (stmt.kind == MirStmtKind::Store) {
        recordPrivateGlobalAddress(stmt.address.get(), function, false, uses);
    } else {
        recordPrivateGlobalAddress(stmt.address.get(), function, true, uses);
    }
    recordPrivateGlobalAddress(stmt.sourceAddress.get(), function, true, uses);
    recordPrivateGlobalAddress(stmt.coefficientAddress.get(), function, true, uses);
    analyzePrivateGlobalInit(stmt.local.init.get(), function, uses);
    analyzePrivateGlobalExpr(stmt.expr.get(), function, uses);
    analyzePrivateGlobalExpr(stmt.secondaryExpr.get(), function, uses);
    analyzePrivateGlobalExpr(stmt.condition.get(), function, uses);
    for (const MirExprPtr& operand : stmt.operands) {
        analyzePrivateGlobalExpr(operand.get(), function, uses);
    }
    for (const ParameterInfo& capture : stmt.captures) {
        auto found = uses.find(capture.name);
        if (found != uses.end()) {
            found->second.owners.insert(function);
            found->second.escaped = true;
        }
    }
    if (stmt.thenStmt) analyzePrivateGlobalStmt(*stmt.thenStmt, function, uses);
    if (stmt.elseStmt) analyzePrivateGlobalStmt(*stmt.elseStmt, function, uses);
    if (stmt.body) analyzePrivateGlobalStmt(*stmt.body, function, uses);
    for (const MirStmtPtr& child : stmt.statements) {
        analyzePrivateGlobalStmt(*child, function, uses);
    }
}

void renamePrivateGlobalExpr(MirExpr* expr, const std::string& from,
                             const std::string& to);

void renamePrivateGlobalAddress(MirAddress* address, const std::string& from,
                                const std::string& to) {
    if (!address) return;
    if (address->name == from) address->name = to;
    for (MirExprPtr& index : address->indices) {
        renamePrivateGlobalExpr(index.get(), from, to);
    }
}

void renamePrivateGlobalExpr(MirExpr* expr, const std::string& from,
                             const std::string& to) {
    if (!expr) return;
    renamePrivateGlobalAddress(expr->address.get(), from, to);
    for (MirExprPtr& operand : expr->operands) {
        renamePrivateGlobalExpr(operand.get(), from, to);
    }
}

void renamePrivateGlobalInit(MirInit* init, const std::string& from,
                             const std::string& to) {
    if (!init) return;
    renamePrivateGlobalExpr(init->expr.get(), from, to);
    for (MirInitPtr& child : init->children) {
        renamePrivateGlobalInit(child.get(), from, to);
    }
}

void renamePrivateGlobalStmt(MirStmt& stmt, const std::string& from,
                             const std::string& to) {
    renamePrivateGlobalAddress(stmt.address.get(), from, to);
    renamePrivateGlobalAddress(stmt.sourceAddress.get(), from, to);
    renamePrivateGlobalAddress(stmt.coefficientAddress.get(), from, to);
    renamePrivateGlobalInit(stmt.local.init.get(), from, to);
    renamePrivateGlobalExpr(stmt.expr.get(), from, to);
    renamePrivateGlobalExpr(stmt.secondaryExpr.get(), from, to);
    renamePrivateGlobalExpr(stmt.condition.get(), from, to);
    for (MirExprPtr& operand : stmt.operands) {
        renamePrivateGlobalExpr(operand.get(), from, to);
    }
    if (stmt.thenStmt) renamePrivateGlobalStmt(*stmt.thenStmt, from, to);
    if (stmt.elseStmt) renamePrivateGlobalStmt(*stmt.elseStmt, from, to);
    if (stmt.body) renamePrivateGlobalStmt(*stmt.body, from, to);
    for (MirStmtPtr& child : stmt.statements) {
        renamePrivateGlobalStmt(*child, from, to);
    }
}

void collectPrivateGlobalLocalNames(const MirStmt& stmt,
                                    std::set<std::string>& names) {
    if (stmt.kind == MirStmtKind::Local) names.insert(stmt.local.name);
    if (stmt.thenStmt) collectPrivateGlobalLocalNames(*stmt.thenStmt, names);
    if (stmt.elseStmt) collectPrivateGlobalLocalNames(*stmt.elseStmt, names);
    if (stmt.body) collectPrivateGlobalLocalNames(*stmt.body, names);
    for (const MirStmtPtr& child : stmt.statements) {
        collectPrivateGlobalLocalNames(*child, names);
    }
}

struct PrivateGlobalCallSite {
    std::string caller;
    bool repeated = false;
};

void collectPrivateGlobalCallsExpr(
    const MirExpr* expr, const std::string& caller, bool repeated,
    std::unordered_map<std::string, std::vector<PrivateGlobalCallSite>>& calls);

void collectPrivateGlobalCallsAddress(
    const MirAddress* address, const std::string& caller, bool repeated,
    std::unordered_map<std::string, std::vector<PrivateGlobalCallSite>>& calls) {
    if (!address) return;
    for (const MirExprPtr& index : address->indices) {
        collectPrivateGlobalCallsExpr(index.get(), caller, repeated, calls);
    }
}

void collectPrivateGlobalCallsExpr(
    const MirExpr* expr, const std::string& caller, bool repeated,
    std::unordered_map<std::string, std::vector<PrivateGlobalCallSite>>& calls) {
    if (!expr) return;
    if (expr->kind == MirExprKind::Call) {
        calls[expr->callee].push_back({caller, repeated});
    }
    collectPrivateGlobalCallsAddress(expr->address.get(), caller, repeated, calls);
    for (const MirExprPtr& operand : expr->operands) {
        collectPrivateGlobalCallsExpr(operand.get(), caller, repeated, calls);
    }
}

void collectPrivateGlobalCallsInit(
    const MirInit* init, const std::string& caller, bool repeated,
    std::unordered_map<std::string, std::vector<PrivateGlobalCallSite>>& calls) {
    if (!init) return;
    collectPrivateGlobalCallsExpr(init->expr.get(), caller, repeated, calls);
    for (const MirInitPtr& child : init->children) {
        collectPrivateGlobalCallsInit(child.get(), caller, repeated, calls);
    }
}

void collectPrivateGlobalCallsStmt(
    const MirStmt& stmt, const std::string& caller, bool repeated,
    std::unordered_map<std::string, std::vector<PrivateGlobalCallSite>>& calls) {
    bool nestedRepeated = repeated || stmt.kind == MirStmtKind::While;
    collectPrivateGlobalCallsAddress(stmt.address.get(), caller, nestedRepeated, calls);
    collectPrivateGlobalCallsAddress(stmt.sourceAddress.get(), caller, nestedRepeated, calls);
    collectPrivateGlobalCallsAddress(stmt.coefficientAddress.get(), caller, nestedRepeated,
                                     calls);
    collectPrivateGlobalCallsInit(stmt.local.init.get(), caller, nestedRepeated, calls);
    collectPrivateGlobalCallsExpr(stmt.expr.get(), caller, nestedRepeated, calls);
    collectPrivateGlobalCallsExpr(stmt.secondaryExpr.get(), caller, nestedRepeated, calls);
    collectPrivateGlobalCallsExpr(stmt.condition.get(), caller, nestedRepeated, calls);
    for (const MirExprPtr& operand : stmt.operands) {
        collectPrivateGlobalCallsExpr(operand.get(), caller, nestedRepeated, calls);
    }
    if (stmt.thenStmt) {
        collectPrivateGlobalCallsStmt(*stmt.thenStmt, caller, nestedRepeated, calls);
    }
    if (stmt.elseStmt) {
        collectPrivateGlobalCallsStmt(*stmt.elseStmt, caller, nestedRepeated, calls);
    }
    if (stmt.body) {
        collectPrivateGlobalCallsStmt(*stmt.body, caller, nestedRepeated, calls);
    }
    for (const MirStmtPtr& child : stmt.statements) {
        collectPrivateGlobalCallsStmt(*child, caller, nestedRepeated, calls);
    }
}

bool privateGlobalReachable(const std::string& current,
                            const std::string& target,
                            const std::unordered_map<std::string,
                                                     std::set<std::string>>& graph,
                            std::set<std::string>& visited) {
    if (!visited.insert(current).second) return false;
    auto found = graph.find(current);
    if (found == graph.end()) return false;
    for (const std::string& successor : found->second) {
        if (successor == target ||
            privateGlobalReachable(successor, target, graph, visited)) {
            return true;
        }
    }
    return false;
}

std::set<std::string> privateGlobalAtMostOnceFunctions(
    const MirModule& module, std::set<std::string>& recursive) {
    std::unordered_map<std::string, std::vector<PrivateGlobalCallSite>> calls;
    std::unordered_map<std::string, std::set<std::string>> graph;
    std::set<std::string> defined;
    for (const MirFunction& function : module.functions) {
        defined.insert(function.name);
        if (function.body) {
            collectPrivateGlobalCallsStmt(*function.body, function.name, false, calls);
        }
    }
    for (const auto& item : calls) {
        if (defined.count(item.first) == 0) continue;
        for (const PrivateGlobalCallSite& site : item.second) {
            graph[site.caller].insert(item.first);
        }
    }

    for (const std::string& function : defined) {
        std::set<std::string> visited;
        if (privateGlobalReachable(function, function, graph, visited)) {
            recursive.insert(function);
        }
    }

    std::set<std::string> once;
    for (const MirFunction& function : module.functions) {
        auto incoming = calls.find(function.name);
        if (function.entryPoint && recursive.count(function.name) == 0 &&
            (incoming == calls.end() || incoming->second.empty())) {
            once.insert(function.name);
        }
    }
    bool changed = true;
    while (changed) {
        changed = false;
        for (const MirFunction& function : module.functions) {
            if (once.count(function.name) != 0 ||
                recursive.count(function.name) != 0) {
                continue;
            }
            auto incoming = calls.find(function.name);
            if (incoming == calls.end() || incoming->second.size() != 1) continue;
            const PrivateGlobalCallSite& site = incoming->second.front();
            if (!site.repeated && once.count(site.caller) != 0) {
                changed |= once.insert(function.name).second;
            }
        }
    }
    return once;
}

bool privateGlobalExprReferences(const MirExpr* expr,
                                 const std::string& name) {
    if (!expr) return false;
    if (expr->address && expr->address->name == name) return true;
    if (expr->address) {
        for (const MirExprPtr& index : expr->address->indices) {
            if (privateGlobalExprReferences(index.get(), name)) return true;
        }
    }
    for (const MirExprPtr& operand : expr->operands) {
        if (privateGlobalExprReferences(operand.get(), name)) return true;
    }
    return false;
}

bool privateGlobalInitReferences(const MirInit* init,
                                 const std::string& name) {
    if (!init) return false;
    if (privateGlobalExprReferences(init->expr.get(), name)) return true;
    for (const MirInitPtr& child : init->children) {
        if (privateGlobalInitReferences(child.get(), name)) return true;
    }
    return false;
}

bool privateGlobalStmtReferences(const MirStmt& stmt,
                                 const std::string& name) {
    auto addressReferences = [&](const MirAddress* address) {
        if (!address) return false;
        if (address->name == name) return true;
        for (const MirExprPtr& index : address->indices) {
            if (privateGlobalExprReferences(index.get(), name)) return true;
        }
        return false;
    };
    if (addressReferences(stmt.address.get()) ||
        addressReferences(stmt.sourceAddress.get()) ||
        addressReferences(stmt.coefficientAddress.get()) ||
        privateGlobalInitReferences(stmt.local.init.get(), name) ||
        privateGlobalExprReferences(stmt.expr.get(), name) ||
        privateGlobalExprReferences(stmt.secondaryExpr.get(), name) ||
        privateGlobalExprReferences(stmt.condition.get(), name)) {
        return true;
    }
    for (const MirExprPtr& operand : stmt.operands) {
        if (privateGlobalExprReferences(operand.get(), name)) return true;
    }
    if (stmt.thenStmt && privateGlobalStmtReferences(*stmt.thenStmt, name)) return true;
    if (stmt.elseStmt && privateGlobalStmtReferences(*stmt.elseStmt, name)) return true;
    if (stmt.body && privateGlobalStmtReferences(*stmt.body, name)) return true;
    for (const MirStmtPtr& child : stmt.statements) {
        if (privateGlobalStmtReferences(*child, name)) return true;
    }
    return false;
}

bool privateGlobalHasDominatingInitialization(const MirFunction& function,
                                              const std::string& name) {
    if (!function.body || function.body->kind != MirStmtKind::Block) return false;
    for (const MirStmtPtr& statement : function.body->statements) {
        if (statement->kind == MirStmtKind::Store && statement->address &&
            statement->address->name == name && statement->address->indices.empty() &&
            !privateGlobalExprReferences(statement->expr.get(), name)) {
            return true;
        }
        if (privateGlobalStmtReferences(*statement, name)) return false;
    }
    return false;
}

class LocalizeEntryGlobalsPass final : public MirPass {
public:
    std::string name() const override { return "localize-entry-globals"; }

    bool run(MirModule& module) override {
        std::unordered_map<std::string, ScalarGlobalUse> uses;
        for (const MirDecl& global : module.globals) {
            if (!global.isConst && global.type.isScalar() &&
                (!global.init || !initHasSideEffects(*global.init))) {
                uses.emplace(global.name, ScalarGlobalUse{});
            }
        }
        if (uses.empty()) return false;
        for (const MirFunction& function : module.functions) {
            if (function.body) {
                analyzePrivateGlobalStmt(*function.body, function.name, uses);
            }
        }

        std::unordered_map<std::string, MirFunction*> functions;
        std::unordered_map<std::string, std::set<std::string>> names;
        for (MirFunction& function : module.functions) {
            functions.emplace(function.name, &function);
            if (!function.body || function.body->kind != MirStmtKind::Block) continue;
            collectPrivateGlobalLocalNames(*function.body, names[function.name]);
            for (const ParameterInfo& parameter : function.params) {
                names[function.name].insert(parameter.name);
            }
        }
        std::set<std::string> recursive;
        std::set<std::string> atMostOnce =
            privateGlobalAtMostOnceFunctions(module, recursive);
        std::unordered_map<std::string, std::vector<MirStmtPtr>> locals;
        std::set<std::string> localized;
        for (MirDecl& global : module.globals) {
            auto found = uses.find(global.name);
            if (found == uses.end() || found->second.escaped ||
                found->second.directUses == 0 || found->second.owners.size() != 1) {
                continue;
            }
            const std::string& ownerName = *found->second.owners.begin();
            auto ownerFound = functions.find(ownerName);
            if (ownerFound == functions.end() || !ownerFound->second->body ||
                ownerFound->second->body->kind != MirStmtKind::Block ||
                names[ownerName].count(global.name) != 0) {
                continue;
            }
            MirFunction& owner = *ownerFound->second;
            bool executesOnce = atMostOnce.count(ownerName) != 0;
            bool dominatingInitialization =
                privateGlobalHasDominatingInitialization(owner, global.name);
            if (!executesOnce &&
                (!dominatingInitialization || recursive.count(ownerName) != 0)) {
                continue;
            }

            std::string localName = "__macrohard_private_" + global.name;
            while (names[ownerName].count(localName) != 0) localName += "_";
            names[ownerName].insert(localName);
            renamePrivateGlobalStmt(*owner.body, global.name, localName);

            auto local = std::make_unique<MirStmt>();
            local->kind = MirStmtKind::Local;
            local->loc = global.loc;
            local->local.loc = global.loc;
            local->local.name = localName;
            local->local.type = global.type;
            local->local.init = global.init ? cloneMirInit(*global.init)
                                            : std::make_unique<MirInit>();
            if (!global.init) {
                local->local.init->kind = MirInitKind::Expr;
                local->local.init->loc = global.loc;
                local->local.init->expr = makeConst(global.loc, global.type, "0");
            }
            local->metadata["localized_global"] = global.name;
            local->metadata["lifetime_proof"] =
                executesOnce ? "at-most-once-from-entry"
                             : "dominating-scalar-initialization";
            locals[ownerName].push_back(std::move(local));
            localized.insert(global.name);
        }
        if (localized.empty()) return false;

        for (auto& item : locals) {
            MirFunction& function = *functions.at(item.first);
            function.body->statements.insert(
                function.body->statements.begin(),
                std::make_move_iterator(item.second.begin()),
                std::make_move_iterator(item.second.end()));
        }
        module.globals.erase(
            std::remove_if(module.globals.begin(), module.globals.end(),
                           [&](const MirDecl& global) {
                               return localized.count(global.name) != 0;
                           }),
            module.globals.end());
        module.metadata["localized_entry_global_count"] =
            std::to_string(localized.size());
        return true;
    }
};

}  // namespace

MC_DEFINE_MIR_PASS_FACTORY(DeadGlobalStorePass)
MC_DEFINE_MIR_PASS_FACTORY(LocalizeEntryGlobalsPass)

}  // namespace mc::mir_detail
