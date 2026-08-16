#include "mir_pass_support.h"

namespace mc::mir_detail {

namespace {

constexpr std::int64_t kStageSlots = 31;

struct CacheStorage {
    Type valuesType;
    Type stageType;
    std::string values;
    std::string tags;
    std::string valid;
};

struct StageRecurrence {
    std::string induction;
    std::string state;
    std::string key;
    MirExprPtr upper;
    MirExprPtr update;
};

MirExprPtr arrayLoad(SourceLocation loc, const std::string& name,
                     const Type& type, MirExprPtr index) {
    auto address = std::make_unique<MirAddress>();
    address->loc = loc;
    address->name = name;
    address->type = type;
    address->indices.push_back(std::move(index));
    auto result = std::make_unique<MirExpr>();
    result->kind = MirExprKind::Load;
    result->loc = loc;
    result->type = Type::intType();
    result->address = std::move(address);
    return result;
}

MirStmtPtr arrayStore(SourceLocation loc, const std::string& name,
                      const Type& type, MirExprPtr index, MirExprPtr value) {
    auto result = std::make_unique<MirStmt>();
    result->kind = MirStmtKind::Store;
    result->loc = loc;
    result->address = std::make_unique<MirAddress>();
    result->address->loc = loc;
    result->address->name = name;
    result->address->type = type;
    result->address->indices.push_back(std::move(index));
    result->expr = std::move(value);
    return result;
}

MirStmtPtr block(SourceLocation loc) {
    auto result = std::make_unique<MirStmt>();
    result->kind = MirStmtKind::Block;
    result->loc = loc;
    return result;
}

MirStmtPtr conditional(SourceLocation loc, MirExprPtr condition,
                       MirStmtPtr thenStmt, MirStmtPtr elseStmt = nullptr) {
    auto result = std::make_unique<MirStmt>();
    result->kind = MirStmtKind::If;
    result->loc = loc;
    result->condition = std::move(condition);
    result->thenStmt = std::move(thenStmt);
    result->elseStmt = std::move(elseStmt);
    return result;
}

MirStmtPtr loop(SourceLocation loc, MirExprPtr condition, MirStmtPtr body) {
    auto result = std::make_unique<MirStmt>();
    result->kind = MirStmtKind::While;
    result->loc = loc;
    result->condition = std::move(condition);
    result->body = std::move(body);
    return result;
}

MirExprPtr cacheIndex(SourceLocation loc, const std::string& trip,
                      const std::string& induction) {
    return makeBinaryExpr(
        loc, "+",
        makeBinaryExpr(loc, "*",
                       makeScalarLoad(loc, trip, Type::intType()),
                       makeIntConst(loc, 2)),
        makeScalarLoad(loc, induction, Type::intType()));
}

MirExprPtr trailingZeros(SourceLocation loc, const std::string& value) {
    auto result = std::make_unique<MirExpr>();
    result->kind = MirExprKind::CountTrailingZeros;
    result->loc = loc;
    result->type = Type::intType();
    result->operands.push_back(
        makeScalarLoad(loc, value, Type::intType()));
    return result;
}

bool containsIndexedAccess(const MirExpr& expr) {
    if (expr.address && !expr.address->indices.empty()) return true;
    if (expr.address) {
        for (const MirExprPtr& index : expr.address->indices) {
            if (containsIndexedAccess(*index)) return true;
        }
    }
    for (const MirExprPtr& operand : expr.operands) {
        if (containsIndexedAccess(*operand)) return true;
    }
    return false;
}

bool scalarZeroInitialization(const MirStmt& stmt, std::string& name) {
    if (stmt.kind == MirStmtKind::Local && stmt.local.type.isScalar() &&
        stmt.local.init && stmt.local.init->expr &&
        isZero(*stmt.local.init->expr)) {
        name = stmt.local.name;
        return true;
    }
    if (stmt.kind == MirStmtKind::Store && stmt.address &&
        stmt.address->indices.empty() && stmt.expr && isZero(*stmt.expr)) {
        name = stmt.address->name;
        return true;
    }
    return false;
}

bool matchLoopShape(const MirStmt& inductionInit, const MirStmt& loopStmt,
                    StageRecurrence& match) {
    if (loopStmt.kind != MirStmtKind::While || !loopStmt.condition ||
        loopStmt.condition->kind != MirExprKind::Binary ||
        loopStmt.condition->op != "<" ||
        loopStmt.condition->operands.size() != 2 || !loopStmt.body ||
        stmtHasCall(loopStmt)) {
        return false;
    }
    std::vector<const MirStmt*> statements;
    collectTransparentStatements(*loopStmt.body, statements);
    if (statements.size() < 2) return false;
    std::string initialized;
    const std::string* induction =
        scalarLoadName(loopStmt.condition->operands[0].get());
    if (!induction || !scalarZeroInitialization(inductionInit, initialized) ||
        initialized != *induction ||
        !matchScalarStore(statements.back(), *induction, "+", *induction, 1) ||
        scalarStoreCount(loopStmt, *induction) != 1 ||
        exprHasSideEffects(*loopStmt.condition->operands[1])) {
        return false;
    }
    match.induction = *induction;
    match.upper = cloneMirExpr(*loopStmt.condition->operands[1]);
    return true;
}

bool matchStateUpdate(
    const MirStmt& stateLocal, const MirStmt& loopStmt,
    const std::set<std::string>& constGlobals,
    const std::unordered_map<std::string, Type>& types,
    StageRecurrence& match) {
    if (stateLocal.kind != MirStmtKind::Local ||
        !stateLocal.local.type.isScalar() || !stateLocal.local.init ||
        !stateLocal.local.init->expr ||
        exprHasSideEffects(*stateLocal.local.init->expr)) {
        return false;
    }
    std::set<std::string> initialReads;
    collectExprReads(*stateLocal.local.init->expr, initialReads);
    if (std::any_of(initialReads.begin(), initialReads.end(),
                    [&](const std::string& name) {
                        return constGlobals.count(name) == 0;
                    })) {
        return false;
    }

    match.state = stateLocal.local.name;
    std::vector<const MirStmt*> statements;
    collectTransparentStatements(*loopStmt.body, statements);
    const MirStmt* update = nullptr;
    std::size_t updateIndex = 0;
    for (std::size_t index = 0; index < statements.size(); ++index) {
        const MirStmt* statement = statements[index];
        if (statement->kind != MirStmtKind::Store || !statement->address ||
            !statement->address->indices.empty() ||
            statement->address->name != match.state) {
            continue;
        }
        if (update) return false;
        update = statement;
        updateIndex = index;
    }
    if (!update || !update->expr || exprHasSideEffects(*update->expr) ||
        containsIndexedAccess(*update->expr) ||
        !exprReadsName(update->expr.get(), match.state) ||
        scalarStoreCount(loopStmt, match.state) != 1) {
        return false;
    }
    for (std::size_t index = updateIndex + 1; index < statements.size(); ++index) {
        std::set<std::string> laterReads;
        std::set<std::string> laterWrites;
        collectStmtReadsWrites(*statements[index], laterReads, laterWrites);
        if (laterReads.count(match.state) != 0) return false;
    }

    std::set<std::string> reads;
    collectExprReads(*update->expr, reads);
    reads.erase(match.state);
    reads.erase(match.induction);
    for (const std::string& global : constGlobals) reads.erase(global);
    if (reads.size() != 1) return false;
    match.key = *reads.begin();
    const auto keyType = types.find(match.key);
    if (keyType == types.end() ||
        keyType->second.scalar != ScalarKind::Int ||
        !keyType->second.isScalar()) {
        return false;
    }
    match.update = cloneMirExpr(*update->expr);

    std::set<std::string> loopReads;
    std::set<std::string> loopWrites;
    collectStmtReadsWrites(loopStmt, loopReads, loopWrites);
    if (loopWrites.count(match.key) != 0 ||
        loopWrites.count(match.induction) == 0) {
        return false;
    }
    std::set<std::string> upperReads;
    collectExprReads(*match.upper, upperReads);
    for (const std::string& read : upperReads) {
        if (loopWrites.count(read) != 0) return false;
    }
    return true;
}

bool stateReadAfter(const MirStmt& blockStmt, std::size_t loopIndex,
                    const std::string& state) {
    for (std::size_t index = loopIndex + 1;
         index < blockStmt.statements.size(); ++index) {
        std::set<std::string> reads;
        std::set<std::string> writes;
        collectStmtReadsWrites(*blockStmt.statements[index], reads, writes);
        if (reads.count(state) != 0) return true;
    }
    return false;
}

std::string freshName(std::set<std::string>& names,
                      const std::string& prefix, std::size_t& next) {
    std::string result;
    do {
        result = prefix + std::to_string(next++);
    } while (names.count(result) != 0);
    names.insert(result);
    return result;
}

MirStmtPtr makeFillLoop(const StageRecurrence& match,
                        const CacheStorage& storage,
                        const std::string& trip, const std::string& fillIndex,
                        SourceLocation loc) {
    auto fillBody = block(loc);
    fillBody->statements.push_back(arrayStore(
        loc, storage.values, storage.valuesType,
        cacheIndex(loc, trip, fillIndex),
        makeScalarLoad(loc, match.state, Type::intType())));
    fillBody->statements.push_back(makeScalarStore(
        loc, match.state, Type::intType(), cloneMirExpr(*match.update)));
    fillBody->statements.push_back(makeScalarStore(
        loc, fillIndex, Type::intType(),
        makeBinaryExpr(loc, "+",
                       makeScalarLoad(loc, fillIndex, Type::intType()),
                       makeIntConst(loc, 1))));
    return loop(
        loc,
        makeBinaryExpr(loc, "<",
                       makeScalarLoad(loc, fillIndex, Type::intType()),
                       makeScalarLoad(loc, trip, Type::intType())),
        std::move(fillBody));
}

MirStmtPtr makeConsumerLoop(const MirStmt& original,
                            const StageRecurrence& match,
                            const CacheStorage& storage,
                            const std::string& trip) {
    MirStmtPtr result = cloneMirStmt(original);
    std::vector<MirStmt*> statements;
    collectTransparentStatements(*result->body, statements);
    MirStmt* update = nullptr;
    for (MirStmt* statement : statements) {
        if (statement->kind != MirStmtKind::Store || !statement->address ||
            !statement->address->indices.empty() ||
            statement->address->name != match.state) {
            continue;
        }
        update = statement;
        break;
    }
    if (update) {
        const SourceLocation loc = update->loc;
        *update = MirStmt{};
        update->kind = MirStmtKind::Nop;
        update->loc = loc;
    }
    std::unordered_map<std::string, MirExprPtr> replacements;
    replacements[match.state] =
        arrayLoad(result->loc, storage.values, storage.valuesType,
                  cacheIndex(result->loc, trip, match.induction));
    substituteScalarExpressions(*result, replacements);
    result->metadata["stage_recurrence_cache"] = "consumer";
    result->metadata["generated_induction_proof"] =
        "zero_based_unit_stride";
    return result;
}

MirStmtPtr buildCachedLoop(const MirStmt& original,
                           const StageRecurrence& match,
                           const CacheStorage& storage,
                           std::int64_t capacity,
                           std::set<std::string>& names,
                           std::size_t& nextTemporary) {
    const SourceLocation loc = original.loc;
    const std::string trip = freshName(
        names, "__macrohard_stage_trip_", nextTemporary);
    const std::string stage = freshName(
        names, "__macrohard_stage_index_", nextTemporary);
    const std::string fillIndex = freshName(
        names, "__macrohard_stage_fill_", nextTemporary);

    auto fast = block(loc);
    fast->statements.push_back(makeInitializedScalarLocal(
        loc, stage, Type::intType(), trailingZeros(loc, trip)));

    MirExprPtr cacheHit = makeBinaryExpr(
        loc, "&&",
        makeBinaryExpr(
            loc, "!=",
            arrayLoad(loc, storage.valid, storage.stageType,
                      makeScalarLoad(loc, stage, Type::intType())),
            makeIntConst(loc, 0)),
        makeBinaryExpr(
            loc, "==",
            arrayLoad(loc, storage.tags, storage.stageType,
                      makeScalarLoad(loc, stage, Type::intType())),
            makeScalarLoad(loc, match.key, Type::intType())));
    auto fill = block(loc);
    fill->statements.push_back(makeInitializedScalarLocal(
        loc, fillIndex, Type::intType(), makeIntConst(loc, 0)));
    fill->statements.push_back(makeFillLoop(
        match, storage, trip, fillIndex, loc));
    fill->statements.push_back(arrayStore(
        loc, storage.tags, storage.stageType,
        makeScalarLoad(loc, stage, Type::intType()),
        makeScalarLoad(loc, match.key, Type::intType())));
    fill->statements.push_back(arrayStore(
        loc, storage.valid, storage.stageType,
        makeScalarLoad(loc, stage, Type::intType()), makeIntConst(loc, 1)));
    fast->statements.push_back(conditional(
        loc, makeBinaryExpr(loc, "==", std::move(cacheHit), makeIntConst(loc, 0)),
        std::move(fill)));
    fast->statements.push_back(makeScalarStore(
        loc, match.induction, Type::intType(), makeIntConst(loc, 0)));
    fast->statements.push_back(
        makeConsumerLoop(original, match, storage, trip));

    MirExprPtr positive = makeBinaryExpr(
        loc, ">", makeScalarLoad(loc, trip, Type::intType()),
        makeIntConst(loc, 0));
    MirExprPtr powerOfTwo = makeBinaryExpr(
        loc, "==",
        makeBinaryExpr(
            loc, "&", makeScalarLoad(loc, trip, Type::intType()),
            makeBinaryExpr(
                loc, "-", makeScalarLoad(loc, trip, Type::intType()),
                makeIntConst(loc, 1))),
        makeIntConst(loc, 0));
    MirExprPtr fits = makeBinaryExpr(
        loc, "<=", makeScalarLoad(loc, trip, Type::intType()),
        makeIntConst(loc, capacity / 3));
    MirExprPtr guard = makeBinaryExpr(
        loc, "&&", std::move(positive),
        makeBinaryExpr(loc, "&&", std::move(powerOfTwo), std::move(fits)));

    auto replacement = block(loc);
    replacement->metadata["stage_recurrence_cache"] =
        "power_of_two_version";
    replacement->statements.push_back(makeInitializedScalarLocal(
        loc, trip, Type::intType(), cloneMirExpr(*match.upper)));
    replacement->statements.push_back(conditional(
        loc, std::move(guard), std::move(fast), cloneMirStmt(original)));
    return replacement;
}

bool transformBlock(MirStmt& blockStmt,
                    const std::set<std::string>& constGlobals,
                    const std::unordered_map<std::string, Type>& types,
                    std::int64_t capacity, std::set<std::string>& names,
                    std::size_t& nextTemporary,
                    std::vector<CacheStorage>& storage) {
    bool changed = false;
    for (MirStmtPtr& statement : blockStmt.statements) {
        if (statement->thenStmt &&
            statement->thenStmt->kind == MirStmtKind::Block) {
            changed |= transformBlock(*statement->thenStmt, constGlobals,
                                      types, capacity, names, nextTemporary,
                                      storage);
        }
        if (statement->elseStmt &&
            statement->elseStmt->kind == MirStmtKind::Block) {
            changed |= transformBlock(*statement->elseStmt, constGlobals,
                                      types, capacity, names, nextTemporary,
                                      storage);
        }
        if (statement->body &&
            statement->body->kind == MirStmtKind::Block) {
            changed |= transformBlock(*statement->body, constGlobals, types,
                                      capacity, names, nextTemporary, storage);
        }
    }

    for (std::size_t index = 2; index < blockStmt.statements.size(); ++index) {
        MirStmt& inductionInit = *blockStmt.statements[index - 2];
        MirStmt& stateLocal = *blockStmt.statements[index - 1];
        MirStmtPtr& candidate = blockStmt.statements[index];
        StageRecurrence match;
        if (!matchLoopShape(inductionInit, *candidate, match) ||
            !matchStateUpdate(stateLocal, *candidate, constGlobals, types,
                              match) ||
            stateReadAfter(blockStmt, index, match.state)) {
            continue;
        }

        CacheStorage cache;
        cache.valuesType = Type::intType();
        cache.valuesType.dims.push_back(capacity);
        cache.stageType = Type::intType();
        cache.stageType.dims.push_back(kStageSlots);
        cache.values = freshName(
            names, "__macrohard_stage_values_", nextTemporary);
        cache.tags = freshName(
            names, "__macrohard_stage_tags_", nextTemporary);
        cache.valid = freshName(
            names, "__macrohard_stage_valid_", nextTemporary);
        candidate = buildCachedLoop(*candidate, match, cache, capacity, names,
                                    nextTemporary);
        storage.push_back(std::move(cache));
        changed = true;
    }
    return changed;
}

void appendGlobal(MirModule& module, const std::string& name,
                  const Type& type) {
    MirDecl global;
    global.name = name;
    global.type = type;
    global.isConst = false;
    module.globals.push_back(std::move(global));
}

std::int64_t cacheCapacity(const MirModule& module) {
    std::int64_t largest = 0;
    for (const MirDecl& global : module.globals) {
        if (global.type.scalar == ScalarKind::Int &&
            global.type.dims.size() == 1 && global.type.dims[0] > largest) {
            largest = global.type.dims[0];
        }
    }
    if (largest <= 0 ||
        largest > std::numeric_limits<std::int32_t>::max() / 2) {
        return 0;
    }
    return largest * 2;
}

bool shadowsConstGlobal(const MirFunction& function,
                        const std::set<std::string>& constGlobals) {
    for (const ParameterInfo& parameter : function.params) {
        if (constGlobals.count(parameter.name) != 0) return true;
    }
    std::set<std::string> declared;
    if (function.body) collectDeclaredNames(*function.body, declared);
    return std::any_of(declared.begin(), declared.end(),
                       [&](const std::string& name) {
                           return constGlobals.count(name) != 0;
                       });
}

bool markPartitionableRecurrencesInBlock(
    MirStmt& blockStmt, const std::set<std::string>& constGlobals,
    const std::unordered_map<std::string, std::int64_t>& constantValues,
    const std::unordered_map<std::string, Type>& types) {
    bool changed = false;
    for (MirStmtPtr& statement : blockStmt.statements) {
        if (statement->thenStmt &&
            statement->thenStmt->kind == MirStmtKind::Block) {
            changed |= markPartitionableRecurrencesInBlock(
                *statement->thenStmt, constGlobals, constantValues, types);
        }
        if (statement->elseStmt &&
            statement->elseStmt->kind == MirStmtKind::Block) {
            changed |= markPartitionableRecurrencesInBlock(
                *statement->elseStmt, constGlobals, constantValues, types);
        }
        if (statement->body &&
            statement->body->kind == MirStmtKind::Block) {
            changed |= markPartitionableRecurrencesInBlock(
                *statement->body, constGlobals, constantValues, types);
        }
    }
    for (std::size_t index = 2; index < blockStmt.statements.size(); ++index) {
        MirStmt& inductionInit = *blockStmt.statements[index - 2];
        MirStmt& stateLocal = *blockStmt.statements[index - 1];
        MirStmt& loopStmt = *blockStmt.statements[index];
        StageRecurrence match;
        if (!matchLoopShape(inductionInit, loopStmt, match) ||
            !matchStateUpdate(stateLocal, loopStmt, constGlobals, types,
                              match) ||
            stateReadAfter(blockStmt, index, match.state) ||
            !stateLocal.local.init || !stateLocal.local.init->expr ||
            !isOne(*stateLocal.local.init->expr) || !match.update ||
            match.update->kind != MirExprKind::WideMulMod ||
            match.update->operands.size() != 3) {
            continue;
        }
        std::int64_t modulus = 0;
        if (isScalarConst(*match.update->operands[2])) {
            modulus = intValue(*match.update->operands[2]);
        } else {
            const std::string* modulusName =
                scalarLoadName(match.update->operands[2].get());
            const auto found =
                modulusName ? constantValues.find(*modulusName)
                            : constantValues.end();
            if (found == constantValues.end()) continue;
            modulus = found->second;
        }
        if (modulus <= 0 ||
            modulus > std::numeric_limits<std::int32_t>::max()) {
            continue;
        }
        const std::string* lhs =
            scalarLoadName(match.update->operands[0].get());
        const std::string* rhs =
            scalarLoadName(match.update->operands[1].get());
        const MirExpr* key = nullptr;
        if (lhs && *lhs == match.state && rhs && *rhs == match.key) {
            key = match.update->operands[1].get();
        } else if (rhs && *rhs == match.state && lhs && *lhs == match.key) {
            key = match.update->operands[0].get();
        }
        if (!key || !integerRangeOf(*key).isNonnegative()) {
            continue;
        }
        loopStmt.metadata["partition_recurrence"] =
            "nonnegative_modular_product";
        loopStmt.metadata["partition_recurrence_state"] = match.state;
        loopStmt.metadata["partition_recurrence_key"] = match.key;
        loopStmt.metadata["partition_recurrence_modulus"] =
            std::to_string(modulus);
        loopStmt.metadata["generated_induction_proof"] =
            "zero_based_unit_stride";
        changed = true;
    }
    return changed;
}

class PartitionableRecurrencePass final : public MirPass {
public:
    std::string name() const override {
        return "partitionable-recurrence";
    }

