#include "mir_pass_support.h"

#include "parallel_config.h"

namespace mc::mir_detail {
namespace {

struct FusionRoles {
    MirStmt* innerLocal = nullptr;
    MirStmt* parallel = nullptr;
    MirStmt* latch = nullptr;
    bool invalid = false;
};

void collectLocalScalarNames(const MirStmt& stmt,
                             std::set<std::string>& names) {
    if (stmt.kind == MirStmtKind::Local && stmt.local.type.isScalar()) {
        names.insert(stmt.local.name);
    }
    if (stmt.thenStmt) collectLocalScalarNames(*stmt.thenStmt, names);
    if (stmt.elseStmt) collectLocalScalarNames(*stmt.elseStmt, names);
    if (stmt.body) collectLocalScalarNames(*stmt.body, names);
    for (const MirStmtPtr& child : stmt.statements) {
        collectLocalScalarNames(*child, names);
    }
}

void collectFusionRoles(MirStmt& stmt, const std::string& outer,
                        FusionRoles& roles) {
    if (roles.invalid || stmt.kind == MirStmtKind::Nop) return;
    if (stmt.kind == MirStmtKind::Block) {
        for (MirStmtPtr& child : stmt.statements) {
            collectFusionRoles(*child, outer, roles);
        }
        return;
    }
    if (stmt.kind == MirStmtKind::Local && stmt.local.type.isScalar() &&
        stmt.local.init && stmt.local.init->kind == MirInitKind::Expr &&
        stmt.local.init->expr) {
        if (roles.innerLocal) {
            roles.invalid = true;
        } else {
            roles.innerLocal = &stmt;
        }
        return;
    }
    if (stmt.kind == MirStmtKind::ParallelFor) {
        if (roles.parallel) {
            roles.invalid = true;
        } else {
            roles.parallel = &stmt;
        }
        return;
    }
    if (stmt.kind == MirStmtKind::Store &&
        isScalarAddressOf(stmt.address.get(), outer) &&
        matchCommutativeLoadConstBinary(stmt.expr.get(), "+", outer, 1)) {
        if (roles.latch) {
            roles.invalid = true;
        } else {
            roles.latch = &stmt;
        }
        return;
    }
    roles.invalid = true;
}

MirExprPtr makeSelect(SourceLocation loc, MirExprPtr condition,
                      MirExprPtr trueValue, MirExprPtr falseValue) {
    auto select = std::make_unique<MirExpr>();
    select->kind = MirExprKind::Select;
    select->loc = loc;
    select->type = Type::intType();
    select->operands.push_back(std::move(condition));
    select->operands.push_back(std::move(trueValue));
    select->operands.push_back(std::move(falseValue));
    return select;
}

MirExprPtr makeCall(SourceLocation loc, const std::string& callee,
                    std::vector<MirExprPtr> arguments) {
    auto call = std::make_unique<MirExpr>();
    call->kind = MirExprKind::Call;
    call->loc = loc;
    call->type = Type::intType();
    call->callee = callee;
    call->operands = std::move(arguments);
    return call;
}

MirStmtPtr makeEval(SourceLocation loc, MirExprPtr expression) {
    auto eval = std::make_unique<MirStmt>();
    eval->kind = MirStmtKind::Eval;
    eval->loc = loc;
    eval->expr = std::move(expression);
    return eval;
}

MirStmtPtr makeReturnZero(SourceLocation loc) {
    auto returned = std::make_unique<MirStmt>();
    returned->kind = MirStmtKind::Return;
    returned->loc = loc;
    returned->expr = makeIntConst(loc, 0);
    return returned;
}

std::string freshName(std::set<std::string>& names,
                      const std::string& stem) {
    std::string result = stem;
    while (names.find(result) != names.end()) result += '_';
    names.insert(result);
    return result;
}

bool expressionReadsAny(const MirExpr& expression,
                        const std::set<std::string>& names) {
    std::set<std::string> reads;
    collectExprReads(expression, reads);
    for (const std::string& name : names) {
        if (reads.find(name) != reads.end()) return true;
    }
    return false;
}

int parallelThreadCount(const MirStmt& parallel, int fallback) {
    auto found = parallel.metadata.find("parallel_threads");
    const int count = found == parallel.metadata.end()
                          ? fallback
                          : static_cast<int>(parseInt(found->second));
    if (count <= 0 || count > kParallelThreadCount ||
        (count & (count - 1)) != 0) {
        return 0;
    }
    return count;
}

MirExprPtr makeChunkBoundary(SourceLocation loc, const std::string& lower,
                             const std::string& upper,
                             const std::string& thread, int threadCount,
                             bool next) {
    MirExprPtr trip = makeBinaryExpr(
        loc, "-", makeScalarLoad(loc, upper, Type::intType()),
        makeScalarLoad(loc, lower, Type::intType()));
    MirExprPtr quotient =
        makeBinaryExpr(loc, "/", cloneMirExpr(*trip),
                       makeIntConst(loc, threadCount));
    MirExprPtr remainder =
        makeBinaryExpr(loc, "%", std::move(trip),
                       makeIntConst(loc, threadCount));
    MirExprPtr index = makeScalarLoad(loc, thread, Type::intType());
    if (next) {
        index = makeBinaryExpr(loc, "+", std::move(index), makeIntConst(loc, 1));
    }
    MirExprPtr limited = makeSelect(
        loc, makeBinaryExpr(loc, "<", cloneMirExpr(*index), cloneMirExpr(*remainder)),
        cloneMirExpr(*index), std::move(remainder));
    return makeBinaryExpr(
        loc, "+",
        makeBinaryExpr(
            loc, "+", makeScalarLoad(loc, lower, Type::intType()),
            makeBinaryExpr(loc, "*", std::move(index), std::move(quotient))),
        std::move(limited));
}

std::vector<MirExprPtr> makeInnerCallArguments(
    SourceLocation loc, const std::string& originalWorker,
    const std::string& innerLower, const std::string& innerUpper,
    const std::string& outer, const std::string& thread,
    const std::vector<ParameterInfo>& forwarded,
    std::size_t dynamicOuterCapture, int threadCount, bool parallel) {
    std::vector<MirExprPtr> arguments;
    if (parallel) {
        arguments.push_back(
            makeChunkBoundary(loc, innerLower, innerUpper, thread, threadCount,
                              false));
        arguments.push_back(
            makeChunkBoundary(loc, innerLower, innerUpper, thread, threadCount,
                              true));
    } else {
        arguments.push_back(
            makeScalarLoad(loc, innerLower, Type::intType()));
        arguments.push_back(
            makeScalarLoad(loc, innerUpper, Type::intType()));
    }
    for (std::size_t index = 0; index < forwarded.size(); ++index) {
        if (index == dynamicOuterCapture) {
            arguments.push_back(makeScalarLoad(loc, outer, Type::intType()));
        } else {
            arguments.push_back(makeCapturedValue(loc, forwarded[index]));
        }
    }
    (void)originalWorker;
    return arguments;
}

MirStmtPtr makePersistentLoop(
    SourceLocation loc, const std::string& originalWorker,
    const std::string& outer, const std::string& outerLower,
    const std::string& outerUpper, const std::string& innerLower,
    const std::string& innerUpper, const std::string& thread,
    const std::vector<ParameterInfo>& forwarded,
    std::size_t dynamicOuterCapture, int threadCount, bool parallel,
    bool barrier, bool cooperativeBarrier) {
    auto block = std::make_unique<MirStmt>();
    block->kind = MirStmtKind::Block;
    block->loc = loc;
    block->statements.push_back(makeInitializedScalarLocal(
        loc, outer, Type::intType(),
        makeScalarLoad(loc, outerLower, Type::intType())));

    auto loop = std::make_unique<MirStmt>();
    loop->kind = MirStmtKind::While;
    loop->loc = loc;
    loop->condition = makeBinaryExpr(
        loc, "<", makeScalarLoad(loc, outer, Type::intType()),
        makeScalarLoad(loc, outerUpper, Type::intType()));
    loop->metadata["canonical"] = "true";
    loop->metadata["induction"] = outer;
    loop->metadata["lower"] = outerLower;
    loop->metadata["upper"] = outerUpper;
    loop->metadata["step"] = "1";
    loop->metadata["bound_op"] = "<";
    loop->metadata["persistent_parallel_outer"] =
        parallel ? (barrier ? "barrier" : "partition_independent")
                 : "sequential_fallback";
    loop->body = std::make_unique<MirStmt>();
    loop->body->kind = MirStmtKind::Block;
    loop->body->loc = loc;
    loop->body->statements.push_back(makeEval(
        loc, makeCall(loc, originalWorker,
                      makeInnerCallArguments(
                          loc, originalWorker, innerLower, innerUpper, outer,
                          thread, forwarded, dynamicOuterCapture, threadCount,
                          parallel))));
    if (parallel && barrier) {
        const std::string barrierName =
            cooperativeBarrier ? "__macrohard_parallel_cooperative_barrier"
                               : "__macrohard_parallel_barrier";
        loop->body->statements.push_back(
            makeEval(loc, makeCall(loc, barrierName, {})));
    }
    loop->body->statements.push_back(makeScalarStore(
        loc, outer, Type::intType(),
        makeBinaryExpr(loc, "+", makeScalarLoad(loc, outer, Type::intType()),
                       makeIntConst(loc, 1))));
    block->statements.push_back(std::move(loop));
    return block;
}

MirFunction makePersistentWorker(
    SourceLocation loc, const std::string& name,
    const std::string& originalWorker,
    const std::vector<ParameterInfo>& captures,
    const std::vector<ParameterInfo>& forwarded,
    std::size_t dynamicOuterCapture, int threadCount, bool barrier,
    bool cooperativeBarrier, std::set<std::string>& names) {
    MirFunction worker;
    worker.loc = loc;
    worker.name = name;
    worker.returnType = Type::intType();
    const std::string begin = freshName(names, "__macrohard_persistent_begin");
    const std::string end = freshName(names, "__macrohard_persistent_end");
    worker.params.push_back({begin, Type::intType()});
    worker.params.push_back({end, Type::intType()});
    worker.params.insert(worker.params.end(), captures.begin(), captures.end());
    worker.metadata["parallel_worker"] = "true";
    worker.metadata["persistent_parallel_worker"] =
        barrier ? "ordered-outer-barrier-v1"
                : "partition-independent-v1";
    if (cooperativeBarrier) {
        worker.metadata["parallel_barrier_wait"] = "cooperative";
    }
    worker.metadata["persistent_outer_lower"] = "proven-zero";

    const std::string outer =
        freshName(names, "__macrohard_persistent_outer");
    const std::string thread =
        freshName(names, "__macrohard_persistent_thread");
    const std::string& outerLower = captures[0].name;
    const std::string& outerUpper = captures[1].name;
    const std::string& innerLower = captures[2].name;
    const std::string& innerUpper = captures[3].name;

    worker.body = std::make_unique<MirStmt>();
    worker.body->kind = MirStmtKind::Block;
    worker.body->loc = loc;
    worker.body->statements.push_back(makeInitializedScalarLocal(
        loc, thread, Type::intType(),
        makeScalarLoad(loc, begin, Type::intType())));

    auto mode = std::make_unique<MirStmt>();
    mode->kind = MirStmtKind::If;
    mode->loc = loc;
    mode->condition = makeBinaryExpr(
        loc, "==",
        makeBinaryExpr(loc, "-", makeScalarLoad(loc, end, Type::intType()),
                       makeScalarLoad(loc, begin, Type::intType())),
        makeIntConst(loc, 1));
    mode->thenStmt = makePersistentLoop(
        loc, originalWorker, outer, outerLower, outerUpper, innerLower,
        innerUpper, thread, forwarded, dynamicOuterCapture, threadCount, true,
        barrier, cooperativeBarrier);
    mode->elseStmt = makePersistentLoop(
        loc, originalWorker, outer, outerLower, outerUpper, innerLower,
        innerUpper, thread, forwarded, dynamicOuterCapture, threadCount, false,
        false, false);
    worker.body->statements.push_back(std::move(mode));
    worker.body->statements.push_back(makeReturnZero(loc));
    return worker;
}

struct FrontierPhase {
    MirStmt* parallel = nullptr;
    MirFunction* worker = nullptr;
    std::string dynamicCapture;
    bool dynamicIsNextFrontier = false;
    std::vector<std::size_t> invariantCaptureIndices;
};

struct FrontierFusionRoles {
    MirStmt* rowLocal = nullptr;
    MirStmt* rowStore = nullptr;
    MirStmt* columnStore = nullptr;
    MirStmt* latch = nullptr;
    FrontierPhase lower;
    FrontierPhase upper;
};

bool matchNextFrontier(const MirExpr* expression,
                       const std::string& frontier) {
    return matchCommutativeLoadConstBinary(expression, "+", frontier, 1);
}

bool collectFrontierFusionRoles(
    MirStmt& body, const std::string& frontier,
    const std::unordered_map<std::string, MirFunction*>& functions,
    FrontierFusionRoles& roles) {
    if (body.kind != MirStmtKind::Block) return false;
    std::vector<MirStmt*> statements;
    std::function<void(MirStmt&)> flatten = [&](MirStmt& statement) {
        if (statement.kind == MirStmtKind::Nop) return;
        if (statement.kind == MirStmtKind::Block) {
            for (MirStmtPtr& child : statement.statements) flatten(*child);
            return;
        }
        statements.push_back(&statement);
    };
    flatten(body);

    for (MirStmt* statement : statements) {
        if (statement->kind == MirStmtKind::Local && statement->local.init &&
            statement->local.init->kind == MirInitKind::Expr &&
            matchNextFrontier(statement->local.init->expr.get(), frontier)) {
            if (roles.rowLocal) return false;
            roles.rowLocal = statement;
            continue;
        }
        if (statement->kind == MirStmtKind::ParallelFor &&
            statement->metadata["parallel_outlined"] == "true" &&
            statement->metadata["parallel_reduction_op"].empty()) {
            FrontierPhase* phase = nullptr;
            if (statement->metadata["triangular_frontier"] ==
                "independent-rows") {
                phase = &roles.lower;
            } else if (roles.lower.parallel && !roles.upper.parallel) {
                phase = &roles.upper;
            }
            if (!phase || phase->parallel) return false;
            auto workerName = statement->metadata.find("worker");
            if (workerName == statement->metadata.end()) return false;
            auto worker = functions.find(workerName->second);
            if (worker == functions.end()) return false;
            phase->parallel = statement;
            phase->worker = worker->second;
            continue;
        }
        if (statement->kind == MirStmtKind::Store &&
            isScalarAddressOf(statement->address.get(), frontier) &&
            matchNextFrontier(statement->expr.get(), frontier)) {
            if (roles.latch) return false;
            roles.latch = statement;
            continue;
        }
        if (statement->kind == MirStmtKind::Store &&
            matchNextFrontier(statement->expr.get(), frontier)) {
            if (roles.rowStore) return false;
            roles.rowStore = statement;
            continue;
        }
        if (statement->kind == MirStmtKind::Store && roles.rowStore &&
            isLoadOf(statement->expr.get(), roles.rowStore->address->name)) {
            if (roles.columnStore) return false;
            roles.columnStore = statement;
            continue;
        }
        return false;
    }
    if (!roles.rowLocal || !roles.rowStore || !roles.columnStore ||
        !roles.latch || !roles.lower.parallel || !roles.upper.parallel ||
        roles.rowLocal->local.name !=
            roles.lower.parallel->metadata["induction"] ||
        !roles.lower.parallel->expr || !roles.lower.parallel->secondaryExpr ||
        !roles.upper.parallel->expr || !roles.upper.parallel->secondaryExpr ||
        !isLoadOf(roles.lower.parallel->expr.get(),
                  roles.rowLocal->local.name) ||
        !isLoadOf(roles.upper.parallel->expr.get(),
                  roles.columnStore->address->name) ||
        exprSummary(*roles.lower.parallel->secondaryExpr) !=
            exprSummary(*roles.upper.parallel->secondaryExpr)) {
        return false;
    }

    auto classifyCaptures = [&](FrontierPhase& phase,
                                const std::string& dynamic) {
        MirStmt& parallel = *phase.parallel;
        if (parallel.operands.size() != parallel.captures.size()) return false;
        phase.dynamicCapture = dynamic;
        bool foundDynamic = false;
        for (std::size_t index = 0; index < parallel.operands.size(); ++index) {
            if (isLoadOf(parallel.operands[index].get(), dynamic)) {
                if (foundDynamic || !parallel.captures[index].type.isScalar()) {
                    return false;
                }
                foundDynamic = true;
            } else {
                if (exprHasSideEffects(*parallel.operands[index]) ||
                    expressionReadsAny(*parallel.operands[index],
                                       {frontier, roles.rowLocal->local.name,
                                        roles.rowStore->address->name,
                                        roles.columnStore->address->name})) {
                    return false;
                }
                phase.invariantCaptureIndices.push_back(index);
            }
        }
        return foundDynamic;
    };
    roles.lower.dynamicIsNextFrontier = false;
    roles.upper.dynamicIsNextFrontier = true;
    return classifyCaptures(roles.lower, frontier) &&
           classifyCaptures(roles.upper, roles.rowStore->address->name);
}

struct FrontierInvariant {
    ParameterInfo parameter;
    MirExprPtr operand;
};

std::size_t findOrAddFrontierInvariant(
    const ParameterInfo& original, const MirExpr& operand,
    std::vector<FrontierInvariant>& invariants, std::set<std::string>& names) {
    const std::string summary = exprSummary(operand);
    for (std::size_t index = 0; index < invariants.size(); ++index) {
        if (invariants[index].parameter.type.scalar == original.type.scalar &&
            invariants[index].parameter.type.dims == original.type.dims &&
            exprSummary(*invariants[index].operand) == summary) {
            return index;
        }
    }
    FrontierInvariant invariant;
    invariant.parameter = original;
    invariant.parameter.name = freshName(
        names, "__macrohard_frontier_capture_" +
                   std::to_string(invariants.size()));
    invariant.operand = cloneMirExpr(operand);
    invariants.push_back(std::move(invariant));
    return invariants.size() - 1;
}

MirStmtPtr makeFrontierPhaseCall(
    SourceLocation loc, const FrontierPhase& phase,
    const std::string& phaseLower, const std::string& phaseUpper,
    const std::string& thread, const std::string& frontier,
    const std::vector<FrontierInvariant>& invariants,
    const std::vector<std::size_t>& captureMapping, int threadCount) {
    std::vector<MirExprPtr> arguments;
    arguments.push_back(
        makeChunkBoundary(loc, phaseLower, phaseUpper, thread, threadCount,
                          false));
    arguments.push_back(
        makeChunkBoundary(loc, phaseLower, phaseUpper, thread, threadCount,
                          true));
    std::size_t invariantPosition = 0;
    for (std::size_t index = 0; index < phase.parallel->captures.size(); ++index) {
        if (isLoadOf(phase.parallel->operands[index].get(),
                     phase.dynamicCapture)) {
            MirExprPtr dynamic = makeScalarLoad(loc, frontier, Type::intType());
            if (phase.dynamicIsNextFrontier) {
                dynamic = makeBinaryExpr(loc, "+", std::move(dynamic),
                                         makeIntConst(loc, 1));
            }
            arguments.push_back(std::move(dynamic));
        } else {
            arguments.push_back(makeCapturedValue(
                loc, invariants[captureMapping[invariantPosition++]].parameter));
        }
    }
    return makeEval(loc,
                    makeCall(loc, phase.worker->name, std::move(arguments)));
}

MirFunction makeFrontierFusionWorker(
    SourceLocation loc, const std::string& name,
    const FrontierFusionRoles& roles,
    const std::vector<FrontierInvariant>& invariants,
    const std::vector<std::size_t>& lowerMapping,
    const std::vector<std::size_t>& upperMapping, int threadCount,
    std::set<std::string>& names) {
    MirFunction worker;
    worker.loc = loc;
    worker.name = name;
    worker.returnType = Type::intType();
    const std::string begin = freshName(names, "__macrohard_frontier_begin");
    const std::string end = freshName(names, "__macrohard_frontier_end");
    const std::string bound = freshName(names, "__macrohard_frontier_bound");
    worker.params.push_back({begin, Type::intType()});
    worker.params.push_back({end, Type::intType()});
    worker.params.push_back({bound, Type::intType()});
    for (const FrontierInvariant& invariant : invariants) {
        worker.params.push_back(invariant.parameter);
    }
    worker.metadata["parallel_worker"] = "true";
    worker.metadata["persistent_parallel_worker"] =
        "two-phase-frontier-barrier-v1";

    const std::string thread = freshName(names, "__macrohard_frontier_thread");
    const std::string frontier =
        freshName(names, "__macrohard_frontier_index");
    const std::string phaseLower =
        freshName(names, "__macrohard_frontier_phase_lower");
    worker.body = std::make_unique<MirStmt>();
    worker.body->kind = MirStmtKind::Block;
    worker.body->loc = loc;
    worker.body->statements.push_back(makeInitializedScalarLocal(
        loc, thread, Type::intType(), makeScalarLoad(loc, begin, Type::intType())));
    worker.body->statements.push_back(makeInitializedScalarLocal(
        loc, frontier, Type::intType(), makeIntConst(loc, 0)));

    auto loop = std::make_unique<MirStmt>();
    loop->kind = MirStmtKind::While;
    loop->loc = loc;
    loop->condition = makeBinaryExpr(
        loc, "<",
        makeBinaryExpr(loc, "+",
                       makeScalarLoad(loc, frontier, Type::intType()),
                       makeIntConst(loc, 1)),
        makeScalarLoad(loc, bound, Type::intType()));
    loop->body = std::make_unique<MirStmt>();
    loop->body->kind = MirStmtKind::Block;
    loop->body->loc = loc;
    loop->body->statements.push_back(makeInitializedScalarLocal(
        loc, phaseLower, Type::intType(),
        makeBinaryExpr(loc, "+",
                       makeScalarLoad(loc, frontier, Type::intType()),
                       makeIntConst(loc, 1))));
    loop->body->statements.push_back(makeFrontierPhaseCall(
        loc, roles.lower, phaseLower, bound, thread, frontier, invariants,
        lowerMapping, threadCount));
    loop->body->statements.push_back(makeEval(
        loc, makeCall(loc, "__macrohard_parallel_barrier", {})));
    loop->body->statements.push_back(makeFrontierPhaseCall(
        loc, roles.upper, phaseLower, bound, thread, frontier, invariants,
        upperMapping, threadCount));
    loop->body->statements.push_back(makeEval(
        loc, makeCall(loc, "__macrohard_parallel_barrier", {})));
    loop->body->statements.push_back(makeScalarStore(
        loc, frontier, Type::intType(),
        makeBinaryExpr(loc, "+",
                       makeScalarLoad(loc, frontier, Type::intType()),
                       makeIntConst(loc, 1))));
    worker.body->statements.push_back(std::move(loop));
    worker.body->statements.push_back(makeReturnZero(loc));
    return worker;
}

bool fuseTriangularFrontier(
    MirStmtPtr& loop,
    const std::unordered_map<std::string, MirFunction*>& functions,
    std::set<std::string>& names, std::vector<MirFunction>& generated,
    std::size_t& nextWorker) {
    if (!loop || loop->kind != MirStmtKind::While || !loop->body ||
        loop->metadata["triangular_frontier"] != "sequential-frontier" ||
        !loop->condition || loop->condition->kind != MirExprKind::Binary ||
        loop->condition->op != "<" || loop->condition->operands.size() != 2) {
        return false;
    }
    const MirExpr* next = loop->condition->operands[0].get();
    const std::string frontier = loop->metadata["parallel_reductions"];
    if (frontier.empty() || !matchNextFrontier(next, frontier) ||
        exprHasSideEffects(*loop->condition->operands[1]) ||
        exprReadsName(loop->condition->operands[1].get(), frontier)) {
        return false;
    }
    FrontierFusionRoles roles;
    if (!collectFrontierFusionRoles(*loop->body, frontier, functions, roles)) {
        return false;
    }
    const int lowerThreadCount = parallelThreadCount(
        *roles.lower.parallel, kBarrierParallelThreadCount);
    const int upperThreadCount = parallelThreadCount(
        *roles.upper.parallel, kBarrierParallelThreadCount);
    if (lowerThreadCount == 0 || lowerThreadCount != upperThreadCount) {
        return false;
    }
    const int threadCount = lowerThreadCount;

    std::vector<FrontierInvariant> invariants;
    std::vector<std::size_t> lowerMapping;
    std::vector<std::size_t> upperMapping;
    auto mapInvariants = [&](const FrontierPhase& phase,
                             std::vector<std::size_t>& mapping) {
        for (std::size_t index : phase.invariantCaptureIndices) {
            mapping.push_back(findOrAddFrontierInvariant(
                phase.parallel->captures[index], *phase.parallel->operands[index],
                invariants, names));
        }
    };
    mapInvariants(roles.lower, lowerMapping);
    mapInvariants(roles.upper, upperMapping);
    std::size_t gprs = 3;
    std::size_t fprs = 0;
    for (const FrontierInvariant& invariant : invariants) {
        if (invariant.parameter.type.scalar == ScalarKind::Float &&
            invariant.parameter.type.dims.empty()) {
            ++fprs;
        } else {
            ++gprs;
        }
    }
    if (gprs > 8 || fprs > 8) return false;

    const std::string workerName = freshName(
        names, "__macrohard_frontier_worker_" + std::to_string(nextWorker++));
    generated.push_back(makeFrontierFusionWorker(
        loop->loc, workerName, roles, invariants, lowerMapping, upperMapping,
        threadCount, names));

    auto persistent = std::make_unique<MirStmt>();
    persistent->kind = MirStmtKind::ParallelFor;
    persistent->loc = loop->loc;
    persistent->expr = makeIntConst(loop->loc, 0);
    persistent->secondaryExpr = makeIntConst(loop->loc, threadCount);
    persistent->captures.push_back(
        {generated.back().params[2].name, Type::intType()});
    persistent->operands.push_back(cloneMirExpr(*loop->condition->operands[1]));
    for (const FrontierInvariant& invariant : invariants) {
        persistent->captures.push_back(invariant.parameter);
        persistent->operands.push_back(cloneMirExpr(*invariant.operand));
    }
    persistent->metadata["worker"] = workerName;
    persistent->metadata["induction"] = frontier;
    persistent->metadata["parallel_min_trip"] = "1";
    persistent->metadata["parallel_outlined"] = "true";
    persistent->metadata["parallel_persistent"] =
        "two-phase-frontier-barrier-v1";
    persistent->metadata["parallel_threads"] = std::to_string(threadCount);

    auto fast = std::make_unique<MirStmt>();
    fast->kind = MirStmtKind::Block;
    fast->loc = loop->loc;
    fast->statements.push_back(std::move(persistent));
    fast->statements.push_back(makeScalarStore(
        loop->loc, frontier, Type::intType(),
        makeBinaryExpr(loop->loc, "-",
                       cloneMirExpr(*loop->condition->operands[1]),
                       makeIntConst(loop->loc, 1))));

    auto version = std::make_unique<MirStmt>();
    version->kind = MirStmtKind::If;
    version->loc = loop->loc;
    version->condition = makeBinaryExpr(
        loop->loc, ">", cloneMirExpr(*loop->condition->operands[1]),
        makeIntConst(loop->loc, 64));
    version->thenStmt = std::move(fast);
    version->elseStmt = cloneMirStmt(*loop);
    version->metadata["persistent_parallel_fusion"] =
        "two-phase-frontier-barrier-v1";
    loop = std::move(version);
    return true;
}

bool findCallerVisibleWorkerWrites(const MirFunction& worker,
                                   const MirStmt& parallel,
                                   std::set<std::string>& writes) {
    if (!worker.body) return false;
    std::set<std::string> reads;
    std::set<std::string> rawWrites;
    collectStmtReadsWrites(*worker.body, reads, rawWrites);
    std::set<std::string> locals;
    collectDeclaredNames(*worker.body, locals);
    for (const std::string& write : rawWrites) {
        if (locals.find(write) != locals.end()) continue;
        auto parameter = std::find_if(
            worker.params.begin(), worker.params.end(),
            [&](const ParameterInfo& candidate) {
                return candidate.name == write;
            });
        if (parameter == worker.params.end()) {
            writes.insert(write);
            continue;
        }
        if (!parameter->type.isArray()) continue;
        const std::size_t parameterIndex = static_cast<std::size_t>(
            std::distance(worker.params.begin(), parameter));
        if (parameterIndex < 2) return false;
        const std::size_t captureIndex = parameterIndex - 2;
        if (captureIndex >= parallel.operands.size() ||
            captureIndex >= parallel.captures.size() ||
            parallel.captures[captureIndex].name != parameter->name) {
            return false;
        }
        const MirExpr& actual = *parallel.operands[captureIndex];
        if ((actual.kind != MirExprKind::Address &&
             actual.kind != MirExprKind::Load) ||
            !actual.address) {
            return false;
        }
        writes.insert(actual.address->name);
    }
    return true;
}

const MirStmt* findReachingZeroDefinition(const MirStmt& block,
                                          std::size_t loopPosition,
                                          const std::string& name) {
    if (block.kind != MirStmtKind::Block) return nullptr;
    for (std::size_t position = loopPosition; position > 0; --position) {
        const MirStmt& statement = *block.statements[position - 1];
        if (statement.kind == MirStmtKind::Local &&
            statement.local.name == name) {
            return scalarZeroDefinition(statement, name) ? &statement : nullptr;
        }
        if (stmtStoresScalarName(statement, name)) {
            return scalarZeroDefinition(statement, name) ? &statement : nullptr;
        }
    }
    return nullptr;
}

bool fuseOuterLoop(MirStmtPtr& loopPtr, const MirStmt& initialization,
                   const std::unordered_map<std::string, MirFunction*>& functions,
                   const std::unordered_map<std::string, std::set<std::string>>&
                       distinctArrayParameters,
                   std::set<std::string>& names,
                   std::vector<MirFunction>& generated,
                   std::size_t& nextWorker,
                   bool requirePartitionProof) {
    if (!loopPtr || loopPtr->kind != MirStmtKind::While || !loopPtr->body ||
        loopPtr->body->kind != MirStmtKind::Block ||
        loopPtr->metadata["canonical"] != "true" ||
        loopPtr->metadata["step"] != "1" ||
        loopPtr->metadata["bound_op"] != "<" || !loopPtr->condition ||
        loopPtr->condition->kind != MirExprKind::Binary ||
        loopPtr->condition->op != "<" ||
        loopPtr->condition->operands.size() != 2) {
        return false;
    }
    const std::string outer = loopPtr->metadata["induction"];
    if (outer.empty() || !scalarZeroDefinition(initialization, outer) ||
        !isLoadOf(loopPtr->condition->operands[0].get(), outer) ||
        exprHasSideEffects(*loopPtr->condition->operands[1]) ||
        exprReadsName(loopPtr->condition->operands[1].get(), outer)) {
        return false;
    }

    FusionRoles roles;
    collectFusionRoles(*loopPtr->body, outer, roles);
    if (roles.invalid || !roles.innerLocal || !roles.parallel || !roles.latch ||
        roles.innerLocal->local.type.scalar != ScalarKind::Int ||
        !roles.innerLocal->local.type.dims.empty() ||
        !isIntegerConstant(roles.innerLocal->local.init->expr.get(), 0)) {
        return false;
    }
    MirStmt& parallel = *roles.parallel;
    const std::string inner = parallel.metadata["induction"];
    if (parallel.metadata["parallel_outlined"] != "true" ||
        !parallel.metadata["parallel_reduction_op"].empty() ||
        parallel.address || parallel.condition || inner.empty() ||
        roles.innerLocal->local.name != inner || !parallel.expr ||
        !parallel.secondaryExpr || !isLoadOf(parallel.expr.get(), inner) ||
        exprHasSideEffects(*parallel.secondaryExpr) ||
        expressionReadsAny(*parallel.secondaryExpr, {outer, inner}) ||
        parallel.operands.size() != parallel.captures.size()) {
        return false;
    }

    auto workerName = parallel.metadata.find("worker");
    if (workerName == parallel.metadata.end()) return false;
    auto worker = functions.find(workerName->second);
    if (worker == functions.end()) return false;
    static const std::set<std::string> noDistinctParameters;
    auto distinct = distinctArrayParameters.find(worker->second->name);
    const bool requiresWavefrontBarrier =
        parallel.metadata["parallel_wavefront_barrier"] == "true";
    const bool cooperativeBarrier =
        parallel.metadata["parallel_barrier_wait"] == "cooperative";
    const int threadCount = parallelThreadCount(
        parallel, requiresWavefrontBarrier ? kBarrierParallelThreadCount
                                           : kParallelThreadCount);
    if (threadCount == 0) return false;
    const bool partitionPreserving =
        !requiresWavefrontBarrier && !worker->second->params.empty() &&
        provePartitionPreservingWorker(*worker->second,
                                       worker->second->params.front().name,
                                       distinct == distinctArrayParameters.end()
                                           ? noDistinctParameters
                                           : distinct->second);
    if (requirePartitionProof && !partitionPreserving) return false;
    std::set<std::string> workerWrites;
    if (!findCallerVisibleWorkerWrites(*worker->second, parallel,
                                       workerWrites)) {
        return false;
    }

    std::size_t dynamicOuterCapture = parallel.operands.size();
    for (std::size_t index = 0; index < parallel.operands.size(); ++index) {
        const MirExpr& operand = *parallel.operands[index];
        if (isLoadOf(&operand, outer)) {
            if (dynamicOuterCapture != parallel.operands.size() ||
                parallel.captures[index].type.scalar != ScalarKind::Int ||
                !parallel.captures[index].type.dims.empty()) {
                return false;
            }
            dynamicOuterCapture = index;
            continue;
        }
        if (exprHasSideEffects(operand) ||
            expressionReadsAny(operand, {outer, inner})) {
            return false;
        }
        if (parallel.captures[index].type.isScalar()) {
            std::set<std::string> reads;
            collectExprReads(operand, reads);
            for (const std::string& read : reads) {
                if (workerWrites.find(read) != workerWrites.end()) return false;
            }
        }
    }
    if (dynamicOuterCapture == parallel.operands.size()) return false;

    std::set<std::string> invariantReads;
    collectExprReads(*loopPtr->condition->operands[1], invariantReads);
    collectExprReads(*parallel.secondaryExpr, invariantReads);
    for (const std::string& read : invariantReads) {
        if (workerWrites.find(read) != workerWrites.end()) return false;
    }

    std::vector<ParameterInfo> captures;
    std::vector<MirExprPtr> operands;
    auto addCapture = [&](const std::string& stem, const Type& type,
                          MirExprPtr operand) {
        captures.push_back({freshName(names, stem), type});
        operands.push_back(std::move(operand));
    };
    addCapture("__macrohard_outer_lower", Type::intType(),
               makeScalarLoad(loopPtr->loc, outer, Type::intType()));
    addCapture("__macrohard_outer_upper", Type::intType(),
               cloneMirExpr(*loopPtr->condition->operands[1]));
    addCapture("__macrohard_inner_lower", Type::intType(),
               cloneMirExpr(*roles.innerLocal->local.init->expr));
    addCapture("__macrohard_inner_upper", Type::intType(),
               cloneMirExpr(*parallel.secondaryExpr));

    std::vector<ParameterInfo> forwarded;
    forwarded.reserve(parallel.captures.size());
    for (std::size_t index = 0; index < parallel.captures.size(); ++index) {
        ParameterInfo forwardedCapture = parallel.captures[index];
        if (index != dynamicOuterCapture) {
            addCapture("__macrohard_forward_" + std::to_string(index),
                       forwardedCapture.type,
                       cloneMirExpr(*parallel.operands[index]));
            forwardedCapture.name = captures.back().name;
        } else {
            forwardedCapture.name = outer;
        }
        forwarded.push_back(std::move(forwardedCapture));
    }

    std::size_t gprs = 2;
    std::size_t fprs = 0;
    for (const ParameterInfo& capture : captures) {
        if (capture.type.scalar == ScalarKind::Float && capture.type.dims.empty()) {
            ++fprs;
        } else {
            ++gprs;
        }
    }
    if (gprs > 8 || fprs > 8) return false;

    const std::string workerStem = partitionPreserving
                                       ? "__macrohard_partition_worker_"
                                       : "__macrohard_persistent_worker_";
    const std::string persistentName =
        freshName(names, workerStem + std::to_string(nextWorker++));
    generated.push_back(makePersistentWorker(
        loopPtr->loc, persistentName, workerName->second, captures, forwarded,
        dynamicOuterCapture, threadCount, !partitionPreserving,
        cooperativeBarrier, names));

    auto persistent = std::make_unique<MirStmt>();
    persistent->kind = MirStmtKind::ParallelFor;
    persistent->loc = loopPtr->loc;
    persistent->expr = makeIntConst(loopPtr->loc, 0);
    persistent->secondaryExpr = makeIntConst(loopPtr->loc, threadCount);
    persistent->captures = captures;
    persistent->operands = std::move(operands);
    persistent->metadata["worker"] = persistentName;
    persistent->metadata["induction"] = outer;
    persistent->metadata["parallel_min_trip"] = "1";
    persistent->metadata["parallel_outlined"] = "true";
    persistent->metadata["parallel_persistent"] =
        partitionPreserving ? "partition-independent-v1"
                            : "ordered-outer-barrier-v1";
    persistent->metadata["parallel_threads"] = std::to_string(threadCount);

    auto fast = std::make_unique<MirStmt>();
    fast->kind = MirStmtKind::Block;
    fast->loc = loopPtr->loc;
    fast->statements.push_back(std::move(persistent));
    fast->statements.push_back(makeScalarStore(
        loopPtr->loc, outer, Type::intType(),
        cloneMirExpr(*loopPtr->condition->operands[1])));

    auto version = std::make_unique<MirStmt>();
    version->kind = MirStmtKind::If;
    version->loc = loopPtr->loc;
    version->condition = makeBinaryExpr(
        loopPtr->loc, "&&",
        makeBinaryExpr(loopPtr->loc, ">",
                       cloneMirExpr(*loopPtr->condition->operands[1]),
                       makeIntConst(loopPtr->loc, 1)),
        makeBinaryExpr(loopPtr->loc, ">",
                       cloneMirExpr(*parallel.secondaryExpr),
                       makeIntConst(loopPtr->loc, 63)));
    version->thenStmt = std::move(fast);
    version->elseStmt = cloneMirStmt(*loopPtr);
    version->metadata["persistent_parallel_fusion"] =
        partitionPreserving ? "partition-independent-v1"
                            : "ordered-outer-barrier-v1";
    loopPtr = std::move(version);
    return true;
}

bool fuseInBlock(MirStmt& stmt,
                 const std::unordered_map<std::string, MirFunction*>& functions,
                 const std::unordered_map<std::string, std::set<std::string>>&
                     distinctArrayParameters,
                 const std::set<std::string>& localScalars,
                 std::set<std::string>& names,
                 std::vector<MirFunction>& generated,
                 std::size_t& nextWorker,
                 bool requirePartitionProof) {
    bool changed = false;
    if (stmt.kind == MirStmtKind::Block) {
        for (std::size_t index = 0; index < stmt.statements.size(); ++index) {
            MirStmt& candidate = *stmt.statements[index];
            if (candidate.kind == MirStmtKind::While) {
                if (fuseTriangularFrontier(stmt.statements[index], functions, names,
                                           generated, nextWorker)) {
                    changed = true;
                    changed |= fuseInBlock(*stmt.statements[index], functions,
                                           distinctArrayParameters, localScalars, names,
                                           generated, nextWorker,
                                           requirePartitionProof);
                    continue;
                }
                auto induction = candidate.metadata.find("induction");
                if (induction != candidate.metadata.end() &&
                    localScalars.find(induction->second) != localScalars.end()) {
                    const MirStmt* initialization =
                        findReachingZeroDefinition(stmt, index, induction->second);
                    if (initialization) {
                        changed |= fuseOuterLoop(
                            stmt.statements[index], *initialization, functions,
                            distinctArrayParameters, names, generated, nextWorker,
                            requirePartitionProof);
                    }
                }
            }
            changed |= fuseInBlock(*stmt.statements[index], functions,
                                   distinctArrayParameters, localScalars, names,
                                   generated, nextWorker, requirePartitionProof);
        }
    }
    if (stmt.thenStmt) {
        changed |= fuseInBlock(*stmt.thenStmt, functions, distinctArrayParameters,
                               localScalars, names, generated,
                               nextWorker, requirePartitionProof);
    }
    if (stmt.elseStmt) {
        changed |= fuseInBlock(*stmt.elseStmt, functions, distinctArrayParameters,
                               localScalars, names, generated,
                               nextWorker, requirePartitionProof);
    }
    if (stmt.body) {
        changed |= fuseInBlock(*stmt.body, functions, distinctArrayParameters,
                               localScalars, names, generated,
                               nextWorker, requirePartitionProof);
    }
    return changed;
}

class PersistentParallelFusionPass final : public MirPass {
public:
    std::string name() const override {
        return "persistent-parallel-fusion";
    }

