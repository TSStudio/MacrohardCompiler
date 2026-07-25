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

enum class GuardClampDirection {
  Lower,
  Upper,
};

struct MonotonicGuardClamp {
  GuardClampDirection direction = GuardClampDirection::Lower;
  MirExprPtr exclusiveBoundary;
};

MirExprPtr makeSelectExpr(SourceLocation loc, MirExprPtr condition,
                          MirExprPtr ifTrue, MirExprPtr ifFalse) {
  auto selected = std::make_unique<MirExpr>();
  selected->kind = MirExprKind::Select;
  selected->loc = loc;
  selected->type = Type::intType();
  selected->operands.push_back(std::move(condition));
  selected->operands.push_back(std::move(ifTrue));
  selected->operands.push_back(std::move(ifFalse));
  return selected;
}

MirExprPtr makeExclusiveBoundary(SourceLocation loc, const MirExpr& boundary,
                                 bool increment) {
  MirExprPtr result = cloneMirExpr(boundary);
  if (increment) {
    MirExprPtr atMaximum =
        makeBinaryExpr(loc, "==", cloneMirExpr(boundary),
                       makeIntConst(loc, 2147483647));
    MirExprPtr incremented =
        makeBinaryExpr(loc, "+", std::move(result), makeIntConst(loc, 1));
    result = makeSelectExpr(loc, std::move(atMaximum),
                            makeIntConst(loc, 2147483647),
                            std::move(incremented));
  }
  return result;
}

bool matchMonotonicGuard(const MirStmt& guard, const std::string& induction,
                         MonotonicGuardClamp& clamp) {
  if (guard.kind != MirStmtKind::If || guard.elseStmt || !guard.condition ||
      guard.condition->kind != MirExprKind::Binary ||
      guard.condition->operands.size() != 2 || !guard.thenStmt) {
    return false;
  }
  const MirExpr& lhs = *guard.condition->operands[0];
  const MirExpr& rhs = *guard.condition->operands[1];
  const std::string* lhsName = scalarLoadName(&lhs);
  const std::string* rhsName = scalarLoadName(&rhs);
  const MirExpr* boundary = nullptr;
  bool increment = false;
  if (lhsName && *lhsName == induction) {
    boundary = &rhs;
    if (guard.condition->op == "<") {
      clamp.direction = GuardClampDirection::Lower;
    } else if (guard.condition->op == "<=") {
      clamp.direction = GuardClampDirection::Lower;
      increment = true;
    } else if (guard.condition->op == ">") {
      clamp.direction = GuardClampDirection::Upper;
      increment = true;
    } else if (guard.condition->op == ">=") {
      clamp.direction = GuardClampDirection::Upper;
    } else {
      return false;
    }
  } else if (rhsName && *rhsName == induction) {
    boundary = &lhs;
    if (guard.condition->op == "<") {
      clamp.direction = GuardClampDirection::Upper;
      increment = true;
    } else if (guard.condition->op == "<=") {
      clamp.direction = GuardClampDirection::Upper;
    } else if (guard.condition->op == ">") {
      clamp.direction = GuardClampDirection::Lower;
    } else if (guard.condition->op == ">=") {
      clamp.direction = GuardClampDirection::Lower;
      increment = true;
    } else {
      return false;
    }
  } else {
    return false;
  }

  const MirStmt* thenStmt = guard.thenStmt.get();
  if (thenStmt->kind != MirStmtKind::Block || thenStmt->statements.size() != 2 ||
      !matchScalarStore(thenStmt->statements[0].get(), induction, "+", induction, 1) ||
      thenStmt->statements[1]->kind != MirStmtKind::Continue ||
      !boundary->type.isScalar() ||
      boundary->type.scalar != ScalarKind::Int ||
      exprHasSideEffects(*boundary)) {
    return false;
  }
  clamp.exclusiveBoundary =
      makeExclusiveBoundary(guard.loc, *boundary, increment);
  return true;
}

