#include "mir_pass_support.h"

namespace mc::mir_detail {

void collectFunctionLocalNames(const MirStmt& stmt, std::set<std::string>& names) {
    if (stmt.kind == MirStmtKind::Local) names.insert(stmt.local.name);
    if (stmt.thenStmt) collectFunctionLocalNames(*stmt.thenStmt, names);
    if (stmt.elseStmt) collectFunctionLocalNames(*stmt.elseStmt, names);
    if (stmt.body) collectFunctionLocalNames(*stmt.body, names);
    for (const MirStmtPtr& child : stmt.statements) {
        collectFunctionLocalNames(*child, names);
    }
}

bool namesOverlap(const std::set<std::string>& lhs,
                  const std::set<std::string>& rhs) {
    return std::any_of(lhs.begin(), lhs.end(),
                       [&](const std::string& name) { return rhs.count(name) != 0; });
}

bool pureFunctionExpr(const MirExpr& expr, const std::set<std::string>& valueNames,
                      const std::set<std::string>& constGlobals,
                      const std::unordered_map<std::string, bool>& pureFunctions);

bool pureFunctionAddress(const MirAddress& address, const std::set<std::string>& valueNames,
                         const std::set<std::string>& constGlobals,
                         const std::unordered_map<std::string, bool>& pureFunctions) {
    if (!address.indices.empty() ||
        (valueNames.find(address.name) == valueNames.end() &&
         constGlobals.find(address.name) == constGlobals.end())) {
        return false;
    }
    for (const MirExprPtr& index : address.indices) {
        if (!pureFunctionExpr(*index, valueNames, constGlobals, pureFunctions)) return false;
    }
    return true;
}

bool pureFunctionExpr(const MirExpr& expr, const std::set<std::string>& valueNames,
                      const std::set<std::string>& constGlobals,
                      const std::unordered_map<std::string, bool>& pureFunctions) {
    if (expr.address &&
        !pureFunctionAddress(*expr.address, valueNames, constGlobals, pureFunctions)) {
        return false;
    }
    if (expr.kind == MirExprKind::Call) {
        auto callee = pureFunctions.find(expr.callee);
        if (callee == pureFunctions.end() || !callee->second) return false;
    }
    for (const MirExprPtr& operand : expr.operands) {
        if (!pureFunctionExpr(*operand, valueNames, constGlobals, pureFunctions)) return false;
    }
    return true;
}

bool pureFunctionInit(const MirInit& init, const std::set<std::string>& valueNames,
                      const std::set<std::string>& constGlobals,
                      const std::unordered_map<std::string, bool>& pureFunctions) {
    if (init.expr &&
        !pureFunctionExpr(*init.expr, valueNames, constGlobals, pureFunctions)) {
        return false;
    }
    for (const MirInitPtr& child : init.children) {
        if (!pureFunctionInit(*child, valueNames, constGlobals, pureFunctions)) return false;
    }
    return true;
}

bool pureFunctionStmt(const MirStmt& stmt, const std::set<std::string>& valueNames,
                      const std::set<std::string>& constGlobals,
                      const std::unordered_map<std::string, bool>& pureFunctions) {
    switch (stmt.kind) {
        case MirStmtKind::Nop:
        case MirStmtKind::Break:
        case MirStmtKind::Continue:
            return true;
        case MirStmtKind::Local:
            return stmt.local.type.isFirstClassValue() &&
                   (!stmt.local.init || pureFunctionInit(*stmt.local.init, valueNames, constGlobals,
                                                         pureFunctions));
        case MirStmtKind::Store:
            return stmt.address && stmt.address->indices.empty() &&
                   valueNames.find(stmt.address->name) != valueNames.end() && stmt.expr &&
                   pureFunctionExpr(*stmt.expr, valueNames, constGlobals, pureFunctions);
        case MirStmtKind::Eval:
        case MirStmtKind::Return:
            return !stmt.expr ||
                   pureFunctionExpr(*stmt.expr, valueNames, constGlobals, pureFunctions);
        case MirStmtKind::If:
            return stmt.condition &&
                   pureFunctionExpr(*stmt.condition, valueNames, constGlobals, pureFunctions) &&
                   (!stmt.thenStmt || pureFunctionStmt(*stmt.thenStmt, valueNames, constGlobals,
                                                       pureFunctions)) &&
                   (!stmt.elseStmt || pureFunctionStmt(*stmt.elseStmt, valueNames, constGlobals,
                                                       pureFunctions));
        case MirStmtKind::While:
            return stmt.condition && stmt.body &&
                   pureFunctionExpr(*stmt.condition, valueNames, constGlobals, pureFunctions) &&
                   pureFunctionStmt(*stmt.body, valueNames, constGlobals, pureFunctions);
        case MirStmtKind::Block:
            for (const MirStmtPtr& child : stmt.statements) {
                if (!pureFunctionStmt(*child, valueNames, constGlobals, pureFunctions)) return false;
            }
            return true;
        case MirStmtKind::VectorMulAdd:
        case MirStmtKind::VectorFill:
        case MirStmtKind::VectorAxpy:
        case MirStmtKind::VectorDivAdd:
        case MirStmtKind::ParallelFor:
            return false;
    }
    return false;
}

struct StableCacheEffectProof {
    bool sawCacheLoad = false;
    bool sawCacheStore = false;
};

bool validateStableCacheExpr(const MirExpr& expr,
                             const std::set<std::string>& localNames,
                             const std::set<std::string>& stableGlobals,
                             const std::set<std::string>& cacheGlobals,
                             StableCacheEffectProof& proof);

bool validateStableCacheAddress(const MirAddress& address,
                                const std::set<std::string>& localNames,
                                const std::set<std::string>& stableGlobals,
                                const std::set<std::string>& cacheGlobals,
                                StableCacheEffectProof& proof) {
    if (localNames.count(address.name) == 0 &&
        stableGlobals.count(address.name) == 0) {
        return false;
    }
    return std::all_of(
        address.indices.begin(), address.indices.end(),
        [&](const MirExprPtr& index) {
            return index && validateStableCacheExpr(
                                *index, localNames, stableGlobals, cacheGlobals,
                                proof);
        });
}

bool validateCacheAddress(const MirAddress& address,
                          const std::set<std::string>& localNames,
                          const std::set<std::string>& stableGlobals,
                          const std::set<std::string>& cacheGlobals,
                          StableCacheEffectProof& proof) {
    if (cacheGlobals.count(address.name) == 0 || address.indices.size() != 1) {
        return false;
    }
    return std::all_of(
        address.indices.begin(), address.indices.end(),
        [&](const MirExprPtr& index) {
            return index && validateStableCacheExpr(
                                *index, localNames, stableGlobals, cacheGlobals,
                                proof);
        });
}

bool validateStableCacheExpr(const MirExpr& expr,
                             const std::set<std::string>& localNames,
                             const std::set<std::string>& stableGlobals,
                             const std::set<std::string>& cacheGlobals,
                             StableCacheEffectProof& proof) {
    if (expr.kind == MirExprKind::Call) return false;
    if (expr.kind == MirExprKind::Load && expr.address &&
        cacheGlobals.count(expr.address->name) != 0) {
        if (!validateCacheAddress(*expr.address, localNames, stableGlobals,
                                  cacheGlobals, proof)) {
            return false;
        }
        proof.sawCacheLoad = true;
        return std::all_of(
            expr.operands.begin(), expr.operands.end(),
            [&](const MirExprPtr& operand) {
                return operand && validateStableCacheExpr(
                                      *operand, localNames, stableGlobals,
                                      cacheGlobals, proof);
            });
    }
    if (expr.address &&
        !validateStableCacheAddress(*expr.address, localNames, stableGlobals,
                                    cacheGlobals, proof)) {
        return false;
    }
    return std::all_of(
        expr.operands.begin(), expr.operands.end(),
        [&](const MirExprPtr& operand) {
            return operand && validateStableCacheExpr(
                                  *operand, localNames, stableGlobals,
                                  cacheGlobals, proof);
        });
}

bool validateStableCacheInit(const MirInit& init,
                             const std::set<std::string>& localNames,
                             const std::set<std::string>& stableGlobals,
                             const std::set<std::string>& cacheGlobals,
                             StableCacheEffectProof& proof) {
    if (init.expr &&
        !validateStableCacheExpr(*init.expr, localNames, stableGlobals,
                                 cacheGlobals, proof)) {
        return false;
    }
    return std::all_of(
        init.children.begin(), init.children.end(),
        [&](const MirInitPtr& child) {
            return child && validateStableCacheInit(
                                *child, localNames, stableGlobals, cacheGlobals,
                                proof);
        });
}

bool validateStableCacheStmt(const MirStmt& stmt,
                             const std::set<std::string>& localNames,
                             const std::set<std::string>& stableGlobals,
                             const std::set<std::string>& cacheGlobals,
                             StableCacheEffectProof& proof) {
    switch (stmt.kind) {
        case MirStmtKind::Nop:
        case MirStmtKind::Break:
        case MirStmtKind::Continue:
            return true;
        case MirStmtKind::Local:
            return !stmt.local.init ||
                   validateStableCacheInit(*stmt.local.init, localNames,
                                           stableGlobals, cacheGlobals, proof);
        case MirStmtKind::Store:
            if (stmt.address &&
                cacheGlobals.count(stmt.address->name) != 0) {
                if (!validateCacheAddress(*stmt.address, localNames,
                                          stableGlobals, cacheGlobals,
                                          proof) ||
                    !stmt.expr ||
                    !validateStableCacheExpr(*stmt.expr, localNames,
                                             stableGlobals, cacheGlobals,
                                             proof)) {
                    return false;
                }
                proof.sawCacheStore = true;
                return true;
            }
            return stmt.address && localNames.count(stmt.address->name) != 0 &&
                   validateStableCacheAddress(*stmt.address, localNames,
                                              stableGlobals, cacheGlobals, proof) &&
                   stmt.expr && validateStableCacheExpr(*stmt.expr, localNames, stableGlobals, cacheGlobals, proof);
        case MirStmtKind::Eval:
        case MirStmtKind::Return:
            return !stmt.expr || validateStableCacheExpr(
                                     *stmt.expr, localNames, stableGlobals,
                                     cacheGlobals, proof);
        case MirStmtKind::If:
            return stmt.condition &&
                   validateStableCacheExpr(*stmt.condition, localNames,
                                           stableGlobals, cacheGlobals, proof) &&
                   (!stmt.thenStmt || validateStableCacheStmt(
                                          *stmt.thenStmt, localNames, stableGlobals,
                                          cacheGlobals, proof)) &&
                   (!stmt.elseStmt || validateStableCacheStmt(
                                          *stmt.elseStmt, localNames, stableGlobals,
                                          cacheGlobals, proof));
        case MirStmtKind::While:
            return stmt.condition && stmt.body &&
                   validateStableCacheExpr(*stmt.condition, localNames,
                                           stableGlobals, cacheGlobals, proof) &&
                   validateStableCacheStmt(*stmt.body, localNames, stableGlobals,
                                           cacheGlobals, proof);
        case MirStmtKind::Block:
            return std::all_of(
                stmt.statements.begin(), stmt.statements.end(),
                [&](const MirStmtPtr& child) {
                    return child && validateStableCacheStmt(
                                        *child, localNames, stableGlobals,
                                        cacheGlobals, proof);
                });
        case MirStmtKind::VectorMulAdd:
        case MirStmtKind::VectorFill:
        case MirStmtKind::VectorAxpy:
        case MirStmtKind::VectorDivAdd:
        case MirStmtKind::ParallelFor:
            return false;
    }
    return false;
}

bool proveStableReadIdempotentCacheEffect(const MirModule& module,
                                          const MirFunction& function) {
    const auto cacheVersion = function.metadata.find("affine_state_cache");
    const auto publication =
        function.metadata.find("affine_state_cache_publication");
    const auto configuration =
        function.metadata.find("affine_state_cache_configuration");
    const auto storage = function.metadata.find("affine_state_cache_storage");
    if (!function.body || cacheVersion == function.metadata.end() ||
        cacheVersion->second != "iterative-path-compression-v1" ||
        publication == function.metadata.end() ||
        publication->second != "single-word-idempotent-encoded" ||
        configuration == function.metadata.end() ||
        configuration->second != "invariants-write-once-before-calls" ||
        storage == function.metadata.end()) {
        return false;
    }

    std::set<std::string> cacheGlobals;
    std::set<std::string> stableGlobals;
    bool storageFound = false;
    for (const MirDecl& global : module.globals) {
        const auto cache = global.metadata.find("affine_state_cache");
        if (cache != global.metadata.end() && cache->second == "cache") {
            if (global.name == storage->second) {
                cacheGlobals.insert(global.name);
                storageFound = true;
            }
        } else {
            stableGlobals.insert(global.name);
        }
    }
    if (!storageFound) return false;

    std::set<std::string> declaredLocals;
    collectFunctionLocalNames(*function.body, declaredLocals);
    std::set<std::string> visibleGlobals = stableGlobals;
    visibleGlobals.insert(cacheGlobals.begin(), cacheGlobals.end());
    if (namesOverlap(declaredLocals, visibleGlobals)) return false;

    std::set<std::string> localNames = std::move(declaredLocals);
    for (const ParameterInfo& parameter : function.params) {
        if (!parameter.type.isScalar()) return false;
        localNames.insert(parameter.name);
    }

    StableCacheEffectProof proof;
    return validateStableCacheStmt(*function.body, localNames, stableGlobals,
                                   cacheGlobals, proof) &&
           proof.sawCacheLoad && proof.sawCacheStore;
}

std::unordered_map<std::string, bool> analyzePureFunctions(const MirModule& module) {
    std::set<std::string> constGlobals;
    std::set<std::string> allGlobals;
    for (const MirDecl& global : module.globals) {
        allGlobals.insert(global.name);
        if (global.isConst && global.type.isFirstClassValue()) constGlobals.insert(global.name);
    }

    std::unordered_map<std::string, bool> pureFunctions;
    for (const MirFunction& function : module.functions) {
        bool firstClassParameters = true;
        for (const ParameterInfo& parameter : function.params) {
            firstClassParameters &= parameter.type.isFirstClassValue();
        }
        pureFunctions[function.name] = firstClassParameters && function.body != nullptr;
    }

    bool changed = true;
    while (changed) {
        changed = false;
        for (const MirFunction& function : module.functions) {
            if (!pureFunctions[function.name]) continue;
            auto parallelEffect = function.metadata.find("parallel_call_effect");
            if (parallelEffect != function.metadata.end() &&
                parallelEffect->second == "stable-read-idempotent-cache" &&
                proveStableReadIdempotentCacheEffect(module, function)) {
                continue;
            }
            std::set<std::string> declaredLocals;
            collectFunctionLocalNames(*function.body, declaredLocals);
            if (namesOverlap(declaredLocals, allGlobals)) {
                pureFunctions[function.name] = false;
                changed = true;
                continue;
            }
            std::set<std::string> valueNames = std::move(declaredLocals);
            for (const ParameterInfo& parameter : function.params) valueNames.insert(parameter.name);
            if (!pureFunctionStmt(*function.body, valueNames, constGlobals, pureFunctions)) {
                pureFunctions[function.name] = false;
                changed = true;
            }
        }
    }
    return pureFunctions;
}

struct ValueGlobalWriteEffect {
    bool unknown = false;
    std::set<std::string> writes;
    std::set<std::string> callees;
};

bool expressionCallsOnlyPureFunctions(
    const MirExpr& expr, const std::unordered_map<std::string, bool>& pureFunctions,
    bool& containsCall);
std::unordered_map<std::string, bool> analyzeMemoryOnlyCallBarriers(
    const MirModule& module) {
    std::set<std::string> mutableValueGlobals;
    std::set<std::string> functionNames;
    for (const MirDecl& global : module.globals) {
        if (!global.isConst && global.type.isFirstClassValue()) {
            mutableValueGlobals.insert(global.name);
        }
    }
    for (const MirFunction& function : module.functions) {
        functionNames.insert(function.name);
    }

    std::unordered_map<std::string, ValueGlobalWriteEffect> effects;
    for (const MirFunction& function : module.functions) {
        ValueGlobalWriteEffect effect;
        if (!function.body) {
            effect.unknown = true;
            effects.emplace(function.name, std::move(effect));
            continue;
        }

        std::set<std::string> declaredLocals;
        collectFunctionLocalNames(*function.body, declaredLocals);
        if (namesOverlap(declaredLocals, mutableValueGlobals)) {
            effect.unknown = true;
        }
        std::set<std::string> locals = std::move(declaredLocals);
        for (const ParameterInfo& parameter : function.params) {
            locals.insert(parameter.name);
        }

        std::set<std::string> reads;
        std::set<std::string> writes;
        collectStmtReadsWrites(*function.body, reads, writes);
        for (const std::string& written : writes) {
            if (mutableValueGlobals.find(written) != mutableValueGlobals.end() &&
                locals.find(written) == locals.end()) {
                effect.writes.insert(written);
            }
        }

        std::vector<const MirExpr*> calls;
        collectCallExpressions(*function.body, calls);
        for (const MirExpr* call : calls) {
            if (functionNames.find(call->callee) == functionNames.end()) {
                effect.unknown = true;
            } else {
                effect.callees.insert(call->callee);
            }
        }
        effects.emplace(function.name, std::move(effect));
    }

    bool changed = true;
    while (changed) {
        changed = false;
        for (auto& [name, effect] : effects) {
            (void)name;
            for (const std::string& callee : effect.callees) {
                const ValueGlobalWriteEffect& child = effects.at(callee);
                if (child.unknown && !effect.unknown) {
                    effect.unknown = true;
                    changed = true;
                }
                std::size_t before = effect.writes.size();
                effect.writes.insert(child.writes.begin(), child.writes.end());
                changed |= effect.writes.size() != before;
            }
        }
    }

    std::unordered_map<std::string, bool> mayCross;
    for (const auto& [name, effect] : effects) {
        mayCross[name] = !effect.unknown && effect.writes.empty();
    }
    return mayCross;
}

std::string pureExpressionKey(const MirExpr& expr) {
    std::string key = std::to_string(static_cast<int>(expr.kind)) + ":" +
                      expr.type.str() + ":" + expr.value + ":" + expr.op + ":" +
                      expr.callee;
    if (expr.address) {
        key += "@[" + expr.address->name;
        for (const MirExprPtr& index : expr.address->indices) {
            key += "," + pureExpressionKey(*index);
        }
        key += "]";
    }
    key += "(";
    for (const MirExprPtr& operand : expr.operands) {
        key += pureExpressionKey(*operand) + ";";
    }
    return key + ")";
}

bool expressionHasOnlyFirstClassInputs(const MirExpr& expr) {
    if (expr.address &&
        (!expr.address->indices.empty() || expr.address->type.isArray())) {
        return false;
    }
    return std::all_of(expr.operands.begin(), expr.operands.end(),
                       [](const MirExprPtr& operand) {
                           return expressionHasOnlyFirstClassInputs(*operand);
                       });
}

bool pureCallCseCandidate(
    const MirExpr& expr,
    const std::unordered_map<std::string, bool>& pureFunctions,
    bool requireFirstClassInputs) {
    if (!expr.type.isFirstClassValue() ||
        (requireFirstClassInputs && !expressionHasOnlyFirstClassInputs(expr))) {
        return false;
    }
    bool containsCall = false;
    return expressionCallsOnlyPureFunctions(expr, pureFunctions, containsCall) &&
           containsCall;
}

void countPureCallExpressions(
    const MirExpr* expr,
    const std::unordered_map<std::string, bool>& pureFunctions,
    std::unordered_map<std::string, std::size_t>& counts,
    bool requireFirstClassInputs) {
    if (!expr) return;
    if (pureCallCseCandidate(*expr, pureFunctions, requireFirstClassInputs)) {
        ++counts[pureExpressionKey(*expr)];
    }
    if (expr->address) {
        for (const MirExprPtr& index : expr->address->indices) {
            countPureCallExpressions(index.get(), pureFunctions, counts,
                                     requireFirstClassInputs);
        }
    }
    for (const MirExprPtr& operand : expr->operands) {
        countPureCallExpressions(operand.get(), pureFunctions, counts,
                                 requireFirstClassInputs);
    }
}

template <typename Callback>
void forEachStatementExpression(MirStmt& stmt, Callback&& callback) {
    if (stmt.local.init && stmt.local.init->expr) callback(stmt.local.init->expr);
    callback(stmt.expr);
    callback(stmt.secondaryExpr);
    callback(stmt.condition);
    for (MirExprPtr& operand : stmt.operands) callback(operand);
    auto visitAddress = [&](std::unique_ptr<MirAddress>& address) {
        if (!address) return;
        for (MirExprPtr& index : address->indices) callback(index);
    };
    visitAddress(stmt.address);
    visitAddress(stmt.sourceAddress);
    visitAddress(stmt.coefficientAddress);
}

struct AvailablePureCall {
    std::string name;
    std::set<std::string> reads;
};

void replaceRepeatedPureCallExpression(
    MirExprPtr& expr, const std::unordered_map<std::string, bool>& pureFunctions,
    const std::unordered_map<std::string, std::size_t>& counts,
    std::unordered_map<std::string, AvailablePureCall>& available,
    std::vector<MirStmtPtr>& prefix, std::set<std::string>& usedNames,
    std::size_t& nextId, bool requireFirstClassInputs, bool& changed) {
    if (!expr) return;
    if (pureCallCseCandidate(*expr, pureFunctions, requireFirstClassInputs)) {
        const std::string key = pureExpressionKey(*expr);
        auto count = counts.find(key);
        if (count != counts.end() && count->second > 1) {
            auto found = available.find(key);
            if (found == available.end()) {
                std::set<std::string> reads;
                collectExprReads(*expr, reads);
                std::string name;
                do {
                    name = "__macrohard_pure_cse_" + std::to_string(nextId++);
                } while (usedNames.find(name) != usedNames.end());
                usedNames.insert(name);
                SourceLocation loc = expr->loc;
                Type type = expr->type;
                prefix.push_back(makeInitializedScalarLocal(loc, name, type, std::move(expr)));
                prefix.back()->metadata["pure_call_cse"] = requireFirstClassInputs
                                                               ? (type.isVector()
                                                                      ? "closed_world_vector_inputs"
                                                                      : "closed_world_scalar_inputs")
                                                               : "same_statement_read_snapshot";
                available.emplace(key, AvailablePureCall{name, std::move(reads)});
                expr = makeScalarLoad(loc, name, type);
            } else {
                SourceLocation loc = expr->loc;
                Type type = expr->type;
                expr = makeScalarLoad(loc, found->second.name, type);
            }
            changed = true;
            return;
        }
    }
    if (expr->address) {
        for (MirExprPtr& index : expr->address->indices) {
            replaceRepeatedPureCallExpression(index, pureFunctions, counts, available, prefix,
                                              usedNames, nextId, requireFirstClassInputs,
                                              changed);
        }
    }
    for (MirExprPtr& operand : expr->operands) {
        replaceRepeatedPureCallExpression(operand, pureFunctions, counts, available, prefix,
                                          usedNames, nextId, requireFirstClassInputs,
                                          changed);
    }
}

bool pureCallCseBarrier(
    const MirStmt& stmt,
    const std::unordered_map<std::string, bool>& pureFunctions,
    const std::unordered_map<std::string, bool>& memoryOnlyCalls) {
    if (stmt.kind == MirStmtKind::If || stmt.kind == MirStmtKind::While ||
        stmt.kind == MirStmtKind::Block || stmt.kind == MirStmtKind::Return ||
        stmt.kind == MirStmtKind::Break || stmt.kind == MirStmtKind::Continue ||
        stmt.kind == MirStmtKind::ParallelFor || stmt.kind == MirStmtKind::VectorMulAdd ||
        stmt.kind == MirStmtKind::VectorFill || stmt.kind == MirStmtKind::VectorAxpy ||
        stmt.kind == MirStmtKind::VectorDivAdd) {
        return true;
    }
    std::vector<const MirExpr*> calls;
    collectCallExpressions(stmt, calls);
    return std::any_of(calls.begin(), calls.end(), [&](const MirExpr* call) {
        auto found = pureFunctions.find(call->callee);
        if (found != pureFunctions.end() && found->second) return false;
        auto memoryOnly = memoryOnlyCalls.find(call->callee);
        return memoryOnly == memoryOnlyCalls.end() || !memoryOnly->second;
    });
}

bool csePureCallsInStmt(MirStmt& stmt,
                        const std::unordered_map<std::string, bool>& pureFunctions,
                        const std::unordered_map<std::string, bool>& memoryOnlyCalls,
                        std::set<std::string>& usedNames, std::size_t& nextId);

bool csePureCallsInBlock(MirStmt& block,
                         const std::unordered_map<std::string, bool>& pureFunctions,
                         const std::unordered_map<std::string, bool>& memoryOnlyCalls,
                         std::set<std::string>& usedNames, std::size_t& nextId) {
    bool changed = false;
    std::vector<MirStmtPtr> result;
    std::vector<MirStmtPtr> segment;
    auto flush = [&]() {
        if (segment.empty()) return;

        // Calls whose arguments read arrays may be commoned inside one statement:
        // every address and value expression is evaluated before the statement's
        // single write becomes visible. Keep these snapshots statement-local so
        // no alias or intervening-store reasoning is required.
        std::vector<MirStmtPtr> snapshotted;
        for (MirStmtPtr& stmt : segment) {
            std::unordered_map<std::string, std::size_t> localCounts;
            forEachStatementExpression(*stmt, [&](const MirExprPtr& expr) {
                countPureCallExpressions(expr.get(), pureFunctions, localCounts, false);
            });
            std::unordered_map<std::string, AvailablePureCall> localAvailable;
            std::vector<MirStmtPtr> prefix;
            forEachStatementExpression(*stmt, [&](MirExprPtr& expr) {
                replaceRepeatedPureCallExpression(
                    expr, pureFunctions, localCounts, localAvailable, prefix, usedNames,
                    nextId, false, changed);
            });
            for (MirStmtPtr& local : prefix) snapshotted.push_back(std::move(local));
            snapshotted.push_back(std::move(stmt));
        }
        segment = std::move(snapshotted);

        std::unordered_map<std::string, std::size_t> counts;
        for (const MirStmtPtr& stmt : segment) {
            forEachStatementExpression(*stmt, [&](const MirExprPtr& expr) {
                countPureCallExpressions(expr.get(), pureFunctions, counts, true);
            });
        }
        std::unordered_map<std::string, AvailablePureCall> available;
        for (MirStmtPtr& stmt : segment) {
            std::vector<MirStmtPtr> prefix;
            forEachStatementExpression(*stmt, [&](MirExprPtr& expr) {
                replaceRepeatedPureCallExpression(expr, pureFunctions, counts, available, prefix,
                                                  usedNames, nextId, true, changed);
            });
            for (MirStmtPtr& local : prefix) result.push_back(std::move(local));

            std::set<std::string> reads;
            std::set<std::string> writes;
            collectStmtReadsWrites(*stmt, reads, writes);
            for (auto candidate = available.begin(); candidate != available.end();) {
                bool invalidated = std::any_of(
                    writes.begin(), writes.end(), [&](const std::string& written) {
                        return candidate->second.reads.find(written) !=
                               candidate->second.reads.end();
                    });
                if (invalidated) {
                    candidate = available.erase(candidate);
                } else {
                    ++candidate;
                }
            }
            result.push_back(std::move(stmt));
        }
        segment.clear();
    };

    for (MirStmtPtr& stmt : block.statements) {
        if (pureCallCseBarrier(*stmt, pureFunctions, memoryOnlyCalls)) {
            flush();
            changed |= csePureCallsInStmt(*stmt, pureFunctions, memoryOnlyCalls,
                                          usedNames, nextId);
            result.push_back(std::move(stmt));
        } else {
            segment.push_back(std::move(stmt));
        }
    }
    flush();
    block.statements = std::move(result);
    return changed;
}

bool csePureCallsInStmt(MirStmt& stmt,
                        const std::unordered_map<std::string, bool>& pureFunctions,
                        const std::unordered_map<std::string, bool>& memoryOnlyCalls,
                        std::set<std::string>& usedNames, std::size_t& nextId) {
    bool changed = false;
    if (stmt.kind == MirStmtKind::Block) {
        changed |= csePureCallsInBlock(stmt, pureFunctions, memoryOnlyCalls,
                                       usedNames, nextId);
    } else {
        if (stmt.thenStmt) {
            changed |= csePureCallsInStmt(*stmt.thenStmt, pureFunctions,
                                          memoryOnlyCalls, usedNames, nextId);
        }
        if (stmt.elseStmt) {
            changed |= csePureCallsInStmt(*stmt.elseStmt, pureFunctions,
                                          memoryOnlyCalls, usedNames, nextId);
        }
        if (stmt.body) {
            changed |= csePureCallsInStmt(*stmt.body, pureFunctions, memoryOnlyCalls,
                                          usedNames, nextId);
        }
    }
    return changed;
}

class PureCallCsePass final : public MirPass {
public:
    std::string name() const override { return "pure-call-cse"; }

