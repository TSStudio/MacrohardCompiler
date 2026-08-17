#include "mir_pass_support.h"

namespace mc::mir_detail {

bool parseExactInt(const std::string& text, std::int64_t& value) {
    errno = 0;
    char* end = nullptr;
    long long parsed = std::strtoll(text.c_str(), &end, 0);
    if (errno != 0 || end == text.c_str() || *end != '\0') {
        return false;
    }
    value = static_cast<std::int64_t>(parsed);
    return true;
}

bool loopConditionHolds(std::int64_t value, std::int64_t upper, const std::string& op) {
    if (op == "<") return value < upper;
    if (op == "<=") return value <= upper;
    if (op == ">") return value > upper;
    if (op == ">=") return value >= upper;
    return false;
}

bool constantTripCount(const MirStmt& loop, std::size_t& count) {
    auto canonical = loop.metadata.find("canonical");
    auto lower = loop.metadata.find("lower");
    auto upper = loop.metadata.find("upper");
    auto step = loop.metadata.find("step");
    auto op = loop.metadata.find("bound_op");
    if (canonical == loop.metadata.end() || canonical->second != "true" ||
        lower == loop.metadata.end() || upper == loop.metadata.end() ||
        step == loop.metadata.end() || op == loop.metadata.end()) {
        return false;
    }

    std::int64_t current = 0;
    std::int64_t bound = 0;
    std::int64_t increment = 0;
    if (!parseExactInt(lower->second, current) || !parseExactInt(upper->second, bound) ||
        !parseExactInt(step->second, increment) || increment == 0) {
        return false;
    }
    if (current < std::numeric_limits<std::int32_t>::min() ||
        current > std::numeric_limits<std::int32_t>::max() ||
        bound < std::numeric_limits<std::int32_t>::min() ||
        bound > std::numeric_limits<std::int32_t>::max()) {
        return false;
    }
    if ((op->second == "<" || op->second == "<=") && increment < 0) return false;
    if ((op->second == ">" || op->second == ">=") && increment > 0) return false;

    count = 0;
    while (loopConditionHolds(current, bound, op->second)) {
        if (++count > 8) return false;
        if ((increment > 0 && current > std::numeric_limits<std::int64_t>::max() - increment) ||
            (increment < 0 && current < std::numeric_limits<std::int64_t>::min() - increment)) {
            return false;
        }
        current += increment;
        if (current < std::numeric_limits<std::int32_t>::min() ||
            current > std::numeric_limits<std::int32_t>::max()) {
            return false;
        }
    }
    return true;
}

std::size_t statementCost(const MirStmt& stmt) {
    std::size_t cost = 1;
    if (stmt.thenStmt) cost += statementCost(*stmt.thenStmt);
    if (stmt.elseStmt) cost += statementCost(*stmt.elseStmt);
    if (stmt.body) cost += statementCost(*stmt.body);
    for (const auto& child : stmt.statements) cost += statementCost(*child);
    return cost;
}

bool containsUnrolledIteration(const MirStmt& stmt) {
    if (stmt.metadata.find("unrolled_iteration") != stmt.metadata.end()) return true;
    if (stmt.thenStmt && containsUnrolledIteration(*stmt.thenStmt)) return true;
    if (stmt.elseStmt && containsUnrolledIteration(*stmt.elseStmt)) return true;
    if (stmt.body && containsUnrolledIteration(*stmt.body)) return true;
    for (const auto& child : stmt.statements) {
        if (containsUnrolledIteration(*child)) return true;
    }
    return false;
}

bool containsVectorPseudo(const MirStmt& stmt) {
    if (stmt.kind == MirStmtKind::VectorMulAdd ||
        stmt.kind == MirStmtKind::VectorFill ||
        stmt.kind == MirStmtKind::VectorAxpy ||
        stmt.kind == MirStmtKind::VectorDivAdd ||
        stmt.kind == MirStmtKind::ParallelFor) {
        return true;
    }
    if (stmt.thenStmt && containsVectorPseudo(*stmt.thenStmt)) return true;
    if (stmt.elseStmt && containsVectorPseudo(*stmt.elseStmt)) return true;
    if (stmt.body && containsVectorPseudo(*stmt.body)) return true;
    for (const MirStmtPtr& child : stmt.statements) {
        if (containsVectorPseudo(*child)) return true;
    }
    return false;
}

std::size_t scalarStoreCount(const MirStmt& stmt, const std::string& name) {
    std::size_t count = stmt.kind == MirStmtKind::Store && stmt.address &&
                                stmt.address->indices.empty() && stmt.address->name == name
                            ? 1
                            : 0;
    if (stmt.thenStmt) count += scalarStoreCount(*stmt.thenStmt, name);
    if (stmt.elseStmt) count += scalarStoreCount(*stmt.elseStmt, name);
    if (stmt.body) count += scalarStoreCount(*stmt.body, name);
    for (const auto& child : stmt.statements) {
        if (child) count += scalarStoreCount(*child, name);
    }
    return count;
}

bool unrollLoopsInBlock(MirStmt& block, std::size_t& budget);

bool unrollLoopsInStmt(MirStmt& stmt, std::size_t& budget) {
    bool changed = false;
    if (stmt.kind == MirStmtKind::Block) changed |= unrollLoopsInBlock(stmt, budget);
    if (stmt.thenStmt) changed |= unrollLoopsInStmt(*stmt.thenStmt, budget);
    if (stmt.elseStmt) changed |= unrollLoopsInStmt(*stmt.elseStmt, budget);
    if (stmt.body) changed |= unrollLoopsInStmt(*stmt.body, budget);
    return changed;
}

bool unrollLoopsInBlock(MirStmt& block, std::size_t& budget) {
    bool changed = false;
    std::vector<MirStmtPtr> next;
    for (auto& stmt : block.statements) {
        changed |= unrollLoopsInStmt(*stmt, budget);
        std::size_t tripCount = 0;
        std::size_t bodyCost = stmt->body ? statementCost(*stmt->body) : 0;
        std::size_t growth = 0;
        bool canUnroll = stmt->kind == MirStmtKind::While && stmt->body &&
                         constantTripCount(*stmt, tripCount);
        growth = canUnroll && tripCount > 1 ? bodyCost * (tripCount - 1) : 0;
        canUnroll = canUnroll && bodyCost <= 48 && growth <= budget &&
                    !containsUnrolledIteration(*stmt->body) &&
                    !containsVectorPseudo(*stmt->body) &&
                    scalarStoreCount(*stmt->body, stmt->metadata["induction"]) == 1 &&
                    !stmtHasBreakOrContinue(*stmt->body) && !stmtHasCall(*stmt->body);
        if (!canUnroll) {
            next.push_back(std::move(stmt));
            continue;
        }
        budget -= growth;
        for (std::size_t iteration = 0; iteration < tripCount; ++iteration) {
            MirStmtPtr body = cloneMirStmt(*stmt->body);
            body->metadata["unrolled_iteration"] = std::to_string(iteration);
            next.push_back(std::move(body));
        }
        changed = true;
    }
    block.statements = std::move(next);
    return changed;
}

class LoopUnrollPass final : public MirPass {
public:
    std::string name() const override { return "loop-unroll"; }

