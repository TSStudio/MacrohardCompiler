#include "mir_pass_support.h"

namespace mc::mir_detail {

const MirAddress* loadedVectorAddress(const MirExpr* expr) {
    return expr && expr->kind == MirExprKind::Load && expr->address ? expr->address.get() : nullptr;
}

bool continuousVectorAddress(const MirAddress& address, const std::string& induction) {
    if (addressHasSideEffects(address) || address.indices.empty() ||
        !isLoadOf(address.indices.back().get(), induction)) {
        return false;
    }
    for (std::size_t i = 0; i + 1 < address.indices.size(); ++i) {
        if (exprReadsName(address.indices[i].get(), induction)) return false;
    }
    return true;
}

std::unique_ptr<MirAddress> vectorBaseAddress(const MirAddress& address) {
    std::unique_ptr<MirAddress> result = cloneMirAddress(address);
    result->indices.back() = makeIntConst(address.loc, 0);
    return result;
}

namespace {

struct VectorLoopMatch {
    std::string induction;
    std::int64_t lower = 0;
    MirExprPtr count;
    MirStmtPtr store;
};

MirExprPtr expandVectorTemporary(
    const MirExpr& expression,
    const std::unordered_map<std::string, MirExprPtr>& definitions,
    std::set<std::string>& active) {
    if (expression.kind == MirExprKind::Load && expression.address &&
        expression.address->indices.empty()) {
        auto definition = definitions.find(expression.address->name);
        if (definition != definitions.end()) {
            if (!active.insert(expression.address->name).second) return nullptr;
            MirExprPtr expanded =
                expandVectorTemporary(*definition->second, definitions, active);
            active.erase(expression.address->name);
            return expanded;
        }
    }
    MirExprPtr result = cloneMirExpr(expression);
    if (result->address) {
        for (MirExprPtr& index : result->address->indices) {
            index = expandVectorTemporary(*index, definitions, active);
            if (!index) return nullptr;
        }
    }
    for (MirExprPtr& operand : result->operands) {
        operand = expandVectorTemporary(*operand, definitions, active);
        if (!operand) return nullptr;
    }
    return result;
}

bool expandVectorAddress(
    MirAddress& address,
    const std::unordered_map<std::string, MirExprPtr>& definitions) {
    std::set<std::string> active;
    for (MirExprPtr& index : address.indices) {
        index = expandVectorTemporary(*index, definitions, active);
        if (!index) return false;
    }
    return !addressHasSideEffects(address);
}

bool matchVectorLoop(MirStmtPtr& loop, VectorLoopMatch& result,
                     bool allowScalarVisibleStore = false) {
    if (!loop || loop->kind != MirStmtKind::While || !loop->condition ||
        !loop->body || loop->metadata["canonical"] != "true" ||
        loop->metadata["step"] != "1" ||
        loop->metadata["bound_op"] != "<" ||
        loop->condition->kind != MirExprKind::Binary ||
        loop->condition->op != "<" ||
        loop->condition->operands.size() != 2 ||
        !parseExactInt(loop->metadata["lower"], result.lower) ||
        result.lower < 0) {
        return false;
    }
    result.induction = loop->metadata["induction"];
    if (result.induction.empty() ||
        !isLoadOf(loop->condition->operands[0].get(), result.induction) ||
        exprHasSideEffects(*loop->condition->operands[1])) {
        return false;
    }

    std::vector<MirStmt*> statements;
    collectTransparentStatements(*loop->body, statements);
    std::set<std::string> scalarLocals;
    std::unordered_map<std::string, MirExprPtr> definitions;
    MirStmt* visibleStore = nullptr;
    std::size_t visibleStoreIndex = 0;
    std::size_t latchIndex = 0;
    bool sawLatch = false;
    std::set<std::string> visibleWrites;
    for (std::size_t index = 0; index < statements.size(); ++index) {
        MirStmt& statement = *statements[index];
        if (statement.kind == MirStmtKind::Eval &&
            (!statement.expr || !exprHasSideEffects(*statement.expr))) {
            continue;
        }
        if (statement.kind == MirStmtKind::Local &&
            statement.local.type.isScalar() && statement.local.init &&
            statement.local.init->kind == MirInitKind::Expr &&
            statement.local.init->expr &&
            !exprHasSideEffects(*statement.local.init->expr)) {
            scalarLocals.insert(statement.local.name);
            std::set<std::string> active;
            MirExprPtr expanded = expandVectorTemporary(
                *statement.local.init->expr, definitions, active);
            if (!expanded) return false;
            definitions[statement.local.name] = std::move(expanded);
            continue;
        }
        if (statement.kind != MirStmtKind::Store || !statement.address ||
            !statement.expr) {
            return false;
        }
        if (isScalarAddressOf(statement.address.get(), result.induction)) {
            std::string step;
            if (sawLatch ||
                !matchStepExpr(statement.expr.get(), result.induction, step) ||
                step != "1") {
                return false;
            }
            sawLatch = true;
            latchIndex = index;
            continue;
        }
        if (statement.address->indices.empty() &&
            scalarLocals.count(statement.address->name)) {
            if (exprHasSideEffects(*statement.expr)) return false;
            std::set<std::string> active;
            MirExprPtr expanded =
                expandVectorTemporary(*statement.expr, definitions, active);
            if (!expanded) return false;
            definitions[statement.address->name] = std::move(expanded);
            continue;
        }
        if (visibleStore ||
            (statement.address->indices.empty() && !allowScalarVisibleStore)) {
            return false;
        }
        visibleStore = &statement;
        visibleStoreIndex = index;
        result.store = cloneMirStmt(statement);
        std::set<std::string> active;
        result.store->expr =
            expandVectorTemporary(*statement.expr, definitions, active);
        if (!result.store->expr || !result.store->address ||
            !expandVectorAddress(*result.store->address, definitions) ||
            exprHasSideEffects(*result.store->expr)) {
            return false;
        }
        visibleWrites.insert(statement.address->name);
    }
    if (!visibleStore || !sawLatch || visibleStoreIndex >= latchIndex ||
        (!allowScalarVisibleStore &&
         !continuousVectorAddress(*result.store->address, result.induction))) {
        return false;
    }

    std::set<std::string> upperReads;
    collectExprReads(*loop->condition->operands[1], upperReads);
    for (const std::string& write : visibleWrites) {
        if (upperReads.count(write) != 0) return false;
    }

    if (result.lower == 0) {
        result.count = cloneMirExpr(*loop->condition->operands[1]);
    } else {
        result.count = makeBinaryExpr(
            loop->loc, "-", cloneMirExpr(*loop->condition->operands[1]),
            makeIntConst(loop->loc, result.lower));
    }
    return true;
}

std::unique_ptr<MirAddress> vectorBaseAddress(const MirAddress& address,
                                              std::int64_t lower) {
    std::unique_ptr<MirAddress> result = cloneMirAddress(address);
    result->indices.back() = makeIntConst(address.loc, lower);
    return result;
}

void attachVectorLoopMetadata(MirStmt& vector, const VectorLoopMatch& match) {
    vector.metadata["induction"] = match.induction;
    if (match.lower != 0) {
        vector.metadata["vector_lower"] = std::to_string(match.lower);
    }
}

}  // namespace

bool tryVectorizeMulAdd(MirStmtPtr& loop) {
    VectorLoopMatch match;
    if (!matchVectorLoop(loop, match)) return false;
    MirStmt& store = *match.store;
    const std::string& induction = match.induction;

    const MirExpr* sum = store.expr.get();
    if (sum->kind != MirExprKind::Binary || sum->op != "+" || sum->operands.size() != 2) {
        return false;
    }
    const MirExpr* multiply = nullptr;
    const MirExpr* sourceLoad = nullptr;
    for (int side = 0; side < 2; ++side) {
        const MirExpr* candidate = sum->operands[side].get();
        if (candidate->kind == MirExprKind::Binary && candidate->op == "*" &&
            candidate->operands.size() == 2) {
            multiply = candidate;
            sourceLoad = sum->operands[1 - side].get();
            break;
        }
    }
    const MirAddress* source = loadedVectorAddress(sourceLoad);
    if (!multiply || !source || !continuousVectorAddress(*source, induction)) return false;

    const MirAddress* coefficient = nullptr;
    bool foundDestinationLoad = false;
    for (int side = 0; side < 2; ++side) {
        const MirAddress* loaded = loadedVectorAddress(multiply->operands[side].get());
        if (!loaded) continue;
        if (sameVectorAddress(*loaded, *store.address)) {
            foundDestinationLoad = true;
            coefficient = loadedVectorAddress(multiply->operands[1 - side].get());
            break;
        }
    }
    if (!foundDestinationLoad || !coefficient || coefficient->indices.empty()) return false;
    for (const MirExprPtr& index : coefficient->indices) {
        if (exprReadsName(index.get(), induction)) return false;
    }

    MirStmtPtr vector = std::make_unique<MirStmt>();
    vector->kind = MirStmtKind::VectorMulAdd;
    vector->loc = loop->loc;
    vector->address = vectorBaseAddress(*store.address, match.lower);
    vector->sourceAddress = vectorBaseAddress(*source, match.lower);
    vector->coefficientAddress = cloneMirAddress(*coefficient);
    vector->expr = std::move(match.count);
    attachVectorLoopMetadata(*vector, match);
    vector->metadata["vector_width"] = "4";
    vector->metadata["alias_guard"] = "runtime";
    loop = std::move(vector);
    return true;
}

bool vectorizeMulAddStmt(MirStmtPtr& stmt) {
    if (!stmt) return false;
    bool changed = false;
    if (stmt->thenStmt) changed |= vectorizeMulAddStmt(stmt->thenStmt);
    if (stmt->elseStmt) changed |= vectorizeMulAddStmt(stmt->elseStmt);
    if (stmt->body) changed |= vectorizeMulAddStmt(stmt->body);
    for (MirStmtPtr& child : stmt->statements) changed |= vectorizeMulAddStmt(child);
    changed |= tryVectorizeMulAdd(stmt);
    return changed;
}

class VectorizeMulAddPass final : public MirPass {
public:
    std::string name() const override { return "vectorize-muladd"; }
    bool run(MirModule& module) override {
        bool changed = false;
        for (MirFunction& function : module.functions) {
            changed |= vectorizeMulAddStmt(function.body);
        }
        return changed;
    }
};

bool matchCanonicalVectorLoop(MirStmtPtr& loop, std::string& induction, MirStmt*& store,
                              MirExpr*& upper) {
    VectorLoopMatch match;
    if (!matchVectorLoop(loop, match) || match.lower != 0) return false;
    induction = match.induction;
    std::vector<MirStmt*> statements;
    collectTransparentStatements(*loop->body, statements);
    store = nullptr;
    for (MirStmt* statement : statements) {
        if (statement->kind == MirStmtKind::Store && statement->address &&
            !statement->address->indices.empty()) {
            if (store) return false;
            store = statement;
        }
    }
    upper = loop->condition->operands[1].get();
    return store != nullptr;
}

bool tryVectorizeAxpy(MirStmtPtr& loop) {
    VectorLoopMatch match;
    if (!matchVectorLoop(loop, match)) return false;
    const std::string& induction = match.induction;
    MirStmt* store = match.store.get();
    MirExpr* expression = store->expr.get();
    if (expression->kind != MirExprKind::Binary || expression->operands.size() != 2 ||
        (expression->op != "+" && expression->op != "-")) {
        return false;
    }
    const MirExpr* destinationLoad = nullptr;
    const MirExpr* product = nullptr;
    std::string operation = expression->op;
    if (operation == "-") {
        destinationLoad = expression->operands[0].get();
        product = expression->operands[1].get();
    } else {
        for (int side = 0; side < 2; ++side) {
            const MirAddress* loaded = loadedVectorAddress(expression->operands[side].get());
            if (loaded && sameVectorAddress(*loaded, *store->address)) {
                destinationLoad = expression->operands[side].get();
                product = expression->operands[1 - side].get();
                break;
            }
        }
    }
    const MirAddress* destination = loadedVectorAddress(destinationLoad);
    if (!destination || !sameVectorAddress(*destination, *store->address) || !product ||
        product->kind != MirExprKind::Binary || product->op != "*" ||
        product->operands.size() != 2) {
        return false;
    }
    const MirAddress* source = nullptr;
    const MirExpr* coefficient = nullptr;
    for (int side = 0; side < 2; ++side) {
        const MirAddress* candidate = loadedVectorAddress(product->operands[side].get());
        if (candidate && continuousVectorAddress(*candidate, induction)) {
            source = candidate;
            coefficient = product->operands[1 - side].get();
            break;
        }
    }
    if (!source || !coefficient || exprReadsName(coefficient, induction) ||
        exprHasSideEffects(*coefficient) || store->expr->type.dims.size() != 0 ||
        (store->expr->type.scalar != ScalarKind::Int &&
         store->expr->type.scalar != ScalarKind::Float)) {
        return false;
    }
    MirStmtPtr vector = std::make_unique<MirStmt>();
    vector->kind = MirStmtKind::VectorAxpy;
    vector->loc = loop->loc;
    vector->address = vectorBaseAddress(*store->address, match.lower);
    vector->sourceAddress = vectorBaseAddress(*source, match.lower);
    vector->condition = cloneMirExpr(*coefficient);
    vector->expr = std::move(match.count);
    attachVectorLoopMetadata(*vector, match);
    vector->metadata["operation"] = operation;
    vector->metadata["element_type"] = store->expr->type.scalar == ScalarKind::Float ? "f32"
                                                                                     : "i32";
    vector->metadata["alias_guard"] = "runtime";
    loop = std::move(vector);
    return true;
}

bool matchInvariantVectorProduct(const MirExpr* expression, const std::string& induction,
                                 const MirAddress*& source, const MirExpr*& coefficient) {
    if (!expression || expression->kind != MirExprKind::Binary || expression->op != "*" ||
        expression->operands.size() != 2) {
        return false;
    }
    for (int side = 0; side < 2; ++side) {
        const MirAddress* candidate = loadedVectorAddress(expression->operands[side].get());
        const MirExpr* invariant = expression->operands[1 - side].get();
        if (candidate && continuousVectorAddress(*candidate, induction) &&
            !exprReadsName(invariant, induction) && !exprHasSideEffects(*invariant)) {
            source = candidate;
            coefficient = invariant;
            return true;
        }
    }
    return false;
}

bool tryVectorizeAffine(MirStmtPtr& loop) {
    VectorLoopMatch match;
    if (!matchVectorLoop(loop, match)) return false;
    const std::string& induction = match.induction;
    MirStmt* store = match.store.get();
    if (store->expr->type.scalar != ScalarKind::Int ||
        !store->expr->type.dims.empty()) {
        return false;
    }
    const MirExpr* sum = store->expr.get();
    if (sum->kind != MirExprKind::Binary || sum->op != "+" || sum->operands.size() != 2) {
        return false;
    }
    const MirAddress* source0 = nullptr;
    const MirAddress* source1 = nullptr;
    const MirExpr* coefficient0 = nullptr;
    const MirExpr* coefficient1 = nullptr;
    if (!matchInvariantVectorProduct(sum->operands[0].get(), induction, source0,
                                     coefficient0) ||
        !matchInvariantVectorProduct(sum->operands[1].get(), induction, source1,
                                     coefficient1)) {
        return false;
    }

    MirStmtPtr vector = std::make_unique<MirStmt>();
    vector->kind = MirStmtKind::VectorAxpy;
    vector->loc = loop->loc;
    vector->address = vectorBaseAddress(*store->address, match.lower);
    vector->sourceAddress = vectorBaseAddress(*source0, match.lower);
    vector->coefficientAddress = vectorBaseAddress(*source1, match.lower);
    vector->condition = cloneMirExpr(*coefficient0);
    vector->secondaryExpr = cloneMirExpr(*coefficient1);
    vector->expr = std::move(match.count);
    attachVectorLoopMetadata(*vector, match);
    vector->metadata["element_type"] = "i32";
    vector->metadata["mode"] = "affine-two-source";
    vector->metadata["alias_guard"] = "runtime";
    loop = std::move(vector);
    return true;
}

bool vectorizeAffineStmt(MirStmtPtr& stmt) {
    if (!stmt) return false;
    bool changed = false;
    if (stmt->thenStmt) changed |= vectorizeAffineStmt(stmt->thenStmt);
    if (stmt->elseStmt) changed |= vectorizeAffineStmt(stmt->elseStmt);
    if (stmt->body) changed |= vectorizeAffineStmt(stmt->body);
    for (MirStmtPtr& child : stmt->statements) changed |= vectorizeAffineStmt(child);
    return tryVectorizeAffine(stmt) || changed;
}

class VectorizeAffinePass final : public MirPass {
public:
    std::string name() const override { return "vectorize-affine"; }
    bool run(MirModule& module) override {
        bool changed = false;
        for (MirFunction& function : module.functions) {
            changed |= vectorizeAffineStmt(function.body);
        }
        return changed;
    }
};

bool vectorizeAxpyStmt(MirStmtPtr& stmt) {
    if (!stmt) return false;
    bool changed = false;
    if (stmt->thenStmt) changed |= vectorizeAxpyStmt(stmt->thenStmt);
    if (stmt->elseStmt) changed |= vectorizeAxpyStmt(stmt->elseStmt);
    if (stmt->body) changed |= vectorizeAxpyStmt(stmt->body);
    for (MirStmtPtr& child : stmt->statements) changed |= vectorizeAxpyStmt(child);
    return tryVectorizeAxpy(stmt) || changed;
}

class VectorizeAxpyPass final : public MirPass {
public:
    std::string name() const override { return "vectorize-axpy"; }
    bool run(MirModule& module) override {
        bool changed = false;
        for (MirFunction& function : module.functions) changed |= vectorizeAxpyStmt(function.body);
        return changed;
    }
};

bool tryVectorizeDotReduction(MirStmtPtr& loop) {
    VectorLoopMatch match;
    if (!matchVectorLoop(loop, match, true)) return false;
    const std::string& induction = match.induction;
    MirStmt& reduction = *match.store;
    if (reduction.kind != MirStmtKind::Store || !reduction.address ||
        !reduction.expr || !isScalarAddressOf(reduction.address.get(), reduction.address->name) ||
        reduction.address->name == induction) {
        return false;
    }

    const MirExpr* expression = reduction.expr.get();
    if (expression->kind != MirExprKind::Binary ||
        (expression->op != "+" && expression->op != "-") ||
        expression->operands.size() != 2 ||
        expression->type.scalar != ScalarKind::Int ||
        !expression->type.dims.empty()) {
        return false;
    }
    const std::string accumulator = reduction.address->name;
    const MirExpr* product = nullptr;
    if (expression->op == "-") {
        if (!isLoadOf(expression->operands[0].get(), accumulator)) return false;
        product = expression->operands[1].get();
    } else {
        for (int side = 0; side < 2; ++side) {
            if (isLoadOf(expression->operands[side].get(), accumulator)) {
                product = expression->operands[1 - side].get();
                break;
            }
        }
    }
    if (!product || product->kind != MirExprKind::Binary ||
        product->op != "*" || product->operands.size() != 2) {
        return false;
    }
    const MirAddress* lhs = loadedVectorAddress(product->operands[0].get());
    const MirAddress* rhs = loadedVectorAddress(product->operands[1].get());
    if (!lhs || !rhs || !continuousVectorAddress(*lhs, induction) ||
        !continuousVectorAddress(*rhs, induction) ||
        lhs->type.scalar != ScalarKind::Int ||
        rhs->type.scalar != ScalarKind::Int) {
        return false;
    }

    MirStmtPtr vector = std::make_unique<MirStmt>();
    vector->kind = MirStmtKind::VectorMulAdd;
    vector->loc = loop->loc;
    vector->address = vectorBaseAddress(*lhs, match.lower);
    vector->sourceAddress = vectorBaseAddress(*rhs, match.lower);
    vector->expr = std::move(match.count);
    vector->metadata = loop->metadata;
    vector->metadata["mode"] = "dot-reduction-i32";
    vector->metadata["operation"] = expression->op;
    vector->metadata["reduction"] = accumulator;
    attachVectorLoopMetadata(*vector, match);
    vector->metadata["vector_width"] = "16";
    vector->metadata["reduction_proof"] =
        "canonical-unit-stride-wrapping-i32";
    loop = std::move(vector);
    return true;
}

bool vectorizeDotReductionStmt(MirStmtPtr& stmt) {
    if (!stmt) return false;
    bool changed = false;
    if (stmt->thenStmt) changed |= vectorizeDotReductionStmt(stmt->thenStmt);
    if (stmt->elseStmt) changed |= vectorizeDotReductionStmt(stmt->elseStmt);
    if (stmt->body) changed |= vectorizeDotReductionStmt(stmt->body);
    for (MirStmtPtr& child : stmt->statements) {
        changed |= vectorizeDotReductionStmt(child);
    }
    return tryVectorizeDotReduction(stmt) || changed;
}

class VectorizeDotReductionPass final : public MirPass {
public:
    std::string name() const override { return "vectorize-dot-reduction"; }
    bool run(MirModule& module) override {
        bool changed = false;
        for (MirFunction& function : module.functions) {
            changed |= vectorizeDotReductionStmt(function.body);
        }
        return changed;
    }
};

bool addressHasTwoScalarIndices(const MirAddress& address, const std::string& first,
                                const std::string& second) {
    return address.indices.size() == 2 &&
           isLoadOf(address.indices[0].get(), first) &&
           isLoadOf(address.indices[1].get(), second);
}

MC_DEFINE_MIR_PASS_FACTORY(VectorizeMulAddPass)
MC_DEFINE_MIR_PASS_FACTORY(VectorizeAffinePass)
MC_DEFINE_MIR_PASS_FACTORY(VectorizeAxpyPass)
MC_DEFINE_MIR_PASS_FACTORY(VectorizeDotReductionPass)

}  // namespace mc::mir_detail
