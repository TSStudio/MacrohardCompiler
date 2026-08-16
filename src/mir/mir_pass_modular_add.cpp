#include "mir_pass_support.h"

namespace mc::mir_detail {

bool transparentModularLoopStatement(const MirStmt& statement) {
    if (statement.kind == MirStmtKind::Nop) return true;
    if (statement.kind == MirStmtKind::Eval) {
        return !statement.expr || !exprHasSideEffects(*statement.expr);
    }
    if (statement.kind == MirStmtKind::Local) {
        return statement.local.type.isScalar() &&
               (!statement.local.init ||
                (statement.local.init->kind == MirInitKind::Expr &&
                 statement.local.init->expr &&
                 !exprHasSideEffects(*statement.local.init->expr)));
    }
    if (statement.kind != MirStmtKind::Block) return false;
    return std::all_of(statement.statements.begin(), statement.statements.end(),
                       [](const MirStmtPtr& child) {
                           return child && transparentModularLoopStatement(*child);
                       });
}

const MirStmt* dominatingScalarDefinition(const MirStmt& block,
                                          std::size_t loopIndex,
                                          const std::string& name) {
    for (std::size_t index = loopIndex; index > 0; --index) {
        const MirStmt& statement = *block.statements[index - 1];
        if (statement.kind == MirStmtKind::Local &&
            statement.local.name == name) {
            return &statement;
        }
        if (statement.kind == MirStmtKind::Store &&
            isScalarAddressOf(statement.address.get(), name)) {
            return &statement;
        }
        if (!transparentModularLoopStatement(statement)) return nullptr;
    }
    return nullptr;
}

bool isZeroScalarDefinition(const MirStmt* statement,
                            const std::string& name) {
    if (!statement) return false;
    if (statement->kind == MirStmtKind::Local &&
        statement->local.name == name && statement->local.init &&
        statement->local.init->kind == MirInitKind::Expr &&
        statement->local.init->expr) {
        return isZero(*statement->local.init->expr);
    }
    return statement->kind == MirStmtKind::Store &&
           isScalarAddressOf(statement->address.get(), name) && statement->expr &&
           isZero(*statement->expr);
}

bool tryFoldRepeatedModularAdd(MirStmtPtr& loop, const MirStmt& parent,
                               std::size_t loopIndex) {
    if (!loop || loop->kind != MirStmtKind::While || !loop->condition ||
        loop->condition->kind != MirExprKind::Binary || loop->condition->op != "<" ||
        loop->condition->operands.size() != 2 || !loop->body ||
        loop->body->kind != MirStmtKind::Block) {
        return false;
    }
    const std::string* induction = scalarLoadName(loop->condition->operands[0].get());
    const MirExpr& count = *loop->condition->operands[1];
    if (!induction || exprHasSideEffects(count)) return false;
    const MirStmt* definition =
        dominatingScalarDefinition(parent, loopIndex, *induction);
    if (!isZeroScalarDefinition(definition, *induction)) {
        return false;
    }

    std::vector<const MirStmt*> payload;
    const MirStmt* inductionUpdate = nullptr;
    std::vector<const MirStmt*> statements;
    collectTransparentStatements(*loop->body, statements);
    for (const MirStmt* statement : statements) {
        if (transparentModularLoopStatement(*statement)) continue;
        if (matchScalarStore(statement, *induction, "+", *induction, 1)) {
            if (inductionUpdate) return false;
            inductionUpdate = statement;
            continue;
        }
        payload.push_back(statement);
    }
    if (!inductionUpdate || (payload.size() != 1 && payload.size() != 2)) {
        return false;
    }

    std::string accumulator;
    std::int64_t increment = 0;
    std::int64_t modulus = 0;
    const bool matchedStep =
        payload.size() == 1
            ? matchPositiveModularStep(*payload[0], accumulator, increment, modulus)
            : matchSplitPositiveModularStep(*payload[0], *payload[1], accumulator,
                                            increment, modulus);
    if (!matchedStep || exprReadsName(&count, accumulator) ||
        exprReadsName(&count, *induction) ||
        modulus > (static_cast<std::int64_t>(
                       std::numeric_limits<std::int32_t>::max()) +
                   2) /
                      2) {
        return false;
    }
    std::set<std::string> declared;
    collectDeclaredNames(*loop->body, declared);
    if (declared.count(*induction) != 0 || declared.count(accumulator) != 0) {
        return false;
    }

    SourceLocation loc = loop->loc;
    MirStmtPtr original = cloneMirStmt(*loop);
    auto product = std::make_unique<MirExpr>();
    product->kind = MirExprKind::WideMulMod;
    product->loc = loc;
    product->type = Type::intType();
    product->operands.push_back(cloneMirExpr(count));
    product->operands.push_back(makeIntConst(loc, increment));
    product->operands.push_back(makeIntConst(loc, modulus));
    MirExprPtr currentMod = makeBinaryExpr(
        loc, "%", makeScalarLoad(loc, accumulator, Type::intType()),
        makeIntConst(loc, modulus));
    MirExprPtr combined = makeBinaryExpr(loc, "+", std::move(currentMod),
                                         std::move(product));
    MirExprPtr result = makeBinaryExpr(loc, "%", std::move(combined),
                                       makeIntConst(loc, modulus));

    auto fast = std::make_unique<MirStmt>();
    fast->kind = MirStmtKind::Block;
    fast->loc = loc;
    fast->statements.push_back(makeScalarStore(loc, accumulator, Type::intType(),
                                               std::move(result)));
    fast->statements.push_back(makeScalarStore(loc, *induction, Type::intType(),
                                               cloneMirExpr(count)));

    MirExprPtr positiveCount =
        makeBinaryExpr(loc, ">", cloneMirExpr(count), makeIntConst(loc, 0));
    MirExprPtr noFirstStepOverflow = makeBinaryExpr(
        loc, "<=", makeScalarLoad(loc, accumulator, Type::intType()),
        makeIntConst(loc, std::numeric_limits<std::int32_t>::max() - increment));
    auto version = std::make_unique<MirStmt>();
    version->kind = MirStmtKind::If;
    version->loc = loc;
    version->condition = makeBinaryExpr(loc, "&&", std::move(positiveCount),
                                        std::move(noFirstStepOverflow));
    version->thenStmt = std::move(fast);
    version->elseStmt = std::move(original);
    version->metadata["repeat_modular_add"] = "role-scanned-guarded-i64-summary";
    version->metadata["repeat_modular_add_proof"] =
        "unique-induction-unique-modular-state-transparent-body";
    loop = std::move(version);
    return true;
}

bool foldRepeatedModularAddsInBlock(MirStmt& block) {
    bool changed = false;
    for (std::size_t index = 0; index < block.statements.size(); ++index) {
        MirStmtPtr& stmt = block.statements[index];
        changed |= tryFoldRepeatedModularAdd(stmt, block, index);
        if (stmt->kind == MirStmtKind::Block) changed |= foldRepeatedModularAddsInBlock(*stmt);
        if (stmt->thenStmt && stmt->thenStmt->kind == MirStmtKind::Block) {
            changed |= foldRepeatedModularAddsInBlock(*stmt->thenStmt);
        }
        if (stmt->elseStmt && stmt->elseStmt->kind == MirStmtKind::Block) {
            changed |= foldRepeatedModularAddsInBlock(*stmt->elseStmt);
        }
        if (stmt->body && stmt->body->kind == MirStmtKind::Block) {
            changed |= foldRepeatedModularAddsInBlock(*stmt->body);
        }
    }
    return changed;
}

class RepeatModularAddPass final : public MirPass {
public:
    std::string name() const override { return "repeat-modular-add"; }
    bool run(MirModule& module) override {
        bool changed = false;
        for (MirFunction& function : module.functions) {
            if (function.body && function.body->kind == MirStmtKind::Block) {
                changed |= foldRepeatedModularAddsInBlock(*function.body);
            }
        }
        return changed;
    }
};

bool matchLoopCondition(const MirExpr* expr, const std::string& iv, std::string& op,
                        std::string& bound) {
    if (expr == nullptr || expr->kind != MirExprKind::Binary || expr->operands.size() != 2) {
        return false;
    }
    if (isLoadOf(expr->operands[0].get(), iv)) {
        op = expr->op;
        bound = exprSummary(*expr->operands[1]);
        return op == "<" || op == "<=" || op == ">" || op == ">=";
    }
    if (isLoadOf(expr->operands[1].get(), iv)) {
        bound = exprSummary(*expr->operands[0]);
        if (expr->op == "<") {
            op = ">";
        } else if (expr->op == "<=") {
            op = ">=";
        } else if (expr->op == ">") {
            op = "<";
        } else if (expr->op == ">=") {
            op = "<=";
        } else {
            return false;
        }
        return true;
    }
    return false;
}

MC_DEFINE_MIR_PASS_FACTORY(RepeatModularAddPass)

}  // namespace mc::mir_detail
