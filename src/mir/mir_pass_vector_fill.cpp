#include "mir_pass_support.h"

namespace mc::mir_detail {

namespace {

constexpr std::int64_t kA53MaxVectorIotaPeriod = 256;

struct FillLoopMatch {
    std::string induction;
    std::int64_t lower = 0;
    MirExprPtr count;
    std::vector<MirStmtPtr> stores;
};

MirExprPtr expandFillTemporary(
    const MirExpr& expression,
    const std::unordered_map<std::string, MirExprPtr>& definitions,
    std::set<std::string>& active) {
    if (expression.kind == MirExprKind::Load && expression.address &&
        expression.address->indices.empty()) {
        auto definition = definitions.find(expression.address->name);
        if (definition != definitions.end()) {
            if (!active.insert(expression.address->name).second) return nullptr;
            MirExprPtr expanded =
                expandFillTemporary(*definition->second, definitions, active);
            active.erase(expression.address->name);
            return expanded;
        }
    }
    MirExprPtr result = cloneMirExpr(expression);
    if (result->address) {
        for (MirExprPtr& index : result->address->indices) {
            index = expandFillTemporary(*index, definitions, active);
            if (!index) return nullptr;
        }
    }
    for (MirExprPtr& operand : result->operands) {
        operand = expandFillTemporary(*operand, definitions, active);
        if (!operand) return nullptr;
    }
    return result;
}

bool expandFillAddress(
    MirAddress& address,
    const std::unordered_map<std::string, MirExprPtr>& definitions) {
    std::set<std::string> active;
    for (MirExprPtr& index : address.indices) {
        index = expandFillTemporary(*index, definitions, active);
        if (!index) return false;
    }
    return !addressHasSideEffects(address);
}

bool matchFillLoop(MirStmtPtr& loop, std::size_t storeCount,
                   FillLoopMatch& result) {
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
    std::unordered_map<std::string, MirExprPtr> definitions;
    std::set<std::string> scalarLocals;
    bool sawLatch = false;
    std::size_t lastStoreIndex = 0;
    std::size_t latchIndex = 0;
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
            MirExprPtr expanded = expandFillTemporary(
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
                expandFillTemporary(*statement.expr, definitions, active);
            if (!expanded) return false;
            definitions[statement.address->name] = std::move(expanded);
            continue;
        }
        if (statement.address->indices.empty() ||
            result.stores.size() == storeCount ||
            !continuousVectorAddress(*statement.address, result.induction)) {
            return false;
        }
        MirStmtPtr store = cloneMirStmt(statement);
        std::set<std::string> active;
        store->expr = expandFillTemporary(*statement.expr, definitions, active);
        if (!store->expr || !store->address ||
            !expandFillAddress(*store->address, definitions) ||
            exprHasSideEffects(*store->expr)) {
            return false;
        }
        visibleWrites.insert(statement.address->name);
        result.stores.push_back(std::move(store));
        lastStoreIndex = index;
    }
    if (!sawLatch || result.stores.size() != storeCount ||
        lastStoreIndex >= latchIndex) {
        return false;
    }
    std::set<std::string> upperReads;
    collectExprReads(*loop->condition->operands[1], upperReads);
    for (const std::string& write : visibleWrites) {
        if (upperReads.count(write) != 0) return false;
    }
    result.count = result.lower == 0
                       ? cloneMirExpr(*loop->condition->operands[1])
                       : makeBinaryExpr(
                             loop->loc, "-",
                             cloneMirExpr(*loop->condition->operands[1]),
                             makeIntConst(loop->loc, result.lower));
    return true;
}

std::unique_ptr<MirAddress> fillBaseAddress(const MirAddress& address,
                                            std::int64_t lower) {
    std::unique_ptr<MirAddress> result = cloneMirAddress(address);
    result->indices.back() = makeIntConst(address.loc, lower);
    return result;
}

void attachFillLoopMetadata(MirStmt& vector, const FillLoopMatch& match) {
    vector.metadata["induction"] = match.induction;
    if (match.lower != 0) {
        vector.metadata["vector_lower"] = std::to_string(match.lower);
    }
}

}  // namespace

