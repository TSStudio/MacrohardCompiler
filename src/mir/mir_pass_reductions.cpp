#include "mir_pass_support.h"

namespace mc::mir_detail {

bool isScalarAddressOf(const MirAddress* address, const std::string& name) {
    return address != nullptr && address->name == name && address->indices.empty();
}

bool isLoadOf(const MirExpr* expr, const std::string& name) {
    return expr != nullptr && expr->kind == MirExprKind::Load && isScalarAddressOf(expr->address.get(), name);
}

bool matchStepExpr(const MirExpr* expr, const std::string& iv, std::string& step) {
    if (expr == nullptr || expr->kind != MirExprKind::Binary || expr->operands.size() != 2) {
        return false;
    }
    if (expr->op == "+" && isLoadOf(expr->operands[0].get(), iv) && isScalarConst(*expr->operands[1])) {
        step = expr->operands[1]->value;
        return true;
    }
    if (expr->op == "+" && isLoadOf(expr->operands[1].get(), iv) && isScalarConst(*expr->operands[0])) {
        step = expr->operands[0]->value;
        return true;
    }
    if (expr->op == "-" && isLoadOf(expr->operands[0].get(), iv) && isScalarConst(*expr->operands[1])) {
        step = "-" + expr->operands[1]->value;
        return true;
    }
    if (expr->op == "+" && isLoadOf(expr->operands[0].get(), iv) &&
        scalarLoadName(expr->operands[1].get()) &&
        *scalarLoadName(expr->operands[1].get()) != iv) {
        step = *scalarLoadName(expr->operands[1].get());
        return true;
    }
    if (expr->op == "+" && isLoadOf(expr->operands[1].get(), iv) &&
        scalarLoadName(expr->operands[0].get()) &&
        *scalarLoadName(expr->operands[0].get()) != iv) {
        step = *scalarLoadName(expr->operands[0].get());
        return true;
    }
    return false;
}

bool exprReadsName(const MirExpr* expr, const std::string& name) {
    if (!expr) return false;
    const std::string* loaded = scalarLoadName(expr);
    if (loaded && *loaded == name) return true;
    if (expr->address) {
        for (const MirExprPtr& index : expr->address->indices) {
            if (exprReadsName(index.get(), name)) return true;
        }
    }
    for (const MirExprPtr& operand : expr->operands) {
        if (exprReadsName(operand.get(), name)) return true;
    }
    return false;
}

void collectDeclaredNames(const MirStmt& stmt, std::set<std::string>& names) {
    if (stmt.kind == MirStmtKind::Local) names.insert(stmt.local.name);
    if (stmt.thenStmt) collectDeclaredNames(*stmt.thenStmt, names);
    if (stmt.elseStmt) collectDeclaredNames(*stmt.elseStmt, names);
    if (stmt.body) collectDeclaredNames(*stmt.body, names);
    for (const MirStmtPtr& child : stmt.statements) collectDeclaredNames(*child, names);
}

std::size_t expressionReadCount(const MirExpr* expression,
                                const std::string& name) {
    if (!expression) return 0;
    std::size_t count = 0;
    if (expression->address) {
        if (expression->address->name == name) ++count;
        for (const MirExprPtr& index : expression->address->indices) {
            count += expressionReadCount(index.get(), name);
        }
    }
    for (const MirExprPtr& operand : expression->operands) {
        count += expressionReadCount(operand.get(), name);
    }
    return count;
}

std::size_t initializerReadCount(const MirInit* initializer,
                                 const std::string& name) {
    if (!initializer) return 0;
    std::size_t count = expressionReadCount(initializer->expr.get(), name);
    for (const MirInitPtr& child : initializer->children) {
        count += initializerReadCount(child.get(), name);
    }
    return count;
}

std::size_t statementReadCount(const MirStmt& statement,
                               const std::string& name) {
    std::size_t count = initializerReadCount(statement.local.init.get(), name);
    auto countAddressIndices = [&](const std::unique_ptr<MirAddress>& address) {
        if (!address) return;
        for (const MirExprPtr& index : address->indices) {
            count += expressionReadCount(index.get(), name);
        }
    };
    countAddressIndices(statement.address);
    countAddressIndices(statement.sourceAddress);
    countAddressIndices(statement.coefficientAddress);
    count += expressionReadCount(statement.expr.get(), name);
    count += expressionReadCount(statement.secondaryExpr.get(), name);
    count += expressionReadCount(statement.condition.get(), name);
    for (const MirExprPtr& operand : statement.operands) {
        count += expressionReadCount(operand.get(), name);
    }
    if (statement.thenStmt) count += statementReadCount(*statement.thenStmt, name);
    if (statement.elseStmt) count += statementReadCount(*statement.elseStmt, name);
    if (statement.body) count += statementReadCount(*statement.body, name);
    for (const MirStmtPtr& child : statement.statements) {
        count += statementReadCount(*child, name);
    }
    return count;
}

bool repeatedReductionBodyIsSafe(const MirStmt& stmt) {
    if (stmt.kind == MirStmtKind::Return || stmt.kind == MirStmtKind::Break ||
        stmt.kind == MirStmtKind::Continue) {
        return false;
    }
    if (stmt.kind == MirStmtKind::Store &&
        (!stmt.address || !stmt.address->indices.empty())) {
        return false;
    }
    if (stmtHasCall(stmt)) return false;
    if (stmt.thenStmt && !repeatedReductionBodyIsSafe(*stmt.thenStmt)) return false;
    if (stmt.elseStmt && !repeatedReductionBodyIsSafe(*stmt.elseStmt)) return false;
    if (stmt.body && !repeatedReductionBodyIsSafe(*stmt.body)) return false;
    for (const MirStmtPtr& child : stmt.statements) {
        if (!repeatedReductionBodyIsSafe(*child)) return false;
    }
    return true;
}

void collectAddReductionStores(const MirStmt& stmt,
                               std::unordered_map<std::string, std::size_t>& counts) {
    if (stmt.kind == MirStmtKind::Store && stmt.address && stmt.address->indices.empty() &&
        stmt.expr && stmt.expr->kind == MirExprKind::Binary && stmt.expr->op == "+" &&
        stmt.expr->operands.size() == 2) {
        const std::string& name = stmt.address->name;
        bool lhs = scalarLoadName(stmt.expr->operands[0].get()) &&
                   *scalarLoadName(stmt.expr->operands[0].get()) == name &&
                   !exprReadsName(stmt.expr->operands[1].get(), name);
        bool rhs = scalarLoadName(stmt.expr->operands[1].get()) &&
                   *scalarLoadName(stmt.expr->operands[1].get()) == name &&
                   !exprReadsName(stmt.expr->operands[0].get(), name);
        if (lhs || rhs) ++counts[name];
    }
    if (stmt.thenStmt) collectAddReductionStores(*stmt.thenStmt, counts);
    if (stmt.elseStmt) collectAddReductionStores(*stmt.elseStmt, counts);
    if (stmt.body) collectAddReductionStores(*stmt.body, counts);
    for (const MirStmtPtr& child : stmt.statements) collectAddReductionStores(*child, counts);
}

std::size_t scalarStoreCountIn(const MirStmt& stmt, const std::string& name) {
    std::size_t count = stmt.kind == MirStmtKind::Store && stmt.address &&
                                stmt.address->indices.empty() && stmt.address->name == name
                            ? 1
                            : 0;
    if (stmt.thenStmt) count += scalarStoreCountIn(*stmt.thenStmt, name);
    if (stmt.elseStmt) count += scalarStoreCountIn(*stmt.elseStmt, name);
    if (stmt.body) count += scalarStoreCountIn(*stmt.body, name);
    for (const MirStmtPtr& child : stmt.statements) count += scalarStoreCountIn(*child, name);
    return count;
}

void replaceReductionAccumulator(MirStmt& stmt, const std::string& from,
                                 const std::string& to) {
    auto replaceExpr = [&](auto&& self, MirExprPtr& expr) -> void {
        if (!expr) return;
        if (expr->address && expr->address->name == from && expr->address->indices.empty()) {
            expr->address->name = to;
        }
        if (expr->address) {
            for (MirExprPtr& index : expr->address->indices) self(self, index);
        }
        for (MirExprPtr& operand : expr->operands) self(self, operand);
    };
    if (stmt.address && stmt.address->name == from && stmt.address->indices.empty()) {
        stmt.address->name = to;
    }
    if (stmt.local.init && stmt.local.init->expr) replaceExpr(replaceExpr, stmt.local.init->expr);
    replaceExpr(replaceExpr, stmt.expr);
    replaceExpr(replaceExpr, stmt.condition);
    if (stmt.thenStmt) replaceReductionAccumulator(*stmt.thenStmt, from, to);
    if (stmt.elseStmt) replaceReductionAccumulator(*stmt.elseStmt, from, to);
    if (stmt.body) replaceReductionAccumulator(*stmt.body, from, to);
    for (MirStmtPtr& child : stmt.statements) replaceReductionAccumulator(*child, from, to);
}

bool tryFoldRepeatedReduction(MirStmtPtr& loop, const MirStmt* previous,
                              std::size_t& nextTemporary) {
    if (!loop || loop->kind != MirStmtKind::While || !loop->condition ||
        loop->condition->kind != MirExprKind::Binary || loop->condition->op != "<" ||
        loop->condition->operands.size() != 2 || !loop->body ||
        loop->body->kind != MirStmtKind::Block || loop->body->statements.empty()) {
        return false;
    }
    const std::string* iv = scalarLoadName(loop->condition->operands[0].get());
    MirExpr* upper = loop->condition->operands[1].get();
    if (!iv || exprHasSideEffects(*upper)) return false;
    bool zeroInitialized = false;
    if (previous && previous->kind == MirStmtKind::Local && previous->local.name == *iv &&
        previous->local.init && previous->local.init->expr) {
        zeroInitialized = isZero(*previous->local.init->expr);
    } else if (previous && previous->kind == MirStmtKind::Store && previous->address &&
               previous->address->name == *iv && previous->expr) {
        zeroInitialized = isZero(*previous->expr);
    }
    if (!zeroInitialized) return false;

    const MirStmt* tail = loop->body->statements.back().get();
    if (!matchScalarStore(tail, *iv, "+", *iv, 1)) return false;
    MirStmtPtr once = cloneMirStmt(*loop->body);
    once->statements.pop_back();
    if (!repeatedReductionBodyIsSafe(*once)) return false;

    std::set<std::string> reads;
    std::set<std::string> writes;
    collectStmtReadsWrites(*once, reads, writes);
    if (reads.find(*iv) != reads.end()) return false;
    std::set<std::string> upperReads;
    collectExprReads(*upper, upperReads);
    for (const std::string& name : upperReads) {
        if (writes.find(name) != writes.end()) return false;
    }

    std::set<std::string> declared;
    collectDeclaredNames(*once, declared);
    if (declared.find(*iv) != declared.end()) return false;
    std::set<std::string> resetNames;
    std::vector<const MirExpr*> resetValues;
    for (const MirStmtPtr& child : once->statements) {
        if (child->kind != MirStmtKind::Store || !child->address ||
            !child->address->indices.empty() || !child->expr ||
            exprReadsName(child->expr.get(), child->address->name) ||
            exprReadsName(child->expr.get(), *iv) || exprHasSideEffects(*child->expr)) {
            break;
        }
        resetNames.insert(child->address->name);
        resetValues.push_back(child->expr.get());
    }

    std::unordered_map<std::string, std::size_t> reductions;
    collectAddReductionStores(*once, reductions);
    std::vector<std::string> candidates;
    for (const auto& item : reductions) {
        if (item.second == 1 && declared.find(item.first) == declared.end() &&
            resetNames.find(item.first) == resetNames.end() && item.first != *iv &&
            scalarStoreCountIn(*once, item.first) == 1) {
            candidates.push_back(item.first);
        }
    }
    if (candidates.size() != 1) return false;
    const std::string accumulator = candidates.front();
    if (statementReadCount(*once, accumulator) != 1) return false;
    for (const MirExpr* resetValue : resetValues) {
        std::set<std::string> resetReads;
        collectExprReads(*resetValue, resetReads);
        if (std::any_of(resetReads.begin(), resetReads.end(),
                        [&](const std::string& name) {
                            return writes.find(name) != writes.end();
                        })) {
            return false;
        }
    }
    for (const std::string& written : writes) {
        if (written != accumulator && written != *iv && declared.find(written) == declared.end() &&
            resetNames.find(written) == resetNames.end()) {
            return false;
        }
    }

    SourceLocation loc = loop->loc;
    std::string temporary = "__mc_repeat_reduction_" + std::to_string(nextTemporary++);
    replaceReductionAccumulator(*once, accumulator, temporary);

    auto local = std::make_unique<MirStmt>();
    local->kind = MirStmtKind::Local;
    local->loc = loc;
    local->local.loc = loc;
    local->local.name = temporary;
    local->local.type = Type::intType();
    local->local.init = std::make_unique<MirInit>();
    local->local.init->kind = MirInitKind::Expr;
    local->local.init->loc = loc;
    local->local.init->expr = makeIntConst(loc, 0);

    auto thenBlock = std::make_unique<MirStmt>();
    thenBlock->kind = MirStmtKind::Block;
    thenBlock->loc = loc;
    thenBlock->statements.push_back(std::move(local));
    thenBlock->statements.push_back(std::move(once));
    MirExprPtr product = makeBinaryExpr(
        loc, "*", makeScalarLoad(loc, temporary, Type::intType()), cloneMirExpr(*upper));
    thenBlock->statements.push_back(makeScalarStore(
        loc, accumulator, Type::intType(),
        makeBinaryExpr(loc, "+", makeScalarLoad(loc, accumulator, Type::intType()),
                       std::move(product))));
    thenBlock->statements.push_back(
        makeScalarStore(loc, *iv, Type::intType(), cloneMirExpr(*upper)));

    auto replacement = std::make_unique<MirStmt>();
    replacement->kind = MirStmtKind::If;
    replacement->loc = loc;
    replacement->condition = makeBinaryExpr(loc, ">", cloneMirExpr(*upper), makeIntConst(loc, 0));
    replacement->thenStmt = std::move(thenBlock);
    replacement->metadata["repeat_reduction"] = accumulator;
    loop = std::move(replacement);
    return true;
}

bool foldRepeatedReductionsInBlock(MirStmt& block, std::size_t& nextTemporary) {
    bool changed = false;
    for (std::size_t i = 0; i < block.statements.size(); ++i) {
        MirStmtPtr& stmt = block.statements[i];
        MirStmt* previous = i == 0 ? nullptr : block.statements[i - 1].get();
        if (tryFoldRepeatedReduction(stmt, previous, nextTemporary)) changed = true;
        if (stmt->kind == MirStmtKind::Block) {
            changed |= foldRepeatedReductionsInBlock(*stmt, nextTemporary);
        }
        if (stmt->thenStmt && stmt->thenStmt->kind == MirStmtKind::Block) {
            changed |= foldRepeatedReductionsInBlock(*stmt->thenStmt, nextTemporary);
        }
        if (stmt->elseStmt && stmt->elseStmt->kind == MirStmtKind::Block) {
            changed |= foldRepeatedReductionsInBlock(*stmt->elseStmt, nextTemporary);
        }
        if (stmt->body && stmt->body->kind == MirStmtKind::Block) {
            changed |= foldRepeatedReductionsInBlock(*stmt->body, nextTemporary);
        }
    }
    return changed;
}

class RepeatReductionPass final : public MirPass {
public:
    std::string name() const override { return "repeat-reduction"; }
    bool run(MirModule& module) override {
        bool changed = false;
        std::size_t nextTemporary = 0;
        for (MirFunction& function : module.functions) {
            if (function.body && function.body->kind == MirStmtKind::Block) {
                changed |= foldRepeatedReductionsInBlock(*function.body, nextTemporary);
            }
        }
        return changed;
    }
};

bool matchPositiveModularStep(const MirStmt& stmt, std::string& accumulator,
                              std::int64_t& increment, std::int64_t& modulus) {
    if (stmt.kind != MirStmtKind::Store || !stmt.address ||
        !stmt.address->indices.empty() || !stmt.expr ||
        stmt.expr->kind != MirExprKind::Binary || stmt.expr->op != "%" ||
        stmt.expr->operands.size() != 2 ||
        !isScalarConst(*stmt.expr->operands[1])) {
        return false;
    }
    modulus = intValue(*stmt.expr->operands[1]);
    const MirExpr& sum = *stmt.expr->operands[0];
    if (sum.kind != MirExprKind::Binary || sum.op != "+" || sum.operands.size() != 2) {
        return false;
    }
    accumulator = stmt.address->name;
    const std::string* lhs = scalarLoadName(sum.operands[0].get());
    const std::string* rhs = scalarLoadName(sum.operands[1].get());
    if (lhs && *lhs == accumulator && isScalarConst(*sum.operands[1])) {
        increment = intValue(*sum.operands[1]);
    } else if (rhs && *rhs == accumulator && isScalarConst(*sum.operands[0])) {
        increment = intValue(*sum.operands[0]);
    } else {
        return false;
    }
    return increment > 0 && modulus > 0 && increment < modulus &&
           modulus <= std::numeric_limits<std::int32_t>::max() / 2;
}

bool matchSplitPositiveModularStep(const MirStmt& addition, const MirStmt& reduction,
                                   std::string& accumulator, std::int64_t& increment,
                                   std::int64_t& modulus) {
    if (addition.kind != MirStmtKind::Store || !addition.address ||
        !addition.address->indices.empty() || !addition.expr ||
        addition.expr->kind != MirExprKind::Binary || addition.expr->op != "+" ||
        addition.expr->operands.size() != 2 || reduction.kind != MirStmtKind::Store ||
        !reduction.address || !reduction.address->indices.empty() ||
        reduction.address->name != addition.address->name || !reduction.expr ||
        reduction.expr->kind != MirExprKind::Binary || reduction.expr->op != "%" ||
        reduction.expr->operands.size() != 2 ||
        !isLoadOf(reduction.expr->operands[0].get(), addition.address->name) ||
        !isScalarConst(*reduction.expr->operands[1])) {
        return false;
    }
    accumulator = addition.address->name;
    const std::string* lhs = scalarLoadName(addition.expr->operands[0].get());
    const std::string* rhs = scalarLoadName(addition.expr->operands[1].get());
    if (lhs && *lhs == accumulator && isScalarConst(*addition.expr->operands[1])) {
        increment = intValue(*addition.expr->operands[1]);
    } else if (rhs && *rhs == accumulator && isScalarConst(*addition.expr->operands[0])) {
        increment = intValue(*addition.expr->operands[0]);
    } else {
        return false;
    }
    modulus = intValue(*reduction.expr->operands[1]);
    return increment > 0 && modulus > 0 && increment < modulus &&
           modulus <= std::numeric_limits<std::int32_t>::max() / 2;
}

MC_DEFINE_MIR_PASS_FACTORY(RepeatReductionPass)

}  // namespace mc::mir_detail
