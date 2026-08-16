#include "mir_pass_support.h"

#include "parallel_config.h"

namespace mc::mir_detail {
namespace {

struct CanonicalLoop {
    MirStmt* statement = nullptr;
    std::string induction;
    const MirExpr* upper = nullptr;
};

struct TriangularCell {
    MirStmt* accumulatorInit = nullptr;
    MirStmt* reductionInit = nullptr;
    MirStmt* reductionLoop = nullptr;
    MirStmt* recurrence = nullptr;
    MirStmt* reductionLatch = nullptr;
    MirStmt* output = nullptr;
    MirStmt* columnLatch = nullptr;
    std::string accumulator;
    std::string reduction;
    const MirAddress* matrix = nullptr;
};

MirStmtPtr makeBlock(SourceLocation loc) {
    auto block = std::make_unique<MirStmt>();
    block->kind = MirStmtKind::Block;
    block->loc = loc;
    return block;
}

bool metadataIs(const MirStmt& statement, const std::string& key,
                const std::string& value) {
    const auto found = statement.metadata.find(key);
    return found != statement.metadata.end() && found->second == value;
}

bool unitLatch(const MirStmt& statement, const std::string& induction) {
    if (statement.kind != MirStmtKind::Store ||
        !isScalarAddressOf(statement.address.get(), induction)) {
        return false;
    }
    std::string step;
    return matchStepExpr(statement.expr.get(), induction, step) && step == "1";
}

void flattenStatements(MirStmt& statement, std::vector<MirStmt*>& result) {
    if (statement.kind == MirStmtKind::Nop) return;
    if (statement.kind == MirStmtKind::Block) {
        for (MirStmtPtr& child : statement.statements) {
            if (child) flattenStatements(*child, result);
        }
        return;
    }
    result.push_back(&statement);
}

bool canonicalUnitLoop(MirStmt& statement, CanonicalLoop& loop) {
    const auto induction = statement.metadata.find("induction");
    if (statement.kind != MirStmtKind::While || !statement.body ||
        !metadataIs(statement, "canonical", "true") ||
        !metadataIs(statement, "step", "1") ||
        !metadataIs(statement, "bound_op", "<") ||
        induction == statement.metadata.end() || induction->second.empty() ||
        !statement.condition ||
        statement.condition->kind != MirExprKind::Binary ||
        statement.condition->op != "<" ||
        statement.condition->operands.size() != 2 ||
        !isLoadOf(statement.condition->operands[0].get(), induction->second)) {
        return false;
    }
    loop.statement = &statement;
    loop.induction = induction->second;
    loop.upper = statement.condition->operands[1].get();
    return true;
}

const MirExpr* scalarDefinition(const MirStmt& statement,
                                const std::string& name) {
    if (statement.kind == MirStmtKind::Store &&
        isScalarAddressOf(statement.address.get(), name)) {
        return statement.expr.get();
    }
    if (statement.kind == MirStmtKind::Local && statement.local.name == name &&
        statement.local.init &&
        statement.local.init->kind == MirInitKind::Expr) {
        return statement.local.init->expr.get();
    }
    return nullptr;
}

bool matchReductionBody(MirStmt& body, const std::string& accumulator,
                        const std::string& reduction, TriangularCell& cell) {
    std::vector<MirStmt*> statements;
    flattenStatements(body, statements);
    std::set<MirStmt*> consumed;
    for (MirStmt* statement : statements) {
        if (unitLatch(*statement, reduction)) {
            if (cell.reductionLatch) return false;
            cell.reductionLatch = statement;
            consumed.insert(statement);
        }
    }
    for (MirStmt* statement : statements) {
        if (consumed.count(statement) != 0 ||
            statement->kind != MirStmtKind::Store ||
            !isScalarAddressOf(statement->address.get(), accumulator) ||
            !statement->expr || statement->expr->kind != MirExprKind::Binary ||
            statement->expr->op != "-" || statement->expr->operands.size() != 2 ||
            !isLoadOf(statement->expr->operands[0].get(), accumulator)) {
            continue;
        }
        if (cell.recurrence) return false;
        cell.recurrence = statement;
        consumed.insert(statement);
    }
    return cell.recurrence && cell.reductionLatch &&
           consumed.size() == statements.size();
}

bool matchTriangularCell(CanonicalLoop& rowLoop, const std::string& row,
                         TriangularCell& cell) {
    if (!rowLoop.statement || !rowLoop.statement->body ||
        !metadataIs(*rowLoop.statement, "lower", "0") ||
        !isLoadOf(rowLoop.upper, row)) {
        return false;
    }
    std::vector<MirStmt*> statements;
    flattenStatements(*rowLoop.statement->body, statements);
    std::set<MirStmt*> consumed;

    for (MirStmt* statement : statements) {
        if (unitLatch(*statement, rowLoop.induction)) {
            if (cell.columnLatch) return false;
            cell.columnLatch = statement;
            consumed.insert(statement);
            continue;
        }
        CanonicalLoop reductionLoop;
        if (canonicalUnitLoop(*statement, reductionLoop) &&
            metadataIs(*statement, "lower", "0") &&
            isLoadOf(reductionLoop.upper, rowLoop.induction)) {
            if (cell.reductionLoop) return false;
            cell.reductionLoop = statement;
            cell.reduction = reductionLoop.induction;
            consumed.insert(statement);
        }
    }
    if (!cell.columnLatch || !cell.reductionLoop) return false;

    for (MirStmt* statement : statements) {
        if (consumed.count(statement) == 0 &&
            scalarZeroDefinition(*statement, cell.reduction)) {
            if (cell.reductionInit) return false;
            cell.reductionInit = statement;
            consumed.insert(statement);
        }
    }

    for (MirStmt* statement : statements) {
        if (consumed.count(statement) != 0 ||
            statement->kind != MirStmtKind::Store || !statement->address ||
            !statement->address->indices.empty() || !statement->expr ||
            statement->expr->kind != MirExprKind::Load ||
            !statement->expr->address) {
            continue;
        }
        if (cell.accumulatorInit) return false;
        cell.accumulatorInit = statement;
        cell.accumulator = statement->address->name;
        cell.matrix = statement->expr->address.get();
        consumed.insert(statement);
    }

    for (MirStmt* statement : statements) {
        if (consumed.count(statement) != 0 ||
            statement->kind != MirStmtKind::Store || !statement->address ||
            !statement->expr || statement->expr->kind != MirExprKind::Binary ||
            statement->expr->op != "/" || statement->expr->operands.size() != 2 ||
            !isLoadOf(statement->expr->operands[0].get(), cell.accumulator)) {
            continue;
        }
        if (cell.output) return false;
        cell.output = statement;
        consumed.insert(statement);
    }

    if (!cell.reductionInit || !cell.accumulatorInit || !cell.output ||
        consumed.size() != statements.size() || !cell.matrix ||
        !addressHasTwoScalarIndices(*cell.matrix, row, rowLoop.induction) ||
        !sameVectorAddress(*cell.matrix, *cell.output->address)) {
        return false;
    }
    const MirAddress* diagonal =
        loadedVectorAddress(cell.output->expr->operands[1].get());
    if (!diagonal || diagonal->name != cell.matrix->name ||
        !addressHasTwoScalarIndices(*diagonal, rowLoop.induction,
                                    rowLoop.induction) ||
        !matchReductionBody(*cell.reductionLoop->body, cell.accumulator,
                            cell.reduction, cell)) {
        return false;
    }

    const MirExpr* product = cell.recurrence->expr->operands[1].get();
    if (!product || product->kind != MirExprKind::Binary ||
        product->op != "*" || product->operands.size() != 2) {
        return false;
    }
    for (int side = 0; side < 2; ++side) {
        const MirAddress* coefficient =
            loadedVectorAddress(product->operands[side].get());
        const MirAddress* source =
            loadedVectorAddress(product->operands[1 - side].get());
        std::int64_t scale = 0;
        std::int64_t offset = 0;
        if (coefficient && source && source->indices.size() == 2 &&
            coefficient->name == cell.matrix->name &&
            source->name == cell.matrix->name &&
            addressHasTwoScalarIndices(*coefficient, row, cell.reduction) &&
            isLoadOf(source->indices[0].get(), cell.reduction) &&
            affineInductionIndex(*source->indices[1], rowLoop.induction, scale,
                                 offset) &&
            scale == 1 && offset >= -1) {
            return true;
        }
    }
    return false;
}

bool matchUpperCell(CanonicalLoop& loop, const std::string& row,
                    const std::string& matrix) {
    if (!loop.statement || !loop.statement->body) return false;
    std::vector<MirStmt*> statements;
    flattenStatements(*loop.statement->body, statements);
    std::set<MirStmt*> consumed;
    MirStmt* accumulatorInit = nullptr;
    MirStmt* reductionInit = nullptr;
    MirStmt* reductionLoop = nullptr;
    MirStmt* output = nullptr;
    MirStmt* columnLatch = nullptr;
    std::string accumulator;
    std::string reduction;

    for (MirStmt* statement : statements) {
        if (unitLatch(*statement, loop.induction)) {
            if (columnLatch) return false;
            columnLatch = statement;
            consumed.insert(statement);
            continue;
        }
        CanonicalLoop inner;
        if (canonicalUnitLoop(*statement, inner) &&
            metadataIs(*statement, "lower", "0") &&
            isLoadOf(inner.upper, row)) {
            if (reductionLoop) return false;
            reductionLoop = statement;
            reduction = inner.induction;
            consumed.insert(statement);
        }
    }
    for (MirStmt* statement : statements) {
        if (consumed.count(statement) == 0 && !reduction.empty() &&
            scalarZeroDefinition(*statement, reduction)) {
            if (reductionInit) return false;
            reductionInit = statement;
            consumed.insert(statement);
        }
    }
    for (MirStmt* statement : statements) {
        if (consumed.count(statement) != 0 ||
            statement->kind != MirStmtKind::Store || !statement->address ||
            !statement->address->indices.empty() || !statement->expr ||
            statement->expr->kind != MirExprKind::Load ||
            !statement->expr->address) {
            continue;
        }
        if (accumulatorInit) return false;
        accumulatorInit = statement;
        accumulator = statement->address->name;
        consumed.insert(statement);
    }
    for (MirStmt* statement : statements) {
        if (consumed.count(statement) != 0 ||
            statement->kind != MirStmtKind::Store || !statement->address ||
            !isLoadOf(statement->expr.get(), accumulator)) {
            continue;
        }
        if (output) return false;
        output = statement;
        consumed.insert(statement);
    }
    if (!accumulatorInit || !reductionInit || !reductionLoop || !output ||
        !columnLatch || consumed.size() != statements.size() ||
        !accumulatorInit->expr->address ||
        accumulatorInit->expr->address->name != matrix ||
        !addressHasTwoScalarIndices(*accumulatorInit->expr->address, row,
                                    loop.induction) ||
        !sameVectorAddress(*accumulatorInit->expr->address, *output->address)) {
        return false;
    }

    TriangularCell reductionCell;
    if (!matchReductionBody(*reductionLoop->body, accumulator, reduction,
                            reductionCell)) {
        return false;
    }
    const MirExpr* product = reductionCell.recurrence->expr->operands[1].get();
    if (!product || product->kind != MirExprKind::Binary ||
        product->op != "*" || product->operands.size() != 2) {
        return false;
    }
    for (int side = 0; side < 2; ++side) {
        const MirAddress* lhs = loadedVectorAddress(product->operands[side].get());
        const MirAddress* rhs =
            loadedVectorAddress(product->operands[1 - side].get());
        if (lhs && rhs && lhs->name == matrix && rhs->name == matrix &&
            addressHasTwoScalarIndices(*lhs, row, reduction) &&
            addressHasTwoScalarIndices(*rhs, reduction, loop.induction)) {
            return true;
        }
    }
    return false;
}

bool removeUnitLatch(MirStmtPtr& statement, const std::string& induction) {
    if (!statement) return false;
    if (unitLatch(*statement, induction)) {
        statement->kind = MirStmtKind::Nop;
        statement->address.reset();
        statement->expr.reset();
        return true;
    }
    bool removed = false;
    if (statement->body) removed |= removeUnitLatch(statement->body, induction);
    for (MirStmtPtr& child : statement->statements) {
        removed |= removeUnitLatch(child, induction);
    }
    return removed;
}

std::string freshName(std::set<std::string>& names, std::string base) {
    while (names.count(base) != 0) base += '_';
    names.insert(base);
    return base;
}

bool transformOuterLoop(MirStmtPtr& outer, std::set<std::string>& names,
                        const std::set<std::string>& globalScalars,
                        const std::set<std::string>& shadowingNames) {
    if (!outer || !outer->body || outer->body->kind != MirStmtKind::Block ||
        !metadataIs(*outer, "lower", "0")) {
        return false;
    }
    CanonicalLoop outerInfo;
    if (!canonicalUnitLoop(*outer, outerInfo) ||
        (globalScalars.count(outerInfo.induction) != 0 &&
         shadowingNames.count(outerInfo.induction) == 0) ||
        exprHasSideEffects(*outerInfo.upper)) {
        return false;
    }
    std::set<std::string> upperReads;
    std::set<std::string> loopReads;
    std::set<std::string> loopWrites;
    collectExprReads(*outerInfo.upper, upperReads);
    collectStmtReadsWrites(*outer, loopReads, loopWrites);
    for (const std::string& read : upperReads) {
        if (loopWrites.count(read) != 0) return false;
    }

    std::vector<MirStmt*> statements;
    flattenStatements(*outer->body, statements);
    CanonicalLoop lower;
    CanonicalLoop upper;
    MirStmt* lowerInit = nullptr;
    MirStmt* upperInit = nullptr;
    MirStmt* outerLatch = nullptr;
    std::set<MirStmt*> consumed;

    for (MirStmt* statement : statements) {
        if (unitLatch(*statement, outerInfo.induction)) {
            if (outerLatch) return false;
            outerLatch = statement;
            consumed.insert(statement);
            continue;
        }
        CanonicalLoop candidate;
        if (!canonicalUnitLoop(*statement, candidate)) continue;
        if (metadataIs(*statement, "lower", "0") &&
            isLoadOf(candidate.upper, outerInfo.induction)) {
            if (lower.statement) return false;
            lower = candidate;
            consumed.insert(statement);
        } else if (metadataIs(*statement, "lower", outerInfo.induction) &&
                   sameVectorExpr(*candidate.upper, *outerInfo.upper)) {
            if (upper.statement) return false;
            upper = candidate;
            consumed.insert(statement);
        }
    }
    if (!lower.statement || !upper.statement || !outerLatch ||
        lower.induction != upper.induction) {
        return false;
    }
    for (MirStmt* statement : statements) {
        if (consumed.count(statement) != 0) continue;
        const MirExpr* value = scalarDefinition(*statement, lower.induction);
        if (!value) continue;
        if (isIntegerConstant(value, 0) && !lowerInit) {
            lowerInit = statement;
            consumed.insert(statement);
        } else if (isLoadOf(value, outerInfo.induction) && !upperInit) {
            upperInit = statement;
            consumed.insert(statement);
        }
    }
    if (!lowerInit || !upperInit || consumed.size() != statements.size()) {
        return false;
    }

    TriangularCell lowerCell;
    if (!matchTriangularCell(lower, outerInfo.induction, lowerCell)) {
        return false;
    }
    if (!matchUpperCell(upper, outerInfo.induction, lowerCell.matrix->name)) {
        return false;
    }
    auto isUnshadowedGlobal = [&](const std::string& name) {
        return globalScalars.count(name) != 0 &&
               shadowingNames.count(name) == 0;
    };
    if (isUnshadowedGlobal(lower.induction) ||
        isUnshadowedGlobal(lowerCell.reduction) ||
        isUnshadowedGlobal(lowerCell.accumulator)) {
        return false;
    }
    lowerCell.output->metadata["axis_shadow_coherence"] =
        "outside-proven-read-domain";

    const SourceLocation loc = outer->loc;
    const std::string frontier =
        freshName(names, "__mc_triangular_frontier");
    const std::string row = freshName(names, "__mc_triangular_row");
    MirExprPtr upperBound = cloneMirExpr(*outerInfo.upper);

    auto transformed = makeBlock(loc);
    auto nonempty = std::make_unique<MirStmt>();
    nonempty->kind = MirStmtKind::If;
    nonempty->loc = loc;
    nonempty->condition = makeBinaryExpr(
        loc, "<", makeIntConst(loc, 0), cloneMirExpr(*upperBound));
    nonempty->thenStmt = makeBlock(loc);
    MirStmt& active = *nonempty->thenStmt;

    active.statements.push_back(cloneMirStmt(*upperInit));
    MirStmtPtr initialUpper = cloneMirStmt(*upper.statement);
    active.statements.push_back(std::move(initialUpper));
    active.statements.push_back(makeInitializedScalarLocal(
        loc, frontier, Type::intType(), makeIntConst(loc, 0)));

    auto frontierLoop = std::make_unique<MirStmt>();
    frontierLoop->kind = MirStmtKind::While;
    frontierLoop->loc = loc;
    frontierLoop->condition = makeBinaryExpr(
        loc, "<",
        makeBinaryExpr(loc, "+",
                       makeScalarLoad(loc, frontier, Type::intType()),
                       makeIntConst(loc, 1)),
        cloneMirExpr(*upperBound));
    frontierLoop->body = makeBlock(loc);
    frontierLoop->metadata["canonical"] = "true";
    frontierLoop->metadata["induction"] = frontier;
    frontierLoop->metadata["lower"] = "0";
    frontierLoop->metadata["upper"] = exprSummary(*upperBound);
    frontierLoop->metadata["bound_op"] = "<";
    frontierLoop->metadata["step"] = "1";
    frontierLoop->metadata["triangular_frontier"] = "sequential-frontier";

    MirStmt& frontierBody = *frontierLoop->body;
    frontierBody.statements.push_back(makeInitializedScalarLocal(
        loc, row, Type::intType(),
        makeBinaryExpr(loc, "+",
                       makeScalarLoad(loc, frontier, Type::intType()),
                       makeIntConst(loc, 1))));

    MirStmtPtr rowLoop = cloneMirStmt(*lower.statement);
    rowLoop->condition = makeBinaryExpr(
        loc, "<", makeScalarLoad(loc, row, Type::intType()),
        cloneMirExpr(*upperBound));
    rowLoop->metadata["canonical"] = "true";
    rowLoop->metadata["induction"] = row;
    rowLoop->metadata["lower"] = "(" + frontier + "+1)";
    rowLoop->metadata["upper"] = exprSummary(*upperBound);
    rowLoop->metadata["bound_op"] = "<";
    rowLoop->metadata["step"] = "1";
    rowLoop->metadata["triangular_frontier"] = "independent-rows";
    rowLoop->metadata["parallel_threads"] =
        std::to_string(kBarrierParallelThreadCount);
    std::unordered_map<std::string, MirExprPtr> replacements;
    replacements[outerInfo.induction] =
        makeScalarLoad(loc, row, Type::intType());
    replacements[lower.induction] =
        makeScalarLoad(loc, frontier, Type::intType());
    if (!removeUnitLatch(rowLoop->body, lower.induction)) return false;
    substituteScalarExpressions(*rowLoop->body, replacements);
    rowLoop->body->statements.push_back(makeScalarStore(
        loc, row, Type::intType(),
        makeBinaryExpr(loc, "+", makeScalarLoad(loc, row, Type::intType()),
                       makeIntConst(loc, 1))));
    frontierBody.statements.push_back(std::move(rowLoop));

    frontierBody.statements.push_back(makeScalarStore(
        loc, outerInfo.induction, Type::intType(),
        makeBinaryExpr(loc, "+",
                       makeScalarLoad(loc, frontier, Type::intType()),
                       makeIntConst(loc, 1))));
    frontierBody.statements.push_back(cloneMirStmt(*upperInit));
    MirStmtPtr completedUpper = cloneMirStmt(*upper.statement);
    frontierBody.statements.push_back(std::move(completedUpper));
    frontierBody.statements.push_back(makeScalarStore(
        loc, frontier, Type::intType(),
        makeBinaryExpr(loc, "+",
                       makeScalarLoad(loc, frontier, Type::intType()),
                       makeIntConst(loc, 1))));
    active.statements.push_back(std::move(frontierLoop));
    active.statements.push_back(makeScalarStore(
        loc, outerInfo.induction, Type::intType(), std::move(upperBound)));
    transformed->statements.push_back(std::move(nonempty));
    transformed->metadata["triangular_frontier"] = "affine-two-phase";
    outer = std::move(transformed);
    return true;
}

bool transformChildren(MirStmtPtr& statement, std::set<std::string>& names,
                       const std::set<std::string>& globalScalars,
                       const std::set<std::string>& shadowingNames) {
    if (!statement) return false;
    if (transformOuterLoop(statement, names, globalScalars, shadowingNames)) {
        return true;
    }
    bool changed = false;
    if (statement->thenStmt) {
        changed |= transformChildren(statement->thenStmt, names, globalScalars,
                                     shadowingNames);
    }
    if (statement->elseStmt) {
        changed |= transformChildren(statement->elseStmt, names, globalScalars,
                                     shadowingNames);
    }
    if (statement->body) {
        changed |= transformChildren(statement->body, names, globalScalars,
                                     shadowingNames);
    }
    for (MirStmtPtr& child : statement->statements) {
        changed |=
            transformChildren(child, names, globalScalars, shadowingNames);
    }
    return changed;
}

}  // namespace

class TriangularFrontierPass final : public MirPass {
public:
    std::string name() const override { return "triangular-frontier"; }

    bool run(MirModule& module) override {
        std::set<std::string> globalScalars;
        std::set<std::string> reservedNames;
        for (const MirDecl& global : module.globals) {
            reservedNames.insert(global.name);
            if (global.type.isScalar()) globalScalars.insert(global.name);
        }
        for (const MirFunction& function : module.functions) {
            reservedNames.insert(function.name);
        }
        bool changed = false;
        for (MirFunction& function : module.functions) {
            if (!function.body) continue;
            std::set<std::string> shadowingNames;
            for (const ParameterInfo& parameter : function.params) {
                shadowingNames.insert(parameter.name);
            }
            collectDeclaredNames(*function.body, shadowingNames);
            std::set<std::string> names = reservedNames;
            names.insert(shadowingNames.begin(), shadowingNames.end());
            const bool transformed = transformChildren(
                function.body, names, globalScalars, shadowingNames);
            if (transformed) {
                function.metadata["axis_shadow_initialization"] =
                    "write-dominated-triangular-domain";
            }
            changed |= transformed;
        }
        return changed;
    }
};

MC_DEFINE_MIR_PASS_FACTORY(TriangularFrontierPass)

}  // namespace mc::mir_detail
