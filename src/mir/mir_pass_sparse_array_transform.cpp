#include "mir_pass_sparse_array.h"

namespace mc::mir_detail {
namespace {

MirExprPtr makeSelectExpr(SourceLocation loc, MirExprPtr condition,
                          MirExprPtr ifTrue, MirExprPtr ifFalse) {
    auto result = std::make_unique<MirExpr>();
    result->kind = MirExprKind::Select;
    result->loc = loc;
    result->type = Type::intType();
    result->operands.push_back(std::move(condition));
    result->operands.push_back(std::move(ifTrue));
    result->operands.push_back(std::move(ifFalse));
    return result;
}

MirExprPtr conjunction(SourceLocation loc, MirExprPtr lhs, MirExprPtr rhs) {
    return makeBinaryExpr(loc, "&&", std::move(lhs), std::move(rhs));
}

MirExprPtr disjunction(SourceLocation loc, MirExprPtr lhs, MirExprPtr rhs) {
    return makeBinaryExpr(loc, "||", std::move(lhs), std::move(rhs));
}

MirStmtPtr makeReturn(SourceLocation loc, MirExprPtr value) {
    auto result = std::make_unique<MirStmt>();
    result->kind = MirStmtKind::Return;
    result->loc = loc;
    result->expr = std::move(value);
    return result;
}

MirStmtPtr makeBlock(SourceLocation loc) {
    auto result = std::make_unique<MirStmt>();
    result->kind = MirStmtKind::Block;
    result->loc = loc;
    return result;
}

MirStmtPtr makeIf(SourceLocation loc, MirExprPtr condition, MirStmtPtr thenStmt,
                  MirStmtPtr elseStmt = nullptr) {
    auto result = std::make_unique<MirStmt>();
    result->kind = MirStmtKind::If;
    result->loc = loc;
    result->condition = std::move(condition);
    result->thenStmt = std::move(thenStmt);
    result->elseStmt = std::move(elseStmt);
    return result;
}

MirExprPtr makeCallExpr(SourceLocation loc, const std::string& callee,
                        std::vector<MirExprPtr> operands) {
    auto result = std::make_unique<MirExpr>();
    result->kind = MirExprKind::Call;
    result->loc = loc;
    result->type = Type::intType();
    result->callee = callee;
    result->operands = std::move(operands);
    return result;
}

std::string freshName(const std::set<std::string>& occupied,
                      const std::string& stem) {
    std::string result = stem;
    while (occupied.find(result) != occupied.end()) result += '_';
    return result;
}

std::set<std::string> functionNames(const MirFunction& function) {
    std::set<std::string> result;
    for (const ParameterInfo& parameter : function.params) {
        result.insert(parameter.name);
    }
    if (function.body) collectDeclaredNames(*function.body, result);
    return result;
}

MirExprPtr substituteTwo(const MirExpr& expr, const std::string& first,
                         MirExprPtr firstValue, const std::string& second,
                         MirExprPtr secondValue) {
    std::unordered_map<std::string, MirExprPtr> replacements;
    replacements[first] = std::move(firstValue);
    replacements[second] = std::move(secondValue);
    return substituteExpr(expr, replacements);
}

MirFunction makeResolver(const SparseArrayDemandProof& proof,
                         const std::string& name,
                         const std::set<std::string>& moduleNames) {
    const AffineCopyTransferProof& transfer = proof.transfer;
    SourceLocation loc = transfer.function->loc;
    MirFunction resolver;
    resolver.loc = loc;
    resolver.name = name;
    resolver.returnType = Type::intType();
    for (std::size_t index : transfer.scalarParameters) {
        resolver.params.push_back(transfer.function->params[index]);
    }

    std::set<std::string> occupied = moduleNames;
    for (const ParameterInfo& parameter : resolver.params) occupied.insert(parameter.name);
    for (const MirStmtPtr& statement : transfer.scalarPrologue) {
        if (statement->kind == MirStmtKind::Local) occupied.insert(statement->local.name);
    }
    const std::string index = freshName(occupied, "__mc_sparse_index");
    occupied.insert(index);
    resolver.params.push_back({index, Type::intType()});
    const std::string stride = freshName(occupied, "__mc_sparse_stride");
    occupied.insert(stride);
    const std::string innerExtent =
        freshName(occupied, "__mc_sparse_inner_extent");
    occupied.insert(innerExtent);
    const std::string candidateOuter =
        freshName(occupied, "__mc_sparse_outer");
    occupied.insert(candidateOuter);
    const std::string candidateInner =
        freshName(occupied, "__mc_sparse_inner");
    occupied.insert(candidateInner);
    const std::string limitOuter =
        freshName(occupied, "__mc_sparse_limit_outer");
    occupied.insert(limitOuter);
    const std::string limitInner =
        freshName(occupied, "__mc_sparse_limit_inner");

    resolver.body = makeBlock(loc);
    for (const MirStmtPtr& statement : transfer.scalarPrologue) {
        resolver.body->statements.push_back(cloneMirStmt(*statement));
    }
    resolver.body->statements.push_back(makeInitializedScalarLocal(
        loc, stride, Type::intType(), cloneMirExpr(*transfer.outerExtent)));
    resolver.body->statements.push_back(makeInitializedScalarLocal(
        loc, innerExtent, Type::intType(), cloneMirExpr(*transfer.innerExtent)));

    MirExprPtr overflow = conjunction(
        loc,
        makeBinaryExpr(loc, ">", makeScalarLoad(loc, stride, Type::intType()),
                       makeIntConst(loc, 0)),
        conjunction(
            loc,
            makeBinaryExpr(loc, ">",
                           makeScalarLoad(loc, innerExtent, Type::intType()),
                           makeIntConst(loc, 0)),
            makeBinaryExpr(
                loc, ">",
                makeScalarLoad(loc, innerExtent, Type::intType()),
                makeBinaryExpr(
                    loc, "/", makeIntConst(loc, std::numeric_limits<std::int32_t>::max()),
                    makeScalarLoad(loc, stride, Type::intType())))));
    resolver.body->statements.push_back(
        makeIf(loc, std::move(overflow), makeReturn(loc, makeIntConst(loc, -2))));
    resolver.body->statements.push_back(makeIf(
        loc,
        makeBinaryExpr(loc, "<", makeScalarLoad(loc, index, Type::intType()),
                       makeIntConst(loc, 0)),
        makeReturn(loc, makeIntConst(loc, -1))));
    MirExprPtr emptyDomain = disjunction(
        loc,
        makeBinaryExpr(loc, "<=", makeScalarLoad(loc, stride, Type::intType()),
                       makeIntConst(loc, 0)),
        makeBinaryExpr(loc, "<=",
                       makeScalarLoad(loc, innerExtent, Type::intType()),
                       makeIntConst(loc, 0)));
    resolver.body->statements.push_back(makeIf(
        loc, std::move(emptyDomain),
        makeReturn(loc, makeScalarLoad(loc, index, Type::intType()))));
    resolver.body->statements.push_back(makeInitializedScalarLocal(
        loc, candidateOuter, Type::intType(),
        makeBinaryExpr(loc, "%", makeScalarLoad(loc, index, Type::intType()),
                       makeScalarLoad(loc, stride, Type::intType()))));
    resolver.body->statements.push_back(makeInitializedScalarLocal(
        loc, candidateInner, Type::intType(),
        makeBinaryExpr(loc, "/", makeScalarLoad(loc, index, Type::intType()),
                       makeScalarLoad(loc, stride, Type::intType()))));
    resolver.body->statements.push_back(makeInitializedScalarLocal(
        loc, limitOuter, Type::intType(),
        makeIntConst(loc, std::numeric_limits<std::int32_t>::max())));
    resolver.body->statements.push_back(makeInitializedScalarLocal(
        loc, limitInner, Type::intType(),
        makeIntConst(loc, std::numeric_limits<std::int32_t>::max())));

    MirExprPtr active = substituteTwo(
        *transfer.activeCondition, transfer.outerInduction,
        makeScalarLoad(loc, candidateOuter, Type::intType()),
        transfer.innerInduction,
        makeScalarLoad(loc, candidateInner, Type::intType()));
    MirExprPtr earlier = disjunction(
        loc,
        makeBinaryExpr(loc, "<",
                       makeScalarLoad(loc, candidateOuter, Type::intType()),
                       makeScalarLoad(loc, limitOuter, Type::intType())),
        conjunction(
            loc,
            makeBinaryExpr(loc, "==",
                           makeScalarLoad(loc, candidateOuter, Type::intType()),
                           makeScalarLoad(loc, limitOuter, Type::intType())),
            makeBinaryExpr(loc, "<",
                           makeScalarLoad(loc, candidateInner, Type::intType()),
                           makeScalarLoad(loc, limitInner, Type::intType()))));
    MirExprPtr domain = conjunction(
        loc,
        makeBinaryExpr(loc, "<",
                       makeScalarLoad(loc, candidateOuter, Type::intType()),
                       makeScalarLoad(loc, stride, Type::intType())),
        makeBinaryExpr(loc, "<",
                       makeScalarLoad(loc, candidateInner, Type::intType()),
                       makeScalarLoad(loc, innerExtent, Type::intType())));
    domain = conjunction(loc, std::move(domain), std::move(active));
    domain = conjunction(loc, std::move(domain), std::move(earlier));

    auto loop = std::make_unique<MirStmt>();
    loop->kind = MirStmtKind::While;
    loop->loc = loc;
    loop->condition = std::move(domain);
    loop->body = makeBlock(loc);
    loop->body->statements.push_back(makeScalarStore(
        loc, limitOuter, Type::intType(),
        makeScalarLoad(loc, candidateOuter, Type::intType())));
    loop->body->statements.push_back(makeScalarStore(
        loc, limitInner, Type::intType(),
        makeScalarLoad(loc, candidateInner, Type::intType())));
    MirExprPtr nextIndex = substituteTwo(
        *transfer.sourceIndex, transfer.outerInduction,
        makeScalarLoad(loc, candidateOuter, Type::intType()),
        transfer.innerInduction,
        makeScalarLoad(loc, candidateInner, Type::intType()));
    loop->body->statements.push_back(
        makeScalarStore(loc, index, Type::intType(), std::move(nextIndex)));
    loop->body->statements.push_back(makeScalarStore(
        loc, candidateOuter, Type::intType(),
        makeBinaryExpr(loc, "%", makeScalarLoad(loc, index, Type::intType()),
                       makeScalarLoad(loc, stride, Type::intType()))));
    loop->body->statements.push_back(makeScalarStore(
        loc, candidateInner, Type::intType(),
        makeBinaryExpr(loc, "/", makeScalarLoad(loc, index, Type::intType()),
                       makeScalarLoad(loc, stride, Type::intType()))));
    loop->metadata["sparse_affine_transfer"] = "lexicographic_inverse";
    resolver.body->statements.push_back(std::move(loop));
    resolver.body->statements.push_back(
        makeReturn(loc, makeScalarLoad(loc, index, Type::intType())));
    resolver.metadata["sparse_affine_resolver"] = "mixed_radix_copy";
    return resolver;
}

bool rewriteCallToResolver(MirExprPtr& expr, const std::string& from,
                           const std::string& to, std::size_t arrayParameter,
                           int& replacements) {
    if (!expr) return true;
    if (expr->kind == MirExprKind::Call && expr->callee == from) {
        if (arrayParameter >= expr->operands.size()) return false;
        expr->callee = to;
        expr->operands.erase(expr->operands.begin() +
                             static_cast<std::ptrdiff_t>(arrayParameter));
        expr->operands.push_back(makeIntConst(expr->loc, -1));
        ++replacements;
    }
    if (expr->address) {
        for (MirExprPtr& index : expr->address->indices) {
            if (!rewriteCallToResolver(index, from, to, arrayParameter, replacements)) {
                return false;
            }
        }
    }
    for (MirExprPtr& operand : expr->operands) {
        if (!rewriteCallToResolver(operand, from, to, arrayParameter, replacements)) {
            return false;
        }
    }
    return true;
}

bool rewriteCallsInStmt(MirStmt& stmt, const std::string& from,
                        const std::string& to, std::size_t arrayParameter,
                        int& replacements) {
    auto rewriteAddress = [&](std::unique_ptr<MirAddress>& address) {
        if (!address) return true;
        for (MirExprPtr& index : address->indices) {
            if (!rewriteCallToResolver(index, from, to, arrayParameter, replacements)) {
                return false;
            }
        }
        return true;
    };
    auto rewriteInit = [&](MirInit* init, auto&& self) -> bool {
        if (!init) return true;
        if (!rewriteCallToResolver(init->expr, from, to, arrayParameter,
                                   replacements)) {
            return false;
        }
        for (MirInitPtr& child : init->children) {
            if (!self(child.get(), self)) return false;
        }
        return true;
    };
    if (!rewriteAddress(stmt.address) ||
        !rewriteAddress(stmt.sourceAddress) ||
        !rewriteAddress(stmt.coefficientAddress) ||
        !rewriteCallToResolver(stmt.expr, from, to, arrayParameter, replacements) ||
        !rewriteCallToResolver(stmt.secondaryExpr, from, to, arrayParameter,
                               replacements) ||
        !rewriteCallToResolver(stmt.condition, from, to, arrayParameter,
                               replacements) ||
        !rewriteInit(stmt.local.init.get(), rewriteInit)) {
        return false;
    }
    for (MirExprPtr& operand : stmt.operands) {
        if (!rewriteCallToResolver(operand, from, to, arrayParameter, replacements)) {
            return false;
        }
    }
    if (stmt.thenStmt &&
        !rewriteCallsInStmt(*stmt.thenStmt, from, to, arrayParameter, replacements)) {
        return false;
    }
    if (stmt.elseStmt &&
        !rewriteCallsInStmt(*stmt.elseStmt, from, to, arrayParameter, replacements)) {
        return false;
    }
    if (stmt.body &&
        !rewriteCallsInStmt(*stmt.body, from, to, arrayParameter, replacements)) {
        return false;
    }
    for (MirStmtPtr& child : stmt.statements) {
        if (!rewriteCallsInStmt(*child, from, to, arrayParameter, replacements)) {
            return false;
        }
    }
    return true;
}

bool replaceArrayLoads(MirExprPtr& expr, const std::string& array,
                       const MirExpr& replacement) {
    if (!expr) return true;
    if (expr->kind == MirExprKind::Load && expr->address &&
        expr->address->name == array) {
        expr = cloneMirExpr(replacement);
        return true;
    }
    if (expr->address) {
        for (MirExprPtr& index : expr->address->indices) {
            if (!replaceArrayLoads(index, array, replacement)) return false;
        }
    }
    for (MirExprPtr& operand : expr->operands) {
        if (!replaceArrayLoads(operand, array, replacement)) return false;
    }
    return true;
}

bool replaceArrayLoadsInStmt(MirStmt& stmt, const std::string& array,
                             const MirExpr& replacement) {
    auto replaceAddress = [&](std::unique_ptr<MirAddress>& address) {
        if (!address) return true;
        for (MirExprPtr& index : address->indices) {
            if (!replaceArrayLoads(index, array, replacement)) return false;
        }
        return true;
    };
    auto replaceInit = [&](MirInit* init, auto&& self) -> bool {
        if (!init) return true;
        if (!replaceArrayLoads(init->expr, array, replacement)) return false;
        for (MirInitPtr& child : init->children) {
            if (!self(child.get(), self)) return false;
        }
        return true;
    };
    if (!replaceAddress(stmt.address) ||
        !replaceAddress(stmt.sourceAddress) ||
        !replaceAddress(stmt.coefficientAddress) ||
        !replaceArrayLoads(stmt.expr, array, replacement) ||
        !replaceArrayLoads(stmt.secondaryExpr, array, replacement) ||
        !replaceArrayLoads(stmt.condition, array, replacement)) {
        return false;
    }
    if (!replaceInit(stmt.local.init.get(), replaceInit)) return false;
    for (MirExprPtr& operand : stmt.operands) {
        if (!replaceArrayLoads(operand, array, replacement)) return false;
    }
    if (stmt.thenStmt &&
        !replaceArrayLoadsInStmt(*stmt.thenStmt, array, replacement)) return false;
    if (stmt.elseStmt &&
        !replaceArrayLoadsInStmt(*stmt.elseStmt, array, replacement)) return false;
    if (stmt.body &&
        !replaceArrayLoadsInStmt(*stmt.body, array, replacement)) return false;
    for (MirStmtPtr& child : stmt.statements) {
        if (!replaceArrayLoadsInStmt(*child, array, replacement)) return false;
    }
    return true;
}

MirExprPtr makeCostGuard(const SparseArrayDemandProof& proof) {
    SourceLocation loc = proof.initializer.upper->loc;
    MirExprPtr nonnegative = conjunction(
        loc,
        makeBinaryExpr(loc, ">=", cloneMirExpr(*proof.initializer.upper),
                       makeIntConst(loc, 0)),
        conjunction(
            loc,
            makeBinaryExpr(loc, ">=", cloneMirExpr(*proof.callUpper),
                           makeIntConst(loc, 0)),
            makeBinaryExpr(loc, ">=", cloneMirExpr(*proof.consumerUpper),
                           makeIntConst(loc, 0))));
    MirExprPtr bounded = conjunction(
        loc,
        makeBinaryExpr(loc, "<=", cloneMirExpr(*proof.callUpper),
                       makeIntConst(loc, 4096)),
        makeBinaryExpr(loc, "<=", cloneMirExpr(*proof.consumerUpper),
                       makeIntConst(loc, 4096)));
    MirExprPtr demandCost =
        makeBinaryExpr(loc, "*", cloneMirExpr(*proof.callUpper),
                       cloneMirExpr(*proof.consumerUpper));
    MirExprPtr cheap = makeBinaryExpr(
        loc, "<=", std::move(demandCost),
        makeBinaryExpr(loc, "/", cloneMirExpr(*proof.initializer.upper),
                       makeIntConst(loc, 8)));
    return conjunction(loc, std::move(nonnegative),
                       conjunction(loc, std::move(bounded), std::move(cheap)));
}

MirStmtPtr makeOptimizedInitializer(const SparseArrayDemandProof& proof) {
    SourceLocation loc = proof.initializer.upper->loc;
    MirExprPtr finalValue = makeSelectExpr(
        loc,
        makeBinaryExpr(loc, ">", cloneMirExpr(*proof.initializer.upper),
                       makeIntConst(loc, 0)),
        cloneMirExpr(*proof.initializer.upper), makeIntConst(loc, 0));
    MirStmtPtr result = makeScalarStore(
        loc, proof.initializer.induction, Type::intType(), std::move(finalValue));
    result->metadata["sparse_array_initialization"] = "deferred";
    return result;
}

MirStmtPtr makeValidationLoop(const SparseArrayDemandProof& proof,
                              const std::string& resolver,
                              const std::string& enabled,
                              const std::string& induction) {
    SourceLocation loc = proof.callUpper->loc;
    auto block = makeBlock(loc);
    block->statements.push_back(makeInitializedScalarLocal(
        loc, induction, Type::intType(), makeIntConst(loc, 0)));

    std::vector<MirExprPtr> operands;
    std::unordered_map<std::string, MirExprPtr> replacement;
    replacement[proof.callInduction] =
        makeScalarLoad(loc, induction, Type::intType());
    for (std::size_t parameter : proof.transfer.scalarParameters) {
        operands.push_back(
            substituteExpr(*proof.callOperands[parameter], replacement));
    }
    operands.push_back(makeIntConst(loc, -1));

    auto loop = std::make_unique<MirStmt>();
    loop->kind = MirStmtKind::While;
    loop->loc = loc;
    loop->condition = conjunction(
        loc, makeScalarLoad(loc, enabled, Type::intType()),
        makeBinaryExpr(loc, "<",
                       makeScalarLoad(loc, induction, Type::intType()),
                       cloneMirExpr(*proof.callUpper)));
    loop->body = makeBlock(loc);
    loop->body->statements.push_back(makeIf(
        loc,
        makeBinaryExpr(loc, "!=",
                       makeCallExpr(loc, resolver, std::move(operands)),
                       makeIntConst(loc, -1)),
        makeScalarStore(loc, enabled, Type::intType(), makeIntConst(loc, 0))));
    loop->body->statements.push_back(makeScalarStore(
        loc, induction, Type::intType(),
        makeBinaryExpr(loc, "+",
                       makeScalarLoad(loc, induction, Type::intType()),
                       makeIntConst(loc, 1))));
    loop->metadata["sparse_array_validation"] = "mixed_radix_no_overflow";
    block->statements.push_back(std::move(loop));
    return block;
}

MirStmtPtr makeOptimizedConsumer(const SparseArrayDemandProof& proof,
                                 const std::string& resolver,
                                 const std::string& index,
                                 const std::string& replay) {
    MirStmtPtr result =
        cloneMirStmt(*proof.caller->body->statements[proof.consumerStatementIndex]);
    SourceLocation loc = result->loc;

    std::unordered_map<std::string, MirExprPtr> initReplacement;
    initReplacement[proof.initializer.induction] =
        makeScalarLoad(loc, index, Type::intType());
    MirExprPtr initialized =
        substituteExpr(*proof.initializer.value, initReplacement);
    MirExprPtr inRange = conjunction(
        loc,
        makeBinaryExpr(loc, ">=", makeScalarLoad(loc, index, Type::intType()),
                       makeIntConst(loc, 0)),
        makeBinaryExpr(loc, "<", makeScalarLoad(loc, index, Type::intType()),
                       cloneMirExpr(*proof.initializer.upper)));
    MirExprPtr replacement =
        makeSelectExpr(loc, std::move(inRange), std::move(initialized),
                       makeIntConst(loc, 0));
    if (!replaceArrayLoadsInStmt(*result->body, proof.array, *replacement)) {
        return nullptr;
    }

    std::vector<MirExprPtr> resolverOperands;
    std::unordered_map<std::string, MirExprPtr> replayReplacement;
    replayReplacement[proof.callInduction] =
        makeScalarLoad(loc, replay, Type::intType());
    for (std::size_t parameter : proof.transfer.scalarParameters) {
        resolverOperands.push_back(
            substituteExpr(*proof.callOperands[parameter], replayReplacement));
    }
    resolverOperands.push_back(makeScalarLoad(loc, index, Type::intType()));

    auto replayLoop = std::make_unique<MirStmt>();
    replayLoop->kind = MirStmtKind::While;
    replayLoop->loc = loc;
    replayLoop->condition =
        makeBinaryExpr(loc, ">", makeScalarLoad(loc, replay, Type::intType()),
                       makeIntConst(loc, 0));
    replayLoop->body = makeBlock(loc);
    replayLoop->body->statements.push_back(makeScalarStore(
        loc, replay, Type::intType(),
        makeBinaryExpr(loc, "-", makeScalarLoad(loc, replay, Type::intType()),
                       makeIntConst(loc, 1))));
    replayLoop->body->statements.push_back(makeScalarStore(
        loc, index, Type::intType(),
        makeCallExpr(loc, resolver, std::move(resolverOperands))));
    replayLoop->metadata["sparse_array_replay"] = "reverse_call_order";

    std::vector<MirStmtPtr> prefix;
    prefix.push_back(makeInitializedScalarLocal(
        loc, index, Type::intType(), cloneMirExpr(*proof.demandIndex)));
    prefix.push_back(makeInitializedScalarLocal(
        loc, replay, Type::intType(), cloneMirExpr(*proof.callUpper)));
    prefix.push_back(std::move(replayLoop));
    auto& body = result->body->statements;
    body.insert(body.begin(), std::make_move_iterator(prefix.begin()),
                std::make_move_iterator(prefix.end()));
    result->metadata["sparse_array_demand"] = "runtime_version";
    return result;
}

}  // namespace

bool materializeSparseArrayDemand(MirModule& module,
                                  SparseArrayDemandProof proof,
                                  std::size_t sequence) {
    if (!proof.caller || !proof.caller->body ||
        proof.caller->body->kind != MirStmtKind::Block) {
        return false;
    }
    std::set<std::string> moduleNames;
    for (const MirDecl& global : module.globals) {
        moduleNames.insert(global.name);
    }
    for (const MirFunction& function : module.functions) {
        moduleNames.insert(function.name);
    }
    std::set<std::string> occupied = functionNames(*proof.caller);
    occupied.insert(moduleNames.begin(), moduleNames.end());
    std::string enabled =
        freshName(occupied, "__mc_sparse_enabled_" + std::to_string(sequence));
    occupied.insert(enabled);
    std::string index =
        freshName(occupied, "__mc_sparse_index_" + std::to_string(sequence));
    occupied.insert(index);
    std::string replay =
        freshName(occupied, "__mc_sparse_replay_" + std::to_string(sequence));
    occupied.insert(replay);
    std::string validation = freshName(
        occupied, "__mc_sparse_validation_" + std::to_string(sequence));

    std::string resolver =
        freshName(moduleNames, "__macrohard_sparse_affine_resolver_" +
                                   std::to_string(sequence));

    auto& statements = proof.caller->body->statements;
    MirStmtPtr originalInit =
        cloneMirStmt(*statements[proof.initializer.statementIndex]);
    MirStmtPtr originalCall =
        cloneMirStmt(*statements[proof.callStatementIndex]);
    MirStmtPtr originalConsumer =
        cloneMirStmt(*statements[proof.consumerStatementIndex]);

    MirStmtPtr precheck = cloneMirStmt(*originalCall);
    int rewrittenCalls = 0;
    if (!rewriteCallsInStmt(*precheck, proof.transfer.function->name, resolver,
                            proof.transfer.arrayParameter, rewrittenCalls) ||
        rewrittenCalls != 1) {
        return false;
    }
    precheck->metadata["sparse_array_precheck"] = "preserve_scalar_evaluation";
    MirStmtPtr optimizedConsumer =
        makeOptimizedConsumer(proof, resolver, index, replay);
    if (!optimizedConsumer) return false;

    SourceLocation loc = originalInit->loc;
    statements[proof.initializer.statementIndex] = makeIf(
        loc, makeScalarLoad(loc, enabled, Type::intType()),
        makeOptimizedInitializer(proof), std::move(originalInit));
    statements[proof.callStatementIndex] = makeIf(
        originalCall->loc, makeScalarLoad(originalCall->loc, enabled, Type::intType()),
        std::move(precheck), std::move(originalCall));
    statements[proof.consumerStatementIndex] = makeIf(
        originalConsumer->loc,
        makeScalarLoad(originalConsumer->loc, enabled, Type::intType()),
        std::move(optimizedConsumer), std::move(originalConsumer));
    MirStmtPtr enabledLocal = makeInitializedScalarLocal(
        loc, enabled, Type::intType(), makeCostGuard(proof));
    enabledLocal->metadata["sparse_array_cost_guard"] =
        "calls*demands<=initialization/8; bounds<=4096";
    statements.insert(
        statements.begin() +
            static_cast<std::ptrdiff_t>(proof.initializer.statementIndex),
        std::move(enabledLocal));
    statements.insert(
        statements.begin() +
            static_cast<std::ptrdiff_t>(proof.initializer.statementIndex + 1),
        makeValidationLoop(proof, resolver, enabled, validation));

    proof.caller->metadata["sparse_array_demand"] = "versioned";
    module.functions.push_back(makeResolver(proof, resolver, moduleNames));
    return true;
}

class DemandDrivenAffineReplayPass final : public MirPass {
public:
    std::string name() const override {
        return "demand-driven-affine-replay";
    }

    bool run(MirModule& module) override {
        std::size_t sequence = 0;
        const std::size_t originalFunctions = module.functions.size();
        const auto pureFunctions = analyzePureScalarFunctions(module);
        for (std::size_t index = 0; index < originalFunctions; ++index) {
            AffineCopyTransferProof transfer;
            if (!proveAffineCopyTransfer(module.functions[index], transfer)) continue;
            SparseArrayDemandProof demand;
            if (!findSparseArrayDemandProof(module, transfer, demand, pureFunctions)) {
                continue;
            }
            return materializeSparseArrayDemand(module, std::move(demand), sequence++);
        }
        return false;
    }
};

MC_DEFINE_MIR_PASS_FACTORY(DemandDrivenAffineReplayPass)

}  // namespace mc::mir_detail