    bool run(MirModule& module) override {
        bool changed = false;
        for (MirFunction& function : module.functions) {
            std::size_t budget = 512;
            if (function.body) changed |= unrollLoopsInBlock(*function.body, budget);
        }
        return changed;
    }
};

bool collectDeclNames(const MirStmt& block, std::set<std::string>& names) {
    if (block.kind != MirStmtKind::Block) {
        return false;
    }
    for (const auto& stmt : block.statements) {
        if (stmt->kind == MirStmtKind::Local) {
            names.insert(stmt->local.name);
        }
    }
    return true;
}

bool isSpeculatableLicmExpression(const MirExpr& expression) {
    if (expression.kind == MirExprKind::Const) return true;
    if (expression.kind == MirExprKind::Load) {
        return expression.address && expression.address->indices.empty();
    }
    if (expression.kind == MirExprKind::Unary ||
        expression.kind == MirExprKind::Cast) {
        return expression.operands.size() == 1 &&
               isSpeculatableLicmExpression(*expression.operands.front());
    }
    if (expression.kind != MirExprKind::Binary ||
        expression.operands.size() != 2 || expression.op == "/" ||
        expression.op == "%" || expression.op == "&&" ||
        expression.op == "||") {
        return false;
    }
    return isSpeculatableLicmExpression(*expression.operands[0]) &&
           isSpeculatableLicmExpression(*expression.operands[1]);
}

bool hoistLoopLocalsInBlock(MirStmt& block);

bool hoistLoopLocalsInStmt(MirStmt& stmt) {
    bool changed = false;
    if (stmt.kind == MirStmtKind::Block) {
        changed |= hoistLoopLocalsInBlock(stmt);
    }
    if (stmt.thenStmt) {
        changed |= hoistLoopLocalsInStmt(*stmt.thenStmt);
    }
    if (stmt.elseStmt) {
        changed |= hoistLoopLocalsInStmt(*stmt.elseStmt);
    }
    if (stmt.body) {
        changed |= hoistLoopLocalsInStmt(*stmt.body);
    }
    return changed;
}

bool hoistLoopLocalsInBlock(MirStmt& block) {
    bool changed = false;
    std::set<std::string> parentNames;
    collectDeclNames(block, parentNames);

    std::vector<MirStmtPtr> next;
    for (auto& stmt : block.statements) {
        if (stmt->kind == MirStmtKind::While && stmt->body && stmt->body->kind == MirStmtKind::Block) {
            std::set<std::string> reads;
            std::set<std::string> writes;
            collectStmtReadsWrites(*stmt->body, reads, writes);
            bool loopHasCall = stmtHasCall(*stmt->body);
            std::vector<MirStmtPtr> bodyNext;
            for (auto& bodyStmt : stmt->body->statements) {
                bool canHoist = bodyStmt->kind == MirStmtKind::Local &&
                                bodyStmt->local.type.isFirstClassValue() &&
                                bodyStmt->local.init && bodyStmt->local.init->expr &&
                                !loopHasCall &&
                                !exprHasSideEffects(*bodyStmt->local.init->expr) &&
                                isSpeculatableLicmExpression(
                                    *bodyStmt->local.init->expr) &&
                                parentNames.find(bodyStmt->local.name) == parentNames.end() &&
                                !stmtStoresScalarName(*stmt->body, bodyStmt->local.name);
                if (canHoist) {
                    std::set<std::string> exprReads;
                    collectExprReads(*bodyStmt->local.init->expr, exprReads);  // collect all the variable names that are read in the expression of the local variable initialization
                    for (const std::string& read : exprReads) {
                        // if any of the variables read in the expression are written to in the loop body, we cannot hoist this local variable declaration
                        if (writes.find(read) != writes.end()) {
                            canHoist = false;
                            break;
                        }
                    }
                }
                if (canHoist) {
                    bodyStmt->metadata["licm"] = "hoisted";
                    parentNames.insert(bodyStmt->local.name);
                    next.push_back(std::move(bodyStmt));
                    changed = true;
                } else {
                    bodyNext.push_back(std::move(bodyStmt));
                }
            }
            stmt->body->statements = std::move(bodyNext);
        }
        changed |= hoistLoopLocalsInStmt(*stmt);
        next.push_back(std::move(stmt));
    }
    block.statements = std::move(next);
    return changed;
}

MC_DEFINE_MIR_PASS_FACTORY(LoopUnrollPass)

}  // namespace mc::mir_detail