MirExprPtr* strictIncreasingLoopBound(MirStmt& loop,
                                      const std::string& induction) {
  if (!loop.condition || loop.condition->kind != MirExprKind::Binary ||
      loop.condition->operands.size() != 2) {
    return nullptr;
  }
  if (loop.condition->op == "<" &&
      isLoadOf(loop.condition->operands[0].get(), induction)) {
    return &loop.condition->operands[1];
  }
  if (loop.condition->op == ">" &&
      isLoadOf(loop.condition->operands[1].get(), induction)) {
    return &loop.condition->operands[0];
  }
  return nullptr;
}

bool loopBodyHasOtherEscapingControl(const MirStmt& body) {
  if (body.kind != MirStmtKind::Block || body.statements.size() < 2) {
    return true;
  }
  for (std::size_t i = 1; i + 1 < body.statements.size(); ++i) {
    if (stmtHasEscapingLoopControl(*body.statements[i])) return true;
  }
  return false;
}

void collectReadsOutsideStmt(const MirStmt& stmt, const MirStmt* excluded,
                             std::set<std::string>& reads) {
  if (&stmt == excluded) return;
  if (stmt.kind == MirStmtKind::Block) {
    for (const MirStmtPtr& child : stmt.statements) {
      collectReadsOutsideStmt(*child, excluded, reads);
    }
    return;
  }
  if (stmt.kind == MirStmtKind::If) {
    if (stmt.condition) collectExprReads(*stmt.condition, reads);
    if (stmt.thenStmt) {
      collectReadsOutsideStmt(*stmt.thenStmt, excluded, reads);
    }
    if (stmt.elseStmt) {
      collectReadsOutsideStmt(*stmt.elseStmt, excluded, reads);
    }
    return;
  }
  if (stmt.kind == MirStmtKind::While) {
    if (stmt.condition) collectExprReads(*stmt.condition, reads);
    if (stmt.body) collectReadsOutsideStmt(*stmt.body, excluded, reads);
    return;
  }
  std::set<std::string> writes;
  collectStmtReadsWrites(stmt, reads, writes);
}

bool scalarReadOutsideLoop(const MirStmt& functionBody, const MirStmt& loop,
                           const std::string& name) {
  std::set<std::string> reads;
  collectReadsOutsideStmt(functionBody, &loop, reads);
  return reads.count(name) != 0;
}

std::string freshLoopGuardName(std::set<std::string>& usedNames,
                               std::size_t& nextTemporary,
                               const std::string& role) {
  std::string name;
  do {
    name = "__loop_guard_" + role + "_" +
           std::to_string(nextTemporary++);
  } while (usedNames.count(name) != 0);
  usedNames.insert(name);
  return name;
}

bool clampMonotonicGuardsInBlock(MirStmt& block,
                                 const MirStmt& functionBody,
                                 std::set<std::string>& usedNames,
                                 std::size_t& nextTemporary);

bool clampMonotonicGuardsInStmt(MirStmt& stmt,
                                const MirStmt& functionBody,
                                std::set<std::string>& usedNames,
                                std::size_t& nextTemporary) {
  bool changed = false;
  if (stmt.kind == MirStmtKind::Block) {
    changed |= clampMonotonicGuardsInBlock(
        stmt, functionBody, usedNames, nextTemporary);
  }
  if (stmt.thenStmt) {
    changed |= clampMonotonicGuardsInStmt(
        *stmt.thenStmt, functionBody, usedNames, nextTemporary);
  }
  if (stmt.elseStmt) {
    changed |= clampMonotonicGuardsInStmt(
        *stmt.elseStmt, functionBody, usedNames, nextTemporary);
  }
  if (stmt.body) {
    changed |= clampMonotonicGuardsInStmt(
        *stmt.body, functionBody, usedNames, nextTemporary);
  }
  return changed;
}