bool tryVectorizeFill(MirStmtPtr& loop) {
    FillLoopMatch match;
    if (!matchFillLoop(loop, 2, match)) return false;
    MirStmt& first = *match.stores[0];
    MirStmt& second = *match.stores[1];
    if (
        first.expr->type.scalar != ScalarKind::Int || !first.expr->type.dims.empty() ||
        second.expr->type.scalar != ScalarKind::Int || !second.expr->type.dims.empty() ||
        !isIntegerConstant(first.expr.get(), intValue(*first.expr)) ||
        !isIntegerConstant(second.expr.get(), intValue(*second.expr))) {
        return false;
    }

    MirStmtPtr vector = std::make_unique<MirStmt>();
    vector->kind = MirStmtKind::VectorFill;
    vector->loc = loop->loc;
    vector->address = fillBaseAddress(*first.address, match.lower);
    vector->sourceAddress = fillBaseAddress(*second.address, match.lower);
    vector->condition = cloneMirExpr(*first.expr);
    vector->secondaryExpr = cloneMirExpr(*second.expr);
    vector->expr = std::move(match.count);
    attachFillLoopMetadata(*vector, match);
    vector->metadata["vector_width"] = "4";
    vector->metadata["alias_guard"] = "runtime";
    loop = std::move(vector);
    return true;
}

const MirStmt* unwrapSingleStatement(const MirStmt* stmt) {
    if (!stmt) return nullptr;
    if (stmt->kind != MirStmtKind::Block) return stmt;
    return stmt->statements.size() == 1 ? stmt->statements.front().get() : nullptr;
}

bool matchPeriodicIotaCondition(const MirExpr* condition, const std::string& induction,
                                std::int64_t& period) {
    if (!condition || condition->kind != MirExprKind::Binary || condition->op != "==" ||
        condition->operands.size() != 2 || !isIntegerConstant(condition->operands[1].get(), 0)) {
        return false;
    }
    const MirExpr* remainder = condition->operands[0].get();
    if (!remainder || remainder->kind != MirExprKind::Binary || remainder->op != "%" ||
        remainder->operands.size() != 2 || !isLoadOf(remainder->operands[0].get(), induction) ||
        !isScalarConst(*remainder->operands[1])) {
        return false;
    }
    period = intValue(*remainder->operands[1]);
    return period >= 2 && period <= kA53MaxVectorIotaPeriod &&
           (period & (period - 1)) == 0;
}

