#include "mir_pass_support.h"
#include "parallel_config.h"

namespace mc::mir_detail {

MirExprPtr makeParallelWideMulMod(SourceLocation loc, MirExprPtr lhs,
                                  MirExprPtr rhs, std::int64_t modulus) {
    auto result = std::make_unique<MirExpr>();
    result->kind = MirExprKind::WideMulMod;
    result->loc = loc;
    result->type = Type::intType();
    result->operands.push_back(std::move(lhs));
    result->operands.push_back(std::move(rhs));
    result->operands.push_back(makeIntConst(loc, modulus));
    result->metadata["partition_recurrence"] =
        "nonnegative_modular_product";
    return result;
}

std::string freshParallelLocal(std::set<std::string>& names,
                               const std::string& prefix) {
    std::string result = prefix;
    while (names.find(result) != names.end()) result += '_';
    names.insert(result);
    return result;
}

std::size_t widenSignedModularWorkerReduction(
    MirStmtPtr& stmt, const std::string& reduction,
    const std::string& wideReduction, std::int64_t modulus) {
    if (!stmt) return 0;
    if (stmt->kind == MirStmtKind::Block &&
        stmt->metadata["modular_add_strength_reduced"] ==
            "signed_single_correction" &&
        stmt->metadata["modular_reduction"] == reduction &&
        parseInt(stmt->metadata["modular_modulus"]) == modulus) {
        const std::string contribution =
            stmt->metadata["modular_contribution"];
        MirStmtPtr declaration;
        for (MirStmtPtr& child : stmt->statements) {
            if (child && child->kind == MirStmtKind::Local &&
                child->local.name == contribution && child->local.init &&
                child->local.init->expr) {
                declaration = std::move(child);
                break;
            }
        }
        if (!declaration) return 0;
        const SourceLocation loc = stmt->loc;
        stmt->statements.clear();
        stmt->statements.push_back(std::move(declaration));
        stmt->statements.push_back(makeScalarStore(
            loc, wideReduction, Type::int64Type(),
            makeBinaryExpr(
                loc, "+",
                makeScalarLoad(loc, wideReduction, Type::int64Type()),
                makeCastExpr(
                    loc, "sext", Type::int64Type(),
                    makeScalarLoad(loc, contribution, Type::intType())))));
        stmt->metadata["parallel_signed_modular_accumulator"] = "i64";
        return 1;
    }
    std::size_t changed = 0;
    changed += widenSignedModularWorkerReduction(
        stmt->thenStmt, reduction, wideReduction, modulus);
    changed += widenSignedModularWorkerReduction(
        stmt->elseStmt, reduction, wideReduction, modulus);
    changed += widenSignedModularWorkerReduction(
        stmt->body, reduction, wideReduction, modulus);
    for (MirStmtPtr& child : stmt->statements) {
        changed += widenSignedModularWorkerReduction(
            child, reduction, wideReduction, modulus);
    }
    return changed;
}

bool appendPartitionRecurrenceInitializer(
    MirStmt& body, const MirStmt& loop, const std::string& induction,
    std::set<std::string>& usedNames) {
    if (loop.metadata.find("partition_recurrence") == loop.metadata.end()) {
        return true;
    }
    if (loop.metadata.at("partition_recurrence") !=
        "nonnegative_modular_product") {
        return false;
    }
    const std::string state = loop.metadata.at("partition_recurrence_state");
    const std::string key = loop.metadata.at("partition_recurrence_key");
    const std::int64_t modulus =
        parseInt(loop.metadata.at("partition_recurrence_modulus"));
    if (state.empty() || key.empty() || modulus <= 0 ||
        modulus > std::numeric_limits<std::int32_t>::max()) {
        return false;
    }
    const SourceLocation loc = loop.loc;
    const std::string base =
        freshParallelLocal(usedNames, "__macrohard_partition_base");
    const std::string exponent =
        freshParallelLocal(usedNames, "__macrohard_partition_exponent");
    body.statements.push_back(makeInitializedScalarLocal(
        loc, state, Type::intType(), makeIntConst(loc, 1)));
    body.statements.push_back(makeInitializedScalarLocal(
        loc, base, Type::intType(),
        makeParallelWideMulMod(
            loc, makeIntConst(loc, 1),
            makeScalarLoad(loc, key, Type::intType()), modulus)));
    body.statements.push_back(makeInitializedScalarLocal(
        loc, exponent, Type::intType(),
        makeScalarLoad(loc, induction, Type::intType())));

    auto powBody = std::make_unique<MirStmt>();
    powBody->kind = MirStmtKind::Block;
    powBody->loc = loc;
    auto odd = std::make_unique<MirStmt>();
    odd->kind = MirStmtKind::If;
    odd->loc = loc;
    odd->condition = makeBinaryExpr(
        loc, "!=",
        makeBinaryExpr(
            loc, "&", makeScalarLoad(loc, exponent, Type::intType()),
            makeIntConst(loc, 1)),
        makeIntConst(loc, 0));
    odd->thenStmt = makeScalarStore(
        loc, state, Type::intType(),
        makeParallelWideMulMod(
            loc, makeScalarLoad(loc, state, Type::intType()),
            makeScalarLoad(loc, base, Type::intType()), modulus));
    powBody->statements.push_back(std::move(odd));
    powBody->statements.push_back(makeScalarStore(
        loc, base, Type::intType(),
        makeParallelWideMulMod(
            loc, makeScalarLoad(loc, base, Type::intType()),
            makeScalarLoad(loc, base, Type::intType()), modulus)));
    powBody->statements.push_back(makeScalarStore(
        loc, exponent, Type::intType(),
        makeBinaryExpr(
            loc, ">>", makeScalarLoad(loc, exponent, Type::intType()),
            makeIntConst(loc, 1))));

    auto powLoop = std::make_unique<MirStmt>();
    powLoop->kind = MirStmtKind::While;
    powLoop->loc = loc;
    powLoop->condition = makeBinaryExpr(
        loc, ">", makeScalarLoad(loc, exponent, Type::intType()),
        makeIntConst(loc, 0));
    powLoop->body = std::move(powBody);
    powLoop->metadata["partition_recurrence_initializer"] =
        "binary_modular_power";
    body.statements.push_back(std::move(powLoop));
    return true;
}

bool outlineParallelLoop(MirStmtPtr& loop, MirFunction& function,
                         const std::unordered_map<std::string, Type>& types,
                         const std::set<std::string>& globals,
                         const std::set<std::string>& liveAfter,
                         std::vector<MirFunction>& workers, std::size_t& nextWorker) {
    if (!loop || loop->kind != MirStmtKind::While ||
        loop->metadata["parallel_candidate"] != "true" || !loop->condition ||
        loop->condition->kind != MirExprKind::Binary ||
        (loop->condition->op != "<" && loop->condition->op != "<=") ||
        loop->condition->operands.size() != 2 || !loop->body) {
        return false;
    }
    const std::string induction = loop->metadata["induction"];
    if (induction.empty() || !isLoadOf(loop->condition->operands[0].get(), induction)) {
        return false;
    }
    const bool cyclicSchedule = loop->metadata["parallel_schedule"] == "cyclic";
    int threadCount = kParallelThreadCount;
    auto threadCountMetadata = loop->metadata.find("parallel_threads");
    if (threadCountMetadata != loop->metadata.end()) {
        threadCount = static_cast<int>(parseInt(threadCountMetadata->second));
    }
    if (threadCount <= 0 || threadCount > kParallelThreadCount ||
        (threadCount & (threadCount - 1)) != 0) {
        return false;
    }
    std::string strideName;
    const bool strided = loop->metadata["step"] != "1";
    if (strided) {
        MirStmt* update = lastStmtInBody(loop->body.get());
        std::string matchedStep;
        if (loop->condition->op != "<" || !update || update->kind != MirStmtKind::Store ||
            !isScalarAddressOf(update->address.get(), induction) ||
            !matchStepExpr(update->expr.get(), induction, matchedStep) ||
            matchedStep != loop->metadata["step"] ||
            !scalarLoadName(update->expr->operands[0].get()) ||
            !scalarLoadName(update->expr->operands[1].get())) {
            return false;
        }
        const std::string* lhs = scalarLoadName(update->expr->operands[0].get());
        const std::string* rhs = scalarLoadName(update->expr->operands[1].get());
        strideName = lhs && *lhs != induction ? *lhs : (rhs && *rhs != induction ? *rhs : "");
        if (strideName.empty() || liveAfter.find(induction) != liveAfter.end()) return false;
    }
    const std::int64_t minTrip = parallelTripThreshold(*loop);
    if (isScalarConst(*loop->condition->operands[1])) {
        std::int64_t lower = parseInt(loop->metadata["lower"]);
        std::int64_t upper = intValue(*loop->condition->operands[1]);
        if (upper <= lower || upper - lower < minTrip) return false;
    }
    std::set<std::string> privateNames = splitParallelNames(loop->metadata["parallel_private"]);
    for (const std::string& name : privateNames) {
        if (liveAfter.find(name) != liveAfter.end()) {
            loop->metadata["parallel_outline_reject"] =
                "private_live_out:" + name;
            return false;
        }
    }
    std::set<std::string> reductions = splitParallelNames(loop->metadata["parallel_reductions"]);
    if (reductions.size() > 1) return false;
    const bool signedModularReduction =
        loop->metadata["parallel_reduction_op"] == "signed-mod+";
    const bool modularReduction = signedModularReduction ||
                                  loop->metadata["parallel_reduction_op"] == "mod+";
    if (strided && modularReduction && !signedModularReduction &&
        loop->metadata["parallel_modular_contribution_nonnegative"] != "true" &&
        loop->metadata["parallel_modular_runtime_version"] != "true") {
        return false;
    }
    const bool inclusiveBound = loop->condition->op == "<=";
    if (inclusiveBound && !modularReduction) return false;
    std::int64_t reductionModulus = 0;
    if (modularReduction) {
        auto modulus = loop->metadata.find("parallel_reduction_modulus");
        if (modulus == loop->metadata.end()) return false;
        reductionModulus = parseInt(modulus->second);
        if (reductionModulus <= 0 ||
            reductionModulus > std::numeric_limits<std::int32_t>::max() / 2) {
            return false;
        }
    }

    MirStmtPtr originalLoop = modularReduction ? cloneMirStmt(*loop) : nullptr;
    MirExprPtr originalLower = modularReduction
                                   ? cloneMirExpr(*loop->condition->operands[0])
                                   : nullptr;
    MirExprPtr originalUpper = modularReduction
                                   ? cloneMirExpr(*loop->condition->operands[1])
                                   : nullptr;

    std::set<std::string> declared;
    collectDeclaredNames(*loop->body, declared);
    std::set<std::string> usedNames;
    collectParallelNamesStmt(*loop->body, usedNames);
    collectParallelNamesExpr(loop->condition->operands[1].get(), usedNames);
    std::vector<ParameterInfo> captures;
    for (const std::string& name : usedNames) {
        if (name == induction || globals.find(name) != globals.end() ||
            privateNames.find(name) != privateNames.end() ||
            reductions.find(name) != reductions.end() || declared.find(name) != declared.end()) {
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
    int cyclicStrideCapture = -1;
    std::string cyclicStrideName;
    if (cyclicSchedule) {
        cyclicStrideName = "__macrohard_parallel_cyclic_stride";
        while (types.find(cyclicStrideName) != types.end() ||
               usedNames.find(cyclicStrideName) != usedNames.end()) {
            cyclicStrideName += '_';
        }
        cyclicStrideCapture = static_cast<int>(captures.size());
        captures.push_back({cyclicStrideName, Type::intType()});
    }
    int strideCapture = -1;
    if (strided) {
        for (std::size_t index = 0; index < captures.size(); ++index) {
            if (captures[index].name == strideName) {
                strideCapture = static_cast<int>(index);
                break;
            }
        }
        if (strideCapture < 0) return false;
    }
    std::size_t gprCaptures = 2;
    std::size_t fprCaptures = 0;
    for (const ParameterInfo& capture : captures) {
        if (capture.type.isVector()) {
            loop->metadata["parallel_outline_reject"] = "vector_capture:" + capture.name;
            return false;
        }
        if (capture.type.scalar == ScalarKind::Float && capture.type.dims.empty())
            ++fprCaptures;
        else
            ++gprCaptures;
    }
    if (gprCaptures > 8 || fprCaptures > 8) return false;

    std::string workerName = "__macrohard_parallel_worker_" + std::to_string(nextWorker++);
    std::string endName = "__macrohard_parallel_end";
    while (types.find(endName) != types.end() || usedNames.find(endName) != usedNames.end()) {
        endName += '_';
    }
    MirFunction worker;
    worker.loc = loop->loc;
    worker.name = workerName;
    worker.returnType = Type::intType();
    worker.params.push_back({induction, Type::intType()});
    worker.params.push_back({endName, Type::intType()});
    worker.params.insert(worker.params.end(), captures.begin(), captures.end());
    worker.metadata["parallel_worker"] = "true";

    auto body = std::make_unique<MirStmt>();
    body->kind = MirStmtKind::Block;
    body->loc = loop->loc;
    const std::string partitionRecurrenceState =
        loop->metadata["partition_recurrence_state"];
    for (const std::string& name : privateNames) {
        if (!partitionRecurrenceState.empty() &&
            name == partitionRecurrenceState) {
            continue;
        }
        if (declared.find(name) != declared.end()) continue;
        auto found = types.find(name);
        if (found == types.end() || found->second.isArray()) return false;
        body->statements.push_back(makeUninitializedLocal(loop->loc, name, found->second));
    }
    std::string reductionName;
    std::string wideReductionName;
    if (!reductions.empty()) {
        reductionName = *reductions.begin();
        auto found = types.find(reductionName);
        if (found == types.end() || found->second.scalar != ScalarKind::Int ||
            !found->second.dims.empty()) {
            return false;
        }
        std::int64_t identity =
            loop->metadata["parallel_reduction_op"] == "&" ? -1 : 0;
        Type localType = found->second;
        std::string localName = reductionName;
        if (signedModularReduction) {
            wideReductionName = freshParallelLocal(
                usedNames, "__macrohard_signed_modular_sum");
            localType = Type::int64Type();
            localName = wideReductionName;
        }
        auto local =
            makeUninitializedLocal(loop->loc, localName, localType);
        local->local.init = std::make_unique<MirInit>();
        local->local.init->kind = MirInitKind::Expr;
        local->local.init->loc = loop->loc;
        local->local.init->expr =
            signedModularReduction ? makeInt64Const(loop->loc, identity)
                                   : makeIntConst(loop->loc, identity);
        body->statements.push_back(std::move(local));
    }
    if (!appendPartitionRecurrenceInitializer(
            *body, *loop, induction, usedNames)) {
        return false;
    }
    MirStmtPtr workerLoop = cloneMirStmt(*loop);
    workerLoop->condition->operands[1] = makeScalarLoad(loop->loc, endName, Type::intType());
    workerLoop->condition->op = "<";
    workerLoop->metadata["bound_op"] = "<";
    workerLoop->metadata["parallel_worker_loop"] = "true";
    if (cyclicSchedule) {
        MirStmt* update = lastStmtInBody(workerLoop->body.get());
        std::string matchedStep;
        if (!update || update->kind != MirStmtKind::Store ||
            !isScalarAddressOf(update->address.get(), induction) ||
            !matchStepExpr(update->expr.get(), induction, matchedStep) ||
            matchedStep != "1") {
            return false;
        }
        update->expr = makeBinaryExpr(
            update->loc, "+", makeScalarLoad(update->loc, induction, Type::intType()),
            makeScalarLoad(update->loc, cyclicStrideName, Type::intType()));
        workerLoop->metadata["step"] = cyclicStrideName;
        workerLoop->metadata["parallel_schedule"] = "cyclic";
    }
    if (modularReduction && !signedModularReduction) {
        usedNames.insert(endName);
        usedNames.insert(induction);
        usedNames.insert(reductionName);
        for (const ParameterInfo& capture : captures) usedNames.insert(capture.name);
        std::size_t nextTemporary = 0;
        guardModularReductionStores(workerLoop->body, reductionName, reductionModulus,
                                    usedNames, nextTemporary,
                                    loop->metadata["parallel_modular_conditional_subtract"] ==
                                        "true");
    } else if (signedModularReduction &&
               widenSignedModularWorkerReduction(
                   workerLoop->body, reductionName, wideReductionName,
                   reductionModulus) == 0) {
        return false;
    }
    const bool nonnegativeWorkerSpecialization =
        signedModularReduction && strided &&
        simplifyNonnegativeInductionSelects(workerLoop->body, induction);
    if (nonnegativeWorkerSpecialization) {
        workerLoop->metadata["parallel_positive_step_guarded"] = "true";
    }
    body->statements.push_back(std::move(workerLoop));
    auto returned = std::make_unique<MirStmt>();
    returned->kind = MirStmtKind::Return;
    returned->loc = loop->loc;
    if (signedModularReduction) {
        returned->expr = makeCastExpr(
            loop->loc, "trunc", Type::intType(),
            makeBinaryExpr(
                loop->loc, "%",
                makeScalarLoad(loop->loc, wideReductionName,
                               Type::int64Type()),
                makeInt64Const(loop->loc, reductionModulus)));
    } else {
        returned->expr =
            reductionName.empty()
                ? makeIntConst(loop->loc, 0)
                : makeScalarLoad(loop->loc, reductionName, Type::intType());
    }
    body->statements.push_back(std::move(returned));
    worker.body = std::move(body);

    auto parallel = std::make_unique<MirStmt>();
    parallel->kind = MirStmtKind::ParallelFor;
    parallel->loc = loop->loc;
    parallel->expr = cloneMirExpr(*loop->condition->operands[0]);
    parallel->secondaryExpr = inclusiveBound
                                  ? makeBinaryExpr(loop->loc, "+",
                                                   cloneMirExpr(*loop->condition->operands[1]),
                                                   makeIntConst(loop->loc, 1))
                                  : cloneMirExpr(*loop->condition->operands[1]);
    parallel->captures = captures;
    for (std::size_t index = 0; index < captures.size(); ++index) {
        parallel->operands.push_back(
            static_cast<int>(index) == cyclicStrideCapture
                ? makeIntConst(loop->loc, threadCount)
                : makeCapturedValue(loop->loc, captures[index]));
    }
    if (!reductionName.empty()) {
        parallel->condition = makeScalarLoad(loop->loc, reductionName, Type::intType());
        parallel->address = std::make_unique<MirAddress>();
        parallel->address->loc = loop->loc;
        parallel->address->name = reductionName;
        parallel->address->type = Type::intType();
    }
    parallel->metadata = loop->metadata;
    parallel->metadata["worker"] = workerName;
    parallel->metadata["parallel_end_param"] = endName;
    parallel->metadata["parallel_min_trip"] = std::to_string(minTrip);
    parallel->metadata["parallel_outlined"] = "true";
    if (strideCapture >= 0) {
        parallel->metadata["parallel_stride_capture"] = std::to_string(strideCapture);
    }
    if (cyclicStrideCapture >= 0) {
        parallel->metadata["parallel_cyclic_stride_capture"] =
            std::to_string(cyclicStrideCapture);
    }
    workers.push_back(std::move(worker));
    if (!modularReduction) {
        loop = std::move(parallel);
    } else {
        auto freshSnapshotName = [&](const std::string& stem) {
            std::string name = stem;
            while (usedNames.find(name) != usedNames.end() || types.find(name) != types.end()) {
                name += '_';
            }
            usedNames.insert(name);
            return name;
        };
        const std::string savedReduction =
            freshSnapshotName("__macrohard_modular_initial_reduction");
        const std::string savedInduction =
            freshSnapshotName("__macrohard_modular_initial_induction");
        MirExprPtr initialReduction =
            makeScalarLoad(loop->loc, savedReduction, Type::intType());
        MirExprPtr initialInduction =
            makeScalarLoad(loop->loc, savedInduction, Type::intType());
        parallel->expr = cloneMirExpr(*initialInduction);
        parallel->condition = cloneMirExpr(*initialReduction);
        auto makeFallback = [&]() {
            auto fallback = std::make_unique<MirStmt>();
            fallback->kind = MirStmtKind::Block;
            fallback->loc = loop->loc;
            fallback->statements.push_back(makeScalarStore(
                loop->loc, reductionName, Type::intType(), cloneMirExpr(*initialReduction)));
            fallback->statements.push_back(makeScalarStore(
                loop->loc, induction, Type::intType(), cloneMirExpr(*initialInduction)));
            MirStmtPtr sequential = cloneMirStmt(*originalLoop);
            sequential->metadata["parallel_candidate"] = "false";
            sequential->metadata["parallel_reason"] = "versioned_fallback";
            fallback->statements.push_back(std::move(sequential));
            return fallback;
        };

        auto parallelPath = std::make_unique<MirStmt>();
        parallelPath->kind = MirStmtKind::Block;
        parallelPath->loc = loop->loc;
        parallelPath->statements.push_back(std::move(parallel));
        auto failed = std::make_unique<MirStmt>();
        failed->kind = MirStmtKind::If;
        failed->loc = loop->loc;
        failed->condition = makeBinaryExpr(
            loop->loc, "<", makeScalarLoad(loop->loc, reductionName, Type::intType()),
            makeIntConst(loop->loc, 0));
        failed->thenStmt = makeFallback();
        failed->metadata["parallel_fallback"] = "modular_worker_range";
        parallelPath->statements.push_back(std::move(failed));

        MirExprPtr safeInitial = signedModularReduction
                                     ? makeBinaryExpr(
                                           loop->loc, "&&",
                                           makeBinaryExpr(
                                               loop->loc, ">",
                                               cloneMirExpr(*initialReduction),
                                               makeIntConst(loop->loc,
                                                            -reductionModulus)),
                                           makeBinaryExpr(
                                               loop->loc, "<",
                                               cloneMirExpr(*initialReduction),
                                               makeIntConst(loop->loc,
                                                            reductionModulus)))
                                     : makeBinaryExpr(
                                           loop->loc, "&&",
                                           makeBinaryExpr(
                                               loop->loc, ">=",
                                               cloneMirExpr(*initialReduction),
                                               makeIntConst(loop->loc, 0)),
                                           makeBinaryExpr(
                                               loop->loc, "<",
                                               cloneMirExpr(*initialReduction),
                                               makeIntConst(loop->loc,
                                                            reductionModulus)));
        if (inclusiveBound) {
            safeInitial = makeBinaryExpr(
                loop->loc, "&&", std::move(safeInitial),
                makeBinaryExpr(loop->loc, "<", cloneMirExpr(*originalUpper),
                               makeIntConst(loop->loc,
                                            std::numeric_limits<std::int32_t>::max())));
        }
        if (nonnegativeWorkerSpecialization) {
            safeInitial = makeBinaryExpr(
                loop->loc, "&&", std::move(safeInitial),
                makeBinaryExpr(
                    loop->loc, "&&",
                    makeBinaryExpr(loop->loc, ">=",
                                   cloneMirExpr(*initialInduction),
                                   makeIntConst(loop->loc, 0)),
                    makeBinaryExpr(
                        loop->loc, ">",
                        makeScalarLoad(loop->loc, strideName,
                                       Type::intType()),
                        makeIntConst(loop->loc, 0))));
        }
        auto version = std::make_unique<MirStmt>();
        version->kind = MirStmtKind::If;
        version->loc = loop->loc;
        version->condition = std::move(safeInitial);
        version->thenStmt = std::move(parallelPath);
        version->elseStmt = makeFallback();
        version->metadata["parallel_version"] =
            signedModularReduction ? "bounded_signed_modular_reduction"
                                   : "nonnegative_modular_reduction";
        auto versioned = std::make_unique<MirStmt>();
        versioned->kind = MirStmtKind::Block;
        versioned->loc = loop->loc;
        versioned->statements.push_back(makeInitializedScalarLocal(
            loop->loc, savedReduction, Type::intType(),
            makeScalarLoad(loop->loc, reductionName, Type::intType())));
        versioned->statements.push_back(makeInitializedScalarLocal(
            loop->loc, savedInduction, Type::intType(), std::move(originalLower)));
        versioned->statements.push_back(std::move(version));
        loop = std::move(versioned);
    }
    function.metadata["contains_parallel"] = "true";
    return true;
}

bool outlineParallelChildren(MirStmtPtr& stmt, MirFunction& function,
                             const std::unordered_map<std::string, Type>& types,
                             const std::set<std::string>& globals,
                             const std::set<std::string>& inheritedLiveAfter,
                             std::vector<MirFunction>& workers, std::size_t& nextWorker) {
    if (!stmt) return false;
    bool changed = false;
    if (stmt->kind == MirStmtKind::Block) {
        for (std::size_t index = 0; index < stmt->statements.size(); ++index) {
            std::set<std::string> assigned;
            std::set<std::string> liveAfter = inheritedLiveAfter;
            for (std::size_t suffix = index + 1; suffix < stmt->statements.size(); ++suffix) {
                analyzePrivateAssignments(*stmt->statements[suffix], assigned, liveAfter);
            }
            bool outlined = outlineParallelLoop(stmt->statements[index], function, types, globals,
                                                liveAfter, workers, nextWorker);
            changed |= outlined;
            if (!outlined) {
                changed |= outlineParallelChildren(stmt->statements[index], function, types, globals,
                                                   liveAfter, workers, nextWorker);
            }
        }
        return changed;
    }
    if (stmt->thenStmt) {
        changed |= outlineParallelChildren(stmt->thenStmt, function, types, globals,
                                           inheritedLiveAfter, workers, nextWorker);
    }
    if (stmt->elseStmt) {
        changed |= outlineParallelChildren(stmt->elseStmt, function, types, globals,
                                           inheritedLiveAfter, workers, nextWorker);
    }
    if (stmt->body) {
        changed |= outlineParallelChildren(stmt->body, function, types, globals,
                                           inheritedLiveAfter, workers, nextWorker);
    }
    return changed;
}

}  // namespace mc::mir_detail