bool clampMonotonicGuardsInBlock(MirStmt& block,
                                 const MirStmt& functionBody,
                                 std::set<std::string>& usedNames,
                                 std::size_t& nextTemporary) {
  bool changed = false;
  for (std::size_t i = 0; i < block.statements.size(); ++i) {
    MirStmt& loop = *block.statements[i];
    if (loop.kind == MirStmtKind::While && loop.metadata["canonical"] == "true" &&
        loop.metadata["step"] == "1" &&
        loop.metadata["bound_op"] == "<" && loop.condition &&
        loop.body && loop.body->kind == MirStmtKind::Block &&
        loop.body->statements.size() >= 2) {
      const std::string induction = loop.metadata["induction"];
      MonotonicGuardClamp clamp;
      MirStmt& guard = *loop.body->statements.front();
      MirStmt& update = *loop.body->statements.back();
      MirExprPtr* originalBound =
          strictIncreasingLoopBound(loop, induction);
      if (!induction.empty() &&
          originalBound &&
          matchMonotonicGuard(guard, induction, clamp) &&
          matchScalarStore(&update, induction, "+", induction, 1) &&
          !exprHasSideEffects(**originalBound) &&
          !stmtHasCall(*loop.body) &&
          !loopBodyHasOtherEscapingControl(*loop.body)) {
        std::set<std::string> boundaryReads;
        std::set<std::string> boundReads;
        std::set<std::string> bodyReads;
        std::set<std::string> bodyWrites;
        collectExprReads(*clamp.exclusiveBoundary, boundaryReads);
        collectExprReads(**originalBound, boundReads);
        collectStmtReadsWrites(*loop.body, bodyReads, bodyWrites);
        bool invariant = true;
        for (const std::string& read : boundaryReads) {
          invariant &= bodyWrites.count(read) == 0;
        }
        for (const std::string& read : boundReads) {
          invariant &= bodyWrites.count(read) == 0;
        }
        if (invariant) {
          SourceLocation loc = guard.loc;
          MirExprPtr inductionValue =
              makeScalarLoad(loc, induction, Type::intType());
          MirExprPtr boundValue = cloneMirExpr(**originalBound);

          std::size_t insertedBefore = 0;
          if (clamp.direction == GuardClampDirection::Lower) {
            MirExprPtr raisedCondition =
                makeBinaryExpr(loc, "<", cloneMirExpr(*inductionValue),
                               cloneMirExpr(*clamp.exclusiveBoundary));
            MirExprPtr raised = makeSelectExpr(
                loc, std::move(raisedCondition),
                cloneMirExpr(*clamp.exclusiveBoundary),
                cloneMirExpr(*inductionValue));
            MirExprPtr cappedCondition =
                makeBinaryExpr(loc, "<", cloneMirExpr(*raised),
                               cloneMirExpr(*boundValue));
            MirExprPtr capped = makeSelectExpr(
                loc, std::move(cappedCondition), cloneMirExpr(*raised),
                cloneMirExpr(*boundValue));
            MirExprPtr enteredCondition =
                makeBinaryExpr(loc, "<", cloneMirExpr(*inductionValue),
                               cloneMirExpr(*boundValue));
            MirExprPtr effectiveLower = makeSelectExpr(
                loc, std::move(enteredCondition), std::move(capped),
                std::move(inductionValue));

            std::string lowerName = freshLoopGuardName(
                usedNames, nextTemporary, "lower");
            MirStmtPtr lower = makeInitializedScalarLocal(
                loc, lowerName, Type::intType(), std::move(effectiveLower));
            lower->metadata["loop_guard_clamp"] = induction;
            lower->metadata["guard_clamp_direction"] = "lower";
            MirStmtPtr initialize = makeScalarStore(
                loc, induction, Type::intType(),
                makeScalarLoad(loc, lowerName, Type::intType()));
            initialize->metadata["loop_guard_clamp"] = induction;

            auto position = block.statements.begin() +
                            static_cast<std::ptrdiff_t>(i);
            block.statements.insert(position, std::move(lower));
            block.statements.insert(
                block.statements.begin() +
                    static_cast<std::ptrdiff_t>(i + 1),
                std::move(initialize));
            insertedBefore = 2;
            loop.metadata["lower"] = lowerName;
            loop.metadata["guard_clamp_direction"] = "lower";
          } else {
            const bool restoreExit =
                scalarReadOutsideLoop(functionBody, loop, induction);
            MirExprPtr boundCondition =
                makeBinaryExpr(loc, "<",
                               cloneMirExpr(*clamp.exclusiveBoundary),
                               cloneMirExpr(*boundValue));
            MirExprPtr selectedBound = makeSelectExpr(
                loc, std::move(boundCondition),
                cloneMirExpr(*clamp.exclusiveBoundary),
                cloneMirExpr(*boundValue));

            std::string boundName = freshLoopGuardName(
                usedNames, nextTemporary, "upper");
            MirStmtPtr bound = makeInitializedScalarLocal(
                loc, boundName, Type::intType(), std::move(selectedBound));
            bound->metadata["loop_guard_clamp"] = induction;
            bound->metadata["guard_clamp_direction"] = "upper";

            block.statements.insert(
                block.statements.begin() +
                    static_cast<std::ptrdiff_t>(i),
                std::move(bound));
            insertedBefore = 1;
            if (restoreExit) {
              MirExprPtr exitCondition =
                  makeBinaryExpr(loc, "<", cloneMirExpr(*inductionValue),
                                 cloneMirExpr(*boundValue));
              MirExprPtr originalExit = makeSelectExpr(
                  loc, std::move(exitCondition), cloneMirExpr(*boundValue),
                  cloneMirExpr(*inductionValue));
              std::string exitName = freshLoopGuardName(
                  usedNames, nextTemporary, "exit");
              MirStmtPtr exit = makeInitializedScalarLocal(
                  loc, exitName, Type::intType(), std::move(originalExit));
              exit->metadata["loop_guard_clamp"] = induction;
              MirStmtPtr restore = makeScalarStore(
                  loc, induction, Type::intType(),
                  makeScalarLoad(loc, exitName, Type::intType()));
              restore->metadata["loop_guard_clamp_restore"] = induction;
              block.statements.insert(
                  block.statements.begin() +
                      static_cast<std::ptrdiff_t>(i + 1),
                  std::move(exit));
              insertedBefore = 2;
              block.statements.insert(
                  block.statements.begin() +
                      static_cast<std::ptrdiff_t>(i + insertedBefore + 1),
                  std::move(restore));
              loop.metadata["guard_clamp_exit"] = "restored";
            } else {
              loop.metadata["guard_clamp_exit"] = "dead";
            }
            *originalBound =
                makeScalarLoad(loc, boundName, Type::intType());
            loop.metadata["upper"] = boundName;
            loop.metadata["guard_clamp_direction"] = "upper";
          }

          loop.metadata["guard_clamped"] = "true";
          loop.body->statements.erase(loop.body->statements.begin());
          i += insertedBefore;
          changed = true;
        }
      }
    }
    changed |= clampMonotonicGuardsInStmt(
        *block.statements[i], functionBody, usedNames, nextTemporary);
  }
  return changed;
}

class LoopGuardClampPass final : public MirPass {
 public:
  std::string name() const override { return "loop-guard-clamp"; }

  bool run(MirModule& module) override {
    bool changed = false;
    for (MirFunction& function : module.functions) {
      std::set<std::string> usedNames;
      std::size_t nextTemporary = 0;
      if (function.body) {
        collectDeclaredNames(*function.body, usedNames);
        for (const ParameterInfo& parameter : function.params) {
          usedNames.insert(parameter.name);
        }
        changed |= clampMonotonicGuardsInStmt(
            *function.body, *function.body, usedNames, nextTemporary);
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
