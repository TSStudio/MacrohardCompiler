#include "mir_pass_support.h"

namespace mc::mir_detail {

bool tryFoldRepeatedModularAdd(MirStmtPtr& loop, const MirStmt* previous) {
  if (!loop || loop->kind != MirStmtKind::While || !loop->condition ||
      loop->condition->kind != MirExprKind::Binary || loop->condition->op != "<" ||
      loop->condition->operands.size() != 2 || !loop->body ||
      loop->body->kind != MirStmtKind::Block ||
      (loop->body->statements.size() != 2 && loop->body->statements.size() != 3)) {
    return false;
  }
  const std::string* induction = scalarLoadName(loop->condition->operands[0].get());
  const MirExpr& count = *loop->condition->operands[1];
  if (!induction || exprHasSideEffects(count)) return false;
  bool zeroInitialized = false;
  if (previous && previous->kind == MirStmtKind::Local &&
      previous->local.name == *induction && previous->local.init &&
      previous->local.init->expr) {
    zeroInitialized = isZero(*previous->local.init->expr);
  } else if (previous && previous->kind == MirStmtKind::Store && previous->address &&
             previous->address->indices.empty() &&
             previous->address->name == *induction && previous->expr) {
    zeroInitialized = isZero(*previous->expr);
  }
  const std::size_t updateIndex = loop->body->statements.size() - 1;
  if (!zeroInitialized || !matchScalarStore(loop->body->statements[updateIndex].get(),
                                            *induction, "+", *induction, 1)) {
    return false;
  }

  std::string accumulator;
  std::int64_t increment = 0;
  std::int64_t modulus = 0;
  const bool matchedStep =
      updateIndex == 1
          ? matchPositiveModularStep(*loop->body->statements[0], accumulator, increment,
                                     modulus)
          : matchSplitPositiveModularStep(*loop->body->statements[0],
                                          *loop->body->statements[1], accumulator,
                                          increment, modulus);
  if (!matchedStep || exprReadsName(&count, accumulator) ||
      exprReadsName(&count, *induction)) {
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
  version->metadata["repeat_modular_add"] = "guarded_i64_summary";
  loop = std::move(version);
  return true;
}

bool foldRepeatedModularAddsInBlock(MirStmt& block) {
  bool changed = false;
  for (std::size_t index = 0; index < block.statements.size(); ++index) {
    MirStmtPtr& stmt = block.statements[index];
    MirStmt* previous = index == 0 ? nullptr : block.statements[index - 1].get();
    changed |= tryFoldRepeatedModularAdd(stmt, previous);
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
