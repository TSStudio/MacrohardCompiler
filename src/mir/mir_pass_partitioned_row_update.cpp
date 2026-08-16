#include "mir_pass_support.h"

namespace mc::mir_detail {
namespace {

MirExprPtr loadAddress(std::unique_ptr<MirAddress> address) {
    auto load = std::make_unique<MirExpr>();
    load->kind = MirExprKind::Load;
    load->loc = address->loc;
    load->type = address->type;
    load->address = std::move(address);
    return load;
}

bool metadataIs(const MirStmt& statement, const std::string& key,
                const std::string& value) {
    auto found = statement.metadata.find(key);
    return found != statement.metadata.end() && found->second == value;
}

void flatten(const MirStmt& statement, std::vector<const MirStmt*>& result) {
    if (statement.kind == MirStmtKind::Nop) return;
    if (statement.kind == MirStmtKind::Block) {
        for (const MirStmtPtr& child : statement.statements) {
            if (child) flatten(*child, result);
        }
        return;
    }
    result.push_back(&statement);
}

bool unitLatch(const MirStmt& statement, const std::string& induction) {
    if (statement.kind != MirStmtKind::Store ||
        !isScalarAddressOf(statement.address.get(), induction)) {
        return false;
    }
    std::string step;
    return matchStepExpr(statement.expr.get(), induction, step) && step == "1";
}

struct UpdateMatch {
    MirStmt* loop = nullptr;
    const MirStmt* accumulatorInit = nullptr;
    const MirStmt* reductionInit = nullptr;
    const MirStmt* dot = nullptr;
    const MirStmt* matrixStore = nullptr;
    const MirStmt* shadowStore = nullptr;
    const MirStmt* latch = nullptr;
    const MirStmt* mirroredInit = nullptr;
    std::string column;
    std::string end;
    std::string row;
    std::string reduction;
    std::string accumulator;
    std::string mirroredValue;
    const MirAddress* matrix = nullptr;
    const MirAddress* shadow = nullptr;
};

bool matchPartitionedUpdate(MirFunction& function, UpdateMatch& match) {
    if (!function.body || function.body->kind != MirStmtKind::Block ||
        function.metadata["parallel_worker"] != "true" ||
        function.params.size() < 3) {
        return false;
    }
    for (MirStmtPtr& statement : function.body->statements) {
        if (statement && statement->kind == MirStmtKind::While &&
            metadataIs(*statement, "parallel_worker_loop", "true")) {
            if (match.loop) return false;
            match.loop = statement.get();
        }
    }
    if (!match.loop || !match.loop->body ||
        match.loop->body->kind != MirStmtKind::Block ||
        !metadataIs(*match.loop, "canonical", "true") ||
        !metadataIs(*match.loop, "step", "1") ||
        !metadataIs(*match.loop, "bound_op", "<") ||
        !match.loop->condition ||
        match.loop->condition->kind != MirExprKind::Binary ||
        match.loop->condition->op != "<" ||
        match.loop->condition->operands.size() != 2) {
        return false;
    }
    match.column = match.loop->metadata["induction"];
    const std::string* end =
        scalarLoadName(match.loop->condition->operands[1].get());
    if (match.column.empty() ||
        !isLoadOf(match.loop->condition->operands[0].get(), match.column) ||
        !end || *end == match.column) {
        return false;
    }
    match.end = *end;

    std::vector<const MirStmt*> statements;
    flatten(*match.loop->body, statements);
    std::set<const MirStmt*> consumed;
    for (const MirStmt* statement : statements) {
        if (unitLatch(*statement, match.column)) {
            if (match.latch) return false;
            match.latch = statement;
            consumed.insert(statement);
        } else if (statement->kind == MirStmtKind::VectorMulAdd &&
                   metadataIs(*statement, "mode", "dot-reduction-i32") &&
                   metadataIs(*statement, "operation", "-")) {
            if (match.dot) return false;
            match.dot = statement;
            match.reduction = statement->metadata.at("induction");
            match.accumulator = statement->metadata.at("reduction");
            consumed.insert(statement);
        }
    }
    if (!match.latch || !match.dot || match.reduction.empty() ||
        match.accumulator.empty() || !match.dot->address ||
        !match.dot->sourceAddress || !match.dot->expr ||
        match.dot->address->indices.size() != 2 ||
        match.dot->sourceAddress->indices.size() != 2) {
        return false;
    }
    const std::string* row = scalarLoadName(match.dot->address->indices[0].get());
    if (!row || !isIntegerConstant(match.dot->address->indices[1].get(), 0) ||
        !isLoadOf(match.dot->expr.get(), *row) ||
        !isLoadOf(match.dot->sourceAddress->indices[0].get(), match.column) ||
        !isIntegerConstant(match.dot->sourceAddress->indices[1].get(), 0) ||
        match.dot->address->name == match.dot->sourceAddress->name) {
        return false;
    }
    match.row = *row;
    match.matrix = match.dot->address.get();
    match.shadow = match.dot->sourceAddress.get();

    for (const MirStmt* statement : statements) {
        if (consumed.count(statement) != 0 ||
            statement->kind != MirStmtKind::Local ||
            !statement->local.init ||
            statement->local.init->kind != MirInitKind::Expr ||
            !isLoadOf(statement->local.init->expr.get(), match.accumulator)) {
            continue;
        }
        if (!match.mirroredValue.empty()) return false;
        match.mirroredValue = statement->local.name;
        match.mirroredInit = statement;
        consumed.insert(statement);
    }
    if (match.mirroredValue.empty()) match.mirroredValue = match.accumulator;

    for (const MirStmt* statement : statements) {
        if (consumed.count(statement) != 0) continue;
        if ((statement->kind == MirStmtKind::Store ||
             statement->kind == MirStmtKind::Local) &&
            scalarZeroDefinition(*statement, match.reduction)) {
            if (match.reductionInit) return false;
            match.reductionInit = statement;
            consumed.insert(statement);
            continue;
        }
        if (statement->kind == MirStmtKind::Store &&
            isScalarAddressOf(statement->address.get(), match.accumulator) &&
            statement->expr && statement->expr->kind == MirExprKind::Load &&
            statement->expr->address &&
            statement->expr->address->name == match.matrix->name &&
            addressHasTwoScalarIndices(*statement->expr->address, match.row,
                                       match.column)) {
            if (match.accumulatorInit) return false;
            match.accumulatorInit = statement;
            consumed.insert(statement);
            continue;
        }
        if (statement->kind == MirStmtKind::Store && statement->address &&
            isLoadOf(statement->expr.get(), match.mirroredValue)) {
            if (statement->address->name == match.matrix->name &&
                addressHasTwoScalarIndices(*statement->address, match.row,
                                           match.column)) {
                if (match.matrixStore) return false;
                match.matrixStore = statement;
                consumed.insert(statement);
            } else if (statement->address->name == match.shadow->name &&
                       addressHasTwoScalarIndices(*statement->address,
                                                  match.column, match.row)) {
                if (match.shadowStore) return false;
                match.shadowStore = statement;
                consumed.insert(statement);
            }
        }
    }
    if (!match.reductionInit || !match.accumulatorInit || !match.matrixStore ||
        !match.shadowStore || consumed.size() != statements.size()) {
        return false;
    }
    std::unordered_map<const MirStmt*, std::size_t> order;
    for (std::size_t index = 0; index < statements.size(); ++index) {
        order[statements[index]] = index;
    }
    if (!(order[match.reductionInit] < order[match.dot] &&
          order[match.accumulatorInit] < order[match.dot] &&
          order[match.dot] < order[match.matrixStore] &&
          order[match.dot] < order[match.shadowStore] &&
          order[match.matrixStore] < order[match.latch] &&
          order[match.shadowStore] < order[match.latch])) {
        return false;
    }
    return !match.mirroredInit ||
           (order[match.dot] < order[match.mirroredInit] &&
            order[match.mirroredInit] < order[match.matrixStore] &&
            order[match.mirroredInit] < order[match.shadowStore]);
}

MirStmtPtr makeVectorUpdate(const UpdateMatch& match) {
    const SourceLocation loc = match.loop->loc;
    auto coefficientAddress = cloneMirAddress(*match.matrix);
    coefficientAddress->indices[0] =
        makeScalarLoad(loc, match.row, Type::intType());
    coefficientAddress->indices[1] =
        makeScalarLoad(loc, match.reduction, Type::intType());

    auto destination = cloneMirAddress(*match.matrix);
    destination->indices[0] =
        makeScalarLoad(loc, match.row, Type::intType());
    destination->indices[1] =
        makeScalarLoad(loc, match.column, Type::intType());
    auto source = cloneMirAddress(*match.matrix);
    source->indices[0] =
        makeScalarLoad(loc, match.reduction, Type::intType());
    source->indices[1] =
        makeScalarLoad(loc, match.column, Type::intType());

    auto vector = std::make_unique<MirStmt>();
    vector->kind = MirStmtKind::VectorAxpy;
    vector->loc = loc;
    vector->address = std::move(destination);
    vector->sourceAddress = std::move(source);
    vector->condition = loadAddress(cloneMirAddress(*coefficientAddress));
    vector->expr = makeBinaryExpr(
        loc, "-", makeScalarLoad(loc, match.end, Type::intType()),
        makeScalarLoad(loc, match.column, Type::intType()));
    vector->metadata["operation"] = "-";
    vector->metadata["element_type"] = "i32";
    vector->metadata["alias_guard"] = "proven-noalias";
    vector->metadata["partitioned_row_update"] = "coefficient-major";

    auto guard = std::make_unique<MirStmt>();
    guard->kind = MirStmtKind::If;
    guard->loc = loc;
    guard->condition = makeBinaryExpr(
        loc, "!=", loadAddress(std::move(coefficientAddress)),
        makeIntConst(loc, 0));
    guard->thenStmt = std::move(vector);
    return guard;
}

bool transform(MirFunction& function) {
    UpdateMatch match;
    if (!matchPartitionedUpdate(function, match)) return false;
    const SourceLocation loc = match.loop->loc;

    auto replacement = std::make_unique<MirStmt>();
    replacement->kind = MirStmtKind::Block;
    replacement->loc = loc;
    replacement->metadata["partitioned_row_update"] =
        "coefficient-major-exact-order";
    replacement->statements.push_back(makeScalarStore(
        loc, match.reduction, Type::intType(), makeIntConst(loc, 0)));

    auto reductionLoop = std::make_unique<MirStmt>();
    reductionLoop->kind = MirStmtKind::While;
    reductionLoop->loc = loc;
    reductionLoop->condition = makeBinaryExpr(
        loc, "<", makeScalarLoad(loc, match.reduction, Type::intType()),
        makeScalarLoad(loc, match.row, Type::intType()));
    reductionLoop->body = std::make_unique<MirStmt>();
    reductionLoop->body->kind = MirStmtKind::Block;
    reductionLoop->body->loc = loc;
    reductionLoop->body->statements.push_back(makeVectorUpdate(match));
    reductionLoop->body->statements.push_back(makeScalarStore(
        loc, match.reduction, Type::intType(),
        makeBinaryExpr(
            loc, "+",
            makeScalarLoad(loc, match.reduction, Type::intType()),
            makeIntConst(loc, 1))));
    replacement->statements.push_back(std::move(reductionLoop));

    auto mirrorLoop = cloneMirStmt(*match.loop);
    mirrorLoop->body = std::make_unique<MirStmt>();
    mirrorLoop->body->kind = MirStmtKind::Block;
    mirrorLoop->body->loc = loc;
    auto mirror = cloneMirStmt(*match.shadowStore);
    mirror->expr = loadAddress(cloneMirAddress(*match.matrixStore->address));
    mirrorLoop->body->statements.push_back(std::move(mirror));
    mirrorLoop->body->statements.push_back(cloneMirStmt(*match.latch));
    replacement->statements.push_back(std::move(mirrorLoop));

    *match.loop = std::move(*replacement);
    function.metadata["partitioned_row_update"] =
        "coefficient-major-exact-order";
    return true;
}

}  // namespace

class PartitionedRowUpdatePass final : public MirPass {
public:
    std::string name() const override { return "partitioned-row-update"; }

    bool run(MirModule& module) override {
        bool changed = false;
        for (MirFunction& function : module.functions) {
            changed |= transform(function);
        }
        return changed;
    }
};

MC_DEFINE_MIR_PASS_FACTORY(PartitionedRowUpdatePass)

}  // namespace mc::mir_detail
