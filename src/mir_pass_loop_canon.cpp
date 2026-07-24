#include "mir_pass_support.h"

namespace mc::mir_detail {

MirStmt* lastStmtInBody(MirStmt* body) {
  if (body == nullptr) {
    return nullptr;
  }
  if (body->kind == MirStmtKind::Block && !body->statements.empty()) {
    return body->statements.back().get();
  }
  return body;
}

bool markLoopCanonInBlock(MirStmt& block);

bool clearLoopAnalysisMetadata(MirStmt& stmt) {
  bool changed = false;
  if (stmt.kind == MirStmtKind::While) {
    static const char* keys[] = {"canonical",          "induction",       "lower",
                                 "bound_op",           "upper",           "step",
                                 "parallel_candidate", "parallel_reason"};
    for (const char* key : keys) changed |= stmt.metadata.erase(key) != 0;
  }
  if (stmt.thenStmt) changed |= clearLoopAnalysisMetadata(*stmt.thenStmt);
  if (stmt.elseStmt) changed |= clearLoopAnalysisMetadata(*stmt.elseStmt);
  if (stmt.body) changed |= clearLoopAnalysisMetadata(*stmt.body);
  for (MirStmtPtr& child : stmt.statements) {
    changed |= clearLoopAnalysisMetadata(*child);
  }
  return changed;
}

bool tryMarkLoopCanon(MirStmt& stmt, MirStmt* previous) {
  std::string iv;
  const MirExpr* lower = nullptr;
  if (previous != nullptr && previous->kind == MirStmtKind::Store && previous->address &&
      previous->address->indices.empty()) {
    iv = previous->address->name;
    lower = previous->expr.get();
  } else if (previous != nullptr && previous->kind == MirStmtKind::Local &&
             previous->local.type.isScalar() && previous->local.init &&
             previous->local.init->kind == MirInitKind::Expr && previous->local.init->expr) {
    iv = previous->local.name;
    lower = previous->local.init->expr.get();
  }
  if (stmt.kind == MirStmtKind::While && !iv.empty() && lower != nullptr) {
    std::string op;
    std::string bound;
    std::string step;
    MirStmt* tail = lastStmtInBody(stmt.body.get());
    if (matchLoopCondition(stmt.condition.get(), iv, op, bound) && tail != nullptr &&
        tail->kind == MirStmtKind::Store && isScalarAddressOf(tail->address.get(), iv) &&
        matchStepExpr(tail->expr.get(), iv, step)) {
      stmt.metadata["canonical"] = "true";
      stmt.metadata["induction"] = iv;
      stmt.metadata["lower"] = exprSummary(*lower);
      stmt.metadata["bound_op"] = op;
      stmt.metadata["upper"] = bound;
      stmt.metadata["step"] = step;
      return true;
    }
  }
  return false;
}

bool markLoopCanonStmt(MirStmt& stmt) {
  bool changed = false;
  if (stmt.kind == MirStmtKind::Block) {
    changed |= markLoopCanonInBlock(stmt);
  }
  if (stmt.thenStmt) {
    changed |= markLoopCanonStmt(*stmt.thenStmt);
  }
  if (stmt.elseStmt) {
    changed |= markLoopCanonStmt(*stmt.elseStmt);
  }
  if (stmt.body) {
    changed |= markLoopCanonStmt(*stmt.body);
  }
  return changed;
}

bool markLoopCanonInBlock(MirStmt& block) {
  bool changed = false;
  for (std::size_t i = 0; i < block.statements.size(); ++i) {
    MirStmt& stmt = *block.statements[i];
    if (stmt.kind == MirStmtKind::While) {
      for (std::size_t j = i; j > 0; --j) {
        MirStmt* candidate = block.statements[j - 1].get();
        if (tryMarkLoopCanon(stmt, candidate)) {
          changed = true;
          break;
        }
        if (candidate->kind != MirStmtKind::Local && candidate->kind != MirStmtKind::Store &&
            candidate->kind != MirStmtKind::Eval && candidate->kind != MirStmtKind::Nop) {
          break;
        }
      }
    }
    changed |= markLoopCanonStmt(stmt);
  }
  return changed;
}

class LoopCanonPass final : public MirPass {
 public:
  std::string name() const override { return "loop-canon"; }

