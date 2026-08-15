#include "mir_pass_support.h"

namespace mc::mir_detail {

namespace {

struct PiecewiseChain {
    std::vector<std::int64_t> exclusiveBounds;
    std::vector<const MirStmt*> branches;
};

bool isInductionLoad(const MirExpr& expr, const std::string& induction) {
    return expr.kind == MirExprKind::Load && expr.address &&
           expr.address->name == induction && expr.address->indices.empty();
}

bool matchThreshold(const MirExpr& condition, const std::string& induction,
                    std::int64_t& exclusiveBound) {
    if (condition.kind != MirExprKind::Binary || condition.operands.size() != 2 ||
        !condition.operands[0] || !condition.operands[1] ||
        !isInductionLoad(*condition.operands[0], induction) ||
        condition.operands[1]->kind != MirExprKind::Const) {
        return false;
    }

    std::int64_t bound = 0;
    if (!parseExactInt(condition.operands[1]->value, bound)) return false;
    if (condition.op == "<") {
        exclusiveBound = bound;
        return true;
    }
    if (condition.op == "<=" && bound < std::numeric_limits<std::int64_t>::max()) {
        exclusiveBound = bound + 1;
        return true;
    }
    return false;
}

bool collectPiecewiseChain(const MirStmt& statement, const std::string& induction,
                           PiecewiseChain& chain) {
    if (statement.kind != MirStmtKind::If || !statement.condition || !statement.thenStmt) {
        return false;
    }
    std::int64_t exclusiveBound = 0;
    if (!matchThreshold(*statement.condition, induction, exclusiveBound)) return false;
    chain.exclusiveBounds.push_back(exclusiveBound);
    chain.branches.push_back(statement.thenStmt.get());
    if (statement.elseStmt && statement.elseStmt->kind == MirStmtKind::If) {
        return collectPiecewiseChain(*statement.elseStmt, induction, chain);
    }
    chain.branches.push_back(statement.elseStmt.get());
    return true;
}

std::size_t scalarStoreCount(const MirStmt& statement, const std::string& name) {
    std::size_t count = statement.kind == MirStmtKind::Store && statement.address &&
                                statement.address->name == name &&
                                statement.address->indices.empty()
                            ? 1
                            : 0;
    if (statement.thenStmt) count += scalarStoreCount(*statement.thenStmt, name);
    if (statement.elseStmt) count += scalarStoreCount(*statement.elseStmt, name);
    if (statement.body) count += scalarStoreCount(*statement.body, name);
    for (const MirStmtPtr& child : statement.statements) {
        if (child) count += scalarStoreCount(*child, name);
    }
    return count;
}

MirStmtPtr makeNoop() {
    auto statement = std::make_unique<MirStmt>();
    statement->kind = MirStmtKind::Nop;
    return statement;
}

MirExprPtr makeLoopCondition(const MirStmt& original, std::int64_t upper) {
    auto condition = cloneMirExpr(*original.condition);
    if (!condition || condition->operands.size() != 2 || !condition->operands[1]) {
        return nullptr;
    }
    auto bound = std::make_unique<MirExpr>();
    bound->kind = MirExprKind::Const;
    bound->loc = condition->operands[1]->loc;
    bound->type = condition->operands[1]->type;
    bound->value = std::to_string(upper);
    bound->metadata["range_bits"] = "32";
    condition->op = "<";
    condition->operands[1] = std::move(bound);
    return condition;
}

bool tryPartitionLoop(const MirStmt& loop, std::vector<MirStmtPtr>& replacement) {
    auto metadataValue = [&](const char* key) -> std::string {
        auto it = loop.metadata.find(key);
        return it == loop.metadata.end() ? std::string() : it->second;
    };
    if (loop.kind != MirStmtKind::While || !loop.body ||
        loop.body->kind != MirStmtKind::Block || metadataValue("canonical") != "true" ||
        loop.metadata.find("piecewise_loop_partition") != loop.metadata.end() ||
        metadataValue("bound_op") != "<" || metadataValue("step") != "1" ||
        stmtHasBreakOrContinue(*loop.body) ||
        scalarStoreCount(*loop.body, metadataValue("induction")) != 1) {
        return false;
    }

    const std::string induction = metadataValue("induction");
    if (induction.empty()) return false;
    std::int64_t lower = 0;
    std::int64_t upper = 0;
    if (!parseExactInt(metadataValue("lower"), lower) ||
        !parseExactInt(metadataValue("upper"), upper) || upper <= lower ||
        upper - lower > 128) {
        return false;
    }

    std::size_t conditionalIndex = loop.body->statements.size();
    for (std::size_t index = 0; index < loop.body->statements.size(); ++index) {
        if (loop.body->statements[index]->kind != MirStmtKind::If) continue;
        if (conditionalIndex != loop.body->statements.size()) return false;
        conditionalIndex = index;
    }
    if (conditionalIndex == loop.body->statements.size()) return false;

    PiecewiseChain chain;
    if (!collectPiecewiseChain(*loop.body->statements[conditionalIndex], induction, chain) ||
        chain.exclusiveBounds.empty() || chain.exclusiveBounds.size() > 7 ||
        chain.branches.size() != chain.exclusiveBounds.size() + 1) {
        return false;
    }
    std::int64_t previous = lower;
    for (std::int64_t bound : chain.exclusiveBounds) {
        if (bound <= previous) return false;
        previous = bound;
    }

    const std::size_t bodyCost = statementCost(*loop.body);
    const std::size_t segmentCount = chain.exclusiveBounds.size() + 1;
    if (bodyCost > 96 || bodyCost * segmentCount > 768) return false;

    std::int64_t segmentLower = lower;
    for (std::size_t branchIndex = 0; branchIndex < segmentCount; ++branchIndex) {
        std::int64_t segmentUpper =
            branchIndex < chain.exclusiveBounds.size()
                ? std::min(upper, chain.exclusiveBounds[branchIndex])
                : upper;
        if (segmentUpper <= segmentLower) {
            segmentLower = std::max(segmentLower, segmentUpper);
            continue;
        }

        auto part = cloneMirStmt(loop);
        part->condition = makeLoopCondition(loop, segmentUpper);
        if (!part->condition || !part->body || part->body->kind != MirStmtKind::Block) {
            return false;
        }
        const MirStmt* branch = chain.branches[branchIndex];
        part->body->statements[conditionalIndex] = branch ? cloneMirStmt(*branch) : makeNoop();
        part->metadata["lower"] = std::to_string(segmentLower);
        part->metadata["upper"] = std::to_string(segmentUpper);
        part->metadata["piecewise_loop_partition"] = "monotone-threshold-chain-v1";
        part->metadata["piecewise_loop_partition_branch"] = std::to_string(branchIndex);
        part->metadata["piecewise_loop_partition_source_lower"] = std::to_string(lower);
        part->metadata["piecewise_loop_partition_source_upper"] = std::to_string(upper);
        part->metadata.erase("partial_unroll");
        replacement.push_back(std::move(part));
        segmentLower = segmentUpper;
    }
    return replacement.size() > 1;
}

bool partitionInStmt(MirStmt& statement);

bool partitionInBlock(MirStmt& block) {
    bool changed = false;
    std::vector<MirStmtPtr> next;
    for (MirStmtPtr& child : block.statements) {
        changed |= partitionInStmt(*child);
        if (child->kind == MirStmtKind::While) {
            std::vector<MirStmtPtr> replacement;
            if (tryPartitionLoop(*child, replacement)) {
                next.insert(next.end(), std::make_move_iterator(replacement.begin()),
                            std::make_move_iterator(replacement.end()));
                changed = true;
                continue;
            }
        }
        next.push_back(std::move(child));
    }
    block.statements = std::move(next);
    return changed;
}

bool partitionInStmt(MirStmt& statement) {
    bool changed = false;
    if (statement.thenStmt) changed |= partitionInStmt(*statement.thenStmt);
    if (statement.elseStmt) changed |= partitionInStmt(*statement.elseStmt);
    if (statement.body) changed |= partitionInStmt(*statement.body);
    if (statement.kind == MirStmtKind::Block) changed |= partitionInBlock(statement);
    return changed;
}

}  // namespace

class PiecewiseLoopPartitionPass final : public MirPass {
public:
    std::string name() const override { return "piecewise-loop-partition"; }

    bool run(MirModule& module) override {
        bool changed = false;
        for (MirFunction& function : module.functions) {
            if (function.body) changed |= partitionInStmt(*function.body);
        }
        return changed;
    }
};

MC_DEFINE_MIR_PASS_FACTORY(PiecewiseLoopPartitionPass)

}  // namespace mc::mir_detail
