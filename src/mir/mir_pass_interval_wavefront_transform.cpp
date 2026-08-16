#include "mir_pass_interval_wavefront_internal.h"

#include "parallel_config.h"

namespace mc::mir_detail {
namespace {

using interval_wavefront::IntervalNest;
using interval_wavefront::proveIntervalNest;

std::string freshName(std::set<std::string>& names,
                      const std::string& stem) {
    std::string candidate = stem;
    std::size_t suffix = 0;
    while (names.count(candidate) != 0) {
        candidate = stem + "_" + std::to_string(++suffix);
    }
    names.insert(candidate);
    return candidate;
}

void renameExpression(MirExpr* expression,
                      const std::unordered_map<std::string, std::string>& names);

void renameAddress(MirAddress* address,
                   const std::unordered_map<std::string, std::string>& names) {
    if (!address) return;
    if (address->indices.empty()) {
        auto found = names.find(address->name);
        if (found != names.end()) address->name = found->second;
    }
    for (MirExprPtr& index : address->indices) {
        renameExpression(index.get(), names);
    }
}

void renameExpression(
    MirExpr* expression,
    const std::unordered_map<std::string, std::string>& names) {
    if (!expression) return;
    renameAddress(expression->address.get(), names);
    for (MirExprPtr& operand : expression->operands) {
        renameExpression(operand.get(), names);
    }
}

void renameStatement(MirStmt& statement,
                     const std::unordered_map<std::string, std::string>& names) {
    auto local = names.find(statement.local.name);
    if (local != names.end()) statement.local.name = local->second;
    auto renameInitializer = [&](MirInit* initializer, auto&& self) -> void {
        if (!initializer) return;
        renameExpression(initializer->expr.get(), names);
        for (MirInitPtr& child : initializer->children) {
            self(child.get(), self);
        }
    };
    renameInitializer(statement.local.init.get(), renameInitializer);
    renameAddress(statement.address.get(), names);
    renameAddress(statement.sourceAddress.get(), names);
    renameAddress(statement.coefficientAddress.get(), names);
    renameExpression(statement.expr.get(), names);
    renameExpression(statement.secondaryExpr.get(), names);
    renameExpression(statement.condition.get(), names);
    for (MirExprPtr& operand : statement.operands) {
        renameExpression(operand.get(), names);
    }
    auto induction = statement.metadata.find("induction");
    if (induction != statement.metadata.end()) {
        auto renamed = names.find(induction->second);
        if (renamed != names.end()) induction->second = renamed->second;
    }
    if (statement.thenStmt) renameStatement(*statement.thenStmt, names);
    if (statement.elseStmt) renameStatement(*statement.elseStmt, names);
    if (statement.body) renameStatement(*statement.body, names);
    for (MirStmtPtr& child : statement.statements) {
        renameStatement(*child, names);
    }
}

MirStmtPtr makeBlock(SourceLocation location) {
    auto block = std::make_unique<MirStmt>();
    block->kind = MirStmtKind::Block;
    block->loc = location;
    return block;
}

MirStmtPtr transformIntervalNest(const IntervalNest& nest,
                                 std::set<std::string>& names) {
    const SourceLocation location = nest.outer->loc;
    constexpr std::int64_t tileSize = kIntervalDpWavefrontTileSize;
    const std::string frontier =
        freshName(names, "__macrohard_interval_frontier");
    const std::string task = freshName(names, "__macrohard_interval_task");
    const std::string rowStart =
        freshName(names, "__macrohard_interval_row_start");
    const std::string rowEnd =
        freshName(names, "__macrohard_interval_row_end");
    const std::string columnStart =
        freshName(names, "__macrohard_interval_column_start");
    const std::string columnEnd =
        freshName(names, "__macrohard_interval_column_end");
    const std::string row = freshName(names, "__macrohard_interval_row");
    const std::string column =
        freshName(names, "__macrohard_interval_column");
    std::unordered_map<std::string, std::string> renamed = {
        {nest.row, row}, {nest.column, column}};
    for (const std::string& split : nest.splitInductions) {
        renamed[split] =
            freshName(names, "__macrohard_interval_split");
    }

    MirExprPtr trip = makeBinaryExpr(
        location, "-", cloneMirExpr(*nest.upper),
        makeIntConst(location, nest.lower));
    MirExprPtr tileTrip = makeBinaryExpr(
        location, "+",
        makeBinaryExpr(
            location, "/",
            makeBinaryExpr(location, "-", cloneMirExpr(*trip),
                           makeIntConst(location, 1)),
            makeIntConst(location, tileSize)),
        makeIntConst(location, 1));
    auto transformed = makeBlock(location);
    transformed->metadata["interval_wavefront"] =
        "contained-subinterval-tiled";
    transformed->statements.push_back(makeInitializedScalarLocal(
        location, frontier, Type::intType(), makeIntConst(location, 0)));

    auto frontierLoop = std::make_unique<MirStmt>();
    frontierLoop->kind = MirStmtKind::While;
    frontierLoop->loc = location;
    frontierLoop->condition = makeBinaryExpr(
        location, "<", makeScalarLoad(location, frontier, Type::intType()),
        cloneMirExpr(*tileTrip));
    frontierLoop->metadata["canonical"] = "true";
    frontierLoop->metadata["induction"] = frontier;
    frontierLoop->metadata["lower"] = "0";
    frontierLoop->metadata["upper"] =
        exprSummary(*frontierLoop->condition->operands[1]);
    frontierLoop->metadata["step"] = "1";
    frontierLoop->metadata["bound_op"] = "<";
    frontierLoop->metadata["interval_wavefront"] = "distance-frontier";
    frontierLoop->metadata["interval_wavefront_tile"] =
        std::to_string(tileSize);
    frontierLoop->body = makeBlock(location);
    frontierLoop->body->statements.push_back(makeInitializedScalarLocal(
        location, task, Type::intType(), makeIntConst(location, 0)));

    auto taskLoop = std::make_unique<MirStmt>();
    taskLoop->kind = MirStmtKind::While;
    taskLoop->loc = location;
    taskLoop->condition = makeBinaryExpr(
        location, "<", makeScalarLoad(location, task, Type::intType()),
        cloneMirExpr(*tileTrip));
    taskLoop->metadata["canonical"] = "true";
    taskLoop->metadata["induction"] = task;
    taskLoop->metadata["lower"] = "0";
    taskLoop->metadata["upper"] = exprSummary(*trip);
    taskLoop->metadata["step"] = "1";
    taskLoop->metadata["bound_op"] = "<";
    taskLoop->metadata["parallel_wavefront_proof"] =
        "contained-strict-subinterval";
    taskLoop->metadata["parallel_wavefront_barrier"] = "true";
    taskLoop->metadata["parallel_wavefront_tile"] =
        std::to_string(tileSize);
    taskLoop->metadata["parallel_threads"] =
        std::to_string(kBarrierParallelThreadCount);
    taskLoop->body = makeBlock(location);
    taskLoop->body->statements.push_back(
        makeUninitializedLocal(location, rowStart, Type::intType()));
    taskLoop->body->statements.push_back(
        makeUninitializedLocal(location, rowEnd, Type::intType()));
    taskLoop->body->statements.push_back(
        makeUninitializedLocal(location, columnStart, Type::intType()));
    taskLoop->body->statements.push_back(
        makeUninitializedLocal(location, columnEnd, Type::intType()));
    taskLoop->body->statements.push_back(
        makeUninitializedLocal(location, row, Type::intType()));
    taskLoop->body->statements.push_back(
        makeUninitializedLocal(location, column, Type::intType()));
    for (const std::string& split : nest.splitInductions) {
        if (nest.externallyDeclaredSplits.count(split) == 0) continue;
        taskLoop->body->statements.push_back(makeUninitializedLocal(
            location, renamed.at(split), Type::intType()));
    }
    taskLoop->body->statements.push_back(makeScalarStore(
        location, rowStart, Type::intType(),
        makeBinaryExpr(
            location, "+",
            makeBinaryExpr(location, "*",
                           makeScalarLoad(location, task, Type::intType()),
                           makeIntConst(location, tileSize)),
            makeIntConst(location, nest.lower))));
    taskLoop->body->statements.push_back(makeScalarStore(
        location, rowEnd, Type::intType(),
        makeBinaryExpr(location, "+",
                       makeScalarLoad(location, rowStart, Type::intType()),
                       makeIntConst(location, tileSize))));
    auto clampRowEnd = std::make_unique<MirStmt>();
    clampRowEnd->kind = MirStmtKind::If;
    clampRowEnd->loc = location;
    clampRowEnd->condition = makeBinaryExpr(
        location, ">", makeScalarLoad(location, rowEnd, Type::intType()),
        cloneMirExpr(*nest.upper));
    clampRowEnd->thenStmt = makeScalarStore(
        location, rowEnd, Type::intType(), cloneMirExpr(*nest.upper));
    taskLoop->body->statements.push_back(std::move(clampRowEnd));
    taskLoop->body->statements.push_back(makeScalarStore(
        location, columnStart, Type::intType(),
        makeBinaryExpr(
            location, "+",
            makeBinaryExpr(
                location, "*",
                makeBinaryExpr(
                    location, "+",
                    makeScalarLoad(location, task, Type::intType()),
                    makeScalarLoad(location, frontier, Type::intType())),
                makeIntConst(location, tileSize)),
            makeIntConst(location, nest.lower))));
    taskLoop->body->statements.push_back(makeScalarStore(
        location, columnEnd, Type::intType(),
        makeBinaryExpr(location, "+",
                       makeScalarLoad(location, columnStart, Type::intType()),
                       makeIntConst(location, tileSize))));
    auto clampColumnEnd = std::make_unique<MirStmt>();
    clampColumnEnd->kind = MirStmtKind::If;
    clampColumnEnd->loc = location;
    clampColumnEnd->condition = makeBinaryExpr(
        location, ">", makeScalarLoad(location, columnEnd, Type::intType()),
        cloneMirExpr(*nest.upper));
    clampColumnEnd->thenStmt = makeScalarStore(
        location, columnEnd, Type::intType(), cloneMirExpr(*nest.upper));
    taskLoop->body->statements.push_back(std::move(clampColumnEnd));
    taskLoop->body->statements.push_back(makeScalarStore(
        location, row, Type::intType(),
        makeBinaryExpr(location, "-",
                       makeScalarLoad(location, rowEnd, Type::intType()),
                       makeIntConst(location, 1))));

    auto cell = makeBlock(location);
    for (const MirStmtPtr& statement : nest.inner->body->statements) {
        if (statement.get() == nest.innerLatch) continue;
        MirStmtPtr cloned = cloneMirStmt(*statement);
        renameStatement(*cloned, renamed);
        cell->statements.push_back(std::move(cloned));
    }
    auto columnLoop = std::make_unique<MirStmt>();
    columnLoop->kind = MirStmtKind::While;
    columnLoop->loc = location;
    columnLoop->condition = makeBinaryExpr(
        location, "<", makeScalarLoad(location, column, Type::intType()),
        makeScalarLoad(location, columnEnd, Type::intType()));
    columnLoop->body = std::move(cell);
    columnLoop->body->statements.push_back(makeScalarStore(
        location, column, Type::intType(),
        makeBinaryExpr(location, "+",
                       makeScalarLoad(location, column, Type::intType()),
                       makeIntConst(location, 1))));

    auto rowLoop = std::make_unique<MirStmt>();
    rowLoop->kind = MirStmtKind::While;
    rowLoop->loc = location;
    rowLoop->condition = makeBinaryExpr(
        location, ">=", makeScalarLoad(location, row, Type::intType()),
        makeScalarLoad(location, rowStart, Type::intType()));
    rowLoop->body = makeBlock(location);
    rowLoop->body->statements.push_back(makeScalarStore(
        location, column, Type::intType(),
        makeScalarLoad(location, columnStart, Type::intType())));
    auto clampColumnStart = std::make_unique<MirStmt>();
    clampColumnStart->kind = MirStmtKind::If;
    clampColumnStart->loc = location;
    clampColumnStart->condition = makeBinaryExpr(
        location, "<=", makeScalarLoad(location, column, Type::intType()),
        makeScalarLoad(location, row, Type::intType()));
    clampColumnStart->thenStmt = makeScalarStore(
        location, column, Type::intType(),
        makeBinaryExpr(location, "+",
                       makeScalarLoad(location, row, Type::intType()),
                       makeIntConst(location, 1)));
    rowLoop->body->statements.push_back(std::move(clampColumnStart));
    rowLoop->body->statements.push_back(std::move(columnLoop));
    rowLoop->body->statements.push_back(makeScalarStore(
        location, row, Type::intType(),
        makeBinaryExpr(location, "-",
                       makeScalarLoad(location, row, Type::intType()),
                       makeIntConst(location, 1))));
    auto validTile = std::make_unique<MirStmt>();
    validTile->kind = MirStmtKind::If;
    validTile->loc = location;
    validTile->condition = makeBinaryExpr(
        location, "<",
        makeScalarLoad(location, columnStart, Type::intType()),
        cloneMirExpr(*nest.upper));
    validTile->thenStmt = std::move(rowLoop);
    taskLoop->body->statements.push_back(std::move(validTile));
    taskLoop->body->statements.push_back(makeScalarStore(
        location, task, Type::intType(),
        makeBinaryExpr(location, "+",
                       makeScalarLoad(location, task, Type::intType()),
                       makeIntConst(location, 1))));
    frontierLoop->body->statements.push_back(std::move(taskLoop));
    frontierLoop->body->statements.push_back(makeScalarStore(
        location, frontier, Type::intType(),
        makeBinaryExpr(location, "+",
                       makeScalarLoad(location, frontier, Type::intType()),
                       makeIntConst(location, 1))));
    transformed->statements.push_back(std::move(frontierLoop));
    transformed->statements.push_back(makeScalarStore(
        location, nest.row, Type::intType(),
        makeIntConst(location, nest.lower - 1)));
    if (nest.columnDeclaredOutside) {
        transformed->statements.push_back(makeScalarStore(
            location, nest.column, Type::intType(), cloneMirExpr(*nest.upper)));
    }
    for (const std::string& split : nest.splitInductions) {
        if (nest.externallyDeclaredSplits.count(split) == 0) continue;
        transformed->statements.push_back(makeScalarStore(
            location, split, Type::intType(),
            makeBinaryExpr(location, "-", cloneMirExpr(*nest.upper),
                           makeIntConst(location, 1))));
    }

    MirExprPtr profitable = makeBinaryExpr(
        location, ">", cloneMirExpr(*nest.upper),
        makeIntConst(location, nest.lower + 1));
    foldExpr(profitable);
    bool constant = false;
    if (constBool(*profitable, constant)) {
        return constant ? std::move(transformed) : cloneMirStmt(*nest.outer);
    }
    auto version = std::make_unique<MirStmt>();
    version->kind = MirStmtKind::If;
    version->loc = location;
    version->condition = std::move(profitable);
    version->thenStmt = std::move(transformed);
    version->elseStmt = cloneMirStmt(*nest.outer);
    version->metadata["interval_wavefront"] = "nonempty-version";
    return version;
}

bool transformBlock(MirStmt& block, MirFunction& function,
                    const std::set<std::string>& globals,
                    const std::set<std::string>& distinctPairs,
                    std::set<std::string>& names) {
    bool changed = false;
    if (block.kind == MirStmtKind::Block) {
        for (std::size_t index = 0; index < block.statements.size(); ++index) {
            MirStmt& statement = *block.statements[index];
            if (statement.kind == MirStmtKind::While && index > 0) {
                IntervalNest nest;
                if (proveIntervalNest(*block.statements[index - 1], statement,
                                      function, globals, distinctPairs, nest)) {
                    block.statements[index] = transformIntervalNest(nest, names);
                    changed = true;
                    continue;
                }
            }
            changed |= transformBlock(statement, function, globals,
                                      distinctPairs, names);
        }
        return changed;
    }
    if (block.thenStmt) {
        changed |= transformBlock(*block.thenStmt, function, globals,
                                  distinctPairs, names);
    }
    if (block.elseStmt) {
        changed |= transformBlock(*block.elseStmt, function, globals,
                                  distinctPairs, names);
    }
    if (block.body) {
        changed |= transformBlock(*block.body, function, globals, distinctPairs,
                                  names);
    }
    return changed;
}

class IntervalDpWavefrontPass final : public MirPass {
public:
    std::string name() const override { return "interval-dp-wavefront"; }

    bool run(MirModule& module) override {
        bool changed = false;
        std::set<std::string> globals;
        for (const MirDecl& global : module.globals) globals.insert(global.name);
        std::set<std::string> reservedNames = globals;
        for (const MirFunction& function : module.functions) {
            reservedNames.insert(function.name);
        }
        const auto distinct = computeDistinctArrayParameterPairs(module);
        static const std::set<std::string> noDistinctPairs;
        for (MirFunction& function : module.functions) {
            if (!function.body) continue;
            std::set<std::string> names = reservedNames;
            collectFunctionLocalNames(*function.body, names);
            for (const ParameterInfo& parameter : function.params) {
                names.insert(parameter.name);
            }
            auto pairs = distinct.find(function.name);
            changed |= transformBlock(
                *function.body, function, globals,
                pairs == distinct.end() ? noDistinctPairs : pairs->second,
                names);
        }
        return changed;
    }
};

}  // namespace

MC_DEFINE_MIR_PASS_FACTORY(IntervalDpWavefrontPass)

}  // namespace mc::mir_detail