  bool run(MirModule& module) override {
    bool changed = false;
    for (MirFunction& fn : module.functions) {
      if (fn.body) {
        changed |= clearLoopAnalysisMetadata(*fn.body);
        changed |= markLoopCanonInBlock(*fn.body);
      }
    }
    return changed;
  }
};

bool matchMonotonicUpperGuard(const MirStmt& guard, const std::string& induction,
                              MirExprPtr& inclusiveUpper) {
  if (guard.kind != MirStmtKind::If || guard.elseStmt || !guard.condition ||
      guard.condition->kind != MirExprKind::Binary ||
      guard.condition->operands.size() != 2 || !guard.thenStmt) {
    return false;
  }
  const MirExpr& lhs = *guard.condition->operands[0];
  const MirExpr& rhs = *guard.condition->operands[1];
  const std::string* lhsName = scalarLoadName(&lhs);
  const std::string* rhsName = scalarLoadName(&rhs);
  const MirExpr* upper = nullptr;
  if (guard.condition->op == "<" && rhsName && *rhsName == induction) {
    upper = &lhs;
  } else if (guard.condition->op == ">" && lhsName && *lhsName == induction) {
    upper = &rhs;
  } else {
    return false;
  }

  const MirStmt* thenStmt = guard.thenStmt.get();
  if (thenStmt->kind != MirStmtKind::Block || thenStmt->statements.size() != 2 ||
      !matchScalarStore(thenStmt->statements[0].get(), induction, "+", induction, 1) ||
      thenStmt->statements[1]->kind != MirStmtKind::Continue || exprHasSideEffects(*upper)) {
    return false;
  }
  inclusiveUpper = cloneMirExpr(*upper);
  return true;
}

bool clampMonotonicGuardsInBlock(MirStmt& block, std::size_t& nextTemporary);

bool clampMonotonicGuardsInStmt(MirStmt& stmt, std::size_t& nextTemporary) {
  bool changed = false;
  if (stmt.kind == MirStmtKind::Block) {
    changed |= clampMonotonicGuardsInBlock(stmt, nextTemporary);
  }
  if (stmt.thenStmt) changed |= clampMonotonicGuardsInStmt(*stmt.thenStmt, nextTemporary);
  if (stmt.elseStmt) changed |= clampMonotonicGuardsInStmt(*stmt.elseStmt, nextTemporary);
  if (stmt.body) changed |= clampMonotonicGuardsInStmt(*stmt.body, nextTemporary);
  return changed;
}

bool clampMonotonicGuardsInBlock(MirStmt& block, std::size_t& nextTemporary) {
  bool changed = false;
  for (std::size_t i = 0; i < block.statements.size(); ++i) {
    MirStmt& loop = *block.statements[i];
    if (loop.kind == MirStmtKind::While && loop.metadata["canonical"] == "true" &&
        loop.metadata["lower"] == "0" && loop.metadata["step"] == "1" &&
        loop.metadata["bound_op"] == "<" && loop.condition &&
        loop.condition->kind == MirExprKind::Binary && loop.condition->operands.size() == 2 &&
        loop.body && loop.body->kind == MirStmtKind::Block &&
        loop.body->statements.size() >= 2) {
      const std::string induction = loop.metadata["induction"];
      MirExprPtr inclusiveUpper;
      MirStmt& guard = *loop.body->statements.front();
      MirStmt& update = *loop.body->statements.back();
      if (!induction.empty() &&
          matchMonotonicUpperGuard(guard, induction, inclusiveUpper) &&
          matchScalarStore(&update, induction, "+", induction, 1) &&
          !exprHasSideEffects(*loop.condition->operands[1])) {
        std::set<std::string> upperReads;
        std::set<std::string> boundReads;
        std::set<std::string> bodyReads;
        std::set<std::string> bodyWrites;
        collectExprReads(*inclusiveUpper, upperReads);
        collectExprReads(*loop.condition->operands[1], boundReads);
        collectStmtReadsWrites(*loop.body, bodyReads, bodyWrites);
        bool invariant = true;
        for (const std::string& read : upperReads) invariant &= bodyWrites.count(read) == 0;
        for (const std::string& read : boundReads) invariant &= bodyWrites.count(read) == 0;
        if (invariant) {
          SourceLocation loc = guard.loc;
          MirExprPtr originalBound = cloneMirExpr(*loop.condition->operands[1]);
          MirExprPtr boundCondition =
              makeBinaryExpr(loc, "<", cloneMirExpr(*inclusiveUpper),
                             cloneMirExpr(*originalBound));
          MirExprPtr incremented = makeBinaryExpr(
              loc, "+", cloneMirExpr(*inclusiveUpper), makeIntConst(loc, 1));
          auto selectedBound = std::make_unique<MirExpr>();
          selectedBound->kind = MirExprKind::Select;
          selectedBound->loc = loc;
          selectedBound->type = Type::intType();
          selectedBound->operands.push_back(std::move(boundCondition));
          selectedBound->operands.push_back(std::move(incremented));
          selectedBound->operands.push_back(std::move(originalBound));

          std::string boundName = "__loop_clamped_bound_" +
                                  std::to_string(nextTemporary++);
          MirStmtPtr local = makeInitializedScalarLocal(
              loc, boundName, Type::intType(), std::move(selectedBound));
          local->metadata["loop_guard_clamp"] = induction;
          block.statements.insert(block.statements.begin() + static_cast<std::ptrdiff_t>(i),
                                  std::move(local));
          ++i;
          loop.condition->operands[1] =
              makeScalarLoad(loc, boundName, Type::intType());
          loop.metadata["upper"] = boundName;
          loop.metadata["guard_clamped"] = "true";
          loop.body->statements.erase(loop.body->statements.begin());
          changed = true;
        }
      }
    }
    changed |= clampMonotonicGuardsInStmt(*block.statements[i], nextTemporary);
  }
  return changed;
}

class LoopGuardClampPass final : public MirPass {
 public:
  std::string name() const override { return "loop-guard-clamp"; }

