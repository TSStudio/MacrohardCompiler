#include "mir_pass_support.h"
#include "parallel_config.h"

namespace mc::mir_detail {

namespace {

constexpr std::int64_t kOrderedEntryBytes = sizeof(std::int32_t);
static_assert(kOrderedMapBytesPerThread % kOrderedEntryBytes == 0);
constexpr std::int64_t kOrderedEntriesPerThread =
    kOrderedMapBytesPerThread / kOrderedEntryBytes;
constexpr std::int64_t kOrderedBatchEntries =
    kOrderedEntriesPerThread * kParallelThreadCount;

MirExprPtr makeSelect(SourceLocation loc, Type type, MirExprPtr condition,
                      MirExprPtr thenValue, MirExprPtr elseValue) {
    auto result = std::make_unique<MirExpr>();
    result->kind = MirExprKind::Select;
    result->loc = loc;
    result->type = std::move(type);
    result->operands.push_back(std::move(condition));
    result->operands.push_back(std::move(thenValue));
    result->operands.push_back(std::move(elseValue));
    return result;
}

std::unique_ptr<MirAddress> indexedAddress(SourceLocation loc,
                                           const std::string& name,
                                           MirExprPtr index) {
    auto address = std::make_unique<MirAddress>();
    address->loc = loc;
    address->name = name;
    address->type = Type::intType();
    address->indices.push_back(std::move(index));
    return address;
}

MirExprPtr indexedLoad(SourceLocation loc, const std::string& name,
                       MirExprPtr index) {
    auto load = std::make_unique<MirExpr>();
    load->kind = MirExprKind::Load;
    load->loc = loc;
    load->type = Type::intType();
    load->address = indexedAddress(loc, name, std::move(index));
    return load;
}

MirStmtPtr indexedStore(SourceLocation loc, const std::string& name,
                        MirExprPtr index, MirExprPtr value) {
    auto store = std::make_unique<MirStmt>();
    store->kind = MirStmtKind::Store;
    store->loc = loc;
    store->address = indexedAddress(loc, name, std::move(index));
    store->expr = std::move(value);
    return store;
}

MirStmt* orderedReductionBlock(MirStmt* stmt, const std::string& reduction,
                               std::int64_t modulus) {
    if (!stmt) return nullptr;
    if (stmt->kind == MirStmtKind::Block &&
        stmt->metadata["modular_add_strength_reduced"] ==
            "signed_single_correction" &&
        stmt->metadata["modular_reduction"] == reduction &&
        parseInt(stmt->metadata["modular_modulus"]) == modulus) {
        return stmt;
    }
    if (MirStmt* found =
            orderedReductionBlock(stmt->thenStmt.get(), reduction, modulus)) {
        return found;
    }
    if (MirStmt* found =
            orderedReductionBlock(stmt->elseStmt.get(), reduction, modulus)) {
        return found;
    }
    if (MirStmt* found =
            orderedReductionBlock(stmt->body.get(), reduction, modulus)) {
        return found;
    }
    for (MirStmtPtr& child : stmt->statements) {
        if (MirStmt* found =
                orderedReductionBlock(child.get(), reduction, modulus)) {
            return found;
        }
    }
    return nullptr;
}

MirExprPtr orderedReductionContribution(const MirStmt& stmt,
                                        const std::string& reduction) {
    if (stmt.kind != MirStmtKind::Store || !stmt.address ||
        !stmt.address->indices.empty() || stmt.address->name != reduction ||
        !stmt.expr || stmt.expr->kind != MirExprKind::Binary ||
        stmt.expr->op != "%" || stmt.expr->operands.size() != 2 ||
        exprHasSideEffects(*stmt.expr->operands[1])) {
        return nullptr;
    }
    std::function<MirExprPtr(const MirExpr&, std::size_t&, bool&)>
        removeAccumulator = [&](const MirExpr& expression,
                                std::size_t& occurrences,
                                bool& valid) -> MirExprPtr {
        if (isLoadOf(&expression, reduction)) {
            ++occurrences;
            return nullptr;
        }
        if (expression.kind == MirExprKind::Binary && expression.op == "+" &&
            expression.operands.size() == 2) {
            MirExprPtr lhs = removeAccumulator(*expression.operands[0],
                                               occurrences, valid);
            MirExprPtr rhs = removeAccumulator(*expression.operands[1],
                                               occurrences, valid);
            if (!valid) return nullptr;
            if (!lhs) return rhs;
            if (!rhs) return lhs;
            return makeBinaryExpr(expression.loc, "+", std::move(lhs),
                                  std::move(rhs));
        }
        if (exprReadsName(&expression, reduction)) {
            valid = false;
            return nullptr;
        }
        return cloneMirExpr(expression);
    };
    std::size_t occurrences = 0;
    bool valid = true;
    MirExprPtr contribution = removeAccumulator(
        *stmt.expr->operands[0], occurrences, valid);
    return valid && occurrences == 1 ? std::move(contribution) : nullptr;
}

void collectDirectReductionStores(MirStmt* stmt, const std::string& reduction,
                                  std::vector<MirStmt*>& stores) {
    if (!stmt) return;
    if (orderedReductionContribution(*stmt, reduction)) {
        stores.push_back(stmt);
        return;
    }
    collectDirectReductionStores(stmt->thenStmt.get(), reduction, stores);
    collectDirectReductionStores(stmt->elseStmt.get(), reduction, stores);
    collectDirectReductionStores(stmt->body.get(), reduction, stores);
    for (MirStmtPtr& child : stmt->statements) {
        collectDirectReductionStores(child.get(), reduction, stores);
    }
}

bool replaceContributionInitializer(MirStmt& block,
                                    const std::string& contribution,
                                    MirExprPtr value) {
    for (MirStmtPtr& statement : block.statements) {
        if (statement->kind == MirStmtKind::Local &&
            statement->local.name == contribution && statement->local.init &&
            statement->local.init->expr) {
            statement->local.init->expr = std::move(value);
            return true;
        }
    }
    return false;
}

bool replaceWorkerReduction(MirStmt& block, const std::string& contribution,
                            const std::string& buffer,
                            const std::string& ordinal) {
    MirStmtPtr declaration;
    for (MirStmtPtr& statement : block.statements) {
        if (statement->kind == MirStmtKind::Local &&
            statement->local.name == contribution && statement->local.init &&
            statement->local.init->expr) {
            declaration = std::move(statement);
            break;
        }
    }
    if (!declaration) return false;
    const SourceLocation loc = block.loc;
    block.statements.clear();
    block.statements.push_back(std::move(declaration));
    block.statements.push_back(indexedStore(
        loc, buffer, makeScalarLoad(loc, ordinal, Type::intType()),
        makeScalarLoad(loc, contribution, Type::intType())));
    block.metadata["ordered_parallel_map"] = "contribution_store";
    return true;
}

bool replaceDirectWorkerReduction(MirStmt& store,
                                  const std::string& reduction,
                                  const std::string& buffer,
                                  const std::string& ordinal) {
    MirExprPtr contribution = orderedReductionContribution(store, reduction);
    if (!contribution) return false;
    MirStmtPtr replacement = indexedStore(
        store.loc, buffer,
        makeScalarLoad(store.loc, ordinal, Type::intType()),
        std::move(contribution));
    replacement->metadata["ordered_parallel_map"] = "contribution_store";
    store = std::move(*replacement);
    return true;
}

bool replaceDirectConsumerReduction(MirStmt& store,
                                    const std::string& reduction,
                                    const std::string& buffer,
                                    const std::string& ordinal) {
    if (!store.expr || store.expr->kind != MirExprKind::Binary ||
        store.expr->op != "%" || store.expr->operands.size() != 2 ||
        !orderedReductionContribution(store, reduction)) {
        return false;
    }
    MirExprPtr modulusExpression = cloneMirExpr(*store.expr->operands[1]);
    MirExprPtr sum = makeBinaryExpr(
        store.loc, "+",
        makeScalarLoad(store.loc, reduction, Type::intType()),
        indexedLoad(store.loc, buffer,
                    makeScalarLoad(store.loc, ordinal, Type::intType())));
    store.expr = makeBinaryExpr(store.loc, "%", std::move(sum),
                                std::move(modulusExpression));
    store.metadata["ordered_parallel_map"] = "ordered_modular_consume";
    return true;
}

MirExprPtr wide(SourceLocation loc, MirExprPtr value) {
    return makeCastExpr(loc, "sext", Type::int64Type(), std::move(value));
}

MirStmtPtr makeIncrement(SourceLocation loc, const std::string& name) {
    return makeScalarStore(
        loc, name, Type::intType(),
        makeBinaryExpr(loc, "+", makeScalarLoad(loc, name, Type::intType()),
                       makeIntConst(loc, 1)));
}

struct OrderedLoop {
    std::string induction;
    std::string stride;
    std::string reduction;
    std::string contribution;
    std::int64_t modulus = 0;
    MirStmt* reductionBlock = nullptr;
    MirStmt* reductionStore = nullptr;
    bool unitStride = false;
    bool inclusiveUpper = false;
};

bool isUnitStride(const std::string& step) {
    errno = 0;
    char* end = nullptr;
    const long long value = std::strtoll(step.c_str(), &end, 0);
    return errno == 0 && end != step.c_str() && *end == '\0' && value == 1;
}

MirExprPtr orderedStrideValue(SourceLocation loc, const OrderedLoop& match) {
    return match.unitStride
               ? makeIntConst(loc, 1)
               : makeScalarLoad(loc, match.stride, Type::intType());
}

MirExprPtr orderedExclusiveUpper(const MirStmt& loop,
                                 const OrderedLoop& match) {
    MirExprPtr upper = cloneMirExpr(*loop.condition->operands[1]);
    if (!match.inclusiveUpper) return upper;
    return makeBinaryExpr(loop.loc, "+", std::move(upper),
                          makeIntConst(loop.loc, 1));
}

void collectParallelCallees(const MirStmt& statement,
                            std::set<std::string>& callees) {
    const auto candidate = statement.metadata.find("parallel_candidate");
    if ((statement.kind == MirStmtKind::While &&
         candidate != statement.metadata.end() &&
         candidate->second == "true") ||
        statement.kind == MirStmtKind::ParallelFor) {
        std::vector<const MirExpr*> calls;
        collectCallExpressions(statement, calls);
        for (const MirExpr* call : calls) callees.insert(call->callee);
        return;
    }
    if (statement.thenStmt) {
        collectParallelCallees(*statement.thenStmt, callees);
    }
    if (statement.elseStmt) {
        collectParallelCallees(*statement.elseStmt, callees);
    }
    if (statement.body) collectParallelCallees(*statement.body, callees);
    for (const MirStmtPtr& child : statement.statements) {
        collectParallelCallees(*child, callees);
    }
}

std::set<std::string> sharedBufferUnsafeFunctions(const MirModule& module) {
    std::unordered_map<std::string, std::set<std::string>> calls;
    std::set<std::string> functionNames;
    for (const MirFunction& function : module.functions) {
        functionNames.insert(function.name);
    }
    for (const MirFunction& function : module.functions) {
        if (!function.body) continue;
        std::vector<const MirExpr*> expressions;
        collectCallExpressions(*function.body, expressions);
        for (const MirExpr* call : expressions) {
            if (functionNames.find(call->callee) != functionNames.end()) {
                calls[function.name].insert(call->callee);
            }
        }
    }

    std::set<std::string> unsafe;
    for (const MirFunction& function : module.functions) {
        std::set<std::string> reachable;
        std::vector<std::string> pending(calls[function.name].begin(),
                                         calls[function.name].end());
        while (!pending.empty()) {
            std::string callee = std::move(pending.back());
            pending.pop_back();
            if (!reachable.insert(callee).second) continue;
            const auto found = calls.find(callee);
            if (found != calls.end()) {
                pending.insert(pending.end(), found->second.begin(),
                               found->second.end());
            }
        }
        if (reachable.find(function.name) != reachable.end()) {
            unsafe.insert(function.name);
        }
    }

    for (const MirFunction& function : module.functions) {
        if (function.body) collectParallelCallees(*function.body, unsafe);
    }
    std::vector<std::string> pending(unsafe.begin(), unsafe.end());
    while (!pending.empty()) {
        std::string caller = std::move(pending.back());
        pending.pop_back();
        const auto found = calls.find(caller);
        if (found == calls.end()) continue;
        for (const std::string& callee : found->second) {
            if (unsafe.insert(callee).second) pending.push_back(callee);
        }
    }
    return unsafe;
}

bool matchOrderedLoop(MirStmt& loop, OrderedLoop& match) {
    if (loop.kind != MirStmtKind::While ||
        (loop.metadata["parallel_reason"] !=
             "signed_modular_stride_not_composable" &&
         loop.metadata["parallel_reason"] !=
             "signed_modular_order_required") ||
        loop.metadata["parallel_reduction_op"] != "mod+" ||
        loop.metadata["canonical"] != "true" ||
        !loop.condition || loop.condition->kind != MirExprKind::Binary ||
        (loop.condition->op != "<" && loop.condition->op != "<=") ||
        loop.condition->operands.size() != 2 ||
        !loop.body || exprHasSideEffects(*loop.condition->operands[1])) {
        return false;
    }
    std::set<std::string> reductions =
        splitParallelNames(loop.metadata["parallel_reductions"]);
    if (reductions.size() != 1) return false;
    match.induction = loop.metadata["induction"];
    match.stride = loop.metadata["step"];
    match.unitStride = isUnitStride(match.stride);
    match.inclusiveUpper = loop.condition->op == "<=";
    match.reduction = *reductions.begin();
    match.modulus = parseInt(loop.metadata["parallel_reduction_modulus"]);
    if (match.induction.empty() || match.stride.empty() ||
        match.modulus <= 0 ||
        match.modulus > std::numeric_limits<std::int32_t>::max() / 2) {
        return false;
    }
    match.reductionBlock =
        orderedReductionBlock(loop.body.get(), match.reduction, match.modulus);
    if (match.reductionBlock) {
        match.contribution =
            match.reductionBlock->metadata["modular_contribution"];
        return !match.contribution.empty();
    }
    std::vector<MirStmt*> directStores;
    collectDirectReductionStores(loop.body.get(), match.reduction,
                                 directStores);
    if (directStores.size() != 1) return false;
    match.reductionStore = directStores.front();
    return true;
}

std::string freshName(const std::set<std::string>& reserved,
                      std::string candidate) {
    while (reserved.find(candidate) != reserved.end()) candidate += '_';
    return candidate;
}

bool transformOrderedLoop(
    MirStmtPtr& loop, MirFunction& function,
    const std::unordered_map<std::string, Type>& types,
    const std::set<std::string>& globals, const std::string& buffer,
    std::vector<MirFunction>& workers, std::size_t& nextWorker) {
    if (!loop) return false;
    OrderedLoop match;
    if (!matchOrderedLoop(*loop, match)) return false;

    auto reductionType = types.find(match.reduction);
    if (reductionType == types.end() ||
        reductionType->second.scalar != ScalarKind::Int ||
        !reductionType->second.dims.empty()) {
        return false;
    }
    if (!match.unitStride) {
        auto strideType = types.find(match.stride);
        if (strideType == types.end() ||
            strideType->second.scalar != ScalarKind::Int ||
            !strideType->second.dims.empty()) {
            return false;
        }
    }

    std::set<std::string> declared;
    collectDeclaredNames(*loop->body, declared);
    std::set<std::string> used;
    collectParallelNamesStmt(*loop->body, used);
    collectParallelNamesExpr(loop->condition->operands[1].get(), used);
    std::set<std::string> privateNames =
        splitParallelNames(loop->metadata["parallel_private"]);
    std::vector<ParameterInfo> captures;
    for (const std::string& name : used) {
        if (name == match.induction || name == match.reduction ||
            globals.find(name) != globals.end() ||
            privateNames.find(name) != privateNames.end() ||
            declared.find(name) != declared.end()) {
            continue;
        }
        auto found = types.find(name);
        if (found == types.end()) return false;
        captures.push_back({name, found->second});
    }
    std::sort(captures.begin(), captures.end(),
              [](const ParameterInfo& lhs, const ParameterInfo& rhs) {
                  return lhs.name < rhs.name;
              });

    int strideCapture = -1;
    for (std::size_t index = 0; index < captures.size(); ++index) {
        if (captures[index].name == match.stride) {
            strideCapture = static_cast<int>(index);
            break;
        }
    }
    if ((!match.unitStride && strideCapture < 0) || captures.size() + 3 > 8) {
        return false;
    }

    std::string workerName =
        "__macrohard_ordered_map_worker_" + std::to_string(nextWorker++);
    const std::string endName =
        freshName(used, "__macrohard_ordered_map_end");
    used.insert(endName);
    const std::string originName =
        freshName(used, "__macrohard_ordered_map_origin");
    used.insert(originName);
    const std::string ordinalName =
        freshName(used, "__macrohard_ordered_map_ordinal");

    MirFunction worker;
    worker.loc = loop->loc;
    worker.name = workerName;
    worker.returnType = Type::intType();
    worker.params.push_back({match.induction, Type::intType()});
    worker.params.push_back({endName, Type::intType()});
    worker.params.insert(worker.params.end(), captures.begin(), captures.end());
    worker.params.push_back({originName, Type::intType()});
    worker.metadata["parallel_worker"] = "true";
    worker.metadata["ordered_parallel_map"] = "signed_modular_contribution";

    auto workerBody = std::make_unique<MirStmt>();
    workerBody->kind = MirStmtKind::Block;
    workerBody->loc = loop->loc;
    for (const std::string& name : privateNames) {
        if (declared.find(name) != declared.end()) continue;
        auto found = types.find(name);
        if (found == types.end() || found->second.isArray()) return false;
        workerBody->statements.push_back(
            makeUninitializedLocal(loop->loc, name, found->second));
    }
    workerBody->statements.push_back(makeInitializedScalarLocal(
        loop->loc, ordinalName, Type::intType(),
        match.unitStride
            ? makeBinaryExpr(
                  loop->loc, "-",
                  makeScalarLoad(loop->loc, match.induction, Type::intType()),
                  makeScalarLoad(loop->loc, originName, Type::intType()))
            : makeBinaryExpr(
                  loop->loc, "/",
                  makeBinaryExpr(
                      loop->loc, "-",
                      makeScalarLoad(loop->loc, match.induction,
                                     Type::intType()),
                      makeScalarLoad(loop->loc, originName,
                                     Type::intType())),
                  orderedStrideValue(loop->loc, match))));

    MirStmtPtr workerLoop = cloneMirStmt(*loop);
    workerLoop->condition->op = "<";
    workerLoop->condition->operands[1] =
        makeScalarLoad(loop->loc, endName, Type::intType());
    workerLoop->metadata["parallel_candidate"] = "false";
    workerLoop->metadata["parallel_worker_loop"] = "true";
    bool workerReplaced = false;
    if (match.reductionBlock) {
        MirStmt* workerReduction = orderedReductionBlock(
            workerLoop->body.get(), match.reduction, match.modulus);
        workerReplaced =
            workerReduction &&
            replaceWorkerReduction(*workerReduction, match.contribution, buffer,
                                   ordinalName);
    } else {
        std::vector<MirStmt*> workerStores;
        collectDirectReductionStores(workerLoop->body.get(), match.reduction,
                                     workerStores);
        workerReplaced =
            workerStores.size() == 1 &&
            replaceDirectWorkerReduction(*workerStores.front(), match.reduction,
                                         buffer, ordinalName);
    }
    if (!workerReplaced || workerLoop->body->kind != MirStmtKind::Block) {
        return false;
    }
    workerLoop->body->statements.push_back(
        makeIncrement(loop->loc, ordinalName));
    workerBody->statements.push_back(std::move(workerLoop));
    auto workerReturn = std::make_unique<MirStmt>();
    workerReturn->kind = MirStmtKind::Return;
    workerReturn->loc = loop->loc;
    workerReturn->expr = makeIntConst(loop->loc, 0);
    workerBody->statements.push_back(std::move(workerReturn));
    worker.body = std::move(workerBody);

    const SourceLocation loc = loop->loc;
    const std::string batchOrigin =
        freshName(used, "__macrohard_ordered_batch_origin");
    used.insert(batchOrigin);
    const std::string batchEnd =
        freshName(used, "__macrohard_ordered_batch_end");
    used.insert(batchEnd);
    const std::string batchCandidate =
        freshName(used, "__macrohard_ordered_batch_candidate");
    used.insert(batchCandidate);
    const std::string batchCount =
        freshName(used, "__macrohard_ordered_batch_count");
    used.insert(batchCount);
    const std::string consumeIndex =
        freshName(used, "__macrohard_ordered_consume_index");

    MirStmtPtr reductionTemplate;
    if (match.reductionBlock) {
        reductionTemplate = cloneMirStmt(*match.reductionBlock);
        if (!replaceContributionInitializer(
                *reductionTemplate, match.contribution,
                indexedLoad(loc, buffer,
                            makeScalarLoad(loc, consumeIndex,
                                           Type::intType())))) {
            return false;
        }
    } else {
        reductionTemplate = cloneMirStmt(*match.reductionStore);
        if (!replaceDirectConsumerReduction(
                *reductionTemplate, match.reduction, buffer, consumeIndex)) {
            return false;
        }
    }

    auto batchBody = std::make_unique<MirStmt>();
    batchBody->kind = MirStmtKind::Block;
    batchBody->loc = loc;
    batchBody->statements.push_back(makeInitializedScalarLocal(
        loc, batchOrigin, Type::intType(),
        makeScalarLoad(loc, match.induction, Type::intType())));
    batchBody->statements.push_back(makeInitializedScalarLocal(
        loc, batchCandidate, Type::int64Type(),
        makeBinaryExpr(
            loc, "+",
            wide(loc, makeScalarLoad(loc, batchOrigin, Type::intType())),
            makeBinaryExpr(
                loc, "*",
                wide(loc, orderedStrideValue(loc, match)),
                makeInt64Const(loc, kOrderedBatchEntries)))));
    MirExprPtr upper64 = wide(loc, orderedExclusiveUpper(*loop, match));
    batchBody->statements.push_back(makeInitializedScalarLocal(
        loc, batchEnd, Type::intType(),
        makeSelect(
            loc, Type::intType(),
            makeBinaryExpr(
                loc, "<",
                makeScalarLoad(loc, batchCandidate, Type::int64Type()),
                cloneMirExpr(*upper64)),
            makeCastExpr(
                loc, "trunc", Type::intType(),
                makeScalarLoad(loc, batchCandidate, Type::int64Type())),
            orderedExclusiveUpper(*loop, match))));

    MirExprPtr countNumerator = makeBinaryExpr(
        loc, "-",
        wide(loc, makeScalarLoad(loc, batchEnd, Type::intType())),
        wide(loc, makeScalarLoad(loc, batchOrigin, Type::intType())));
    countNumerator = makeBinaryExpr(
        loc, "+", std::move(countNumerator),
        makeBinaryExpr(
            loc, "-",
            wide(loc, orderedStrideValue(loc, match)),
            makeInt64Const(loc, 1)));
    MirExprPtr count64 = makeBinaryExpr(
        loc, "/", std::move(countNumerator),
        wide(loc, orderedStrideValue(loc, match)));
    batchBody->statements.push_back(makeInitializedScalarLocal(
        loc, batchCount, Type::intType(),
        makeCastExpr(loc, "trunc", Type::intType(), std::move(count64))));

    auto parallel = std::make_unique<MirStmt>();
    parallel->kind = MirStmtKind::ParallelFor;
    parallel->loc = loc;
    parallel->expr =
        makeScalarLoad(loc, batchOrigin, Type::intType());
    parallel->secondaryExpr =
        makeScalarLoad(loc, batchEnd, Type::intType());
    parallel->captures = captures;
    for (const ParameterInfo& capture : captures) {
        parallel->operands.push_back(makeCapturedValue(loc, capture));
    }
    parallel->captures.push_back({originName, Type::intType()});
    parallel->operands.push_back(
        makeScalarLoad(loc, batchOrigin, Type::intType()));
    parallel->metadata["worker"] = workerName;
    parallel->metadata["induction"] = match.induction;
    parallel->metadata["parallel_min_trip"] =
        std::to_string(parallelTripThreshold(*loop));
    if (!match.unitStride) {
        parallel->metadata["parallel_stride_capture"] =
            std::to_string(strideCapture);
    }
    parallel->metadata["parallel_outlined"] = "true";
    parallel->metadata["ordered_parallel_map"] = "contribution_buffer";
    batchBody->statements.push_back(std::move(parallel));

    batchBody->statements.push_back(makeInitializedScalarLocal(
        loc, consumeIndex, Type::intType(), makeIntConst(loc, 0)));
    auto consume = std::make_unique<MirStmt>();
    consume->kind = MirStmtKind::While;
    consume->loc = loc;
    consume->condition = makeBinaryExpr(
        loc, "<", makeScalarLoad(loc, consumeIndex, Type::intType()),
        makeScalarLoad(loc, batchCount, Type::intType()));
    consume->body = std::make_unique<MirStmt>();
    consume->body->kind = MirStmtKind::Block;
    consume->body->loc = loc;
    consume->body->statements.push_back(std::move(reductionTemplate));
    consume->body->statements.push_back(makeIncrement(loc, consumeIndex));
    consume->metadata["ordered_parallel_consumer"] = "true";
    batchBody->statements.push_back(std::move(consume));
    batchBody->statements.push_back(makeScalarStore(
        loc, match.induction, Type::intType(),
        makeScalarLoad(loc, batchEnd, Type::intType())));

    auto batchLoop = cloneMirStmt(*loop);
    batchLoop->body = std::move(batchBody);
    batchLoop->condition->op = "<";
    batchLoop->condition->operands[1] =
        orderedExclusiveUpper(*loop, match);
    batchLoop->metadata["parallel_candidate"] = "false";
    batchLoop->metadata["parallel_reason"] = "ordered_buffer_outer";
    batchLoop->metadata["ordered_parallel_map"] = "batched";

    MirStmtPtr fallback = cloneMirStmt(*loop);
    fallback->metadata["parallel_candidate"] = "false";
    fallback->metadata["parallel_reason"] = "ordered_buffer_fallback";
    auto version = std::make_unique<MirStmt>();
    version->kind = MirStmtKind::If;
    version->loc = loc;
    MirExprPtr validReduction = makeBinaryExpr(
        loc, "&&",
        makeBinaryExpr(loc, ">",
                       makeScalarLoad(loc, match.reduction, Type::intType()),
                       makeIntConst(loc, -match.modulus)),
        makeBinaryExpr(loc, "<",
                       makeScalarLoad(loc, match.reduction, Type::intType()),
                       makeIntConst(loc, match.modulus)));
    MirExprPtr validVersion =
        match.unitStride
            ? std::move(validReduction)
            : makeBinaryExpr(
                  loc, "&&",
                  makeBinaryExpr(
                      loc, ">",
                      makeScalarLoad(loc, match.stride, Type::intType()),
                      makeIntConst(loc, 0)),
                  std::move(validReduction));
    if (match.inclusiveUpper) {
        validVersion = makeBinaryExpr(
            loc, "&&", std::move(validVersion),
            makeBinaryExpr(
                loc, "<", cloneMirExpr(*loop->condition->operands[1]),
                makeIntConst(loc, std::numeric_limits<std::int32_t>::max())));
    }
    version->condition = std::move(validVersion);
    version->thenStmt = std::move(batchLoop);
    version->elseStmt = std::move(fallback);
    version->metadata["parallel_version"] = "ordered_signed_modular_map";
    loop = std::move(version);

    workers.push_back(std::move(worker));
    function.metadata["contains_parallel"] = "true";
    function.metadata["ordered_parallel_map"] = "true";
    return true;
}

bool transformChildren(
    MirStmtPtr& stmt, MirFunction& function,
    const std::unordered_map<std::string, Type>& types,
    const std::set<std::string>& globals, const std::string& buffer,
    std::vector<MirFunction>& workers, std::size_t& nextWorker) {
    if (!stmt) return false;
    if (transformOrderedLoop(stmt, function, types, globals, buffer, workers,
                             nextWorker)) {
        return true;
    }
    bool changed = false;
    changed |= transformChildren(stmt->thenStmt, function, types, globals, buffer,
                                 workers, nextWorker);
    changed |= transformChildren(stmt->elseStmt, function, types, globals, buffer,
                                 workers, nextWorker);
    changed |= transformChildren(stmt->body, function, types, globals, buffer,
                                 workers, nextWorker);
    for (MirStmtPtr& child : stmt->statements) {
        changed |= transformChildren(child, function, types, globals, buffer,
                                     workers, nextWorker);
    }
    return changed;
}

}  // namespace

class ParallelOrderedMapPass final : public MirPass {
public:
    std::string name() const override { return "parallel-ordered-map"; }

