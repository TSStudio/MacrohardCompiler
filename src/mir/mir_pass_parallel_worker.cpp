#include "mir_pass_support.h"

namespace mc::mir_detail {

namespace {

constexpr std::size_t kReductionUnroll = 2;

void renameScalarExpr(MirExprPtr& expression, const std::string& from,
                      const std::string& to);

void renameScalarAddress(MirAddress* address, const std::string& from,
                         const std::string& to) {
    if (!address) return;
    if (address->name == from && address->indices.empty()) address->name = to;
    for (MirExprPtr& index : address->indices) {
        renameScalarExpr(index, from, to);
    }
}

void renameScalarExpr(MirExprPtr& expression, const std::string& from,
                      const std::string& to) {
    if (!expression) return;
    renameScalarAddress(expression->address.get(), from, to);
    if (expression->address) {
        for (MirExprPtr& index : expression->address->indices) {
            renameScalarExpr(index, from, to);
        }
    }
    for (MirExprPtr& operand : expression->operands) {
        renameScalarExpr(operand, from, to);
    }
}

void renameScalarInit(MirInit* init, const std::string& from,
                      const std::string& to) {
    if (!init) return;
    renameScalarExpr(init->expr, from, to);
    for (MirInitPtr& child : init->children) {
        renameScalarInit(child.get(), from, to);
    }
}

void renameScalarStmt(MirStmtPtr& statement, const std::string& from,
                      const std::string& to) {
    if (!statement) return;
    renameScalarAddress(statement->address.get(), from, to);
    renameScalarAddress(statement->sourceAddress.get(), from, to);
    renameScalarAddress(statement->coefficientAddress.get(), from, to);
    renameScalarInit(statement->local.init.get(), from, to);
    for (MirExprPtr& operand : statement->operands) {
        renameScalarExpr(operand, from, to);
    }
    for (ParameterInfo& capture : statement->captures) {
        if (capture.name == from) capture.name = to;
    }
    renameScalarExpr(statement->expr, from, to);
    renameScalarExpr(statement->secondaryExpr, from, to);
    renameScalarExpr(statement->condition, from, to);
    renameScalarStmt(statement->thenStmt, from, to);
    renameScalarStmt(statement->elseStmt, from, to);
    renameScalarStmt(statement->body, from, to);
    for (MirStmtPtr& child : statement->statements) {
        renameScalarStmt(child, from, to);
    }
}

bool matchWideReductionReturn(const MirStmt& statement,
                              std::string& accumulator) {
    if (statement.kind != MirStmtKind::Return || !statement.expr ||
        statement.expr->kind != MirExprKind::Cast ||
        statement.expr->op != "trunc" ||
        statement.expr->operands.size() != 1) {
        return false;
    }
    const MirExpr& remainder = *statement.expr->operands.front();
    if (remainder.kind != MirExprKind::Binary || remainder.op != "%" ||
        remainder.operands.size() != 2 ||
        !isScalarConst(*remainder.operands[1]) ||
        remainder.operands[1]->type.scalar != ScalarKind::Int64) {
        return false;
    }
    const std::string* name = scalarLoadName(remainder.operands[0].get());
    if (!name || remainder.operands[0]->type.scalar != ScalarKind::Int64) {
        return false;
    }
    accumulator = *name;
    return true;
}

bool isZeroI64Local(const MirStmt& statement, const std::string& name) {
    return statement.kind == MirStmtKind::Local &&
           statement.local.name == name &&
           statement.local.type.scalar == ScalarKind::Int64 &&
           statement.local.type.dims.empty() && statement.local.init &&
           statement.local.init->kind == MirInitKind::Expr &&
           statement.local.init->expr &&
           statement.local.init->expr->type.scalar == ScalarKind::Int64 &&
           isZero(*statement.local.init->expr);
}

bool unrollWideParallelReduction(MirFunction& function) {
    if (function.metadata["parallel_worker"] != "true" || !function.body ||
        function.body->kind != MirStmtKind::Block ||
        function.body->statements.size() != 3) {
        return false;
    }

    MirStmt& declaration = *function.body->statements[0];
    MirStmt& loop = *function.body->statements[1];
    MirStmt& returned = *function.body->statements[2];
    std::string accumulator;
    if (!matchWideReductionReturn(returned, accumulator) ||
        !isZeroI64Local(declaration, accumulator) ||
        loop.kind != MirStmtKind::While || !loop.body ||
        loop.body->kind != MirStmtKind::Block ||
        loop.metadata["parallel_worker_loop"] != "true" ||
        loop.metadata["parallel_reduction_op"] != "signed-mod+" ||
        loop.metadata["canonical"] != "true" ||
        loop.metadata["parallel_positive_step_guarded"] != "true" ||
        !loop.metadata["partial_unroll"].empty() || !loop.condition ||
        loop.condition->kind != MirExprKind::Binary ||
        loop.condition->op != "<" || loop.condition->operands.size() != 2 ||
        stmtHasCall(*loop.body) || stmtHasBreakOrContinue(*loop.body) ||
        scalarStoreCount(*loop.body, accumulator) != 1 ||
        statementCost(*loop.body) > 160) {
        return false;
    }

    std::set<std::string> reads;
    std::set<std::string> writes;
    collectStmtReadsWrites(*loop.body, reads, writes);
    if (reads.find(accumulator) == reads.end() ||
        writes.find(accumulator) == writes.end()) {
        return false;
    }

    const std::string induction = loop.metadata["induction"];
    const std::string step = loop.metadata["step"];
    const std::string* upperLoad =
        scalarLoadName(loop.condition->operands[1].get());
    if (induction.empty() || step.empty() || !upperLoad) return false;
    const std::string upper = *upperLoad;
    std::int64_t constantStep = 0;
    if (parseExactInt(step, constantStep) && constantStep <= 0) return false;
    if (loop.body->statements.empty()) return false;
    std::set<std::string> bodyLocals;
    collectDeclaredNames(*loop.body, bodyLocals);
    if (bodyLocals.find(induction) != bodyLocals.end() ||
        bodyLocals.find(accumulator) != bodyLocals.end()) {
        return false;
    }
    MirStmt* latch = loop.body->statements.back().get();
    std::string matchedStep;
    if (!latch || latch->kind != MirStmtKind::Store ||
        !isScalarAddressOf(latch->address.get(), induction) ||
        !matchStepExpr(latch->expr.get(), induction, matchedStep) ||
        matchedStep != step) {
        return false;
    }

    std::set<std::string> names;
    collectDeclaredNames(*function.body, names);
    for (const ParameterInfo& parameter : function.params) names.insert(parameter.name);
    std::vector<std::string> lanes = {accumulator};
    for (std::size_t lane = 1; lane < kReductionUnroll; ++lane) {
        std::string name = accumulator + "_lane" + std::to_string(lane);
        while (!names.insert(name).second) name.push_back('_');
        lanes.push_back(std::move(name));
    }
    std::vector<std::string> laneInductions = {induction};
    for (std::size_t lane = 1; lane < kReductionUnroll; ++lane) {
        std::string name = induction + "_unroll_lane" + std::to_string(lane);
        while (!names.insert(name).second) name.push_back('_');
        laneInductions.push_back(std::move(name));
    }

    for (std::size_t lane = 1; lane < lanes.size(); ++lane) {
        MirStmtPtr local = makeUninitializedLocal(loop.loc, lanes[lane],
                                                  Type::int64Type());
        local->local.init = std::make_unique<MirInit>();
        local->local.init->kind = MirInitKind::Expr;
        local->local.init->loc = loop.loc;
        local->local.init->expr = makeInt64Const(loop.loc, 0);
        function.body->statements.insert(
            function.body->statements.begin() + static_cast<std::ptrdiff_t>(lane),
            std::move(local));
    }

    // Inserting the lane locals shifts the loop and return, so reacquire them.
    MirStmt& shiftedLoop =
        *function.body->statements[kReductionUnroll];
    MirStmtPtr tailLoop = cloneMirStmt(shiftedLoop);
    MirStmtPtr first = std::move(shiftedLoop.body);
    first->statements.pop_back();
    std::vector<MirStmtPtr> iterations;
    iterations.push_back(std::move(first));
    for (std::size_t lane = 1; lane < lanes.size(); ++lane) {
        MirStmtPtr clone = cloneMirStmt(*iterations.front());
        renameScalarStmt(clone, accumulator, lanes[lane]);
        renameScalarStmt(clone, induction, laneInductions[lane]);
        iterations.push_back(std::move(clone));
    }

    shiftedLoop.body = std::make_unique<MirStmt>();
    shiftedLoop.body->kind = MirStmtKind::Block;
    shiftedLoop.body->loc = shiftedLoop.loc;
    for (std::size_t lane = 1; lane < laneInductions.size(); ++lane) {
        MirExprPtr laneOffset =
            parseExactInt(step, constantStep)
                ? makeIntConst(shiftedLoop.loc,
                               constantStep * static_cast<std::int64_t>(lane))
                : makeBinaryExpr(
                      shiftedLoop.loc, "*",
                      makeScalarLoad(shiftedLoop.loc, step, Type::intType()),
                      makeIntConst(shiftedLoop.loc,
                                   static_cast<std::int64_t>(lane)));
        MirStmtPtr local = makeUninitializedLocal(
            shiftedLoop.loc, laneInductions[lane], Type::intType());
        local->local.init = std::make_unique<MirInit>();
        local->local.init->kind = MirInitKind::Expr;
        local->local.init->loc = shiftedLoop.loc;
        local->local.init->expr = makeBinaryExpr(
            shiftedLoop.loc, "+",
            makeScalarLoad(shiftedLoop.loc, induction, Type::intType()),
            std::move(laneOffset));
        shiftedLoop.body->statements.push_back(std::move(local));
    }
    for (std::size_t lane = 0; lane < iterations.size(); ++lane) {
        iterations[lane]->metadata["parallel_reduction_unroll_lane"] =
            std::to_string(lane);
        shiftedLoop.body->statements.push_back(std::move(iterations[lane]));
    }
    MirExprPtr advance =
        parseExactInt(step, constantStep)
            ? makeIntConst(
                  shiftedLoop.loc,
                  constantStep *
                      static_cast<std::int64_t>(kReductionUnroll))
            : makeBinaryExpr(
                  shiftedLoop.loc, "*",
                  makeScalarLoad(shiftedLoop.loc, step, Type::intType()),
                  makeIntConst(shiftedLoop.loc,
                               static_cast<std::int64_t>(kReductionUnroll)));
    shiftedLoop.body->statements.push_back(makeScalarStore(
        shiftedLoop.loc, induction, Type::intType(),
        makeBinaryExpr(
            shiftedLoop.loc, "+",
            makeScalarLoad(shiftedLoop.loc, induction, Type::intType()),
            std::move(advance))));

    MirExprPtr wideStep;
    if (parseExactInt(step, constantStep)) {
        wideStep = makeInt64Const(shiftedLoop.loc, constantStep);
    } else {
        wideStep = makeCastExpr(
            shiftedLoop.loc, "sext", Type::int64Type(),
            makeScalarLoad(shiftedLoop.loc, step, Type::intType()));
    }
    shiftedLoop.condition = makeBinaryExpr(
        shiftedLoop.loc, "<",
        makeBinaryExpr(
            shiftedLoop.loc, "+",
            makeCastExpr(shiftedLoop.loc, "sext", Type::int64Type(),
                         makeScalarLoad(shiftedLoop.loc, induction,
                                        Type::intType())),
            makeBinaryExpr(shiftedLoop.loc, "*", std::move(wideStep),
                           makeInt64Const(
                               shiftedLoop.loc,
                               static_cast<std::int64_t>(kReductionUnroll - 1)))),
        makeCastExpr(shiftedLoop.loc, "sext", Type::int64Type(),
                     makeScalarLoad(shiftedLoop.loc, upper,
                                    Type::intType())));
    shiftedLoop.metadata["partial_unroll"] =
        std::to_string(kReductionUnroll) + "-wide-additive-reduction";
    tailLoop->metadata["partial_unroll"] =
        std::to_string(kReductionUnroll) + "-wide-additive-tail";

    function.body->statements.insert(
        function.body->statements.begin() +
            static_cast<std::ptrdiff_t>(kReductionUnroll + 1),
        std::move(tailLoop));

    const std::size_t returnIndex = function.body->statements.size() - 1;
    for (std::size_t lane = 1; lane < lanes.size(); ++lane) {
        function.body->statements.insert(
            function.body->statements.begin() +
                static_cast<std::ptrdiff_t>(returnIndex + lane - 1),
            makeScalarStore(
                shiftedLoop.loc, accumulator, Type::int64Type(),
                makeBinaryExpr(
                    shiftedLoop.loc, "+",
                    makeScalarLoad(shiftedLoop.loc, accumulator,
                                   Type::int64Type()),
                    makeScalarLoad(shiftedLoop.loc, lanes[lane],
                                   Type::int64Type()))));
    }
    function.metadata["parallel_reduction_unroll"] =
        std::to_string(kReductionUnroll) + "-independent-i64";
    return true;
}

}  // namespace

class ParallelOutlinePass final : public MirPass {
public:
    std::string name() const override { return "parallel-outline"; }

