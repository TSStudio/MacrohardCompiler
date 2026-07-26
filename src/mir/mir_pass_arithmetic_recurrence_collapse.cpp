#include "mir_pass_arithmetic_recurrence_internal.h"

namespace mc::mir_detail {

namespace {

using recurrence_detail::ArithmeticRecurrenceKind;
using recurrence_detail::ArithmeticRecurrenceProof;
MirExprPtr makeSelect(SourceLocation loc, MirExprPtr condition,
                      MirExprPtr thenExpr, MirExprPtr elseExpr) {
  auto result = std::make_unique<MirExpr>();
  result->kind = MirExprKind::Select;
  result->loc = loc;
  result->type = Type::intType();
  result->operands.push_back(std::move(condition));
  result->operands.push_back(std::move(thenExpr));
  result->operands.push_back(std::move(elseExpr));
  return result;
}

MirStmtPtr buildPowerOfTwoDivisionClosedForm(
    const MirStmt& loop, const ArithmeticRecurrenceProof& proof) {
  const std::string* state = proof.state("value");
  const std::string* induction = proof.state("induction");
  const MirExpr* bound = proof.expression("iteration_bound");
  auto shift = proof.facts.find("shift");
  if (!state || !induction || !bound || shift == proof.facts.end()) {
    return nullptr;
  }

  auto recurrence = std::make_unique<MirExpr>();
  recurrence->kind = MirExprKind::ArithmeticRecurrence;
  recurrence->loc = loop.loc;
  recurrence->type = Type::intType();
  recurrence->op = "signed-divide-power-of-two";
  recurrence->value = shift->second;
  recurrence->metadata["proof_kind"] = proof.proofKind;
  recurrence->operands.push_back(
      makeScalarLoad(loop.loc, *state, Type::intType()));
  recurrence->operands.push_back(cloneMirExpr(*bound));

  MirStmtPtr replacement = std::make_unique<MirStmt>();
  replacement->kind = MirStmtKind::Block;
  replacement->loc = loop.loc;
  replacement->metadata = loop.metadata;
  replacement->metadata["arithmetic_recurrence_collapsed"] = "true";
  replacement->metadata["recurrence_closed_form"] =
      "signed-divide-power-of-two";

  MirStmtPtr stateUpdate = makeScalarStore(
      loop.loc, *state, Type::intType(), std::move(recurrence));
  stateUpdate->metadata["recurrence_role"] = "state";
  replacement->statements.push_back(std::move(stateUpdate));

  MirExprPtr positive = makeBinaryExpr(
      loop.loc, ">", cloneMirExpr(*bound), makeIntConst(loop.loc, 0));
  MirExprPtr finalInduction = makeSelect(
      loop.loc, std::move(positive), cloneMirExpr(*bound),
      makeIntConst(loop.loc, 0));
  MirStmtPtr inductionUpdate = makeScalarStore(
      loop.loc, *induction, Type::intType(), std::move(finalInduction));
  inductionUpdate->metadata["recurrence_role"] = "induction-exit";
  replacement->statements.push_back(std::move(inductionUpdate));
  return replacement;
}

bool collapseInStmt(MirFunction& function, MirStmt& stmt);

bool collapseInBlock(MirFunction& function, MirStmt& block) {
  bool changed = false;
  std::vector<const MirStmt*> prefix;
  for (MirStmtPtr& child : block.statements) {
    if (!child) continue;
    if (child->kind == MirStmtKind::While) {
      ArithmeticRecurrenceProof proof;
      if (recurrence_detail::provePowerOfTwoDivision(
              *child, prefix, proof) &&
          proof.kind == ArithmeticRecurrenceKind::PowerOfTwoDivision) {
        MirStmtPtr replacement =
            buildPowerOfTwoDivisionClosedForm(*child, proof);
        if (replacement) {
          recurrence_detail::recordArithmeticRecurrenceProof(function, proof);
          replacement->metadata.insert(child->metadata.begin(),
                                       child->metadata.end());
          child = std::move(replacement);
          changed = true;
        }
      }
    }
    changed |= collapseInStmt(function, *child);
    prefix.push_back(child.get());
  }
  return changed;
}

bool collapseInStmt(MirFunction& function, MirStmt& stmt) {
  bool changed = false;
  if (stmt.kind == MirStmtKind::Block) {
    changed |= collapseInBlock(function, stmt);
  }
  if (stmt.thenStmt) changed |= collapseInStmt(function, *stmt.thenStmt);
  if (stmt.elseStmt) changed |= collapseInStmt(function, *stmt.elseStmt);
  if (stmt.body) changed |= collapseInStmt(function, *stmt.body);
  return changed;
}

class ArithmeticRecurrenceCollapsePass final : public MirPass {
 public:
  std::string name() const override {
    return "arithmetic-recurrence-collapse";
  }

  bool run(MirModule& module) override {
    bool changed = false;
    for (MirFunction& function : module.functions) {
      if (function.body) {
        changed |= collapseInStmt(function, *function.body);
      }
    }
    return changed;
  }
};

}  // namespace

MC_DEFINE_MIR_PASS_FACTORY(ArithmeticRecurrenceCollapsePass)

}  // namespace mc::mir_detail
