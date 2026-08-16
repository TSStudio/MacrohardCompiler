#include "mir_pass_affine_storage.h"

namespace mc::mir_detail::affine_storage {

MirStmtPtr makeBlock(SourceLocation loc) {
    auto result = std::make_unique<MirStmt>();
    result->kind = MirStmtKind::Block;
    result->loc = loc;
    return result;
}

MirExprPtr makeSelect(SourceLocation loc, MirExprPtr condition,
                      MirExprPtr whenTrue, MirExprPtr whenFalse) {
    auto result = std::make_unique<MirExpr>();
    result->kind = MirExprKind::Select;
    result->loc = loc;
    result->type = Type::intType();
    result->operands.push_back(std::move(condition));
    result->operands.push_back(std::move(whenTrue));
    result->operands.push_back(std::move(whenFalse));
    return result;
}

std::unique_ptr<MirAddress> makeArrayAddress(
    SourceLocation loc, const std::string& name, std::vector<MirExprPtr> indices) {
    auto result = std::make_unique<MirAddress>();
    result->loc = loc;
    result->name = name;
    result->type = Type::intType();
    result->indices = std::move(indices);
    return result;
}

MirExprPtr makeArrayLoad(SourceLocation loc, const std::string& name,
                         std::vector<MirExprPtr> indices) {
    auto result = std::make_unique<MirExpr>();
    result->kind = MirExprKind::Load;
    result->loc = loc;
    result->type = Type::intType();
    result->address = makeArrayAddress(loc, name, std::move(indices));
    return result;
}

MirStmtPtr makeArrayStore(SourceLocation loc, const std::string& name,
                          std::vector<MirExprPtr> indices, MirExprPtr value) {
    auto result = std::make_unique<MirStmt>();
    result->kind = MirStmtKind::Store;
    result->loc = loc;
    result->address = makeArrayAddress(loc, name, std::move(indices));
    result->expr = std::move(value);
    return result;
}

bool canonicalUnitLoop(MirStmt& statement, LoopAxis& axis) {
    if (statement.kind != MirStmtKind::While || !statement.body ||
        statement.body->kind != MirStmtKind::Block || !statement.condition ||
        statement.condition->kind != MirExprKind::Binary ||
        statement.condition->op != "<" ||
        statement.condition->operands.size() != 2 ||
        statement.metadata["canonical"] != "true" ||
        statement.metadata["step"] != "1") {
        return false;
    }
    axis.induction = statement.metadata["induction"];
    if (axis.induction.empty() ||
        !parseExactInt(statement.metadata["lower"], axis.lower) ||
        !isLoadOf(statement.condition->operands[0].get(), axis.induction)) {
        return false;
    }
    MirStmt* latch = lastStmtInBody(statement.body.get());
    if (!latch ||
        !matchScalarStore(latch, axis.induction, "+", axis.induction, 1)) {
        return false;
    }
    axis.loop = &statement;
    axis.latch = latch;
    axis.upper = statement.condition->operands[1].get();
    return axis.upper && !exprHasSideEffects(*axis.upper);
}

void directLoops(MirStmt& statement, std::vector<MirStmt*>& loops) {
    if (statement.kind == MirStmtKind::Block) {
        for (MirStmtPtr& child : statement.statements) directLoops(*child, loops);
    } else if (statement.kind == MirStmtKind::While) {
        loops.push_back(&statement);
    }
}

MirStmt* uniqueChildLoop(MirStmt& body) {
    if (body.kind != MirStmtKind::Block) return nullptr;
    MirStmt* result = nullptr;
    for (MirStmtPtr& statement : body.statements) {
        std::vector<MirStmt*> loops;
        directLoops(*statement, loops);
        if (loops.empty()) continue;
        if (loops.size() != 1 || result) return nullptr;
        result = loops.front();
    }
    return result;
}

bool extractNest(MirStmt& root, LoopNest& nest) {
    MirStmt* current = &root;
    while (current) {
        LoopAxis axis;
        if (!canonicalUnitLoop(*current, axis)) return false;
        nest.axes.push_back(axis);
        current = uniqueChildLoop(*current->body);
    }
    return nest.axes.size() >= 2;
}

void collectIndexedStores(MirStmt& statement, std::vector<MirStmt*>& stores,
                          bool& nestedControl) {
    if (statement.kind == MirStmtKind::While ||
        statement.kind == MirStmtKind::ParallelFor ||
        statement.kind == MirStmtKind::If) {
        nestedControl = true;
        return;
    }
    if (statement.kind == MirStmtKind::Store && statement.address &&
        !statement.address->indices.empty()) {
        stores.push_back(&statement);
    }
    if (statement.kind == MirStmtKind::Block) {
        for (MirStmtPtr& child : statement.statements) {
            collectIndexedStores(*child, stores, nestedControl);
        }
    }
}

bool currentIterationAddress(const MirAddress& address, const LoopNest& nest) {
    if (address.indices.size() != nest.axes.size()) return false;
    for (std::size_t dimension = 0; dimension < nest.axes.size(); ++dimension) {
        if (!isLoadOf(address.indices[dimension].get(),
                      nest.axes[dimension].induction)) {
            return false;
        }
    }
    return true;
}

bool affineOffsets(const MirAddress& address, const LoopNest& nest,
                   std::vector<std::int64_t>& offsets) {
    if (address.indices.size() != nest.axes.size()) return false;
    offsets.clear();
    for (std::size_t dimension = 0; dimension < nest.axes.size(); ++dimension) {
        std::int64_t coefficient = 0;
        std::int64_t offset = 0;
        if (!affineInductionIndex(*address.indices[dimension],
                                  nest.axes[dimension].induction, coefficient,
                                  offset) ||
            coefficient != 1) {
            return false;
        }
        offsets.push_back(offset);
    }
    return true;
}

int lexicographicDirection(const std::vector<std::int64_t>& offsets) {
    for (std::int64_t offset : offsets) {
        if (offset < 0) return -1;
        if (offset > 0) return 1;
    }
    return 0;
}

bool upperWithinFill(const MirExpr& fillUpper, const MirExpr& updateUpper) {
    if (sameVectorExpr(fillUpper, updateUpper)) return true;
    return updateUpper.kind == MirExprKind::Binary &&
           updateUpper.op == "-" && updateUpper.operands.size() == 2 &&
           sameVectorExpr(fillUpper, *updateUpper.operands[0]) &&
           isScalarConst(*updateUpper.operands[1]) &&
           intValue(*updateUpper.operands[1]) >= 0;
}

bool compatibleDomains(const LoopNest& fill, const LoopNest& update) {
    if (fill.axes.size() != update.axes.size()) return false;
    for (std::size_t dimension = 0; dimension < fill.axes.size(); ++dimension) {
        if (fill.axes[dimension].lower != 0 ||
            update.axes[dimension].lower < 0 ||
            !upperWithinFill(*fill.axes[dimension].upper,
                             *update.axes[dimension].upper)) {
            return false;
        }
    }
    return true;
}

bool expressionCallsOnlyPure(
    const MirExpr* expression,
    const std::unordered_map<std::string, bool>& pureFunctions) {
    if (!expression) return true;
    if (expression->kind == MirExprKind::Call) {
        const auto found = pureFunctions.find(expression->callee);
        if (found == pureFunctions.end() || !found->second) return false;
    }
    if (expression->address) {
        for (const MirExprPtr& index : expression->address->indices) {
            if (!expressionCallsOnlyPure(index.get(), pureFunctions)) {
                return false;
            }
        }
    }
    for (const MirExprPtr& operand : expression->operands) {
        if (!expressionCallsOnlyPure(operand.get(), pureFunctions)) return false;
    }
    return true;
}

bool initializerCallsOnlyPure(
    const MirInit* initializer,
    const std::unordered_map<std::string, bool>& pureFunctions) {
    if (!initializer) return true;
    if (!expressionCallsOnlyPure(initializer->expr.get(), pureFunctions)) {
        return false;
    }
    for (const MirInitPtr& child : initializer->children) {
        if (!initializerCallsOnlyPure(child.get(), pureFunctions)) return false;
    }
    return true;
}

bool statementCallsOnlyPure(
    const MirStmt& statement,
    const std::unordered_map<std::string, bool>& pureFunctions) {
    if (!initializerCallsOnlyPure(statement.local.init.get(), pureFunctions) ||
        !expressionCallsOnlyPure(statement.expr.get(), pureFunctions) ||
        !expressionCallsOnlyPure(statement.secondaryExpr.get(), pureFunctions) ||
        !expressionCallsOnlyPure(statement.condition.get(), pureFunctions)) {
        return false;
    }
    auto addressCallsOnlyPure = [&](const std::unique_ptr<MirAddress>& address) {
        if (!address) return true;
        for (const MirExprPtr& index : address->indices) {
            if (!expressionCallsOnlyPure(index.get(), pureFunctions)) {
                return false;
            }
        }
        return true;
    };
    if (!addressCallsOnlyPure(statement.address) ||
        !addressCallsOnlyPure(statement.sourceAddress) ||
        !addressCallsOnlyPure(statement.coefficientAddress)) {
        return false;
    }
    for (const MirExprPtr& operand : statement.operands) {
        if (!expressionCallsOnlyPure(operand.get(), pureFunctions)) return false;
    }
    if (statement.thenStmt &&
        !statementCallsOnlyPure(*statement.thenStmt, pureFunctions)) {
        return false;
    }
    if (statement.elseStmt &&
        !statementCallsOnlyPure(*statement.elseStmt, pureFunctions)) {
        return false;
    }
    if (statement.body &&
        !statementCallsOnlyPure(*statement.body, pureFunctions)) {
        return false;
    }
    for (const MirStmtPtr& child : statement.statements) {
        if (!statementCallsOnlyPure(*child, pureFunctions)) return false;
    }
    return true;
}

bool proveConstantFill(
    MirStmt& statement, ContractionProof& proof,
    const std::unordered_map<std::string, bool>& pureFunctions) {
    if (!extractNest(statement, proof.fillNest) ||
        !statementCallsOnlyPure(statement, pureFunctions)) {
        return false;
    }
    MirStmt& body = *proof.fillNest.axes.back().loop->body;
    std::vector<MirStmt*> stores;
    bool nestedControl = false;
    collectIndexedStores(body, stores, nestedControl);
    if (nestedControl || stores.size() != 1 || !stores.front()->expr ||
        !isScalarConst(*stores.front()->expr) ||
        !currentIterationAddress(*stores.front()->address, proof.fillNest)) {
        return false;
    }
    proof.fill = &statement;
    proof.fillStore = stores.front();
    proof.object = proof.fillStore->address->name;
    proof.initialValue = cloneMirExpr(*proof.fillStore->expr);
    return true;
}

std::size_t nextPowerOfTwo(std::size_t value) {
    std::size_t result = 1;
    while (result < value) result *= 2;
    return result;
}

bool inspectObjectExpr(const MirExpr* expression, const ContractionProof& proof,
                       std::size_t& maximumBackwardDistance) {
    if (!expression) return true;
    if (expression->address && expression->address->name == proof.object) {
        if (expression->kind != MirExprKind::Load) return false;
        std::vector<std::int64_t> offsets;
        if (!affineOffsets(*expression->address, proof.updateNest, offsets) ||
            lexicographicDirection(offsets) > 0) {
            return false;
        }
        if (offsets.front() < 0) {
            maximumBackwardDistance =
                std::max(maximumBackwardDistance,
                         static_cast<std::size_t>(-offsets.front()));
        }
    }
    if (expression->address) {
        for (const MirExprPtr& index : expression->address->indices) {
            if (!inspectObjectExpr(index.get(), proof,
                                   maximumBackwardDistance)) {
                return false;
            }
        }
    }
    for (const MirExprPtr& operand : expression->operands) {
        if (!inspectObjectExpr(operand.get(), proof,
                               maximumBackwardDistance)) {
            return false;
        }
    }
    return true;
}

bool inspectUpdateStmt(const MirStmt& statement, ContractionProof& proof,
                       std::size_t& stores,
                       std::size_t& maximumBackwardDistance) {
    if (statement.address && statement.address->name == proof.object) {
        if (statement.kind != MirStmtKind::Store ||
            !currentIterationAddress(*statement.address, proof.updateNest)) {
            return false;
        }
        proof.updateStore = const_cast<MirStmt*>(&statement);
        ++stores;
    }
    auto inspectAddress = [&](const std::unique_ptr<MirAddress>& address) {
        if (!address) return true;
        if (address->name == proof.object) return false;
        for (const MirExprPtr& index : address->indices) {
            if (!inspectObjectExpr(index.get(), proof,
                                   maximumBackwardDistance)) {
                return false;
            }
        }
        return true;
    };
    if (!inspectAddress(statement.sourceAddress) ||
        !inspectAddress(statement.coefficientAddress) ||
        !inspectObjectExpr(statement.expr.get(), proof,
                           maximumBackwardDistance) ||
        !inspectObjectExpr(statement.secondaryExpr.get(), proof,
                           maximumBackwardDistance) ||
        !inspectObjectExpr(statement.condition.get(), proof,
                           maximumBackwardDistance)) {
        return false;
    }
    auto inspectInit = [&](const MirInit* init, auto&& self) -> bool {
        if (!init) return true;
        if (!inspectObjectExpr(init->expr.get(), proof,
                               maximumBackwardDistance)) {
            return false;
        }
        for (const MirInitPtr& child : init->children) {
            if (!self(child.get(), self)) return false;
        }
        return true;
    };
    if (!inspectInit(statement.local.init.get(), inspectInit)) return false;
    for (const MirExprPtr& operand : statement.operands) {
        if (!inspectObjectExpr(operand.get(), proof,
                               maximumBackwardDistance)) {
            return false;
        }
    }
    if (statement.thenStmt &&
        !inspectUpdateStmt(*statement.thenStmt, proof, stores,
                           maximumBackwardDistance)) {
        return false;
    }
    if (statement.elseStmt &&
        !inspectUpdateStmt(*statement.elseStmt, proof, stores,
                           maximumBackwardDistance)) {
        return false;
    }
    if (statement.body &&
        !inspectUpdateStmt(*statement.body, proof, stores,
                           maximumBackwardDistance)) {
        return false;
    }
    for (const MirStmtPtr& child : statement.statements) {
        if (!inspectUpdateStmt(*child, proof, stores,
                               maximumBackwardDistance)) {
            return false;
        }
    }
    return true;
}

bool proveUpdate(MirStmt& statement, ContractionProof& proof) {
    if (!extractNest(statement, proof.updateNest) ||
        !compatibleDomains(proof.fillNest, proof.updateNest) ||
        stmtHasCall(statement)) {
        return false;
    }
    std::size_t stores = 0;
    std::size_t maximumBackwardDistance = 0;
    proof.updateStore = nullptr;
    if (!inspectUpdateStmt(statement, proof, stores,
                           maximumBackwardDistance) ||
        stores != 1 || !proof.updateStore) {
        return false;
    }
    proof.update = &statement;
    proof.ringPlanes = nextPowerOfTwo(maximumBackwardDistance + 1);
    if (statement.metadata["wavefront_requested"] == "true") {
        const std::int64_t distance =
            parseInt(statement.metadata["wavefront_max_distance"]);
        std::int64_t tile =
            parseInt(statement.metadata["wavefront_tile_size"]);
        if (distance < 0 || tile <= 0 || (tile & (tile - 1)) != 0) {
            return false;
        }
        const std::size_t capacity =
            static_cast<std::size_t>(proof.objectType.dims.front());
        auto requiredRing = [&]() {
            return std::max(
                proof.ringPlanes,
                nextPowerOfTwo(static_cast<std::size_t>(distance * tile) + 1));
        };
        while (tile > 1 && requiredRing() > capacity) tile /= 2;
        proof.ringPlanes = requiredRing();
        statement.metadata["wavefront_tile_size"] = std::to_string(tile);
        statement.metadata["wavefront_ring_planes"] =
            std::to_string(proof.ringPlanes);
    }
    return proof.ringPlanes <=
           static_cast<std::size_t>(proof.objectType.dims.front());
}

bool containsObjectExpr(const MirExpr* expression, const std::string& object) {
    if (!expression) return false;
    if (expression->address && expression->address->name == object) return true;
    if (expression->address) {
        for (const MirExprPtr& index : expression->address->indices) {
            if (containsObjectExpr(index.get(), object)) return true;
        }
    }
    for (const MirExprPtr& operand : expression->operands) {
        if (containsObjectExpr(operand.get(), object)) return true;
    }
    return false;
}

bool containsObjectStmt(const MirStmt& statement, const std::string& object) {
    auto addressContains = [&](const std::unique_ptr<MirAddress>& address) {
        if (!address) return false;
        if (address->name == object) return true;
        return std::any_of(address->indices.begin(), address->indices.end(),
                           [&](const MirExprPtr& index) {
                               return containsObjectExpr(index.get(), object);
                           });
    };
    if (addressContains(statement.address) ||
        addressContains(statement.sourceAddress) ||
        addressContains(statement.coefficientAddress) ||
        containsObjectExpr(statement.expr.get(), object) ||
        containsObjectExpr(statement.secondaryExpr.get(), object) ||
        containsObjectExpr(statement.condition.get(), object)) {
        return true;
    }
    auto initContains = [&](const MirInit* init, auto&& self) -> bool {
        if (!init) return false;
        if (containsObjectExpr(init->expr.get(), object)) return true;
        for (const MirInitPtr& child : init->children) {
            if (self(child.get(), self)) return true;
        }
        return false;
    };
    if (initContains(statement.local.init.get(), initContains)) return true;
    for (const MirExprPtr& operand : statement.operands) {
        if (containsObjectExpr(operand.get(), object)) return true;
    }
    if (statement.thenStmt && containsObjectStmt(*statement.thenStmt, object)) {
        return true;
    }
    if (statement.elseStmt && containsObjectStmt(*statement.elseStmt, object)) {
        return true;
    }
    if (statement.body && containsObjectStmt(*statement.body, object)) {
        return true;
    }
    for (const MirStmtPtr& child : statement.statements) {
        if (containsObjectStmt(*child, object)) return true;
    }
    return false;
}

void collectOutputAddresses(MirExpr* expression, const ContractionProof& proof,
                            bool outputContext,
                            std::vector<SliceDemand>& demands, bool& invalid) {
    if (!expression || invalid) return;
    const bool nestedOutput =
        outputContext || (expression->kind == MirExprKind::Call &&
                          expression->callee == "putarray");
    if (expression->address && expression->address->name == proof.object) {
        if (!nestedOutput || expression->kind != MirExprKind::Address ||
            expression->address->indices.size() + 1 !=
                proof.objectType.dims.size()) {
            invalid = true;
            return;
        }
        SliceDemand demand;
        demand.addressExpr = expression;
        for (const MirExprPtr& index : expression->address->indices) {
            demand.prefix.push_back(cloneMirExpr(*index));
        }
        demands.push_back(std::move(demand));
    }
    if (expression->address) {
        for (MirExprPtr& index : expression->address->indices) {
            collectOutputAddresses(index.get(), proof, nestedOutput, demands,
                                   invalid);
        }
    }
    for (MirExprPtr& operand : expression->operands) {
        collectOutputAddresses(operand.get(), proof, nestedOutput, demands,
                               invalid);
    }
}

MirExprPtr loopExitValue(const LoopAxis& axis) {
    const SourceLocation loc = axis.loop->loc;
    MirExprPtr upper = cloneMirExpr(*axis.upper);
    return makeSelect(
        loc,
        makeBinaryExpr(loc, "<", makeIntConst(loc, axis.lower),
                       cloneMirExpr(*axis.upper)),
        std::move(upper), makeIntConst(loc, axis.lower));
}

bool collectDemands(const MirModule& module, ContractionProof& proof,
                    std::vector<SliceDemand>& demands) {
    for (const MirFunction& function : module.functions) {
        if (&function != proof.function && function.body &&
            containsObjectStmt(*function.body, proof.object)) {
            return false;
        }
    }

    const auto& statements = proof.function->body->statements;
    for (std::size_t index = 0; index < statements.size(); ++index) {
        if (index == proof.fillIndex || index == proof.updateIndex) continue;
        MirStmt& statement = *statements[index];
        if (!containsObjectStmt(statement, proof.object)) continue;
        if (index <= proof.updateIndex || statement.kind != MirStmtKind::Eval ||
            !statement.expr || statement.expr->kind != MirExprKind::Call ||
            statement.expr->callee != "putarray") {
            return false;
        }
        bool invalid = false;
        collectOutputAddresses(statement.expr.get(), proof, false, demands,
                               invalid);
        if (invalid) return false;
    }
    if (demands.empty()) return false;

    std::unordered_map<std::string, MirExprPtr> exits;
    for (const LoopAxis& axis : proof.updateNest.axes) {
        exits[axis.induction] = loopExitValue(axis);
    }
    for (SliceDemand& demand : demands) {
        for (MirExprPtr& index : demand.prefix) {
            index = substituteExpr(*index, exits);
            if (exprHasSideEffects(*index)) return false;
        }
    }
    return true;
}

}  // namespace mc::mir_detail::affine_storage