  bool run(MirModule& module) override {
    bool changed = false;
    for (MirFunction& function : module.functions) {
      std::size_t nextTemporary = 0;
      if (function.body) {
        changed |= clampMonotonicGuardsInStmt(*function.body, nextTemporary);
      }
    }
    return changed;
  }
};

int positivePowerOfTwoShift(const MirExpr* expr) {
  if (!expr || !isScalarConst(*expr)) return -1;
  std::int64_t value = intValue(*expr);
  if (value <= 1 || (value & (value - 1)) != 0) return -1;
  int shift = 0;
  while (value > 1) {
    value >>= 1;
    ++shift;
  }
  return shift;
}

bool collapseRepeatedDivRemFunction(MirFunction& function) {
  if (!function.body || function.body->kind != MirStmtKind::Block) return false;
  auto& statements = function.body->statements;
  std::size_t loopIndex = statements.size();
  for (std::size_t i = 0; i < statements.size(); ++i) {
    if (statements[i]->kind == MirStmtKind::While) {
      loopIndex = i;
      break;
    }
    if (statements[i]->kind != MirStmtKind::Local ||
        (statements[i]->local.init && initHasSideEffects(*statements[i]->local.init))) {
      return false;
    }
  }
  if (loopIndex == statements.size() || loopIndex + 2 != statements.size()) return false;
  MirStmt& loop = *statements[loopIndex];
  MirStmt& returned = *statements[loopIndex + 1];
  if (loop.metadata["canonical"] != "true" || loop.metadata["lower"] != "0" ||
      loop.metadata["step"] != "1" || loop.metadata["bound_op"] != "<" ||
      !loop.condition || loop.condition->kind != MirExprKind::Binary ||
      loop.condition->operands.size() != 2 || !loop.body ||
      loop.body->kind != MirStmtKind::Block || loop.body->statements.size() != 2 ||
      returned.kind != MirStmtKind::Return || !returned.expr) {
    return false;
  }
  const std::string induction = loop.metadata["induction"];
  MirStmt& division = *loop.body->statements[0];
  MirStmt& update = *loop.body->statements[1];
  std::string step;
  if (division.kind != MirStmtKind::Store || !division.address ||
      !division.address->indices.empty() || !division.expr ||
      division.expr->kind != MirExprKind::Binary || division.expr->op != "/" ||
      division.expr->operands.size() != 2 ||
      !isLoadOf(division.expr->operands[0].get(), division.address->name) ||
      update.kind != MirStmtKind::Store ||
      !isScalarAddressOf(update.address.get(), induction) ||
      !matchStepExpr(update.expr.get(), induction, step) || step != "1" ||
      returned.expr->kind != MirExprKind::Binary || returned.expr->op != "%" ||
      returned.expr->operands.size() != 2 ||
      !isLoadOf(returned.expr->operands[0].get(), division.address->name)) {
    return false;
  }
  int shift = positivePowerOfTwoShift(division.expr->operands[1].get());
  if (shift < 1 || positivePowerOfTwoShift(returned.expr->operands[1].get()) != shift) {
    return false;
  }
  bool valueIsParameter = false;
  std::set<std::string> parameterNames;
  for (const ParameterInfo& parameter : function.params) {
    parameterNames.insert(parameter.name);
    valueIsParameter |= parameter.name == division.address->name;
  }
  if (!valueIsParameter) return false;
  std::set<std::string> countReads;
  collectExprReads(*loop.condition->operands[1], countReads);
  for (const std::string& read : countReads) {
    if (parameterNames.find(read) == parameterNames.end()) return false;
  }

  auto intrinsic = std::make_unique<MirExpr>();
  intrinsic->kind = MirExprKind::RepeatedDivRemPow2;
  intrinsic->loc = returned.loc;
  intrinsic->type = returned.expr->type;
  intrinsic->op = std::to_string(shift);
  intrinsic->metadata["collapsed_loop"] = "true";
  intrinsic->operands.push_back(cloneMirExpr(*division.expr->operands[0]));
  intrinsic->operands.push_back(cloneMirExpr(*loop.condition->operands[1]));
  auto replacement = std::make_unique<MirStmt>();
  replacement->kind = MirStmtKind::Return;
  replacement->loc = returned.loc;
  replacement->expr = std::move(intrinsic);
  statements.clear();
  statements.push_back(std::move(replacement));
  function.metadata["repeat_div_rem_pow2"] = "collapsed";
  return true;
}

class RepeatDivRemPow2Pass final : public MirPass {
 public:
  std::string name() const override { return "repeat-div-rem-pow2"; }
  bool run(MirModule& module) override {
    bool changed = false;
    for (MirFunction& function : module.functions) {
      changed |= collapseRepeatedDivRemFunction(function);
    }
    return changed;
  }
};


MC_DEFINE_MIR_PASS_FACTORY(LoopCanonPass)
MC_DEFINE_MIR_PASS_FACTORY(LoopGuardClampPass)
MC_DEFINE_MIR_PASS_FACTORY(RepeatDivRemPow2Pass)

}  // namespace mc::mir_detail