    bool run(MirModule& module) override {
        std::set<std::string> constGlobals;
        std::unordered_map<std::string, std::int64_t> constantValues;
        for (const MirDecl& global : module.globals) {
            if (!global.isConst) continue;
            constGlobals.insert(global.name);
            if (global.type.isScalar() && global.init &&
                global.init->kind == MirInitKind::Expr &&
                global.init->expr &&
                isScalarConst(*global.init->expr)) {
                constantValues[global.name] =
                    intValue(*global.init->expr);
            }
        }
        bool changed = false;
        for (MirFunction& function : module.functions) {
            if (!function.body ||
                function.body->kind != MirStmtKind::Block ||
                shadowsConstGlobal(function, constGlobals)) {
                continue;
            }
            std::unordered_map<std::string, Type> types;
            for (const ParameterInfo& parameter : function.params) {
                types[parameter.name] = parameter.type;
            }
            collectFunctionTypes(*function.body, types);
            changed |= markPartitionableRecurrencesInBlock(
                *function.body, constGlobals, constantValues, types);
        }
        return changed;
    }
};

class StageRecurrenceCachePass final : public MirPass {
public:
    std::string name() const override { return "stage-recurrence-cache"; }

    bool run(MirModule& module) override {
        const std::int64_t capacity = cacheCapacity(module);
        if (capacity < 3) return false;
        std::set<std::string> constGlobals;
        std::set<std::string> names;
        for (const MirDecl& global : module.globals) {
            names.insert(global.name);
            if (global.isConst) constGlobals.insert(global.name);
        }
        for (const MirFunction& function : module.functions) {
            names.insert(function.name);
        }

        std::vector<CacheStorage> storage;
        std::size_t nextTemporary = 0;
        bool changed = false;
        for (MirFunction& function : module.functions) {
            if (!function.body ||
                function.body->kind != MirStmtKind::Block ||
                function.metadata.count("recursive_base_original") != 0 ||
                shadowsConstGlobal(function, constGlobals)) {
                continue;
            }
            std::unordered_map<std::string, Type> types;
            for (const ParameterInfo& parameter : function.params) {
                types[parameter.name] = parameter.type;
            }
            collectFunctionTypes(*function.body, types);
            collectDeclaredNames(*function.body, names);
            changed |= transformBlock(*function.body, constGlobals, types,
                                      capacity, names, nextTemporary, storage);
        }
        for (const CacheStorage& cache : storage) {
            appendGlobal(module, cache.values, cache.valuesType);
            appendGlobal(module, cache.tags, cache.stageType);
            appendGlobal(module, cache.valid, cache.stageType);
        }
        return changed;
    }
};

}  // namespace

MC_DEFINE_MIR_PASS_FACTORY(StageRecurrenceCachePass)
MC_DEFINE_MIR_PASS_FACTORY(PartitionableRecurrencePass)

}  // namespace mc::mir_detail