    bool run(MirModule& module) override {
        std::set<std::string> globals;
        std::unordered_map<std::string, Type> globalTypes;
        for (const MirDecl& global : module.globals) {
            globals.insert(global.name);
            globalTypes[global.name] = global.type;
        }
        std::vector<MirFunction> workers;
        std::size_t nextWorker = 0;
        bool changed = false;
        const std::size_t sourceFunctions = module.functions.size();
        for (std::size_t index = 0; index < sourceFunctions; ++index) {
            MirFunction& function = module.functions[index];
            std::unordered_map<std::string, Type> types = globalTypes;
            std::set<std::string> visibleGlobals = globals;
            for (const ParameterInfo& parameter : function.params) {
                types[parameter.name] = parameter.type;
                visibleGlobals.erase(parameter.name);
            }
            std::set<std::string> localNames;
            if (function.body) collectDeclaredNames(*function.body, localNames);
            for (const std::string& local : localNames) visibleGlobals.erase(local);
            if (function.body) collectFunctionTypes(*function.body, types);
            if (function.metadata["parallel_worker"] != "true") {
                std::set<std::string> noLiveAfter;
                changed |= outlineParallelChildren(function.body, function, types, visibleGlobals,
                                                   noLiveAfter, workers, nextWorker);
            }
        }
        for (MirFunction& worker : workers) module.functions.push_back(std::move(worker));
        return changed;
    }
};

bool unrollParallelWorker(MirFunction& function) {
    if (function.metadata["parallel_worker"] != "true" || !function.body ||
        function.body->kind != MirStmtKind::Block ||
        function.body->statements.size() != 2) {
        return false;
    }
    MirStmt& loop = *function.body->statements.front();
    if (loop.kind != MirStmtKind::While || !loop.body ||
        loop.body->kind != MirStmtKind::Block ||
        loop.metadata["parallel_worker_loop"] != "true" ||
        loop.metadata["canonical"] != "true" || loop.metadata["step"] != "1" ||
        !loop.metadata["partial_unroll"].empty() || !loop.condition ||
        loop.condition->kind != MirExprKind::Binary ||
        loop.condition->op != "<" || loop.condition->operands.size() != 2 ||
        stmtHasCall(*loop.body) || !stmtContainsLoop(*loop.body) ||
        statementCost(*loop.body) > 192) {
        return false;
    }

    MirStmtPtr first = std::move(loop.body);
    MirStmtPtr second = cloneMirStmt(*first);
    MirStmtPtr third = cloneMirStmt(*first);
    MirStmtPtr fourth = cloneMirStmt(*first);
    first->metadata["parallel_worker_unroll_iteration"] = "0";
    second->metadata["parallel_worker_unroll_iteration"] = "1";
    third->metadata["parallel_worker_unroll_iteration"] = "2";
    fourth->metadata["parallel_worker_unroll_iteration"] = "3";

    loop.body = std::make_unique<MirStmt>();
    loop.body->kind = MirStmtKind::Block;
    loop.body->loc = loop.loc;
    loop.body->statements.push_back(std::move(first));
    loop.body->statements.push_back(makePartialUnrollGuard(loop));
    loop.body->statements.push_back(std::move(second));
    loop.body->statements.push_back(makePartialUnrollGuard(loop));
    loop.body->statements.push_back(std::move(third));
    loop.body->statements.push_back(makePartialUnrollGuard(loop));
    loop.body->statements.push_back(std::move(fourth));
    loop.metadata["partial_unroll"] = "4-parallel-worker";
    function.metadata["parallel_worker_unroll"] = "4-guarded-sequential";
    return true;
}

class ParallelWorkerUnrollPass final : public MirPass {
public:
    std::string name() const override { return "parallel-worker-unroll"; }

    bool run(MirModule& module) override {
        bool changed = false;
        for (MirFunction& function : module.functions) {
            changed |= unrollParallelWorker(function);
        }
        return changed;
    }
};

class ParallelReductionUnrollPass final : public MirPass {
public:
    std::string name() const override { return "parallel-reduction-unroll"; }

    bool run(MirModule& module) override {
        bool changed = false;
        for (MirFunction& function : module.functions) {
            changed |= unrollWideParallelReduction(function);
        }
        return changed;
    }
};

MC_DEFINE_MIR_PASS_FACTORY(ParallelOutlinePass)
MC_DEFINE_MIR_PASS_FACTORY(ParallelWorkerUnrollPass)
MC_DEFINE_MIR_PASS_FACTORY(ParallelReductionUnrollPass)

}  // namespace mc::mir_detail