    bool run(MirModule& module) override {
        const auto distinctArrayParameters =
            computeDistinctArrayParameterPairs(module);
        std::unordered_map<std::string, MirFunction*> functions;
        std::set<std::string> names;
        for (MirDecl& global : module.globals) names.insert(global.name);
        for (MirFunction& function : module.functions) {
            functions[function.name] = &function;
            names.insert(function.name);
            for (const ParameterInfo& parameter : function.params) {
                names.insert(parameter.name);
            }
            if (function.body) collectDeclaredNames(*function.body, names);
        }

        std::vector<MirFunction> generated;
        std::size_t nextWorker = 0;
        bool changed = false;
        const std::size_t sourceFunctions = module.functions.size();
        for (std::size_t index = 0; index < sourceFunctions; ++index) {
            MirFunction& function = module.functions[index];
            if (function.metadata["parallel_worker"] == "true" || !function.body) {
                continue;
            }
            std::set<std::string> localScalars;
            collectLocalScalarNames(*function.body, localScalars);
            changed |= fuseInBlock(*function.body, functions,
                                   distinctArrayParameters, localScalars, names,
                                   generated, nextWorker, false);
        }
        if (!changed) return false;

        bool hasBarrier = false;
        for (const FunctionInfo& external : module.externals) {
            hasBarrier |= external.name == "__macrohard_parallel_barrier";
        }
        if (!hasBarrier) {
            FunctionInfo barrier;
            barrier.name = "__macrohard_parallel_barrier";
            barrier.returnType = Type::intType();
            barrier.builtin = true;
            module.externals.push_back(std::move(barrier));
        }
        bool hasCooperativeBarrier = false;
        for (const FunctionInfo& external : module.externals) {
            hasCooperativeBarrier |=
                external.name == "__macrohard_parallel_cooperative_barrier";
        }
        if (!hasCooperativeBarrier) {
            FunctionInfo barrier;
            barrier.name = "__macrohard_parallel_cooperative_barrier";
            barrier.returnType = Type::intType();
            barrier.builtin = true;
            module.externals.push_back(std::move(barrier));
        }
        for (MirFunction& worker : generated) {
            module.functions.push_back(std::move(worker));
        }
        module.metadata["persistent_parallel_fusion"] =
            "ordered-outer-barrier-v1";
        return true;
    }
};

class PartitionedParallelFusionPass final : public MirPass {
public:
    std::string name() const override {
        return "partitioned-parallel-fusion";
    }