    bool run(MirModule& module) override {
        const std::set<std::string> unsafeFunctions =
            sharedBufferUnsafeFunctions(module);
        std::set<std::string> globals;
        std::unordered_map<std::string, Type> globalTypes;
        for (const MirDecl& global : module.globals) {
            globals.insert(global.name);
            globalTypes[global.name] = global.type;
        }
        std::string buffer = "__macrohard_ordered_map_buffer";
        while (globals.find(buffer) != globals.end()) buffer += '_';

        std::vector<MirFunction> workers;
        std::size_t nextWorker = 0;
        bool changed = false;
        const std::size_t sourceFunctions = module.functions.size();
        for (std::size_t index = 0; index < sourceFunctions; ++index) {
            MirFunction& function = module.functions[index];
            if (unsafeFunctions.find(function.name) !=
                unsafeFunctions.end()) {
                continue;
            }
            std::unordered_map<std::string, Type> types = globalTypes;
            for (const ParameterInfo& parameter : function.params) {
                types[parameter.name] = parameter.type;
            }
            if (function.body) collectFunctionTypes(*function.body, types);
            changed |= transformChildren(function.body, function, types, globals,
                                         buffer, workers, nextWorker);
        }
        if (!changed) return false;

        MirDecl storage;
        storage.name = buffer;
        storage.type = Type::intType();
        storage.type.dims = {kOrderedBatchEntries};
        storage.metadata["internal"] = "ordered_parallel_map_buffer";
        module.globals.push_back(std::move(storage));
        for (MirFunction& worker : workers) {
            module.functions.push_back(std::move(worker));
        }
        module.metadata["ordered_parallel_map_entries"] =
            std::to_string(kOrderedBatchEntries);
        return true;
    }
};

MC_DEFINE_MIR_PASS_FACTORY(ParallelOrderedMapPass)

}  // namespace mc::mir_detail
