#include "mir_pass_arithmetic_recurrence_internal.h"

namespace mc::mir_detail {

namespace {

using recurrence_detail::ArithmeticRecurrenceKind;
using recurrence_detail::ArithmeticRecurrenceProof;

enum class TransitionKind {
  Identity,
  ExactShift,
  AffineAdd,
};

struct ParallelAssignment {
  MirStmt* local = nullptr;
  MirStmt* store = nullptr;
  std::size_t localIndex = 0;
  std::string target;
  TransitionKind kind = TransitionKind::Identity;
  int shift = 0;
  int deltaSign = 0;
  const MirExpr* delta = nullptr;
};

bool scalarLoadMatches(const MirExpr* expr, const std::string& name) {
  const std::string* loaded = scalarLoadName(expr);
  return loaded && *loaded == name;
}

int powerOfTwoShift(std::int64_t value) {
  if (value <= 1 || value > (std::int64_t{1} << 30) ||
      (value & (value - 1)) != 0) {
    return -1;
  }
  int shift = 0;
  while (value > 1) {
    value >>= 1;
    ++shift;
  }
  return shift;
}

bool matchExactShiftTransition(const MirExpr* expr,
                               const std::string& target, int& shift) {
  if (!expr || expr->kind != MirExprKind::Binary ||
      expr->operands.size() != 2 ||
      !scalarLoadMatches(expr->operands[0].get(), target) ||
      !isScalarConst(*expr->operands[1])) {
    return false;
  }
  const std::int64_t amount = intValue(*expr->operands[1]);
  if (expr->op == "/") {
    shift = powerOfTwoShift(amount);
    return shift > 0;
  }
  if (expr->op == ">>" && amount > 0 && amount <= 30) {
    shift = static_cast<int>(amount);
    return true;
  }
  return false;
}

bool matchAffineTransition(const MirExpr* expr, const std::string& target,
                           const MirExpr*& delta, int& sign) {
  if (!expr || expr->kind != MirExprKind::Binary ||
      expr->operands.size() != 2) {
    return false;
  }
  if (expr->op == "+") {
    if (scalarLoadMatches(expr->operands[0].get(), target)) {
      delta = expr->operands[1].get();
    } else if (scalarLoadMatches(expr->operands[1].get(), target)) {
      delta = expr->operands[0].get();
    } else {
      return false;
    }
    sign = 1;
  } else if (expr->op == "-" &&
             scalarLoadMatches(expr->operands[0].get(), target)) {
    delta = expr->operands[1].get();
    sign = -1;
  } else {
    return false;
  }
  return delta && delta->type.isScalar() &&
         delta->type.scalar == ScalarKind::Int &&
         !exprHasSideEffects(*delta);
}

bool collectParallelBackedge(
    MirStmt& block, std::vector<ParallelAssignment>& assignments) {
  std::unordered_map<std::string, std::pair<MirStmt*, std::size_t>> locals;
  std::set<std::string> consumedLocals;
  std::set<std::string> storedTargets;
  bool reachedStores = false;
  bool reachedContinue = false;

  for (std::size_t index = 0; index < block.statements.size(); ++index) {
    MirStmt& statement = *block.statements[index];
    if (statement.kind == MirStmtKind::Nop) continue;
    if (reachedContinue) return false;

    if (statement.kind == MirStmtKind::Local) {
      if (reachedStores || !statement.local.type.isScalar() ||
          statement.local.type.scalar != ScalarKind::Int ||
          !statement.local.init ||
          statement.local.init->kind != MirInitKind::Expr ||
          !statement.local.init->expr ||
          !locals.emplace(statement.local.name,
                          std::make_pair(&statement, index))
               .second) {
        return false;
      }
      continue;
    }

    if (statement.kind == MirStmtKind::Store) {
      reachedStores = true;
      if (!statement.address || !statement.address->indices.empty() ||
          !statement.address->type.isScalar() ||
          statement.address->type.scalar != ScalarKind::Int ||
          !statement.expr) {
        return false;
      }
      const std::string* temporary = scalarLoadName(statement.expr.get());
      auto local = temporary ? locals.find(*temporary) : locals.end();
      if (!temporary || local == locals.end() ||
          !consumedLocals.insert(*temporary).second ||
          !storedTargets.insert(statement.address->name).second) {
        return false;
      }
      assignments.push_back(
          {local->second.first, &statement, local->second.second,
           statement.address->name});
      continue;
    }

    if (statement.kind == MirStmtKind::Continue) {
      reachedContinue = true;
      continue;
    }
    return false;
  }
  return reachedContinue && assignments.size() == locals.size();
}

MirStmtPtr* findProvenTailBackedge(MirStmtPtr& branch) {
  MirStmtPtr* current = &branch;
  while (*current) {
    const auto proof = (*current)->metadata.find("tail_recursion");
    if ((*current)->kind == MirStmtKind::Block &&
        proof != (*current)->metadata.end() && proof->second == "backedge") {
      return current;
    }
    if ((*current)->kind != MirStmtKind::Block) return nullptr;

    MirStmtPtr* onlyChild = nullptr;
    for (MirStmtPtr& child : (*current)->statements) {
      if (child->kind == MirStmtKind::Nop) continue;
      if (onlyChild) return nullptr;
      onlyChild = &child;
    }
    if (!onlyChild) return nullptr;
    current = onlyChild;
  }
  return nullptr;
}

bool matchLowBits(const MirExpr* expr, const std::string& value,
                  std::int64_t divisor, std::string& form) {
  if (!expr || expr->kind != MirExprKind::Binary ||
      expr->operands.size() != 2) {
    return false;
  }
  if (expr->op == "%" &&
      scalarLoadMatches(expr->operands[0].get(), value) &&
      isIntegerConstant(expr->operands[1].get(), divisor)) {
    form = "signed-remainder";
    return true;
  }
  if (expr->op == "&") {
    const MirExpr* mask = nullptr;
    if (scalarLoadMatches(expr->operands[0].get(), value)) {
      mask = expr->operands[1].get();
    } else if (scalarLoadMatches(expr->operands[1].get(), value)) {
      mask = expr->operands[0].get();
    }
    if (mask && isIntegerConstant(mask, divisor - 1)) {
      form = "low-bit-mask";
      return true;
    }
  }
  return false;
}

bool classifyDivisibilityGuard(const MirExpr* expr,
                               const std::string& value,
                               std::int64_t divisor,
                               bool& trueMeansDivisible,
                               std::string& form) {
  if (!expr) return false;
  if (expr->kind == MirExprKind::Unary && expr->op == "!" &&
      expr->operands.size() == 1 &&
      matchLowBits(expr->operands[0].get(), value, divisor, form)) {
    trueMeansDivisible = true;
    return true;
  }
  if (matchLowBits(expr, value, divisor, form)) {
    trueMeansDivisible = false;
    return true;
  }
  if (expr->kind != MirExprKind::Binary ||
      (expr->op != "==" && expr->op != "!=") ||
      expr->operands.size() != 2) {
    return false;
  }
  const MirExpr* lowBits = nullptr;
  if (isIntegerConstant(expr->operands[0].get(), 0)) {
    lowBits = expr->operands[1].get();
  } else if (isIntegerConstant(expr->operands[1].get(), 0)) {
    lowBits = expr->operands[0].get();
  }
  if (!matchLowBits(lowBits, value, divisor, form)) return false;
  trueMeansDivisible = expr->op == "==";
  return true;
}

bool classifyTransitions(std::vector<ParallelAssignment>& assignments,
                         ParallelAssignment*& shiftState) {
  for (ParallelAssignment& assignment : assignments) {
    const MirExpr* expr = assignment.local->local.init->expr.get();
    if (scalarLoadMatches(expr, assignment.target)) {
      assignment.kind = TransitionKind::Identity;
      continue;
    }
    int shift = 0;
    if (matchExactShiftTransition(expr, assignment.target, shift)) {
      if (shiftState) return false;
      assignment.kind = TransitionKind::ExactShift;
      assignment.shift = shift;
      shiftState = &assignment;
      continue;
    }
    const MirExpr* delta = nullptr;
    int sign = 0;
    if (!matchAffineTransition(expr, assignment.target, delta, sign)) {
      return false;
    }
    assignment.kind = TransitionKind::AffineAdd;
    assignment.delta = delta;
    assignment.deltaSign = sign;
  }
  if (!shiftState) return false;

  std::set<std::string> evolving;
  for (const ParallelAssignment& assignment : assignments) {
    if (assignment.kind != TransitionKind::Identity) {
      evolving.insert(assignment.target);
    }
  }
  for (const ParallelAssignment& assignment : assignments) {
    if (assignment.kind != TransitionKind::AffineAdd) continue;
    std::set<std::string> reads;
    collectExprReads(*assignment.delta, reads);
    for (const std::string& read : reads) {
      if (evolving.count(read) != 0) return false;
    }
  }
  return true;
}

MirExprPtr makeRunCount(SourceLocation loc, const std::string& value,
                        int shift) {
  auto trailingZeros = std::make_unique<MirExpr>();
  trailingZeros->kind = MirExprKind::CountTrailingZeros;
  trailingZeros->loc = loc;
  trailingZeros->type = Type::intType();
  trailingZeros->metadata["bit_operation"] = "ctz-i32";
  trailingZeros->operands.push_back(
      makeScalarLoad(loc, value, Type::intType()));
  if (shift == 1) return trailingZeros;
  return makeBinaryExpr(loc, "/", std::move(trailingZeros),
                        makeIntConst(loc, shift));
}

MirExprPtr makeScaledDelta(SourceLocation loc, const MirExpr& delta,
                           const std::string& runCount) {
  return makeBinaryExpr(
      loc, "*", cloneMirExpr(delta),
      makeScalarLoad(loc, runCount, Type::intType()));
}

void moveRunCountDefinitionFirst(MirStmt& block,
                                 const ParallelAssignment& shiftState) {
  if (shiftState.localIndex == 0) return;
  MirStmtPtr definition =
      std::move(block.statements[shiftState.localIndex]);
  block.statements.erase(
      block.statements.begin() +
      static_cast<std::ptrdiff_t>(shiftState.localIndex));
  block.statements.insert(block.statements.begin(), std::move(definition));
}

void applyBatching(MirStmtPtr& backedge,
                   std::vector<ParallelAssignment>& assignments,
                   ParallelAssignment& shiftState) {
  MirStmt& block = *backedge;
  const SourceLocation loc = shiftState.local->loc;
  const std::string runCount = shiftState.local->local.name;
  const std::string value = shiftState.target;
  MirStmtPtr zeroFallback = cloneMirStmt(block);
  zeroFallback->metadata["recurrence_batch_fallback"] = "zero-state";

  moveRunCountDefinitionFirst(block, shiftState);
  shiftState.local->local.init->expr =
      makeRunCount(loc, value, shiftState.shift);

  for (ParallelAssignment& assignment : assignments) {
    if (assignment.kind != TransitionKind::AffineAdd) continue;
    MirExprPtr scaled = makeScaledDelta(loc, *assignment.delta, runCount);
    assignment.local->local.init->expr = makeBinaryExpr(
        loc, assignment.deltaSign > 0 ? "+" : "-",
        makeScalarLoad(loc, assignment.target, Type::intType()),
        std::move(scaled));
  }

  MirExprPtr totalShift =
      makeScalarLoad(loc, runCount, Type::intType());
  if (shiftState.shift != 1) {
    totalShift = makeBinaryExpr(
        loc, "*", std::move(totalShift),
        makeIntConst(loc, shiftState.shift));
  }
  shiftState.store->expr = makeBinaryExpr(
      loc, ">>", makeScalarLoad(loc, value, Type::intType()),
      std::move(totalShift));
  block.metadata["recurrence_batch"] =
      "guarded-exact-shift-affine-v1";

  auto nonzero = std::make_unique<MirStmt>();
  nonzero->kind = MirStmtKind::If;
  nonzero->loc = loc;
  nonzero->condition = makeBinaryExpr(
      loc, "!=", makeScalarLoad(loc, value, Type::intType()),
      makeIntConst(loc, 0));
  nonzero->thenStmt = std::move(backedge);
  nonzero->elseStmt = std::move(zeroFallback);
  nonzero->metadata["recurrence_batch_guard"] = "nonzero-i32";
  backedge = std::move(nonzero);
}

bool tryBatchTailRecurrence(MirFunction& function, MirStmt& stateLoopBody,
                            MirStmt& stmt) {
  if (stmt.kind != MirStmtKind::If || !stmt.condition) return false;
  MirStmtPtr* thenBackedge = findProvenTailBackedge(stmt.thenStmt);
  MirStmtPtr* elseBackedge = findProvenTailBackedge(stmt.elseStmt);
  if ((thenBackedge == nullptr) == (elseBackedge == nullptr)) return false;

  const bool backedgeOnTrue = thenBackedge != nullptr;
  MirStmtPtr* backedge = backedgeOnTrue ? thenBackedge : elseBackedge;
  if ((*backedge)->metadata.count("recurrence_batch_fallback") != 0 ||
      (*backedge)->metadata.count("recurrence_batch") != 0) {
    return false;
  }

  std::vector<ParallelAssignment> assignments;
  if (!collectParallelBackedge(**backedge, assignments)) return false;
  ParallelAssignment* shiftState = nullptr;
  if (!classifyTransitions(assignments, shiftState)) return false;

  const std::int64_t divisor = std::int64_t{1} << shiftState->shift;
  bool trueMeansDivisible = false;
  std::string guardForm;
  if (!classifyDivisibilityGuard(
      stmt.condition.get(), shiftState->target, divisor,
      trueMeansDivisible, guardForm) ||
      backedgeOnTrue != trueMeansDivisible ||
      !proveGuardedRecurrencePath(
          stateLoopBody, stmt, shiftState->target, divisor)) {
    return false;
  }

  ArithmeticRecurrenceProof proof;
  proof.kind = ArithmeticRecurrenceKind::GuardedExactShift;
  proof.anchor = &stmt;
  proof.stateRoles["shifted_value"] = shiftState->target;
  std::size_t affineIndex = 0;
  for (const ParallelAssignment& assignment : assignments) {
    if (assignment.kind == TransitionKind::AffineAdd) {
      proof.stateRoles["affine_state_" + std::to_string(affineIndex++)] =
          assignment.target;
    }
  }
  proof.facts["divisor"] = std::to_string(divisor);
  proof.facts["shift"] = std::to_string(shiftState->shift);
  proof.facts["affine_state_count"] = std::to_string(affineIndex);
  proof.facts["guard_form"] = guardForm;
  proof.transition =
      "one exact signed division by 2^shift and zero or more independent "
      "i32 affine state updates";
  proof.measure =
      "the guarded low-zero-bit run decreases by shift on every transition";
  proof.invariant =
      "floor(ctz(value)/shift) transitions preserve every parallel state";
  proof.effectBoundary =
      "constant state-loop path, scalar parallel assignment, proven backedge";
  proof.guardPolicy =
      "nonzero value and exact divisibility established by remainder or mask";
  proof.proofKind = "guarded_exact_shift_affine_state_v1";
  recurrence_detail::recordArithmeticRecurrenceProof(function, proof);

  applyBatching(*backedge, assignments, *shiftState);
  return true;
}

bool batchCandidatesInStateLoop(MirFunction& function,
                                MirStmt& stateLoopBody, MirStmt& stmt) {
  bool changed = false;
  if (stmt.thenStmt) {
    changed |=
        batchCandidatesInStateLoop(function, stateLoopBody, *stmt.thenStmt);
  }
  if (stmt.elseStmt) {
    changed |=
        batchCandidatesInStateLoop(function, stateLoopBody, *stmt.elseStmt);
  }
  for (MirStmtPtr& child : stmt.statements) {
    changed |= batchCandidatesInStateLoop(function, stateLoopBody, *child);
  }
  changed |= tryBatchTailRecurrence(function, stateLoopBody, stmt);
  return changed;
}

bool batchRecurrencesInProvenLoops(MirFunction& function, MirStmt& stmt) {
  bool changed = false;
  if (stmt.kind == MirStmtKind::While && stmt.body) {
    const auto tailLoop = stmt.metadata.find("tail_recursion");
    const bool eliminatedTailLoop =
        tailLoop != stmt.metadata.end() &&
        tailLoop->second == "function_loop";
    const bool inlinedTailLoop =
        stmt.metadata.count("tail_call_inline") != 0;
    if (eliminatedTailLoop || inlinedTailLoop) {
      changed |=
          batchCandidatesInStateLoop(function, *stmt.body, *stmt.body);
    }
  }
  if (stmt.thenStmt) {
    changed |= batchRecurrencesInProvenLoops(function, *stmt.thenStmt);
  }
  if (stmt.elseStmt) {
    changed |= batchRecurrencesInProvenLoops(function, *stmt.elseStmt);
  }
  if (stmt.body) {
    changed |= batchRecurrencesInProvenLoops(function, *stmt.body);
  }
  for (MirStmtPtr& child : stmt.statements) {
    changed |= batchRecurrencesInProvenLoops(function, *child);
  }
  return changed;
}

class GuardedRecurrenceBatchingPass final : public MirPass {
 public:
  std::string name() const override {
    return "guarded-recurrence-batching";
  }

  bool run(MirModule& module) override {
    bool changed = false;
    for (MirFunction& function : module.functions) {
      if (function.body) {
        changed |=
            batchRecurrencesInProvenLoops(function, *function.body);
      }
    }
    return changed;
  }
};

}  // namespace

MC_DEFINE_MIR_PASS_FACTORY(GuardedRecurrenceBatchingPass)

}  // namespace mc::mir_detail