    bool run(MirModule& module) override {
        const auto distinctArrayParameters =
            computeDistinctArrayParameterPairs(module);
        std::unordered_map<std::string, MirFunction*> functions;
        std::set<std::string> names;
        for (MirDecl& global : module.globals) names.insert(global.name);
        for (MirFunction& function : module.functions) {
            functions[function.name] = &function;
            names.insert(function.name);
            for (const ParameterInfo& parameter : function.params) {
                names.insert(parameter.name);
            }
            if (function.body) collectDeclaredNames(*function.body, names);
        }

        std::vector<MirFunction> generated;
        std::size_t nextWorker = 0;
        bool changed = false;
        const std::size_t sourceFunctions = module.functions.size();
        for (std::size_t index = 0; index < sourceFunctions; ++index) {
            MirFunction& function = module.functions[index];
            if (function.metadata["parallel_worker"] == "true" || !function.body) {
                continue;
            }
            std::set<std::string> localScalars;
            collectLocalScalarNames(*function.body, localScalars);
            changed |= fuseInBlock(*function.body, functions,
                                   distinctArrayParameters, localScalars, names,
                                   generated, nextWorker, true);
        }
        if (!changed) return false;

        for (MirFunction& worker : generated) {
            module.functions.push_back(std::move(worker));
        }
        module.metadata["partitioned_parallel_fusion"] =
            "partition-independent-v1";
        return true;
    }
};

}  // namespace

MC_DEFINE_MIR_PASS_FACTORY(PersistentParallelFusionPass)
MC_DEFINE_MIR_PASS_FACTORY(PartitionedParallelFusionPass)

}  // namespace mc::mir_detail
