#include "mir_pass_support.h"

namespace mc::mir_detail {

namespace {

struct JamReductionMatch {
    std::string outer;
    std::string inner;
    std::string accumulator;
    const MirExpr* outerBound = nullptr;
    const MirExpr* innerBound = nullptr;
    std::size_t accumulatorInit = 0;
    std::size_t innerInit = 0;
    std::size_t innerLoop = 0;
    std::size_t output = 0;
    std::size_t outerUpdate = 0;
    std::size_t accumulatorUpdate = 0;
    std::size_t innerUpdate = 0;
};

const MirExpr* scalarAssignment(const MirStmt& stmt, std::string& target) {
    if (stmt.kind == MirStmtKind::Local && stmt.local.type.isScalar() &&
        stmt.local.init && stmt.local.init->kind == MirInitKind::Expr &&
        stmt.local.init->expr) {
        target = stmt.local.name;
        return stmt.local.init->expr.get();
    }
    if (stmt.kind == MirStmtKind::Store && stmt.address &&
        stmt.address->indices.empty() && stmt.expr) {
        target = stmt.address->name;
        return stmt.expr.get();
    }
    return nullptr;
}

const MirExpr* strictIncreasingBound(const MirStmt& loop,
                                     const std::string& induction) {
    if (!loop.condition || loop.condition->kind != MirExprKind::Binary ||
        loop.condition->operands.size() != 2) {
        return nullptr;
    }
    if (loop.condition->op == "<" &&
        isLoadOf(loop.condition->operands[0].get(), induction)) {
        return loop.condition->operands[1].get();
    }
    if (loop.condition->op == ">" &&
        isLoadOf(loop.condition->operands[1].get(), induction)) {
        return loop.condition->operands[0].get();
    }
    return nullptr;
}

void collectLoadAddresses(const MirExpr* expr,
                          std::vector<const MirAddress*>& addresses) {
    if (!expr) return;
    if (expr->kind == MirExprKind::Load && expr->address &&
        !expr->address->indices.empty()) {
        addresses.push_back(expr->address.get());
    }
    if (expr->address) {
        for (const MirExprPtr& index : expr->address->indices) {
            collectLoadAddresses(index.get(), addresses);
        }
    }
    for (const MirExprPtr& operand : expr->operands) {
        collectLoadAddresses(operand.get(), addresses);
    }
}

bool exactIntegerText(const std::string& text, std::int64_t& value) {
    if (text.empty()) return false;
    errno = 0;
    char* end = nullptr;
    long long parsed = std::strtoll(text.c_str(), &end, 0);
    if (errno != 0 || end == text.c_str() || *end != '\0') return false;
    value = static_cast<std::int64_t>(parsed);
    return true;
}

bool outerLowerBoundsInner(const MirStmt& outer, const MirExpr& innerBound) {
    auto lower = outer.metadata.find("lower");
    if (lower == outer.metadata.end()) return false;
    const std::string bound = exprSummary(innerBound);
    if (lower->second == bound) return true;
    std::int64_t lowerValue = 0;
    std::int64_t boundValue = 0;
    return exactIntegerText(lower->second, lowerValue) &&
           exactIntegerText(bound, boundValue) && lowerValue >= boundValue;
}

bool outputPartitionedByOuter(const MirAddress& output,
                              const std::string& outer) {
    for (const MirExprPtr& index : output.indices) {
        std::int64_t coefficient = 0;
        std::int64_t offset = 0;
        if (affineInductionIndex(*index, outer, coefficient, offset) &&
            coefficient != 0 &&
            coefficient > -static_cast<std::int64_t>(UINT64_C(1) << 32) &&
            coefficient < static_cast<std::int64_t>(UINT64_C(1) << 32)) {
            return true;
        }
    }
    return false;
}

bool jamAccessDisjoint(const MirAddress& load, const MirAddress& output,
                       const MirStmt& outer, const std::string& outerName,
                       const std::string& innerName,
                       const MirExpr& innerBound,
                       const std::set<std::string>& arrayParameters) {
    if (load.name != output.name) {
        return arrayParameters.count(load.name) == 0 &&
               arrayParameters.count(output.name) == 0;
    }
    if (load.indices.size() != output.indices.size()) return false;
    bool boundBelowOuter = outerLowerBoundsInner(outer, innerBound);
    const std::string* boundName = scalarLoadName(&innerBound);
    for (std::size_t dimension = 0; dimension < load.indices.size();
         ++dimension) {
        const MirExpr& loadIndex = *load.indices[dimension];
        const MirExpr& outputIndex = *output.indices[dimension];
        if (isScalarConst(loadIndex) && isScalarConst(outputIndex) &&
            intValue(loadIndex) != intValue(outputIndex)) {
            return true;
        }

        std::int64_t innerCoefficient = 0;
        std::int64_t loadOffset = 0;
        if (!affineInductionIndex(loadIndex, innerName, innerCoefficient,
                                  loadOffset) ||
            innerCoefficient != 1) {
            continue;
        }

        std::int64_t outputCoefficient = 0;
        std::int64_t outputOffset = 0;
        if (boundBelowOuter &&
            affineInductionIndex(outputIndex, outerName, outputCoefficient,
                                 outputOffset) &&
            outputCoefficient == 1 && loadOffset == outputOffset) {
            return true;
        }
        if (exprSummary(outputIndex) == exprSummary(innerBound) &&
            loadOffset == 0) {
            return true;
        }
        if (boundName &&
            affineInductionIndex(outputIndex, *boundName, outputCoefficient,
                                 outputOffset) &&
            outputCoefficient == 1 && loadOffset == outputOffset) {
            return true;
        }
    }
    return false;
}

bool ignoredStructuralStmt(const MirStmt& stmt) {
    return stmt.kind == MirStmtKind::Nop;
}

bool expressionStableAcrossBody(const MirExpr& expression,
                                const MirStmt& body) {
    std::set<std::string> reads;
    std::set<std::string> bodyReads;
    std::set<std::string> bodyWrites;
    collectExprReads(expression, reads);
    collectStmtReadsWrites(body, bodyReads, bodyWrites);
    return std::none_of(reads.begin(), reads.end(),
                        [&](const std::string& name) {
                            return bodyWrites.count(name) != 0;
                        });
}

bool findUniqueLoopRole(const std::vector<MirStmtPtr>& statements,
                        std::size_t& index) {
    bool found = false;
    for (std::size_t i = 0; i < statements.size(); ++i) {
        if (statements[i]->kind != MirStmtKind::While) continue;
        if (found) return false;
        found = true;
        index = i;
    }
    return found;
}

bool proveJamReduction(MirStmt& outer, JamReductionMatch& match,
                       const std::set<std::string>& arrayParameters) {
    if (outer.kind != MirStmtKind::While ||
        outer.metadata["canonical"] != "true" ||
        outer.metadata["step"] != "1" || !outer.body ||
        outer.body->kind != MirStmtKind::Block || stmtHasCall(*outer.body) ||
        stmtHasBreakOrContinue(*outer.body)) {
        return false;
    }
    match.outer = outer.metadata["induction"];
    match.outerBound = strictIncreasingBound(outer, match.outer);
    if (match.outer.empty() || !match.outerBound ||
        exprHasSideEffects(*match.outerBound)) {
        return false;
    }

    std::vector<MirStmtPtr>& outerBody = outer.body->statements;
    if (!findUniqueLoopRole(outerBody, match.innerLoop)) return false;
    MirStmt& inner = *outerBody[match.innerLoop];
    if (inner.metadata["canonical"] != "true" ||
        inner.metadata["step"] != "1" || !inner.body ||
        inner.body->kind != MirStmtKind::Block) {
        return false;
    }
    match.inner = inner.metadata["induction"];
    match.innerBound = strictIncreasingBound(inner, match.inner);
    if (match.inner.empty() || !match.innerBound ||
        exprHasSideEffects(*match.innerBound) ||
        exprReadsName(match.innerBound, match.outer) ||
        !expressionStableAcrossBody(*match.outerBound, *outer.body) ||
        !expressionStableAcrossBody(*match.innerBound, *outer.body)) {
        return false;
    }

    bool foundOuterUpdate = false;
    bool foundInnerInit = false;
    for (std::size_t i = 0; i < outerBody.size(); ++i) {
        std::string target;
        const MirExpr* assigned = scalarAssignment(*outerBody[i], target);
        std::string step;
        if (assigned && target == match.outer &&
            matchStepExpr(assigned, match.outer, step) && step == "1") {
            if (foundOuterUpdate) return false;
            foundOuterUpdate = true;
            match.outerUpdate = i;
        }
        if (i < match.innerLoop && assigned && target == match.inner) {
            if (foundInnerInit || exprHasSideEffects(*assigned) ||
                exprReadsName(assigned, match.outer)) {
                return false;
            }
            foundInnerInit = true;
            match.innerInit = i;
        }
    }
    if (!foundOuterUpdate || !foundInnerInit ||
        match.outerUpdate <= match.innerLoop) {
        return false;
    }

    std::vector<MirStmtPtr>& innerBody = inner.body->statements;
    bool foundInnerUpdate = false;
    bool foundAccumulatorUpdate = false;
    for (std::size_t i = 0; i < innerBody.size(); ++i) {
        std::string target;
        const MirExpr* assigned = scalarAssignment(*innerBody[i], target);
        std::string step;
        if (assigned && target == match.inner &&
            matchStepExpr(assigned, match.inner, step) && step == "1") {
            if (foundInnerUpdate ||
                innerBody[i]->kind != MirStmtKind::Store) {
                return false;
            }
            foundInnerUpdate = true;
            match.innerUpdate = i;
            continue;
        }
        if (assigned && innerBody[i]->kind == MirStmtKind::Store &&
            exprReadsName(assigned, target)) {
            if (foundAccumulatorUpdate || target == match.outer ||
                target == match.inner || assigned->type.scalar != ScalarKind::Int ||
                !assigned->type.isScalar()) {
                return false;
            }
            foundAccumulatorUpdate = true;
            match.accumulator = target;
            match.accumulatorUpdate = i;
            continue;
        }
        if (!ignoredStructuralStmt(*innerBody[i])) return false;
    }
    if (!foundInnerUpdate || !foundAccumulatorUpdate ||
        match.accumulatorUpdate >= match.innerUpdate ||
        scalarStoreCount(*inner.body, match.accumulator) != 1) {
        return false;
    }

    bool foundAccumulatorInit = false;
    bool foundOutput = false;
    for (std::size_t i = 0; i < outerBody.size(); ++i) {
        if (i == match.innerLoop || i == match.innerInit ||
            i == match.outerUpdate) {
            continue;
        }
        std::string target;
        const MirExpr* assigned = scalarAssignment(*outerBody[i], target);
        if (i < match.innerLoop && assigned &&
            target == match.accumulator) {
            if (foundAccumulatorInit || exprHasSideEffects(*assigned)) return false;
            foundAccumulatorInit = true;
            match.accumulatorInit = i;
            continue;
        }
        MirStmt& candidate = *outerBody[i];
        if (i > match.innerLoop && i < match.outerUpdate &&
            candidate.kind == MirStmtKind::Store && candidate.address &&
            !candidate.address->indices.empty() && candidate.expr &&
            exprReadsName(candidate.expr.get(), match.accumulator) &&
            !exprHasSideEffects(*candidate.expr) &&
            !addressHasSideEffects(*candidate.address)) {
            if (foundOutput) return false;
            foundOutput = true;
            match.output = i;
            continue;
        }
        if (!ignoredStructuralStmt(candidate)) return false;
    }
    if (!foundAccumulatorInit || !foundOutput) {
        return false;
    }

    MirStmt& accumulatorInit = *outerBody[match.accumulatorInit];
    MirStmt& output = *outerBody[match.output];
    const MirExpr* accumulatorInitialValue = nullptr;
    std::string target;
    accumulatorInitialValue =
        scalarAssignment(accumulatorInit, target);
    if (!accumulatorInitialValue || target != match.accumulator ||
        !output.address || !output.expr ||
        !outputPartitionedByOuter(*output.address, match.outer) ||
        exprReadsName(accumulatorInitialValue, match.inner) ||
        exprReadsName(accumulatorInitialValue, match.accumulator) ||
        exprReadsName(output.expr.get(), match.inner)) {
        return false;
    }
    std::string innerTarget;
    const MirExpr* innerInitialValue =
        scalarAssignment(*outerBody[match.innerInit], innerTarget);
    if (!innerInitialValue || innerTarget != match.inner ||
        exprReadsName(innerInitialValue, match.accumulator) ||
        exprReadsName(match.innerBound, match.accumulator) ||
        !expressionStableAcrossBody(*innerInitialValue, *outer.body)) {
        return false;
    }
    for (const MirExprPtr& index : output.address->indices) {
        if (exprReadsName(index.get(), match.accumulator)) return false;
    }

    std::vector<const MirAddress*> initialLoads;
    std::vector<const MirAddress*> outputLoads;
    std::vector<const MirAddress*> reductionLoads;
    collectLoadAddresses(accumulatorInitialValue, initialLoads);
    collectLoadAddresses(output.expr.get(), outputLoads);
    collectLoadAddresses(
        innerBody[match.accumulatorUpdate]->expr.get(), reductionLoads);
    if (initialLoads.size() != 1 || !outputLoads.empty() ||
        !sameVectorAddress(*initialLoads.front(), *output.address)) {
        return false;
    }
    for (const MirAddress* load : reductionLoads) {
        if (!jamAccessDisjoint(*load, *output.address, outer, match.outer,
                               match.inner, *match.innerBound,
                               arrayParameters)) {
            return false;
        }
    }

    std::set<std::string> innerReads;
    std::set<std::string> innerWrites;
    collectStmtReadsWrites(*inner.body, innerReads, innerWrites);
    for (const std::string& written : innerWrites) {
        if (written != match.accumulator && written != match.inner) {
            return false;
        }
        if (exprReadsName(match.innerBound, written)) return false;
    }
    return outerLowerBoundsInner(outer, *match.innerBound);
}

std::string freshAccumulator(std::set<std::string>& usedNames,
                             std::size_t& nextId) {
    std::string result;
    do {
        result = "__mc_jam_acc_" + std::to_string(nextId++);
    } while (usedNames.count(result) != 0);
    usedNames.insert(result);
    return result;
}

bool applyJamReduction(MirStmt& outer, const JamReductionMatch& match,
                       std::set<std::string>& usedNames,
                       std::size_t& nextId) {
    std::string secondAccumulator = freshAccumulator(usedNames, nextId);
    SourceLocation loc = outer.loc;
    MirExprPtr outerBound = cloneMirExpr(*match.outerBound);
    MirExprPtr nextOuter = makeBinaryExpr(
        loc, "+", makeScalarLoad(loc, match.outer, Type::intType()),
        makeIntConst(loc, 1));
    std::unordered_map<std::string, MirExprPtr> outerReplacement;
    outerReplacement[match.outer] = cloneMirExpr(*nextOuter);
    std::unordered_map<std::string, MirExprPtr> secondReplacement;
    secondReplacement[match.outer] = cloneMirExpr(*nextOuter);
    secondReplacement[match.accumulator] =
        makeScalarLoad(loc, secondAccumulator, Type::intType());

    MirStmtPtr tail = cloneMirStmt(outer);
    auto mainLoop = std::make_unique<MirStmt>(std::move(outer));
    std::vector<MirStmtPtr>& statements = mainLoop->body->statements;
    const MirExpr* initialValue = nullptr;
    std::string initialTarget;
    initialValue =
        scalarAssignment(*statements[match.accumulatorInit], initialTarget);
    MirStmtPtr firstInit = std::move(statements[match.accumulatorInit]);
    MirStmtPtr sharedInnerInit = std::move(statements[match.innerInit]);
    MirStmtPtr jammedInner = std::move(statements[match.innerLoop]);
    MirStmtPtr firstOutput = std::move(statements[match.output]);

    auto secondInit = std::make_unique<MirStmt>();
    secondInit->kind = MirStmtKind::Local;
    secondInit->loc = loc;
    secondInit->local.loc = loc;
    secondInit->local.name = secondAccumulator;
    secondInit->local.type = Type::intType();
    secondInit->local.init = std::make_unique<MirInit>();
    secondInit->local.init->kind = MirInitKind::Expr;
    secondInit->local.init->loc = firstInit->loc;
    secondInit->local.init->expr =
        substituteExpr(*initialValue, outerReplacement);

    MirStmtPtr secondUpdate =
        cloneMirStmt(*jammedInner->body->statements[match.accumulatorUpdate]);
    secondUpdate->address->name = secondAccumulator;
    substituteScalarExpressions(*secondUpdate, secondReplacement);
    jammedInner->body->statements.insert(
        jammedInner->body->statements.begin() +
            static_cast<std::ptrdiff_t>(match.accumulatorUpdate + 1),
        std::move(secondUpdate));

    MirStmtPtr secondOutput = cloneMirStmt(*firstOutput);
    substituteScalarExpressions(*secondOutput, secondReplacement);
    MirStmtPtr restoreAccumulator = makeScalarStore(
        loc, match.accumulator, Type::intType(),
        makeScalarLoad(loc, secondAccumulator, Type::intType()));
    restoreAccumulator->metadata["unroll_jam_restore"] =
        "second-iteration-accumulator";
    MirStmtPtr updateByTwo = makeScalarStore(
        loc, match.outer, Type::intType(),
        makeBinaryExpr(loc, "+",
                       makeScalarLoad(loc, match.outer, Type::intType()),
                       makeIntConst(loc, 2)));

    statements.clear();
    statements.push_back(std::move(firstInit));
    statements.push_back(std::move(secondInit));
    statements.push_back(std::move(sharedInnerInit));
    statements.push_back(std::move(jammedInner));
    statements.push_back(std::move(firstOutput));
    statements.push_back(std::move(secondOutput));
    statements.push_back(std::move(restoreAccumulator));
    statements.push_back(std::move(updateByTwo));
    MirExprPtr firstIterationExists = makeBinaryExpr(
        loc, "<", makeScalarLoad(loc, match.outer, Type::intType()),
        cloneMirExpr(*outerBound));
    MirExprPtr secondIterationExists = makeBinaryExpr(
        loc, "<", std::move(nextOuter), std::move(outerBound));
    mainLoop->condition = makeBinaryExpr(
        loc, "&&", std::move(firstIterationExists),
        std::move(secondIterationExists));
    mainLoop->metadata["unroll_jam"] = "2-main";
    mainLoop->metadata["unroll_jam_proof"] =
        "semantic-roles-affine-disjoint-v2";
    tail->metadata["unroll_jam"] = "2-tail";

    MirStmt replacement;
    replacement.kind = MirStmtKind::Block;
    replacement.loc = loc;
    replacement.metadata["unroll_jam"] = "2-main-tail";
    replacement.metadata["unroll_jam_proof"] =
        "semantic-roles-affine-disjoint-v2";
    replacement.statements.push_back(std::move(mainLoop));
    replacement.statements.push_back(std::move(tail));
    outer = std::move(replacement);
    return true;
}

bool tryUnrollAndJamReduction(MirStmt& outer,
                              std::set<std::string>& usedNames,
                              std::size_t& nextId,
                              const std::set<std::string>& arrayParameters) {
    JamReductionMatch match;
    return proveJamReduction(outer, match, arrayParameters) &&
           applyJamReduction(outer, match, usedNames, nextId);
}

bool unrollAndJamStmt(MirStmt& stmt, std::set<std::string>& usedNames,
                      std::size_t& nextId,
                      const std::set<std::string>& arrayParameters) {
    bool changed = false;
    if (stmt.thenStmt) {
        changed |= unrollAndJamStmt(*stmt.thenStmt, usedNames, nextId,
                                    arrayParameters);
    }
    if (stmt.elseStmt) {
        changed |= unrollAndJamStmt(*stmt.elseStmt, usedNames, nextId,
                                    arrayParameters);
    }
    if (stmt.body) {
        changed |=
            unrollAndJamStmt(*stmt.body, usedNames, nextId, arrayParameters);
    }
    for (MirStmtPtr& child : stmt.statements) {
        changed |= unrollAndJamStmt(*child, usedNames, nextId, arrayParameters);
    }
    changed |=
        tryUnrollAndJamReduction(stmt, usedNames, nextId, arrayParameters);
    return changed;
}

class UnrollAndJamPass final : public MirPass {
public:
    std::string name() const override { return "unroll-and-jam"; }

    bool run(MirModule& module) override {
        bool changed = false;
        for (MirFunction& function : module.functions) {
            if (!function.body) continue;
            std::set<std::string> usedNames;
            std::set<std::string> arrayParameters;
            collectFunctionLocalNames(*function.body, usedNames);
            for (const MirDecl& global : module.globals) {
                usedNames.insert(global.name);
            }
            for (const ParameterInfo& parameter : function.params) {
                usedNames.insert(parameter.name);
                if (parameter.type.isArray()) {
                    arrayParameters.insert(parameter.name);
                }
            }
            std::size_t nextId = 0;
            changed |= unrollAndJamStmt(*function.body, usedNames, nextId,
                                        arrayParameters);
        }
        return changed;
    }
};

}  // namespace

MC_DEFINE_MIR_PASS_FACTORY(UnrollAndJamPass)

}  // namespace mc::mir_detail
