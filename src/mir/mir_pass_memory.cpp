#include "mir_pass_support.h"

namespace mc::mir_detail {

bool sameVectorExpr(const MirExpr& lhs, const MirExpr& rhs);

bool sameVectorAddress(const MirAddress& lhs, const MirAddress& rhs) {
    if (lhs.name != rhs.name || lhs.indices.size() != rhs.indices.size()) return false;
    for (std::size_t i = 0; i < lhs.indices.size(); ++i) {
        if (!sameVectorExpr(*lhs.indices[i], *rhs.indices[i])) return false;
    }
    return true;
}

bool sameVectorExpr(const MirExpr& lhs, const MirExpr& rhs) {
    if (lhs.kind != rhs.kind || lhs.value != rhs.value || lhs.op != rhs.op ||
        lhs.callee != rhs.callee || lhs.operands.size() != rhs.operands.size()) {
        return false;
    }
    if (static_cast<bool>(lhs.address) != static_cast<bool>(rhs.address)) return false;
    if (lhs.address && !sameVectorAddress(*lhs.address, *rhs.address)) return false;
    for (std::size_t i = 0; i < lhs.operands.size(); ++i) {
        if (!sameVectorExpr(*lhs.operands[i], *rhs.operands[i])) return false;
    }
    return true;
}

bool isScalarLoadOfName(const MirExpr* expr, const std::string& name) {
    return expr && expr->kind == MirExprKind::Load && expr->address &&
           expr->address->indices.empty() && expr->address->name == name;
}

bool eliminateCopyStoreBackInBlock(MirStmt& block) {
    if (block.kind != MirStmtKind::Block) return false;
    bool changed = false;
    for (MirStmtPtr& child : block.statements) {
        if (child->thenStmt) changed |= eliminateCopyStoreBackInBlock(*child->thenStmt);
        if (child->elseStmt) changed |= eliminateCopyStoreBackInBlock(*child->elseStmt);
        if (child->body) changed |= eliminateCopyStoreBackInBlock(*child->body);
        changed |= eliminateCopyStoreBackInBlock(*child);
    }

    auto& statements = block.statements;
    for (std::size_t i = 0; i + 2 < statements.size();) {
        MirStmt& saved = *statements[i];
        MirStmt& copied = *statements[i + 1];
        MirStmt& restored = *statements[i + 2];
        const MirExpr* savedValue =
            saved.kind == MirStmtKind::Local && saved.local.init &&
                    saved.local.init->kind == MirInitKind::Expr
                ? saved.local.init->expr.get()
                : nullptr;
        const MirAddress* source =
            savedValue && savedValue->kind == MirExprKind::Load ? savedValue->address.get() : nullptr;
        const MirAddress* copiedValue =
            copied.expr && copied.expr->kind == MirExprKind::Load ? copied.expr->address.get() : nullptr;
        if (!source || !copiedValue || copied.kind != MirStmtKind::Store || !copied.address ||
            restored.kind != MirStmtKind::Store || !restored.address ||
            !isScalarLoadOfName(restored.expr.get(), saved.local.name) ||
            addressHasSideEffects(*source) || addressHasSideEffects(*copied.address) ||
            addressHasSideEffects(*restored.address) ||
            !sameVectorAddress(*source, *copiedValue) ||
            !sameVectorAddress(*source, *restored.address)) {
            ++i;
            continue;
        }

        copied.expr = makeScalarLoad(copied.expr->loc, saved.local.name, saved.local.type);
        statements.erase(statements.begin() + static_cast<std::ptrdiff_t>(i + 2));
        changed = true;
        i += 2;
    }
    return changed;
}

class CopyStoreBackPass final : public MirPass {
public:
    std::string name() const override { return "copy-store-back"; }
    bool run(MirModule& module) override {
        bool changed = false;
        for (MirFunction& function : module.functions) {
            if (function.body) changed |= eliminateCopyStoreBackInBlock(*function.body);
        }
        return changed;
    }
};

struct ScalarAffineExpr {
    std::string base;
    std::int64_t offset = 0;
    bool valid = false;
};

ScalarAffineExpr scalarAffineExpr(const MirExpr& expr) {
    const std::string* loaded = scalarLoadName(&expr);
    if (loaded) return {*loaded, 0, true};
    if (expr.kind != MirExprKind::Binary || expr.operands.size() != 2 ||
        (expr.op != "+" && expr.op != "-")) {
        return {};
    }
    ScalarAffineExpr lhs = scalarAffineExpr(*expr.operands[0]);
    if (lhs.valid && isScalarConst(*expr.operands[1])) {
        std::int64_t offset = intValue(*expr.operands[1]);
        const __int128 combined =
            static_cast<__int128>(lhs.offset) +
            (expr.op == "+" ? static_cast<__int128>(offset)
                            : -static_cast<__int128>(offset));
        if (combined < std::numeric_limits<std::int64_t>::min() ||
            combined > std::numeric_limits<std::int64_t>::max()) {
            return {};
        }
        lhs.offset = static_cast<std::int64_t>(combined);
        return lhs;
    }
    if (expr.op == "+" && isScalarConst(*expr.operands[0])) {
        ScalarAffineExpr rhs = scalarAffineExpr(*expr.operands[1]);
        const __int128 combined =
            static_cast<__int128>(rhs.offset) +
            intValue(*expr.operands[0]);
        if (combined < std::numeric_limits<std::int64_t>::min() ||
            combined > std::numeric_limits<std::int64_t>::max()) {
            return {};
        }
        if (rhs.valid) rhs.offset = static_cast<std::int64_t>(combined);
        return rhs;
    }
    return {};
}

struct ScalarRangeFacts {
    std::set<std::pair<std::string, std::string>> unequal;
    std::map<std::pair<std::string, std::string>, std::int64_t> lowerDifference;
};

std::pair<std::string, std::string> orderedNames(std::string lhs, std::string rhs) {
    if (rhs < lhs) std::swap(lhs, rhs);
    return {std::move(lhs), std::move(rhs)};
}

void addLoopRangeFacts(const MirStmt& loop, ScalarRangeFacts& facts) {
    if (loop.condition && loop.condition->kind == MirExprKind::Binary &&
        loop.condition->operands.size() == 2) {
        ScalarAffineExpr lhs = scalarAffineExpr(*loop.condition->operands[0]);
        ScalarAffineExpr rhs = scalarAffineExpr(*loop.condition->operands[1]);
        if (lhs.valid && rhs.valid && lhs.offset == rhs.offset && lhs.base != rhs.base &&
            loop.body && !stmtStoresScalarName(*loop.body, lhs.base) &&
            !stmtStoresScalarName(*loop.body, rhs.base) &&
            (loop.condition->op == "<" || loop.condition->op == ">")) {
            facts.unequal.insert(orderedNames(lhs.base, rhs.base));
        }
    }
}

bool definitelyDifferent(const MirExpr& lhsExpr, const MirExpr& rhsExpr,
                         const ScalarRangeFacts& facts) {
    ScalarAffineExpr lhs = scalarAffineExpr(lhsExpr);
    ScalarAffineExpr rhs = scalarAffineExpr(rhsExpr);
    if (!lhs.valid || !rhs.valid) return false;
    if (lhs.base == rhs.base) {
        const __int128 difference = static_cast<__int128>(lhs.offset) - rhs.offset;
        if (difference == 0) return false;
        const int bits = lhsExpr.type.scalar == ScalarKind::Int64 ? 64 : 32;
        const __int128 modulus = static_cast<__int128>(1) << bits;
        return difference > -modulus && difference < modulus;
    }
    if (lhs.offset == rhs.offset &&
        facts.unequal.find(orderedNames(lhs.base, rhs.base)) != facts.unequal.end()) {
        return true;
    }
    auto forward = facts.lowerDifference.find({lhs.base, rhs.base});
    if (forward != facts.lowerDifference.end() &&
        forward->second + lhs.offset > rhs.offset) {
        return true;
    }
    auto reverse = facts.lowerDifference.find({rhs.base, lhs.base});
    return reverse != facts.lowerDifference.end() &&
           reverse->second + rhs.offset > lhs.offset;
}

bool stableScalarIndexExpression(const MirExpr& expression) {
    if (expression.kind == MirExprKind::Const) return true;
    if (expression.kind == MirExprKind::Load) {
        return expression.address && expression.address->indices.empty() &&
               expression.type.isScalar();
    }
    if (expression.kind == MirExprKind::Unary ||
        expression.kind == MirExprKind::Cast) {
        return expression.operands.size() == 1 &&
               stableScalarIndexExpression(*expression.operands.front());
    }
    if (expression.kind != MirExprKind::Binary &&
        expression.kind != MirExprKind::Select) {
        return false;
    }
    return !expression.operands.empty() &&
           std::all_of(expression.operands.begin(), expression.operands.end(),
                       [](const MirExprPtr& operand) {
                           return stableScalarIndexExpression(*operand);
                       });
}

bool hasStableScalarIndices(const MirAddress& address) {
    return std::all_of(address.indices.begin(), address.indices.end(),
                       [](const MirExprPtr& index) {
                           return stableScalarIndexExpression(*index);
                       });
}

bool memoryAddressesCannotAlias(const MirAddress& lhs, const MirAddress& rhs,
                                const ScalarRangeFacts& facts,
                                const std::set<std::string>& independentObjects) {
    if (lhs.name != rhs.name) {
        return independentObjects.find(lhs.name) != independentObjects.end() &&
               independentObjects.find(rhs.name) != independentObjects.end();
    }
    if (lhs.indices.size() != rhs.indices.size()) return false;
    for (std::size_t index = 0; index < lhs.indices.size(); ++index) {
        if (definitelyDifferent(*lhs.indices[index], *rhs.indices[index], facts)) return true;
    }
    return false;
}

struct CellCandidate {
    std::unique_ptr<MirAddress> address;
    std::size_t loads = 0;
    std::size_t stores = 0;
};

CellCandidate* cellCandidateFor(std::vector<CellCandidate>& candidates,
                                const MirAddress& address) {
    for (CellCandidate& candidate : candidates) {
        if (sameVectorAddress(*candidate.address, address)) return &candidate;
    }
    CellCandidate candidate;
    candidate.address = cloneMirAddress(address);
    candidates.push_back(std::move(candidate));
    return &candidates.back();
}

void collectCellCandidatesExpr(const MirExpr& expr, std::vector<CellCandidate>& candidates) {
    if (expr.kind == MirExprKind::Load && expr.address && !expr.address->indices.empty()) {
        ++cellCandidateFor(candidates, *expr.address)->loads;
    }
    if (expr.address) {
        for (const MirExprPtr& index : expr.address->indices) {
            collectCellCandidatesExpr(*index, candidates);
        }
    }
    for (const MirExprPtr& operand : expr.operands) {
        collectCellCandidatesExpr(*operand, candidates);
    }
}

void collectCellCandidatesStmt(const MirStmt& stmt, std::vector<CellCandidate>& candidates) {
    if (stmt.kind == MirStmtKind::Store && stmt.address && !stmt.address->indices.empty()) {
        ++cellCandidateFor(candidates, *stmt.address)->stores;
    }
    std::function<void(const MirInit&)> collectInitializer =
        [&](const MirInit& initializer) {
            if (initializer.expr) {
                collectCellCandidatesExpr(*initializer.expr, candidates);
            }
            for (const MirInitPtr& child : initializer.children) {
                collectInitializer(*child);
            }
        };
    if (stmt.local.init) collectInitializer(*stmt.local.init);
    if (stmt.expr) collectCellCandidatesExpr(*stmt.expr, candidates);
    if (stmt.secondaryExpr) collectCellCandidatesExpr(*stmt.secondaryExpr, candidates);
    if (stmt.condition) collectCellCandidatesExpr(*stmt.condition, candidates);
    for (const MirAddress* address : {stmt.address.get(),
                                      stmt.sourceAddress.get(),
                                      stmt.coefficientAddress.get()}) {
        if (!address) continue;
        for (const MirExprPtr& index : address->indices) {
            collectCellCandidatesExpr(*index, candidates);
        }
    }
    for (const MirExprPtr& operand : stmt.operands) {
        collectCellCandidatesExpr(*operand, candidates);
    }
    if (stmt.thenStmt) collectCellCandidatesStmt(*stmt.thenStmt, candidates);
    if (stmt.elseStmt) collectCellCandidatesStmt(*stmt.elseStmt, candidates);
    if (stmt.body) collectCellCandidatesStmt(*stmt.body, candidates);
    for (const MirStmtPtr& child : stmt.statements) collectCellCandidatesStmt(*child, candidates);
}

bool hasGuaranteedCellStore(const MirStmt& stmt, const MirAddress& candidate) {
    if (stmt.kind == MirStmtKind::Store && stmt.address &&
        sameVectorAddress(*stmt.address, candidate)) {
        return true;
    }
    if (stmt.kind != MirStmtKind::Block) return false;
    return std::any_of(stmt.statements.begin(), stmt.statements.end(),
                       [&](const MirStmtPtr& child) {
                           return hasGuaranteedCellStore(*child, candidate);
                       });
}

bool validateCellPromotionExpr(const MirExpr& expr, const MirAddress& candidate,
                               const ScalarRangeFacts& facts,
                               const std::set<std::string>& independentObjects) {
    if (expr.kind == MirExprKind::Call || expr.kind == MirExprKind::Address) return false;
    if (expr.kind == MirExprKind::Load && expr.address &&
        !expr.address->indices.empty() &&
        !sameVectorAddress(*expr.address, candidate) &&
        !memoryAddressesCannotAlias(*expr.address, candidate, facts,
                                    independentObjects)) {
        return false;
    }
    if (expr.address) {
        for (const MirExprPtr& index : expr.address->indices) {
            if (!validateCellPromotionExpr(*index, candidate, facts,
                                           independentObjects)) {
                return false;
            }
        }
    }
    for (const MirExprPtr& operand : expr.operands) {
        if (!validateCellPromotionExpr(*operand, candidate, facts,
                                       independentObjects)) {
            return false;
        }
    }
    return true;
}

bool validateCellPromotionStmt(const MirStmt& stmt, const MirAddress& candidate,
                               ScalarRangeFacts facts,
                               const std::set<std::string>& independentObjects) {
    if (stmt.kind == MirStmtKind::Return || stmt.kind == MirStmtKind::Break ||
        stmt.kind == MirStmtKind::Continue ||
        stmt.kind == MirStmtKind::VectorMulAdd ||
        stmt.kind == MirStmtKind::VectorFill ||
        stmt.kind == MirStmtKind::VectorAxpy ||
        stmt.kind == MirStmtKind::VectorDivAdd ||
        stmt.kind == MirStmtKind::ParallelFor || !stmt.captures.empty()) {
        return false;
    }
    if (stmt.kind == MirStmtKind::Store && stmt.address && !stmt.address->indices.empty() &&
        !sameVectorAddress(*stmt.address, candidate) &&
        !memoryAddressesCannotAlias(*stmt.address, candidate, facts,
                                    independentObjects)) {
        return false;
    }
    for (const MirAddress* address : {stmt.address.get(),
                                      stmt.sourceAddress.get(),
                                      stmt.coefficientAddress.get()}) {
        if (!address) continue;
        for (const MirExprPtr& index : address->indices) {
            if (!validateCellPromotionExpr(*index, candidate, facts,
                                           independentObjects)) {
                return false;
            }
        }
    }
    std::function<bool(const MirInit&)> validateInitializer =
        [&](const MirInit& initializer) {
            if (initializer.expr &&
                !validateCellPromotionExpr(*initializer.expr, candidate, facts,
                                           independentObjects)) {
                return false;
            }
            return std::all_of(
                initializer.children.begin(), initializer.children.end(),
                [&](const MirInitPtr& child) {
                    return child && validateInitializer(*child);
                });
        };
    if (stmt.local.init && !validateInitializer(*stmt.local.init)) {
        return false;
    }
    if (stmt.expr &&
        !validateCellPromotionExpr(*stmt.expr, candidate, facts,
                                   independentObjects)) {
        return false;
    }
    if (stmt.secondaryExpr &&
        !validateCellPromotionExpr(*stmt.secondaryExpr, candidate, facts,
                                   independentObjects)) {
        return false;
    }
    if (stmt.condition &&
        !validateCellPromotionExpr(*stmt.condition, candidate, facts,
                                   independentObjects)) {
        return false;
    }
    for (const MirExprPtr& operand : stmt.operands) {
        if (!validateCellPromotionExpr(*operand, candidate, facts,
                                       independentObjects)) {
            return false;
        }
    }
    if (stmt.thenStmt &&
        !validateCellPromotionStmt(*stmt.thenStmt, candidate, facts,
                                   independentObjects)) {
        return false;
    }
    if (stmt.elseStmt &&
        !validateCellPromotionStmt(*stmt.elseStmt, candidate, facts,
                                   independentObjects)) {
        return false;
    }
    if (stmt.body) {
        if (stmt.kind == MirStmtKind::While) addLoopRangeFacts(stmt, facts);
        if (!validateCellPromotionStmt(*stmt.body, candidate, facts,
                                       independentObjects)) {
            return false;
        }
    }
    for (const MirStmtPtr& child : stmt.statements) {
        if (!validateCellPromotionStmt(*child, candidate, facts,
                                       independentObjects)) {
            return false;
        }
    }
    return true;
}

bool matchesLogicalCell(const MirAddress& address,
                        const std::vector<std::unique_ptr<MirAddress>>& logicalCells) {
    return std::any_of(logicalCells.begin(), logicalCells.end(),
                       [&](const std::unique_ptr<MirAddress>& candidate) {
                           return sameVectorAddress(address, *candidate);
                       });
}

void collectMirroredReplicas(const MirStmt& stmt, const MirAddress& candidate,
                             std::vector<std::unique_ptr<MirAddress>>& replicas) {
    auto metadata = stmt.metadata.find("axis_swapped_shadow");
    if (stmt.kind == MirStmtKind::Block && metadata != stmt.metadata.end() &&
        metadata->second == "mirrored-store") {
        const MirStmt* primary = nullptr;
        for (const MirStmtPtr& child : stmt.statements) {
            if (child->kind == MirStmtKind::Store && child->address &&
                sameVectorAddress(*child->address, candidate)) {
                primary = child.get();
                break;
            }
        }
        if (primary && primary->expr) {
            for (const MirStmtPtr& child : stmt.statements) {
                if (child.get() == primary || child->kind != MirStmtKind::Store ||
                    !child->address || !child->expr ||
                    !sameVectorExpr(*child->expr, *primary->expr)) {
                    continue;
                }
                bool duplicate = sameVectorAddress(*child->address, candidate);
                for (const std::unique_ptr<MirAddress>& replica : replicas) {
                    duplicate |= sameVectorAddress(*child->address, *replica);
                }
                if (!duplicate) replicas.push_back(cloneMirAddress(*child->address));
            }
        }
    }
    if (stmt.thenStmt) collectMirroredReplicas(*stmt.thenStmt, candidate, replicas);
    if (stmt.elseStmt) collectMirroredReplicas(*stmt.elseStmt, candidate, replicas);
    if (stmt.body) collectMirroredReplicas(*stmt.body, candidate, replicas);
    for (const MirStmtPtr& child : stmt.statements) {
        collectMirroredReplicas(*child, candidate, replicas);
    }
}

void rewritePromotedCellExpr(
    MirExprPtr& expr, const std::vector<std::unique_ptr<MirAddress>>& logicalCells,
    const std::string& temporary, const Type& type) {
    if (!expr) return;
    if (expr->kind == MirExprKind::Load && expr->address &&
        matchesLogicalCell(*expr->address, logicalCells)) {
        expr = makeScalarLoad(expr->loc, temporary, type);
        return;
    }
    if (expr->address) {
        for (MirExprPtr& index : expr->address->indices) {
            rewritePromotedCellExpr(index, logicalCells, temporary, type);
        }
    }
    for (MirExprPtr& operand : expr->operands) {
        rewritePromotedCellExpr(operand, logicalCells, temporary, type);
    }
}

void rewritePromotedCellStmt(
    MirStmt& stmt, const std::vector<std::unique_ptr<MirAddress>>& logicalCells,
    const std::string& temporary, const Type& type) {
    std::function<void(MirInit&)> rewriteInitializer =
        [&](MirInit& initializer) {
            rewritePromotedCellExpr(initializer.expr, logicalCells, temporary,
                                    type);
            for (MirInitPtr& child : initializer.children) {
                rewriteInitializer(*child);
            }
        };
    if (stmt.local.init) rewriteInitializer(*stmt.local.init);
    rewritePromotedCellExpr(stmt.expr, logicalCells, temporary, type);
    rewritePromotedCellExpr(stmt.secondaryExpr, logicalCells, temporary, type);
    rewritePromotedCellExpr(stmt.condition, logicalCells, temporary, type);
    for (MirExprPtr& operand : stmt.operands) {
        rewritePromotedCellExpr(operand, logicalCells, temporary, type);
    }
    for (MirAddress* address : {stmt.address.get(), stmt.sourceAddress.get(),
                                stmt.coefficientAddress.get()}) {
        if (!address) continue;
        for (MirExprPtr& index : address->indices) {
            rewritePromotedCellExpr(index, logicalCells, temporary, type);
        }
    }
    if (stmt.kind == MirStmtKind::Store && stmt.address &&
        matchesLogicalCell(*stmt.address, logicalCells)) {
        stmt.address = std::make_unique<MirAddress>();
        stmt.address->loc = stmt.loc;
        stmt.address->name = temporary;
        stmt.address->type = type;
    }
    if (stmt.thenStmt) {
        rewritePromotedCellStmt(*stmt.thenStmt, logicalCells, temporary, type);
    }
    if (stmt.elseStmt) {
        rewritePromotedCellStmt(*stmt.elseStmt, logicalCells, temporary, type);
    }
    if (stmt.body) rewritePromotedCellStmt(*stmt.body, logicalCells, temporary, type);
    for (MirStmtPtr& child : stmt.statements) {
        rewritePromotedCellStmt(*child, logicalCells, temporary, type);
    }
}

bool stmtAccessesCell(const MirStmt& stmt, const MirAddress& candidate) {
    std::vector<CellCandidate> candidates;
    collectCellCandidatesStmt(stmt, candidates);
    for (const CellCandidate& found : candidates) {
        if (sameVectorAddress(*found.address, candidate) && (found.loads || found.stores)) return true;
    }
    return false;
}

std::size_t cellAccessCount(const std::vector<CellCandidate>& candidates,
                            const MirAddress& address) {
    for (const CellCandidate& candidate : candidates) {
        if (sameVectorAddress(*candidate.address, address)) {
            return candidate.loads + candidate.stores;
        }
    }
    return 0;
}

bool containsNestedLoop(const MirStmt& stmt);

std::string freshMemoryTemporary(const std::string& prefix,
                                 std::set<std::string>& usedNames,
                                 std::size_t& nextTemporary) {
    std::string result;
    do {
        result = prefix + std::to_string(nextTemporary++);
    } while (usedNames.count(result) != 0);
    usedNames.insert(result);
    return result;
}

bool tryPromoteLoopCell(MirStmt& loop,
                        const std::set<std::string>& independentObjects,
                        ScalarRangeFacts facts,
                        std::set<std::string>& usedNames,
                        std::size_t& nextTemporary) {
    if (loop.kind != MirStmtKind::While || !loop.body ||
        loop.body->kind != MirStmtKind::Block || stmtHasCall(*loop.body) ||
        containsNestedLoop(*loop.body)) {
        return false;
    }
    std::vector<CellCandidate> candidates;
    collectCellCandidatesStmt(*loop.body, candidates);
    CellCandidate* selected = nullptr;
    std::vector<std::unique_ptr<MirAddress>> selectedReplicas;
    for (CellCandidate& candidate : candidates) {
        if (!hasStableScalarIndices(*candidate.address)) continue;
        std::vector<std::unique_ptr<MirAddress>> replicas;
        collectMirroredReplicas(*loop.body, *candidate.address, replicas);
        if (std::any_of(replicas.begin(), replicas.end(),
                        [](const std::unique_ptr<MirAddress>& replica) {
                            return !hasStableScalarIndices(*replica);
                        })) {
            continue;
        }
        const bool ordinaryCandidate = candidate.stores >= 2 && candidate.loads >= 3;
        const bool synchronizedReplicaCandidate =
            candidate.stores >= 1 && candidate.loads >= 1 && !replicas.empty();
        const bool guaranteedStore =
            hasGuaranteedCellStore(*loop.body, *candidate.address);
        if (guaranteedStore &&
            (ordinaryCandidate || synchronizedReplicaCandidate) &&
            (!selected || candidate.stores + candidate.loads >
                              selected->stores + selected->loads)) {
            selected = &candidate;
            selectedReplicas = std::move(replicas);
        }
    }
    if (!selected) return false;

    std::size_t originalAccesses = selected->loads + selected->stores;
    for (const std::unique_ptr<MirAddress>& replica : selectedReplicas) {
        originalAccesses += cellAccessCount(candidates, *replica);
    }
    const std::size_t promotedBoundaryAccesses = 1 + selectedReplicas.size() + 1;
    if (originalAccesses < promotedBoundaryAccesses + 2) return false;

    if (!validateCellPromotionStmt(*loop.body, *selected->address, facts,
                                   independentObjects)) {
        return false;
    }
    for (const std::unique_ptr<MirAddress>& replica : selectedReplicas) {
        if (!validateCellPromotionStmt(*loop.body, *replica, facts,
                                       independentObjects)) {
            return false;
        }
    }

    std::vector<std::unique_ptr<MirAddress>> logicalCells;
    logicalCells.push_back(cloneMirAddress(*selected->address));
    for (const std::unique_ptr<MirAddress>& replica : selectedReplicas) {
        logicalCells.push_back(cloneMirAddress(*replica));
    }

    std::set<std::string> indexNames;
    for (const std::unique_ptr<MirAddress>& address : logicalCells) {
        for (const MirExprPtr& index : address->indices) collectExprReads(*index, indexNames);
    }
    std::size_t boundary = loop.body->statements.size();
    for (std::size_t i = 0; i < loop.body->statements.size(); ++i) {
        for (const std::string& name : indexNames) {
            if (stmtStoresScalarName(*loop.body->statements[i], name)) {
                boundary = i;
                break;
            }
        }
        if (boundary != loop.body->statements.size()) break;
    }
    auto induction = loop.metadata.find("induction");
    if (induction != loop.metadata.end() && !induction->second.empty()) {
        for (std::size_t i = 0; i < boundary; ++i) {
            if (stmtStoresScalarName(*loop.body->statements[i], induction->second)) {
                boundary = i;
                break;
            }
        }
    }
    for (std::size_t i = boundary; i < loop.body->statements.size(); ++i) {
        for (const std::unique_ptr<MirAddress>& address : logicalCells) {
            if (stmtAccessesCell(*loop.body->statements[i], *address)) return false;
        }
    }

    Type cellType = selected->address->type;
    cellType.dims.clear();
    std::string temporary = freshMemoryTemporary(
        "__mc_promoted_cell_", usedNames, nextTemporary);
    SourceLocation loc = selected->address->loc;

    MirExprPtr initialValue = std::make_unique<MirExpr>();
    initialValue->kind = MirExprKind::Load;
    initialValue->loc = loc;
    initialValue->type = cellType;
    initialValue->address = cloneMirAddress(*selected->address);
    auto local = std::make_unique<MirStmt>();
    local->kind = MirStmtKind::Local;
    local->loc = loc;
    local->local.loc = loc;
    local->local.name = temporary;
    local->local.type = cellType;
    local->local.init = std::make_unique<MirInit>();
    local->local.init->kind = MirInitKind::Expr;
    local->local.init->loc = loc;
    local->local.init->expr = std::move(initialValue);
    local->local.metadata["promoted_memory_cell"] = selected->address->name;

    for (std::size_t i = 0; i < boundary; ++i) {
        rewritePromotedCellStmt(*loop.body->statements[i], logicalCells, temporary, cellType);
    }

    loop.body->statements.insert(loop.body->statements.begin(), std::move(local));
    std::size_t flushPosition = boundary + 1;
    for (const std::unique_ptr<MirAddress>& address : logicalCells) {
        auto flush = std::make_unique<MirStmt>();
        flush->kind = MirStmtKind::Store;
        flush->loc = loc;
        flush->address = cloneMirAddress(*address);
        flush->expr = makeScalarLoad(loc, temporary, cellType);
        flush->metadata["promoted_memory_cell"] = "flush";
        loop.body->statements.insert(
            loop.body->statements.begin() + static_cast<std::ptrdiff_t>(flushPosition++),
            std::move(flush));
    }
    loop.metadata["memoryssa_promoted_cell"] = selected->address->name;
    loop.metadata["memoryssa_logical_replica_count"] =
        std::to_string(logicalCells.size());
    return true;
}

bool containsNestedLoop(const MirStmt& stmt) {
    auto nested = [](const MirStmtPtr& child) {
        return child && (child->kind == MirStmtKind::While ||
                         child->kind == MirStmtKind::ParallelFor ||
                         containsNestedLoop(*child));
    };
    if (nested(stmt.thenStmt) || nested(stmt.elseStmt) || nested(stmt.body)) {
        return true;
    }
    return std::any_of(stmt.statements.begin(), stmt.statements.end(), nested);
}

bool addressInvariantAcrossLoop(const MirAddress& address, const MirStmt& loop) {
    if (!loop.body || addressHasSideEffects(address)) return false;
    std::set<std::string> reads;
    std::set<std::string> loopLocals;
    for (const MirExprPtr& index : address.indices) collectExprReads(*index, reads);
    collectDeclaredNames(*loop.body, loopLocals);
    for (const std::string& name : reads) {
        if (loopLocals.find(name) != loopLocals.end() ||
            stmtStoresScalarName(*loop.body, name)) {
            return false;
        }
    }
    return true;
}

MirStmtPtr makePromotedCellLocal(const MirAddress& address,
                                 const std::string& temporary,
                                 const Type& cellType) {
    MirExprPtr initialValue = std::make_unique<MirExpr>();
    initialValue->kind = MirExprKind::Load;
    initialValue->loc = address.loc;
    initialValue->type = cellType;
    initialValue->address = cloneMirAddress(address);

    auto local = std::make_unique<MirStmt>();
    local->kind = MirStmtKind::Local;
    local->loc = address.loc;
    local->local.loc = address.loc;
    local->local.name = temporary;
    local->local.type = cellType;
    local->local.init = std::make_unique<MirInit>();
    local->local.init->kind = MirInitKind::Expr;
    local->local.init->loc = address.loc;
    local->local.init->expr = std::move(initialValue);
    local->local.metadata["loop_invariant_memory_cell"] = address.name;
    return local;
}

MirStmtPtr makePromotedCellFlush(const MirAddress& address,
                                 const std::string& temporary,
                                 const Type& cellType) {
    auto flush = std::make_unique<MirStmt>();
    flush->kind = MirStmtKind::Store;
    flush->loc = address.loc;
    flush->address = cloneMirAddress(address);
    flush->expr = makeScalarLoad(address.loc, temporary, cellType);
    flush->metadata["loop_invariant_memory_cell"] = "flush";
    return flush;
}

bool tryPromoteInvariantLoopCell(
    MirStmtPtr& loopPtr, const std::set<std::string>& independentObjects,
    const ScalarRangeFacts& facts, std::set<std::string>& usedNames,
    std::size_t& nextTemporary) {
    if (!loopPtr || loopPtr->kind != MirStmtKind::While || !loopPtr->body ||
        loopPtr->body->kind != MirStmtKind::Block || !loopPtr->condition ||
        loopPtr->metadata["canonical"] != "true" || stmtHasCall(*loopPtr->body) ||
        stmtHasEscapingLoopControl(*loopPtr->body) ||
        containsNestedLoop(*loopPtr->body)) {
        return false;
    }

    std::vector<CellCandidate> candidates;
    collectCellCandidatesStmt(*loopPtr->body, candidates);
    CellCandidate* selected = nullptr;
    std::vector<std::unique_ptr<MirAddress>> selectedReplicas;
    for (CellCandidate& candidate : candidates) {
        if (candidate.loads == 0 || candidate.stores == 0 ||
            !hasStableScalarIndices(*candidate.address) ||
            !addressInvariantAcrossLoop(*candidate.address, *loopPtr) ||
            !hasGuaranteedCellStore(*loopPtr->body, *candidate.address)) {
            continue;
        }
        std::vector<std::unique_ptr<MirAddress>> replicas;
        collectMirroredReplicas(*loopPtr->body, *candidate.address, replicas);
        bool replicasInvariant = true;
        for (const std::unique_ptr<MirAddress>& replica : replicas) {
            replicasInvariant &= hasStableScalarIndices(*replica) &&
                                 addressInvariantAcrossLoop(*replica, *loopPtr);
        }
        if (!replicasInvariant) continue;
        if (!selected || candidate.loads + candidate.stores >
                             selected->loads + selected->stores) {
            selected = &candidate;
            selectedReplicas = std::move(replicas);
        }
    }
    if (!selected) return false;
    if (!validateCellPromotionStmt(*loopPtr->body, *selected->address, facts,
                                   independentObjects)) {
        return false;
    }
    for (const std::unique_ptr<MirAddress>& replica : selectedReplicas) {
        if (!validateCellPromotionStmt(*loopPtr->body, *replica, facts,
                                       independentObjects)) {
            return false;
        }
    }

    std::vector<std::unique_ptr<MirAddress>> logicalCells;
    logicalCells.push_back(cloneMirAddress(*selected->address));
    for (const std::unique_ptr<MirAddress>& replica : selectedReplicas) {
        logicalCells.push_back(cloneMirAddress(*replica));
    }

    Type cellType = selected->address->type;
    cellType.dims.clear();
    const std::string temporary = freshMemoryTemporary(
        "__mc_loop_cell_", usedNames, nextTemporary);
    MirExprPtr entryCondition = cloneMirExpr(*loopPtr->condition);
    rewritePromotedCellStmt(*loopPtr->body, logicalCells, temporary, cellType);
    loopPtr->metadata["memoryssa_loop_invariant_cell"] =
        selected->address->name;
    loopPtr->metadata["memoryssa_logical_replica_count"] =
        std::to_string(logicalCells.size());

    MirStmtPtr guardedBody = std::make_unique<MirStmt>();
    guardedBody->kind = MirStmtKind::Block;
    guardedBody->loc = loopPtr->loc;
    guardedBody->statements.push_back(
        makePromotedCellLocal(*selected->address, temporary, cellType));
    guardedBody->statements.push_back(std::move(loopPtr));
    for (const std::unique_ptr<MirAddress>& address : logicalCells) {
        guardedBody->statements.push_back(
            makePromotedCellFlush(*address, temporary, cellType));
    }

    auto guard = std::make_unique<MirStmt>();
    guard->kind = MirStmtKind::If;
    guard->loc = guardedBody->loc;
    guard->condition = std::move(entryCondition);
    guard->thenStmt = std::move(guardedBody);
    guard->metadata["memoryssa_loop_invariant_cell"] = "guarded";
    loopPtr = std::move(guard);
    return true;
}

bool promoteIterationCells(MirStmt& stmt,
                           const std::set<std::string>& independentObjects,
                           ScalarRangeFacts facts,
                           std::set<std::string>& usedNames,
                           std::size_t& nextTemporary) {
    bool changed = false;
    ScalarRangeFacts nestedFacts = facts;
    if (stmt.kind == MirStmtKind::While) addLoopRangeFacts(stmt, nestedFacts);
    if (stmt.thenStmt) {
        changed |= promoteIterationCells(*stmt.thenStmt, independentObjects, facts,
                                         usedNames, nextTemporary);
    }
    if (stmt.elseStmt) {
        changed |= promoteIterationCells(*stmt.elseStmt, independentObjects, facts,
                                         usedNames, nextTemporary);
    }
    if (stmt.body) {
        changed |= promoteIterationCells(*stmt.body, independentObjects,
                                         nestedFacts, usedNames,
                                         nextTemporary);
    }
    for (MirStmtPtr& child : stmt.statements) {
        changed |= promoteIterationCells(*child, independentObjects, nestedFacts,
                                         usedNames, nextTemporary);
    }
    if (stmt.kind == MirStmtKind::While) {
        changed |= tryPromoteLoopCell(stmt, independentObjects, nestedFacts,
                                      usedNames, nextTemporary);
    }
    return changed;
}

bool promoteInvariantCells(MirStmtPtr& stmt,
                           const std::set<std::string>& independentObjects,
                           ScalarRangeFacts facts,
                           std::set<std::string>& usedNames,
                           std::size_t& nextTemporary) {
    if (!stmt) return false;
    bool changed = false;
    ScalarRangeFacts nestedFacts = facts;
    if (stmt->kind == MirStmtKind::While) addLoopRangeFacts(*stmt, nestedFacts);
    if (stmt->thenStmt) {
        changed |= promoteInvariantCells(stmt->thenStmt, independentObjects, facts,
                                         usedNames, nextTemporary);
    }
    if (stmt->elseStmt) {
        changed |= promoteInvariantCells(stmt->elseStmt, independentObjects, facts,
                                         usedNames, nextTemporary);
    }
    if (stmt->body) {
        changed |= promoteInvariantCells(stmt->body, independentObjects, nestedFacts,
                                         usedNames, nextTemporary);
    }
    for (MirStmtPtr& child : stmt->statements) {
        changed |= promoteInvariantCells(child, independentObjects, nestedFacts,
                                         usedNames, nextTemporary);
    }
    if (stmt->kind == MirStmtKind::While) {
        if (tryPromoteInvariantLoopCell(stmt, independentObjects, nestedFacts,
                                        usedNames, nextTemporary)) {
            return true;
        }
    }
    return changed;
}

class MemoryCellPromotionPass final : public MirPass {
public:
    std::string name() const override { return "memory-cell-promote"; }
    bool run(MirModule& module) override {
        bool changed = false;
        std::size_t nextTemporary = 0;
        std::set<std::string> globalObjects;
        for (const MirDecl& global : module.globals) {
            if (global.type.isArray()) globalObjects.insert(global.name);
        }
        for (MirFunction& function : module.functions) {
            if (!function.body) continue;
            std::set<std::string> independentObjects = globalObjects;
            collectLocalArrayObjects(*function.body, independentObjects);
            std::set<std::string> usedNames = globalObjects;
            for (const MirDecl& global : module.globals) {
                usedNames.insert(global.name);
            }
            collectFunctionLocalNames(*function.body, usedNames);
            for (const ParameterInfo& parameter : function.params) {
                usedNames.insert(parameter.name);
            }
            changed |= promoteIterationCells(*function.body, independentObjects,
                                             ScalarRangeFacts{}, usedNames,
                                             nextTemporary);
        }
        return changed;
    }
};

class LoopInvariantCellPromotionPass final : public MirPass {
public:
    std::string name() const override {
        return "loop-invariant-cell-promote";
    }
    bool run(MirModule& module) override {
        bool changed = false;
        std::size_t nextTemporary = 0;
        std::set<std::string> globalObjects;
        for (const MirDecl& global : module.globals) {
            if (global.type.isArray()) globalObjects.insert(global.name);
        }
        for (MirFunction& function : module.functions) {
            if (!function.body) continue;
            std::set<std::string> independentObjects = globalObjects;
            collectLocalArrayObjects(*function.body, independentObjects);
            std::set<std::string> usedNames = globalObjects;
            for (const MirDecl& global : module.globals) {
                usedNames.insert(global.name);
            }
            collectFunctionLocalNames(*function.body, usedNames);
            for (const ParameterInfo& parameter : function.params) {
                usedNames.insert(parameter.name);
            }
            changed |= promoteInvariantCells(function.body, independentObjects,
                                             ScalarRangeFacts{}, usedNames,
                                             nextTemporary);
        }
        return changed;
    }
};

MC_DEFINE_MIR_PASS_FACTORY(CopyStoreBackPass)
MC_DEFINE_MIR_PASS_FACTORY(MemoryCellPromotionPass)
MC_DEFINE_MIR_PASS_FACTORY(LoopInvariantCellPromotionPass)

}  // namespace mc::mir_detail