bool tryVectorizePeriodicIotaFill(MirStmtPtr& loop) {
    if (!loop || loop->kind != MirStmtKind::While || !loop->condition || !loop->body ||
        loop->body->kind != MirStmtKind::Block ||
        loop->metadata["canonical"] != "true" ||
        loop->metadata["step"] != "1" || loop->metadata["bound_op"] != "<") {
        return false;
    }
    const std::string induction = loop->metadata["induction"];
    std::int64_t lower = 0;
    if (induction.empty() || loop->condition->kind != MirExprKind::Binary ||
        loop->condition->operands.size() != 2 ||
        !isLoadOf(loop->condition->operands[0].get(), induction) ||
        exprHasSideEffects(*loop->condition->operands[1]) ||
        !parseExactInt(loop->metadata["lower"], lower) || lower < 0) {
        return false;
    }
    std::vector<const MirStmt*> statements;
    collectTransparentStatements(*loop->body, statements);
    MirStmtPtr initial;
    MirStmtPtr overrideStore;
    MirExprPtr overrideCondition;
    const MirStmt* update = nullptr;
    std::unordered_map<std::string, MirExprPtr> definitions;
    std::set<std::string> scalarLocals;
    std::size_t initialIndex = 0;
    std::size_t overrideIndex = 0;
    std::size_t updateIndex = 0;
    for (std::size_t index = 0; index < statements.size(); ++index) {
        const MirStmt* statement = statements[index];
        if (statement->kind == MirStmtKind::Eval &&
            (!statement->expr || !exprHasSideEffects(*statement->expr))) {
            continue;
        }
        if (statement->kind == MirStmtKind::Local &&
            statement->local.type.isScalar() && statement->local.init &&
            statement->local.init->kind == MirInitKind::Expr &&
            statement->local.init->expr &&
            !exprHasSideEffects(*statement->local.init->expr)) {
            scalarLocals.insert(statement->local.name);
            std::set<std::string> active;
            MirExprPtr expanded = expandFillTemporary(
                *statement->local.init->expr, definitions, active);
            if (!expanded) return false;
            definitions[statement->local.name] = std::move(expanded);
            continue;
        }
        if (statement->kind == MirStmtKind::Store && statement->address &&
            statement->address->indices.empty() &&
            scalarLocals.count(statement->address->name) != 0) {
            if (!statement->expr || exprHasSideEffects(*statement->expr)) {
                return false;
            }
            std::set<std::string> active;
            MirExprPtr expanded = expandFillTemporary(
                *statement->expr, definitions, active);
            if (!expanded) return false;
            definitions[statement->address->name] = std::move(expanded);
            continue;
        }
        if (statement->kind == MirStmtKind::If && !overrideCondition) {
            if (!statement->condition) return false;
            const MirStmt* candidate = statement->elseStmt
                                           ? nullptr
                                           : unwrapSingleStatement(
                                                 statement->thenStmt.get());
            if (!candidate || candidate->kind != MirStmtKind::Store ||
                !candidate->address || !candidate->expr) {
                return false;
            }
            std::set<std::string> active;
            overrideCondition = expandFillTemporary(
                *statement->condition, definitions, active);
            overrideStore = cloneMirStmt(*candidate);
            active.clear();
            overrideStore->expr = expandFillTemporary(
                *candidate->expr, definitions, active);
            if (!overrideCondition || exprHasSideEffects(*overrideCondition) ||
                !overrideStore->expr ||
                exprHasSideEffects(*overrideStore->expr) ||
                !expandFillAddress(*overrideStore->address, definitions)) {
                return false;
            }
            overrideIndex = index;
        } else if (statement->kind == MirStmtKind::Store && statement->address &&
                   isScalarAddressOf(statement->address.get(), induction) &&
                   !update) {
            update = statement;
            updateIndex = index;
        } else if (statement->kind == MirStmtKind::Store && !initial &&
                   statement->address && statement->expr) {
            initial = cloneMirStmt(*statement);
            std::set<std::string> active;
            initial->expr = expandFillTemporary(
                *statement->expr, definitions, active);
            if (!initial->expr || exprHasSideEffects(*initial->expr) ||
                !expandFillAddress(*initial->address, definitions)) {
                return false;
            }
            initialIndex = index;
        } else {
            return false;
        }
    }
    if (!initial || !overrideCondition || !overrideStore || !update ||
        initialIndex >= overrideIndex ||
        overrideIndex >= updateIndex) {
        return false;
    }
    std::int64_t period = 0;
    std::string step;
    if (initial->kind != MirStmtKind::Store || !initial->address ||
        !isLoadOf(initial->expr.get(), induction) ||
        !continuousVectorAddress(*initial->address, induction) ||
        overrideStore->kind != MirStmtKind::Store || !overrideStore->address ||
        !sameVectorAddress(*initial->address, *overrideStore->address) ||
        !overrideStore->expr || !isScalarConst(*overrideStore->expr) ||
        !matchPeriodicIotaCondition(overrideCondition.get(), induction, period) ||
        update->kind != MirStmtKind::Store ||
        !isScalarAddressOf(update->address.get(), induction) ||
        !matchStepExpr(update->expr.get(), induction, step) || step != "1") {
        return false;
    }
    std::set<std::string> upperReads;
    collectExprReads(*loop->condition->operands[1], upperReads);
    if (upperReads.count(initial->address->name) != 0) return false;

    MirStmtPtr vector = std::make_unique<MirStmt>();
    vector->kind = MirStmtKind::VectorFill;
    vector->loc = loop->loc;
    vector->address = fillBaseAddress(*initial->address, lower);
    vector->condition = cloneMirExpr(*overrideStore->expr);
    vector->secondaryExpr = makeIntConst(loop->loc, period);
    vector->expr = lower == 0
                       ? cloneMirExpr(*loop->condition->operands[1])
                       : makeBinaryExpr(
                             loop->loc, "-",
                             cloneMirExpr(*loop->condition->operands[1]),
                             makeIntConst(loop->loc, lower));
    vector->metadata["induction"] = induction;
    vector->metadata["mode"] = "periodic-iota";
    vector->metadata["vector_width"] = "8";
    vector->metadata["period_cost_model"] = "a53-power-of-two-up-to-256";
    if (lower != 0) vector->metadata["vector_lower"] = std::to_string(lower);
    loop = std::move(vector);
    return true;
}

bool vectorizeFillStmt(MirStmtPtr& stmt) {
    if (!stmt) return false;
    bool changed = false;
    if (stmt->thenStmt) changed |= vectorizeFillStmt(stmt->thenStmt);
    if (stmt->elseStmt) changed |= vectorizeFillStmt(stmt->elseStmt);
    if (stmt->body) changed |= vectorizeFillStmt(stmt->body);
    for (MirStmtPtr& child : stmt->statements) changed |= vectorizeFillStmt(child);
    changed |= tryVectorizePeriodicIotaFill(stmt);
    changed |= tryVectorizeFill(stmt);
    return changed;
}

class VectorizeFillPass final : public MirPass {
public:
    std::string name() const override { return "vectorize-fill"; }
    bool run(MirModule& module) override {
        bool changed = false;
        for (MirFunction& function : module.functions) changed |= vectorizeFillStmt(function.body);
        return changed;
    }
};

bool partiallyUnrollStmt(MirStmt& stmt);

MC_DEFINE_MIR_PASS_FACTORY(VectorizeFillPass)

}  // namespace mc::mir_detail
