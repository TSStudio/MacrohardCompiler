#include "mir_pass_support.h"

namespace mc::mir_detail {

MirExprPtr loadFromAddress(std::unique_ptr<MirAddress> address) {
    auto load = std::make_unique<MirExpr>();
    load->kind = MirExprKind::Load;
    load->loc = address->loc;
    load->type = Type::intType();
    load->address = std::move(address);
    return load;
}

void collectRowUpdateStatements(MirStmt& stmt, std::vector<MirStmt*>& statements) {
    if (stmt.kind == MirStmtKind::Nop) return;
    if (stmt.kind == MirStmtKind::Block) {
        for (MirStmtPtr& child : stmt.statements) {
            if (child) collectRowUpdateStatements(*child, statements);
        }
        return;
    }
    statements.push_back(&stmt);
}

const MirExpr* scalarDefinitionValue(const MirStmt& stmt,
                                     const std::string& name) {
    if (stmt.kind == MirStmtKind::Store &&
        isScalarAddressOf(stmt.address.get(), name)) {
        return stmt.expr.get();
    }
    if (stmt.kind == MirStmtKind::Local && stmt.local.name == name &&
        stmt.local.init && stmt.local.init->kind == MirInitKind::Expr) {
        return stmt.local.init->expr.get();
    }
    return nullptr;
}

bool definesScalarName(const MirStmt& stmt, const std::string& name) {
    if (stmt.kind == MirStmtKind::Local && stmt.local.name == name) return true;
    return stmt.kind == MirStmtKind::Store &&
           isScalarAddressOf(stmt.address.get(), name);
}

const MirStmt* findReachingScalarDefinition(const MirStmt& block,
                                            std::size_t before,
                                            const std::string& name) {
    if (block.kind != MirStmtKind::Block || before > block.statements.size()) {
        return nullptr;
    }
    std::vector<MirStmt*> statements;
    for (std::size_t index = 0; index < before; ++index) {
        if (block.statements[index]) {
            collectRowUpdateStatements(*block.statements[index], statements);
        }
    }
    for (auto statement = statements.rbegin(); statement != statements.rend();
         ++statement) {
        if (definesScalarName(**statement, name)) return *statement;
        std::set<std::string> reads;
        std::set<std::string> writes;
        collectStmtReadsWrites(**statement, reads, writes);
        if (writes.count(name) != 0) return nullptr;
    }
    return nullptr;
}

bool metadataEquals(const MirStmt& stmt, const std::string& key,
                    const std::string& value) {
    const auto found = stmt.metadata.find(key);
    return found != stmt.metadata.end() && found->second == value;
}

bool unitInductionLatch(const MirStmt& stmt, const std::string& induction) {
    if (stmt.kind != MirStmtKind::Store ||
        !isScalarAddressOf(stmt.address.get(), induction)) {
        return false;
    }
    std::string step;
    return matchStepExpr(stmt.expr.get(), induction, step) && step == "1";
}

bool canonicalReductionLoop(const MirStmt& loop, const std::string& row,
                            std::string& reduction) {
    const auto induction = loop.metadata.find("induction");
    if (loop.kind != MirStmtKind::While || !loop.body ||
        !metadataEquals(loop, "canonical", "true") ||
        !metadataEquals(loop, "lower", "0") ||
        !metadataEquals(loop, "step", "1") ||
        !metadataEquals(loop, "bound_op", "<") ||
        induction == loop.metadata.end() || induction->second.empty() ||
        !loop.condition || loop.condition->kind != MirExprKind::Binary ||
        loop.condition->operands.size() != 2 ||
        !isLoadOf(loop.condition->operands[0].get(), induction->second) ||
        !isLoadOf(loop.condition->operands[1].get(), row)) {
        return false;
    }
    reduction = induction->second;
    return true;
}

struct RowUpdateRoles {
    MirStmt* accumulatorInit = nullptr;
    MirStmt* reductionInit = nullptr;
    MirStmt* reductionLoop = nullptr;
    MirStmt* recurrence = nullptr;
    MirStmt* reductionLatch = nullptr;
    MirStmt* outputStore = nullptr;
    MirStmt* columnLatch = nullptr;
    std::string accumulator;
    std::string reduction;
};

bool matchReductionBodyRoles(MirStmt& body, const std::string& accumulator,
                             const std::string& reduction,
                             RowUpdateRoles& roles);

bool matchTriangularSolveBody(MirStmt& rowLoop,
                              const std::string& column,
                              RowUpdateRoles& roles) {
    std::vector<MirStmt*> statements;
    collectRowUpdateStatements(*rowLoop.body, statements);
    std::set<MirStmt*> consumed;

    for (MirStmt* statement : statements) {
        if (unitInductionLatch(*statement, column)) {
            if (roles.columnLatch) return false;
            roles.columnLatch = statement;
            consumed.insert(statement);
            continue;
        }
        std::string reduction;
        if (canonicalReductionLoop(*statement, column, reduction)) {
            if (roles.reductionLoop) return false;
            roles.reductionLoop = statement;
            roles.reduction = std::move(reduction);
            consumed.insert(statement);
        }
    }
    if (!roles.columnLatch || !roles.reductionLoop) return false;

    for (MirStmt* statement : statements) {
        if (consumed.count(statement) == 0 &&
            scalarZeroDefinition(*statement, roles.reduction)) {
            if (roles.reductionInit) return false;
            roles.reductionInit = statement;
            consumed.insert(statement);
        }
    }
    if (!roles.reductionInit) return false;

    for (MirStmt* statement : statements) {
        if (consumed.count(statement) != 0 ||
            statement->kind != MirStmtKind::Store || !statement->address ||
            !statement->address->indices.empty() || !statement->expr ||
            statement->expr->kind != MirExprKind::Load ||
            !statement->expr->address) {
            continue;
        }
        if (roles.accumulatorInit) return false;
        roles.accumulatorInit = statement;
        roles.accumulator = statement->address->name;
        consumed.insert(statement);
    }
    if (!roles.accumulatorInit) return false;

    for (MirStmt* statement : statements) {
        if (consumed.count(statement) != 0 ||
            statement->kind != MirStmtKind::Store || !statement->address ||
            !statement->expr || statement->expr->kind != MirExprKind::Binary ||
            statement->expr->op != "/" ||
            statement->expr->operands.size() != 2 ||
            !isLoadOf(statement->expr->operands[0].get(), roles.accumulator)) {
            continue;
        }
        if (roles.outputStore) return false;
        roles.outputStore = statement;
        consumed.insert(statement);
    }
    if (!roles.outputStore || consumed.size() != statements.size()) return false;
    return matchReductionBodyRoles(*roles.reductionLoop->body,
                                   roles.accumulator, roles.reduction, roles);
}

bool tryInterchangeTriangularSolve(
    MirStmt& rowLoop, const MirStmt& outerLoop,
    const std::set<std::string>& globalScalars) {
    if (rowLoop.kind != MirStmtKind::While || !rowLoop.body ||
        rowLoop.body->kind != MirStmtKind::Block ||
        !metadataEquals(rowLoop, "canonical", "true") ||
        !metadataEquals(rowLoop, "lower", "0") ||
        !metadataEquals(rowLoop, "step", "1") ||
        !metadataEquals(rowLoop, "bound_op", "<") ||
        outerLoop.kind != MirStmtKind::While ||
        !metadataEquals(outerLoop, "canonical", "true") ||
        !metadataEquals(outerLoop, "step", "1") ||
        !metadataEquals(outerLoop, "bound_op", "<") ||
        !rowLoop.condition ||
        rowLoop.condition->kind != MirExprKind::Binary ||
        rowLoop.condition->operands.size() != 2 || !outerLoop.condition ||
        outerLoop.condition->kind != MirExprKind::Binary ||
        outerLoop.condition->operands.size() != 2 ||
        rowLoop.metadata.find("induction") == rowLoop.metadata.end() ||
        outerLoop.metadata.find("induction") == outerLoop.metadata.end()) {
        return false;
    }
    const std::string row = outerLoop.metadata.at("induction");
    const std::string column = rowLoop.metadata.at("induction");
    if (row.empty() || column.empty() ||
        !isLoadOf(rowLoop.condition->operands[0].get(), column) ||
        !isLoadOf(rowLoop.condition->operands[1].get(), row)) {
        return false;
    }

    RowUpdateRoles roles;
    if (!matchTriangularSolveBody(rowLoop, column, roles)) {
        return false;
    }
    if (globalScalars.count(row) != 0 || globalScalars.count(column) != 0 ||
        globalScalars.count(roles.reduction) != 0 ||
        globalScalars.count(roles.accumulator) != 0) {
        return false;
    }

    MirStmt& accumulatorInit = *roles.accumulatorInit;
    MirStmt& outputStore = *roles.outputStore;
    MirStmt& recurrence = *roles.recurrence;
    const MirAddress* destination = accumulatorInit.expr->address.get();
    if (!destination || !outputStore.address ||
        !sameVectorAddress(*destination, *outputStore.address) ||
        !addressHasTwoScalarIndices(*destination, row, column) ||
        outputStore.expr->operands.size() != 2) {
        return false;
    }
    const MirAddress* diagonal =
        loadedVectorAddress(outputStore.expr->operands[1].get());
    if (!diagonal || diagonal->name != destination->name ||
        !addressHasTwoScalarIndices(*diagonal, column, column)) {
        return false;
    }

    const MirExpr* product = nullptr;
    if (recurrence.expr && recurrence.expr->kind == MirExprKind::Binary &&
        recurrence.expr->op == "-" && recurrence.expr->operands.size() == 2 &&
        isLoadOf(recurrence.expr->operands[0].get(), roles.accumulator)) {
        product = recurrence.expr->operands[1].get();
    }
    if (!product || product->kind != MirExprKind::Binary ||
        product->op != "*" || product->operands.size() != 2) {
        return false;
    }
    const MirAddress* rowCoefficient = nullptr;
    const MirAddress* sourceRow = nullptr;
    std::int64_t sourceColumnOffset = 0;
    for (int side = 0; side < 2; ++side) {
        const MirAddress* lhs = loadedVectorAddress(product->operands[side].get());
        const MirAddress* rhs =
            loadedVectorAddress(product->operands[1 - side].get());
        std::int64_t coefficient = 0;
        std::int64_t offset = 0;
        if (lhs && rhs && rhs->indices.size() == 2 &&
            addressHasTwoScalarIndices(*lhs, row, roles.reduction) &&
            isLoadOf(rhs->indices[0].get(), roles.reduction) &&
            affineInductionIndex(*rhs->indices[1], column, coefficient, offset) &&
            coefficient == 1) {
            rowCoefficient = lhs;
            sourceRow = rhs;
            sourceColumnOffset = offset;
            break;
        }
    }
    if (!rowCoefficient || !sourceRow ||
        rowCoefficient->name != destination->name ||
        sourceRow->name != destination->name) {
        return false;
    }

    const SourceLocation loc = rowLoop.loc;
    MirExprPtr start = makeBinaryExpr(
        loc, "+", makeScalarLoad(loc, column, Type::intType()),
        makeIntConst(loc, 1));
    auto vector = std::make_unique<MirStmt>();
    vector->kind = MirStmtKind::VectorAxpy;
    vector->loc = loc;
    vector->address = cloneMirAddress(*destination);
    vector->address->indices[1] = cloneMirExpr(*start);
    vector->sourceAddress = cloneMirAddress(*sourceRow);
    vector->sourceAddress->indices[0] =
        makeScalarLoad(loc, column, Type::intType());
    vector->sourceAddress->indices[1] =
        sourceColumnOffset == 0
            ? cloneMirExpr(*start)
            : makeBinaryExpr(
                  loc, sourceColumnOffset > 0 ? "+" : "-",
                  cloneMirExpr(*start),
                  makeIntConst(loc, std::abs(sourceColumnOffset)));
    vector->condition = loadFromAddress(cloneMirAddress(*outputStore.address));
    vector->expr = makeBinaryExpr(
        loc, "-", cloneMirExpr(*rowLoop.condition->operands[1]),
        std::move(start));
    vector->metadata["operation"] = "-";
    vector->metadata["element_type"] = "i32";
    vector->metadata["alias_guard"] = "runtime";
    vector->metadata["row_update_interchange"] =
        "triangular_solve_right_looking";

    auto replacement = std::make_unique<MirStmt>();
    replacement->kind = MirStmtKind::Block;
    replacement->loc = loc;
    replacement->metadata["row_update_interchange"] =
        "triangular_solve_right_looking";
    replacement->statements.push_back(cloneMirStmt(accumulatorInit));
    replacement->statements.push_back(cloneMirStmt(outputStore));
    replacement->statements.push_back(std::move(vector));
    replacement->statements.push_back(cloneMirStmt(*roles.columnLatch));
    rowLoop.body = std::move(replacement);
    rowLoop.metadata["row_update_interchange"] =
        "triangular_solve_right_looking";
    return true;
}

bool matchReductionBodyRoles(MirStmt& body, const std::string& accumulator,
                             const std::string& reduction,
                             RowUpdateRoles& roles) {
    std::vector<MirStmt*> statements;
    collectRowUpdateStatements(body, statements);
    std::set<MirStmt*> consumed;
    for (MirStmt* statement : statements) {
        if (unitInductionLatch(*statement, reduction)) {
            if (roles.reductionLatch) return false;
            roles.reductionLatch = statement;
            consumed.insert(statement);
        }
    }
    if (!roles.reductionLatch) return false;

    for (MirStmt* statement : statements) {
        if (consumed.count(statement) != 0 ||
            statement->kind != MirStmtKind::Store ||
            !isScalarAddressOf(statement->address.get(), accumulator) ||
            !statement->expr || statement->expr->kind != MirExprKind::Binary ||
            (statement->expr->op != "+" && statement->expr->op != "-") ||
            statement->expr->operands.size() != 2) {
            continue;
        }
        if (roles.recurrence) return false;
        roles.recurrence = statement;
        consumed.insert(statement);
    }
    if (!roles.recurrence) return false;

    auto recurrencePosition =
        std::find(statements.begin(), statements.end(), roles.recurrence);
    auto latchPosition =
        std::find(statements.begin(), statements.end(), roles.reductionLatch);
    return consumed.size() == statements.size() &&
           recurrencePosition < latchPosition;
}

bool matchRowBodyRoles(MirStmt& rowLoop, const std::string& row,
                       const std::string& column, RowUpdateRoles& roles) {
    std::vector<MirStmt*> statements;
    collectRowUpdateStatements(*rowLoop.body, statements);
    std::set<MirStmt*> consumed;

    for (MirStmt* statement : statements) {
        if (unitInductionLatch(*statement, column)) {
            if (roles.columnLatch) return false;
            roles.columnLatch = statement;
            consumed.insert(statement);
            continue;
        }
        std::string reduction;
        if (canonicalReductionLoop(*statement, row, reduction)) {
            if (roles.reductionLoop) return false;
            roles.reductionLoop = statement;
            roles.reduction = std::move(reduction);
            consumed.insert(statement);
        }
    }
    if (!roles.columnLatch || !roles.reductionLoop) return false;

    for (MirStmt* statement : statements) {
        if (consumed.count(statement) == 0 &&
            scalarZeroDefinition(*statement, roles.reduction)) {
            if (roles.reductionInit) return false;
            roles.reductionInit = statement;
            consumed.insert(statement);
        }
    }
    if (!roles.reductionInit) return false;

    for (MirStmt* statement : statements) {
        if (consumed.count(statement) != 0 ||
            statement->kind != MirStmtKind::Store || !statement->address ||
            !statement->address->indices.empty() || !statement->expr ||
            statement->expr->kind != MirExprKind::Load ||
            !statement->expr->address) {
            continue;
        }
        if (roles.accumulatorInit) return false;
        roles.accumulatorInit = statement;
        roles.accumulator = statement->address->name;
        consumed.insert(statement);
    }
    if (!roles.accumulatorInit) return false;

    for (MirStmt* statement : statements) {
        if (consumed.count(statement) != 0 ||
            statement->kind != MirStmtKind::Store || !statement->address ||
            !isLoadOf(statement->expr.get(), roles.accumulator)) {
            continue;
        }
        if (roles.outputStore) return false;
        roles.outputStore = statement;
        consumed.insert(statement);
    }
    if (!roles.outputStore || consumed.size() != statements.size()) return false;

    auto accumulatorPosition =
        std::find(statements.begin(), statements.end(), roles.accumulatorInit);
    auto reductionInitPosition =
        std::find(statements.begin(), statements.end(), roles.reductionInit);
    auto reductionLoopPosition =
        std::find(statements.begin(), statements.end(), roles.reductionLoop);
    auto outputPosition =
        std::find(statements.begin(), statements.end(), roles.outputStore);
    auto columnLatchPosition =
        std::find(statements.begin(), statements.end(), roles.columnLatch);
    if (accumulatorPosition >= reductionLoopPosition ||
        reductionInitPosition >= reductionLoopPosition ||
        reductionLoopPosition >= outputPosition ||
        outputPosition >= columnLatchPosition) {
        return false;
    }
    return matchReductionBodyRoles(*roles.reductionLoop->body,
                                   roles.accumulator, roles.reduction, roles);
}

bool tryInterchangeRowUpdate(MirStmt& block, std::size_t loopIndex,
                             const MirStmt& outerLoop,
                             const std::set<std::string>& globalScalars) {
    auto canonical = outerLoop.metadata.find("canonical");
    auto lower = outerLoop.metadata.find("lower");
    auto step = outerLoop.metadata.find("step");
    auto boundOp = outerLoop.metadata.find("bound_op");
    auto induction = outerLoop.metadata.find("induction");
    if (block.kind != MirStmtKind::Block || loopIndex == 0 ||
        outerLoop.kind != MirStmtKind::While ||
        canonical == outerLoop.metadata.end() || canonical->second != "true" ||
        lower == outerLoop.metadata.end() || lower->second != "0" ||
        step == outerLoop.metadata.end() || step->second != "1" ||
        boundOp == outerLoop.metadata.end() || boundOp->second != "<" ||
        induction == outerLoop.metadata.end() || induction->second.empty() ||
        !outerLoop.condition || outerLoop.condition->kind != MirExprKind::Binary ||
        outerLoop.condition->operands.size() != 2) {
        return false;
    }
    for (std::size_t index = 0; index < loopIndex; ++index) {
        if (metadataEquals(*block.statements[index], "row_update_interchange",
                           "triangular_solve_right_looking")) {
            return false;
        }
    }
    MirStmt& rowLoop = *block.statements[loopIndex];
    const std::string& row = induction->second;
    if (rowLoop.kind != MirStmtKind::While ||
        !metadataEquals(rowLoop, "canonical", "true") ||
        !metadataEquals(rowLoop, "step", "1") ||
        !metadataEquals(rowLoop, "bound_op", "<") ||
        !rowLoop.condition || rowLoop.condition->kind != MirExprKind::Binary ||
        rowLoop.condition->operands.size() != 2 || !rowLoop.body ||
        rowLoop.body->kind != MirStmtKind::Block) {
        return false;
    }
    const auto columnMetadata = rowLoop.metadata.find("induction");
    if (columnMetadata == rowLoop.metadata.end() ||
        columnMetadata->second.empty()) {
        return false;
    }
    const std::string column = columnMetadata->second;
    const MirStmt* columnInit =
        findReachingScalarDefinition(block, loopIndex, column);
    if (!columnInit ||
        !isLoadOf(scalarDefinitionValue(*columnInit, column), row) ||
        !isLoadOf(rowLoop.condition->operands[0].get(), column) ||
        exprSummary(*rowLoop.condition->operands[1]) !=
            exprSummary(*outerLoop.condition->operands[1])) {
        return false;
    }

    RowUpdateRoles roles;
    if (!matchRowBodyRoles(rowLoop, row, column, roles)) return false;
    MirStmt& accumulatorInit = *roles.accumulatorInit;
    MirStmt& reductionInit = *roles.reductionInit;
    MirStmt& reductionLoop = *roles.reductionLoop;
    MirStmt& outputStore = *roles.outputStore;
    MirStmt& recurrence = *roles.recurrence;
    MirStmt& reductionUpdate = *roles.reductionLatch;
    const std::string& reduction = roles.reduction;
    if (globalScalars.count(row) != 0 ||
        globalScalars.count(column) != 0 ||
        globalScalars.count(reduction) != 0 ||
        globalScalars.count(roles.accumulator) != 0) {
        return false;
    }

    const MirExpr* product = nullptr;
    std::string operation = recurrence.expr->op;
    if (operation == "-") {
        if (!isLoadOf(recurrence.expr->operands[0].get(),
                      accumulatorInit.address->name)) {
            return false;
        }
        product = recurrence.expr->operands[1].get();
    } else {
        if (isLoadOf(recurrence.expr->operands[0].get(),
                     accumulatorInit.address->name)) {
            product = recurrence.expr->operands[1].get();
        } else if (isLoadOf(recurrence.expr->operands[1].get(),
                            accumulatorInit.address->name)) {
            product = recurrence.expr->operands[0].get();
        }
    }
    if (!product || product->kind != MirExprKind::Binary || product->op != "*" ||
        product->operands.size() != 2) {
        return false;
    }
    const MirAddress* coefficient = nullptr;
    const MirAddress* source = nullptr;
    for (int side = 0; side < 2; ++side) {
        const MirAddress* candidateCoefficient =
            loadedVectorAddress(product->operands[side].get());
        const MirAddress* candidateSource =
            loadedVectorAddress(product->operands[1 - side].get());
        if (candidateCoefficient && candidateSource &&
            addressHasTwoScalarIndices(*candidateCoefficient, row, reduction) &&
            addressHasTwoScalarIndices(*candidateSource, reduction, column)) {
            coefficient = candidateCoefficient;
            source = candidateSource;
            break;
        }
    }
    const MirAddress& destination = *accumulatorInit.expr->address;
    if (!coefficient || !source ||
        !addressHasTwoScalarIndices(destination, row, column) ||
        !addressHasTwoScalarIndices(*outputStore.address, row, column) ||
        !sameVectorAddress(destination, *outputStore.address) ||
        destination.name != coefficient->name || destination.name != source->name ||
        destination.type.scalar != ScalarKind::Int) {
        return false;
    }

    SourceLocation loc = rowLoop.loc;
    auto vector = std::make_unique<MirStmt>();
    vector->kind = MirStmtKind::VectorAxpy;
    vector->loc = loc;
    vector->address = cloneMirAddress(destination);
    vector->address->indices[1] =
        makeScalarLoad(loc, row, Type::intType());
    vector->sourceAddress = cloneMirAddress(*source);
    vector->sourceAddress->indices[1] =
        makeScalarLoad(loc, row, Type::intType());
    vector->condition = loadFromAddress(cloneMirAddress(*coefficient));
    vector->expr = makeBinaryExpr(
        loc, "-", cloneMirExpr(*rowLoop.condition->operands[1]),
        makeScalarLoad(loc, row, Type::intType()));
    vector->metadata["operation"] = operation;
    vector->metadata["element_type"] = "i32";
    vector->metadata["alias_guard"] = "runtime";
    vector->metadata["row_update_interchange"] = "k_outer";

    MirStmtPtr exchangedLoop = cloneMirStmt(reductionLoop);
    exchangedLoop->body->statements.clear();
    exchangedLoop->body->statements.push_back(std::move(vector));
    exchangedLoop->body->statements.push_back(cloneMirStmt(reductionUpdate));
    exchangedLoop->metadata["row_update_interchange"] = "k_outer";

    auto replacement = std::make_unique<MirStmt>();
    replacement->kind = MirStmtKind::Block;
    replacement->loc = loc;
    replacement->metadata["row_update_interchange"] = "k_outer";
    replacement->statements.push_back(cloneMirStmt(reductionInit));
    replacement->statements.push_back(std::move(exchangedLoop));

    auto finalAddress = cloneMirAddress(destination);
    finalAddress->indices[1] = makeBinaryExpr(
        loc, "-", cloneMirExpr(*rowLoop.condition->operands[1]),
        makeIntConst(loc, 1));
    replacement->statements.push_back(makeScalarStore(
        loc, accumulatorInit.address->name, Type::intType(),
        loadFromAddress(std::move(finalAddress))));
    replacement->statements.push_back(makeScalarStore(
        loc, column, Type::intType(),
        cloneMirExpr(*rowLoop.condition->operands[1])));
    block.statements[loopIndex] = std::move(replacement);
    return true;
}

bool interchangeRowUpdates(MirStmt& stmt,
                           const std::set<std::string>& globalScalars,
                           const MirStmt* enclosingLoop = nullptr) {
    bool changed = false;
    if (stmt.kind == MirStmtKind::Block) {
        for (std::size_t index = 0; index < stmt.statements.size(); ++index) {
            if (enclosingLoop) {
                if (stmt.statements[index]->kind == MirStmtKind::While) {
                    changed |= tryInterchangeTriangularSolve(
                        *stmt.statements[index], *enclosingLoop, globalScalars);
                }
                changed |= tryInterchangeRowUpdate(stmt, index, *enclosingLoop,
                                                   globalScalars);
            }
            MirStmt* child = stmt.statements[index].get();
            changed |= interchangeRowUpdates(
                *child, globalScalars,
                child->kind == MirStmtKind::While ? child : enclosingLoop);
        }
        return changed;
    }
    if (stmt.thenStmt) {
        changed |=
            interchangeRowUpdates(*stmt.thenStmt, globalScalars, enclosingLoop);
    }
    if (stmt.elseStmt) {
        changed |=
            interchangeRowUpdates(*stmt.elseStmt, globalScalars, enclosingLoop);
    }
    if (stmt.body) {
        changed |= interchangeRowUpdates(
            *stmt.body, globalScalars,
            stmt.kind == MirStmtKind::While ? &stmt : enclosingLoop);
    }
    return changed;
}

class RowUpdateInterchangePass final : public MirPass {
public:
    std::string name() const override { return "row-update-interchange"; }
    bool run(MirModule& module) override {
        std::set<std::string> globalScalars;
        for (const MirDecl& global : module.globals) {
            if (global.type.isScalar()) globalScalars.insert(global.name);
        }
        bool changed = false;
        for (MirFunction& function : module.functions) {
            if (function.body) {
                changed |= interchangeRowUpdates(*function.body, globalScalars);
            }
        }
        return changed;
    }
};

void collectIndexedLoadObjects(const MirExpr* expression,
                               std::set<std::string>& objects) {
    if (!expression) return;
    if (expression->kind == MirExprKind::Load && expression->address &&
        !expression->address->indices.empty()) {
        objects.insert(expression->address->name);
    }
    if (expression->address) {
        for (const MirExprPtr& index : expression->address->indices) {
            collectIndexedLoadObjects(index.get(), objects);
        }
    }
    for (const MirExprPtr& operand : expression->operands) {
        collectIndexedLoadObjects(operand.get(), objects);
    }
}

bool divAddObjectsCannotAlias(
    const std::string& lhs, const std::string& rhs,
    const std::set<std::string>& localArrays,
    const std::set<std::string>& globalArrays,
    const std::set<std::string>& distinctParameterPairs) {
    if (lhs == rhs) return false;
    if (localArrays.count(lhs) != 0 || localArrays.count(rhs) != 0) {
        return true;
    }
    if (globalArrays.count(lhs) != 0 && globalArrays.count(rhs) != 0) {
        return true;
    }
    return distinctParameterPairs.count(parallelAliasPair(lhs, rhs)) != 0;
}

bool divAddOperandIsInvariant(
    const MirExpr& expression, const std::string& destination,
    const std::set<std::string>& localArrays,
    const std::set<std::string>& globalArrays,
    const std::set<std::string>& distinctParameterPairs) {
    std::set<std::string> loadedObjects;
    collectIndexedLoadObjects(&expression, loadedObjects);
    return std::all_of(
        loadedObjects.begin(), loadedObjects.end(),
        [&](const std::string& loaded) {
            return divAddObjectsCannotAlias(destination, loaded, localArrays,
                                            globalArrays,
                                            distinctParameterPairs);
        });
}

bool tryVectorizeDivAdd(
    MirStmtPtr& loop, const std::set<std::string>& localArrays,
    const std::set<std::string>& globalArrays,
    const std::set<std::string>& distinctParameterPairs) {
    std::string induction;
    MirStmt* store = nullptr;
    MirExpr* upper = nullptr;
    if (!matchCanonicalVectorLoop(loop, induction, store, upper) ||
        store->expr->type.scalar != ScalarKind::Float || !store->expr->type.dims.empty()) {
        return false;
    }
    const MirExpr* add = store->expr.get();
    if (add->kind != MirExprKind::Binary || add->op != "+" || add->operands.size() != 2) {
        return false;
    }
    const MirExpr* division = nullptr;
    const MirExpr* addend = nullptr;
    for (int side = 0; side < 2; ++side) {
        if (add->operands[side]->kind == MirExprKind::Binary &&
            add->operands[side]->op == "/") {
            division = add->operands[side].get();
            addend = add->operands[1 - side].get();
            break;
        }
    }
    if (!division || division->operands.size() != 2 || !addend ||
        exprReadsName(addend, induction) || exprHasSideEffects(*addend)) {
        return false;
    }
    const MirAddress* loaded = loadedVectorAddress(division->operands[0].get());
    const MirExpr* divisor = division->operands[1].get();
    if (!loaded || !sameVectorAddress(*loaded, *store->address) || !divisor ||
        exprReadsName(divisor, induction) || exprHasSideEffects(*divisor)) {
        return false;
    }
    if (!divAddOperandIsInvariant(*divisor, store->address->name, localArrays,
                                  globalArrays, distinctParameterPairs) ||
        !divAddOperandIsInvariant(*addend, store->address->name, localArrays,
                                  globalArrays, distinctParameterPairs)) {
        return false;
    }
    MirStmtPtr vector = std::make_unique<MirStmt>();
    vector->kind = MirStmtKind::VectorDivAdd;
    vector->loc = loop->loc;
    vector->address = vectorBaseAddress(*store->address);
    vector->condition = cloneMirExpr(*divisor);
    vector->secondaryExpr = cloneMirExpr(*addend);
    vector->expr = cloneMirExpr(*upper);
    vector->metadata["induction"] = induction;
    vector->metadata["element_type"] = "f32";
    loop = std::move(vector);
    return true;
}

bool vectorizeDivAddStmt(
    MirStmtPtr& stmt, const std::set<std::string>& localArrays,
    const std::set<std::string>& globalArrays,
    const std::set<std::string>& distinctParameterPairs) {
    if (!stmt) return false;
    bool changed = false;
    if (stmt->thenStmt) {
        changed |= vectorizeDivAddStmt(stmt->thenStmt, localArrays,
                                       globalArrays, distinctParameterPairs);
    }
    if (stmt->elseStmt) {
        changed |= vectorizeDivAddStmt(stmt->elseStmt, localArrays,
                                       globalArrays, distinctParameterPairs);
    }
    if (stmt->body) {
        changed |= vectorizeDivAddStmt(stmt->body, localArrays, globalArrays,
                                       distinctParameterPairs);
    }
    for (MirStmtPtr& child : stmt->statements) {
        changed |= vectorizeDivAddStmt(child, localArrays, globalArrays,
                                       distinctParameterPairs);
    }
    return tryVectorizeDivAdd(stmt, localArrays, globalArrays,
                              distinctParameterPairs) ||
           changed;
}

class VectorizeDivAddPass final : public MirPass {
public:
    std::string name() const override { return "vectorize-divadd"; }
    bool run(MirModule& module) override {
        bool changed = false;
        std::set<std::string> globalArrays;
        for (const MirDecl& global : module.globals) {
            if (global.type.isArray()) globalArrays.insert(global.name);
        }
        const auto distinctPairs = computeDistinctArrayParameterPairs(module);
        for (MirFunction& function : module.functions) {
            std::set<std::string> localArrays;
            std::set<std::string> parameterArrays;
            if (function.body) {
                collectLocalArrayObjects(*function.body, localArrays);
            }
            for (const ParameterInfo& parameter : function.params) {
                if (parameter.type.isArray()) {
                    parameterArrays.insert(parameter.name);
                }
            }
            for (const std::string& global : globalArrays) {
                localArrays.erase(global);
            }
            for (const std::string& parameter : parameterArrays) {
                localArrays.erase(parameter);
            }
            const auto proof = distinctPairs.find(function.name);
            static const std::set<std::string> noDistinctPairs;
            changed |= vectorizeDivAddStmt(
                function.body, localArrays, globalArrays,
                proof == distinctPairs.end() ? noDistinctPairs : proof->second);
        }
        return changed;
    }
};

MC_DEFINE_MIR_PASS_FACTORY(RowUpdateInterchangePass)
MC_DEFINE_MIR_PASS_FACTORY(VectorizeDivAddPass)

}  // namespace mc::mir_detail
