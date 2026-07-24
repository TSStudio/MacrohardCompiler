#include "mir_pass_support.h"

namespace mc::mir_detail {

bool tryVectorizeFill(MirStmtPtr& loop) {
  if (!loop || loop->kind != MirStmtKind::While || !loop->condition || !loop->body ||
      loop->body->kind != MirStmtKind::Block || loop->body->statements.size() != 3 ||
      loop->metadata["canonical"] != "true" || loop->metadata["lower"] != "0" ||
      loop->metadata["step"] != "1" || loop->metadata["bound_op"] != "<") {
    return false;
  }
  const std::string induction = loop->metadata["induction"];
  if (induction.empty() || loop->condition->kind != MirExprKind::Binary ||
      loop->condition->op != "<" || loop->condition->operands.size() != 2 ||
      !isLoadOf(loop->condition->operands[0].get(), induction) ||
      exprHasSideEffects(*loop->condition->operands[1])) {
    return false;
  }
  MirStmt& first = *loop->body->statements[0];
  MirStmt& second = *loop->body->statements[1];
  MirStmt& update = *loop->body->statements[2];
  std::string step;
  if (first.kind != MirStmtKind::Store || second.kind != MirStmtKind::Store ||
      !first.address || !second.address || !first.expr || !second.expr ||
      first.expr->type.scalar != ScalarKind::Int || !first.expr->type.dims.empty() ||
      second.expr->type.scalar != ScalarKind::Int || !second.expr->type.dims.empty() ||
      !isIntegerConstant(first.expr.get(), intValue(*first.expr)) ||
      !isIntegerConstant(second.expr.get(), intValue(*second.expr)) ||
      !continuousVectorAddress(*first.address, induction) ||
      !continuousVectorAddress(*second.address, induction) ||
      update.kind != MirStmtKind::Store ||
      !isScalarAddressOf(update.address.get(), induction) ||
      !matchStepExpr(update.expr.get(), induction, step) || step != "1") {
    return false;
  }

  MirStmtPtr vector = std::make_unique<MirStmt>();
  vector->kind = MirStmtKind::VectorFill;
  vector->loc = loop->loc;
  vector->address = vectorBaseAddress(*first.address);
  vector->sourceAddress = vectorBaseAddress(*second.address);
  vector->condition = cloneMirExpr(*first.expr);
  vector->secondaryExpr = cloneMirExpr(*second.expr);
  vector->expr = cloneMirExpr(*loop->condition->operands[1]);
  vector->metadata["induction"] = induction;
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
  return period >= 2 && period <= 256 && (period & (period - 1)) == 0;
}

bool tryVectorizePeriodicIotaFill(MirStmtPtr& loop) {
  if (!loop || loop->kind != MirStmtKind::While || !loop->condition || !loop->body ||
      loop->body->kind != MirStmtKind::Block || loop->body->statements.size() != 3 ||
      loop->metadata["canonical"] != "true" || loop->metadata["lower"] != "0" ||
      loop->metadata["step"] != "1" || loop->metadata["bound_op"] != "<") {
    return false;
  }
  const std::string induction = loop->metadata["induction"];
  if (induction.empty() || loop->condition->kind != MirExprKind::Binary ||
      loop->condition->operands.size() != 2 ||
      !isLoadOf(loop->condition->operands[0].get(), induction) ||
      exprHasSideEffects(*loop->condition->operands[1])) {
    return false;
  }
  const MirStmt& initial = *loop->body->statements[0];
  const MirStmt& overrideIf = *loop->body->statements[1];
  const MirStmt& update = *loop->body->statements[2];
  const MirStmt* overrideStore =
      overrideIf.kind == MirStmtKind::If && !overrideIf.elseStmt
          ? unwrapSingleStatement(overrideIf.thenStmt.get())
          : nullptr;
  std::int64_t period = 0;
  std::string step;
  if (initial.kind != MirStmtKind::Store || !initial.address ||
      !isLoadOf(initial.expr.get(), induction) ||
      !continuousVectorAddress(*initial.address, induction) || !overrideStore ||
      overrideStore->kind != MirStmtKind::Store || !overrideStore->address ||
      !sameVectorAddress(*initial.address, *overrideStore->address) ||
      !overrideStore->expr || !isScalarConst(*overrideStore->expr) ||
      !matchPeriodicIotaCondition(overrideIf.condition.get(), induction, period) ||
      update.kind != MirStmtKind::Store ||
      !isScalarAddressOf(update.address.get(), induction) ||
      !matchStepExpr(update.expr.get(), induction, step) || step != "1") {
    return false;
  }

  MirStmtPtr vector = std::make_unique<MirStmt>();
  vector->kind = MirStmtKind::VectorFill;
  vector->loc = loop->loc;
  vector->address = vectorBaseAddress(*initial.address);
  vector->condition = cloneMirExpr(*overrideStore->expr);
  vector->secondaryExpr = makeIntConst(loop->loc, period);
  vector->expr = cloneMirExpr(*loop->condition->operands[1]);
  vector->metadata["induction"] = induction;
  vector->metadata["mode"] = "periodic-iota";
  vector->metadata["vector_width"] = "8";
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