    bool run(MirModule& module) override {
        const auto pureFunctions = analyzePureFunctions(module);
        const auto memoryOnlyCalls = analyzeMemoryOnlyCallBarriers(module);
        bool changed = false;
        for (MirFunction& function : module.functions) {
            if (!function.body) continue;
            std::set<std::string> usedNames;
            collectFunctionLocalNames(*function.body, usedNames);
            for (const ParameterInfo& parameter : function.params) {
                usedNames.insert(parameter.name);
            }
            std::size_t nextId = 0;
            changed |= csePureCallsInStmt(*function.body, pureFunctions,
                                          memoryOnlyCalls, usedNames, nextId);
        }
        return changed;
    }
};

bool expressionCallsOnlyPureFunctions(
    const MirExpr& expr, const std::unordered_map<std::string, bool>& pureFunctions,
    bool& containsCall) {
    if (expr.kind == MirExprKind::Call) {
        auto callee = pureFunctions.find(expr.callee);
        if (callee == pureFunctions.end() || !callee->second) return false;
        containsCall = true;
    }
    if (expr.address) {
        for (const MirExprPtr& index : expr.address->indices) {
            if (!expressionCallsOnlyPureFunctions(*index, pureFunctions, containsCall)) return false;
        }
    }
    for (const MirExprPtr& operand : expr.operands) {
        if (!expressionCallsOnlyPureFunctions(*operand, pureFunctions, containsCall)) return false;
    }
    return true;
}

bool invariantPureCallExpression(
    const MirExpr& expr, const std::set<std::string>& loopWrites,
    const std::unordered_map<std::string, bool>& pureFunctions) {
    if (!expr.type.isFirstClassValue()) return false;
    bool containsCall = false;
    if (!expressionCallsOnlyPureFunctions(expr, pureFunctions, containsCall) || !containsCall) {
        return false;
    }
    std::set<std::string> reads;
    collectExprReads(expr, reads);
    for (const std::string& read : reads) {
        if (loopWrites.find(read) != loopWrites.end()) return false;
    }
    return true;
}

bool extractInvariantPureCall(
    MirExprPtr& expr, const std::set<std::string>& loopWrites,
    const std::unordered_map<std::string, bool>& pureFunctions, const std::string& tempName,
    MirExprPtr& extracted) {
    if (invariantPureCallExpression(*expr, loopWrites, pureFunctions)) {
        SourceLocation loc = expr->loc;
        Type type = expr->type;
        extracted = std::move(expr);
        expr = makeScalarLoad(loc, tempName, type);
        return true;
    }

    // A Select branch is conditional. It may only move as part of the complete Select.
    if (expr->kind == MirExprKind::Select) return false;
    bool earlierOperandHasCall = false;
    for (MirExprPtr& operand : expr->operands) {
        if (!earlierOperandHasCall &&
            extractInvariantPureCall(operand, loopWrites, pureFunctions, tempName, extracted)) {
            return true;
        }
        earlierOperandHasCall |= exprHasCall(*operand);
    }
    return false;
}

MC_DEFINE_MIR_PASS_FACTORY(PureCallCsePass)

}  // namespace mc::mir_detail
