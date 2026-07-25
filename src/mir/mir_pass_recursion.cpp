#include "mir_pass_support.h"

namespace mc::mir_detail {

class MemoizePureRecursionPass final : public MirPass {
 public:
  std::string name() const override { return "memoize-pure-recursion"; }

  bool run(MirModule& module) override {
    std::vector<std::pair<std::size_t, std::int64_t>> candidates;
    for (std::size_t functionIndex = 0; functionIndex < module.functions.size();
         ++functionIndex) {
      MirFunction& function = module.functions[functionIndex];
      if (!function.body || function.returnType.scalar != ScalarKind::Int ||
          !function.returnType.isScalar() || function.params.empty() ||
          function.metadata.count("memoize") != 0 ||
          std::any_of(function.params.begin(), function.params.end(),
                      [](const ParameterInfo& parameter) {
                        return parameter.type.scalar != ScalarKind::Int ||
                               !parameter.type.isScalar();
                      })) {
                        // if (1) no function body, or
                        // if (2) return type is not int, or
                        // if (3) return type is not scalar, or
                        // if (4) no parameters, or
                        // if (5) function is already memoized, or
                        // if (6) any parameter is not int or not scalar
                        // then skip this function, no further analysis is needed
        continue;
      }

      std::set<std::string> writableNames;
      for (const ParameterInfo& parameter : function.params) writableNames.insert(parameter.name);
      collectDeclaredNames(*function.body, writableNames);
      if (!memoPureStmt(*function.body, function.name, writableNames)) continue; // check if is pure function, if not, skip this function

      std::vector<const MirExpr*> recursiveCalls;
      bool onlySelf = true;
      collectMemoCallsStmt(*function.body, function.name, recursiveCalls, onlySelf); // find all recursive calls to this function in the body, and check if they are only self calls
      if (!onlySelf || recursiveCalls.size() < 2) continue;
      bool argumentsAreStates = std::all_of(
          recursiveCalls.begin(), recursiveCalls.end(), [&](const MirExpr* call) {
            if (call->operands.size() != function.params.size()) return false;
            for (std::size_t i = 0; i < function.params.size(); ++i) {
              if (!matchesNonincreasingParameter(*call->operands[i],
                                                 function.params[i].name)) {
                return false;
              }
            }
            return true;
          });
      if (!argumentsAreStates) continue;
      bool hasCommonStrictDecrease = false;
      for (std::size_t parameter = 0; parameter < function.params.size(); ++parameter) {
        bool allDecrease = std::all_of(
            recursiveCalls.begin(), recursiveCalls.end(), [&](const MirExpr* call) {
              return matchesStrictParameterDecrease(*call->operands[parameter],
                                                    function.params[parameter].name);
            });
        hasCommonStrictDecrease |= allDecrease;
      }
      if (!hasCommonStrictDecrease) continue;
      std::int64_t tableSize = memoTableSizeForArity(function.params.size()); // compute the size of the memoization table based on the number of parameters
      if (tableSize == 0) continue;
      candidates.emplace_back(functionIndex, tableSize);
    }

    bool changed = false;
    for (const auto& candidate : candidates) {
      std::size_t functionIndex = candidate.first;
      MirFunction& function = module.functions[functionIndex];
      std::vector<const MirExpr*> recursiveCalls;
      bool onlySelf = true;
      collectMemoCallsStmt(*function.body, function.name, recursiveCalls, onlySelf);
      changed |= memoizeRecursiveFunction(module, function, recursiveCalls,
                                           candidate.second);
    }
    return changed;
  }
};

bool rewriteTailReturns(MirStmtPtr& stmt, const MirFunction& function, int loopDepth,
                        std::size_t& nextTemporary) {
  if (!stmt) return false;
  if (stmt->kind == MirStmtKind::Return && loopDepth == 0 && stmt->expr &&
      stmt->expr->kind == MirExprKind::Call && stmt->expr->callee == function.name &&
      stmt->expr->operands.size() == function.params.size()) {
        // if (1) the statement is a return statement, and
        // if (2) we are not inside a loop, and
        // if (3) the return statement has an expression, and
        // if (4) the expression is a call to the same function, and
        // if (5) the number of operands in the call matches the number of parameters in the function
    SourceLocation loc = stmt->loc;
    auto replacement = std::make_unique<MirStmt>();
    replacement->kind = MirStmtKind::Block;
    replacement->loc = loc;
    std::vector<std::string> temporaries;
    temporaries.reserve(function.params.size());
    for (std::size_t i = 0; i < function.params.size(); ++i) {
      // prepare temporary variables to hold the new parameter values for the next iteration of the loop
      const ParameterInfo& parameter = function.params[i];
      std::string temporary = "__mc_tail_" + function.name + "_" +
                              std::to_string(nextTemporary) + "_" + std::to_string(i);
      temporaries.push_back(temporary);
      auto local = std::make_unique<MirStmt>();
      local->kind = MirStmtKind::Local;
      local->loc = loc;
      local->local.loc = loc;
      local->local.name = temporary;
      local->local.type = parameter.type;
      local->local.init = std::make_unique<MirInit>();
      local->local.init->kind = MirInitKind::Expr;
      local->local.init->loc = loc;
      local->local.init->expr = std::move(stmt->expr->operands[i]);
      replacement->statements.push_back(std::move(local)); // add the local variable declaration to the replacement block
    }
    for (std::size_t i = 0; i < function.params.size(); ++i) {
      replacement->statements.push_back(
          makeScalarStore(loc, function.params[i].name, function.params[i].type,
                          makeScalarLoad(loc, temporaries[i], function.params[i].type)));
      // add a store statement to update the function parameter with the new value from the temporary variable
    }
    auto nextIteration = std::make_unique<MirStmt>();
    nextIteration->kind = MirStmtKind::Continue;
    nextIteration->loc = loc;
    replacement->statements.push_back(std::move(nextIteration));
    replacement->metadata["tail_recursion"] = "backedge";
    stmt = std::move(replacement);
    ++nextTemporary;
    return true;
  }

  bool changed = false;
  int nestedDepth = loopDepth + (stmt->kind == MirStmtKind::While ? 1 : 0);
  changed |= rewriteTailReturns(stmt->thenStmt, function, nestedDepth, nextTemporary);
  changed |= rewriteTailReturns(stmt->elseStmt, function, nestedDepth, nextTemporary);
  changed |= rewriteTailReturns(stmt->body, function, nestedDepth, nextTemporary);
  for (MirStmtPtr& child : stmt->statements) {
    changed |= rewriteTailReturns(child, function, nestedDepth, nextTemporary);
  }
  return changed;
}

class TailRecursionPass final : public MirPass {
 public:
  std::string name() const override { return "tail-recursion"; }

  bool run(MirModule& module) override {
    bool changed = false;
    for (MirFunction& function : module.functions) {
      if (!function.body ||
          std::any_of(function.params.begin(), function.params.end(),
                      [](const ParameterInfo& parameter) { return parameter.type.isArray(); })) {
        continue;
      }
      std::size_t nextTemporary = 0;
      if (!rewriteTailReturns(function.body, function, 0, nextTemporary)) continue;

      /**
       * Loop = while (true) { body }
       * body = rewritten body with tail calls replaced by parameter updates and continue statements
       */

      auto loop = std::make_unique<MirStmt>();
      loop->kind = MirStmtKind::While;
      loop->loc = function.loc;
      loop->condition = makeIntConst(function.loc, 1);
      loop->body = std::move(function.body);
      loop->metadata["tail_recursion"] = "function_loop";

      function.body = std::make_unique<MirStmt>();
      function.body->kind = MirStmtKind::Block;
      function.body->loc = function.loc;
      function.body->statements.push_back(std::move(loop));
      function.metadata["tail_recursion"] = "eliminated";
      changed = true;
    }
    return changed;
  }
};

bool isScalarLoadNamed(const MirExpr* expr, const std::string& name) {
  const std::string* loaded = scalarLoadName(expr);
  return loaded && *loaded == name;
}

const MirExpr* binaryOtherOperand(const MirExpr* expr, const std::string& op,
                                  const std::string& loadedName) {
  if (!expr || expr->kind != MirExprKind::Binary || expr->op != op ||
      expr->operands.size() != 2) {
    return nullptr;
  }
  const std::string* lhs = scalarLoadName(expr->operands[0].get());
  const std::string* rhs = scalarLoadName(expr->operands[1].get());
  if (lhs && *lhs == loadedName) return expr->operands[1].get();
  if (rhs && *rhs == loadedName) return expr->operands[0].get();
  return nullptr;
}

bool classifyZeroParityTest(const MirExpr* expr, const std::string& value,
                            bool& trueMeansOdd) {
  if (!expr || expr->kind != MirExprKind::Binary ||
      (expr->op != "==" && expr->op != "!=") ||
      expr->operands.size() != 2) {
    return false;
  }
  const MirExpr* remainder = nullptr;
  const MirExpr* zero = nullptr;
  if (expr->operands[0]->kind == MirExprKind::Binary) {
    remainder = expr->operands[0].get();
    zero = expr->operands[1].get();
  } else if (expr->operands[1]->kind == MirExprKind::Binary) {
    remainder = expr->operands[1].get();
    zero = expr->operands[0].get();
  }
  if (!remainder || !isIntegerConstant(zero, 0) ||
      !matchLoadConstBinary(remainder, "%", value, 2)) {
    return false;
  }
  trueMeansOdd = expr->op == "!=";
  return true;
}

struct TailBackedgeAssignment {
  MirStmt* local = nullptr;
  MirStmt* store = nullptr;
  std::size_t localIndex = 0;
  std::string target;
};

bool collectTailBackedgeAssignments(
    MirStmt& block, std::vector<TailBackedgeAssignment>& assignments) {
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
                          std::make_pair(&statement, index)).second) {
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

bool matchHalvingAssignment(const TailBackedgeAssignment& assignment) {
  const MirExpr* expression = assignment.local->local.init->expr.get();
  return expression->kind == MirExprKind::Binary && expression->op == "/" &&
         expression->operands.size() == 2 &&
         isScalarLoadNamed(expression->operands[0].get(), assignment.target) &&
         isIntegerConstant(expression->operands[1].get(), 2);
}

bool matchIncrementAssignment(const TailBackedgeAssignment& assignment) {
  const MirExpr* increment = binaryOtherOperand(
      assignment.local->local.init->expr.get(), "+", assignment.target);
  return increment && isIntegerConstant(increment, 1);
}

bool matchIdentityAssignment(const TailBackedgeAssignment& assignment) {
  return isScalarLoadNamed(assignment.local->local.init->expr.get(),
                           assignment.target);
}

MirStmtPtr* findTransparentTailBackedge(MirStmtPtr& branch) {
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

bool collapseEvenTailBackedge(MirStmt& stmt) {
  if (stmt.kind != MirStmtKind::If || !stmt.condition) {
    return false;
  }
  MirStmtPtr* thenBackedge = findTransparentTailBackedge(stmt.thenStmt);
  MirStmtPtr* elseBackedge = findTransparentTailBackedge(stmt.elseStmt);
  if ((thenBackedge == nullptr) == (elseBackedge == nullptr)) {
    return false;
  }
  const bool backedgeOnTrue = thenBackedge != nullptr;
  MirStmtPtr* backedge = backedgeOnTrue ? thenBackedge : elseBackedge;
  const auto fallback = (*backedge)->metadata.find("even_run_fallback");
  if (fallback != (*backedge)->metadata.end() && fallback->second == "true") {
    return false;
  }
  MirStmt& block = **backedge;
  std::vector<TailBackedgeAssignment> assignments;
  if (!collectTailBackedgeAssignments(block, assignments)) return false;

  TailBackedgeAssignment* valueAssignment = nullptr;
  TailBackedgeAssignment* countAssignment = nullptr;
  for (TailBackedgeAssignment& assignment : assignments) {
    if (matchHalvingAssignment(assignment)) {
      if (valueAssignment) return false;
      valueAssignment = &assignment;
    } else if (matchIncrementAssignment(assignment)) {
      if (countAssignment) return false;
      countAssignment = &assignment;
    } else if (!matchIdentityAssignment(assignment)) {
      // Any additional evolving state would need its own closed-form proof.
      return false;
    }
  }
  if (!valueAssignment || !countAssignment ||
      valueAssignment->target == countAssignment->target) {
    return false;
  }
  const std::string valueName = valueAssignment->target;

  bool trueMeansOdd = false;
  if (!classifyZeroParityTest(stmt.condition.get(), valueName, trueMeansOdd) ||
      backedgeOnTrue == trueMeansOdd) {
    return false;
  }

  MirStmt& valueLocal = *valueAssignment->local;
  MirStmt& countLocal = *countAssignment->local;
  MirStmt& valueStore = *valueAssignment->store;
  const SourceLocation loc = valueLocal.loc;
  MirStmtPtr zeroFallback = cloneMirStmt(block);
  zeroFallback->metadata["even_run_fallback"] = "true";

  // The summarized count update reads the trailing-zero temporary. Generated
  // backedge locals are parallel-assignment temporaries, so moving this pure
  // local before the others preserves all original argument evaluations.
  if (valueAssignment->localIndex != 0) {
    MirStmtPtr valueTemporary =
        std::move(block.statements[valueAssignment->localIndex]);
    block.statements.erase(
        block.statements.begin() +
        static_cast<std::ptrdiff_t>(valueAssignment->localIndex));
    block.statements.insert(block.statements.begin(), std::move(valueTemporary));
  }

  auto trailingZeros = std::make_unique<MirExpr>();
  trailingZeros->kind = MirExprKind::CountTrailingZeros;
  trailingZeros->loc = loc;
  trailingZeros->type = Type::intType();
  trailingZeros->operands.push_back(
      makeScalarLoad(loc, valueName, Type::intType()));

  valueLocal.local.init->expr = std::move(trailingZeros);

  countLocal.local.init->expr = makeBinaryExpr(
      loc, "+",
      makeScalarLoad(loc, countAssignment->target, Type::intType()),
      makeScalarLoad(loc, valueLocal.local.name, Type::intType()));
  valueStore.expr = makeBinaryExpr(
      loc, ">>", makeScalarLoad(loc, valueName, Type::intType()),
      makeScalarLoad(loc, valueLocal.local.name, Type::intType()));
  block.metadata["collapsed_even_run"] = "cttz";

  auto nonzeroGuard = std::make_unique<MirStmt>();
  nonzeroGuard->kind = MirStmtKind::If;
  nonzeroGuard->loc = loc;
  nonzeroGuard->condition = makeBinaryExpr(
      loc, "!=", makeScalarLoad(loc, valueName, Type::intType()), makeIntConst(loc, 0));
  nonzeroGuard->thenStmt = std::move(*backedge);
  nonzeroGuard->elseStmt = std::move(zeroFallback);
  nonzeroGuard->metadata["collapsed_even_run_guard"] = "nonzero";
  *backedge = std::move(nonzeroGuard);
  return true;
}

bool collapseEvenTailRuns(MirStmt& stmt) {
  bool changed = false;
  if (stmt.thenStmt) changed |= collapseEvenTailRuns(*stmt.thenStmt);
  if (stmt.elseStmt) changed |= collapseEvenTailRuns(*stmt.elseStmt);
  if (stmt.body) changed |= collapseEvenTailRuns(*stmt.body);
  for (MirStmtPtr& child : stmt.statements) changed |= collapseEvenTailRuns(*child);
  changed |= collapseEvenTailBackedge(stmt);
  return changed;
}

class CollapseEvenRunsPass final : public MirPass {
 public:
  std::string name() const override { return "collapse-even-runs"; }
  bool run(MirModule& module) override {
    bool changed = false;
    for (MirFunction& function : module.functions) {
      if (function.body) changed |= collapseEvenTailRuns(*function.body);
    }
    return changed;
  }
};

bool validateTailInlineExpr(const MirExpr& expr, const std::string& functionName,
                            bool directTailPosition, bool& hasSelfCall) {
  if (expr.kind == MirExprKind::Call) {
    if (expr.callee != functionName || !directTailPosition) return false;
    hasSelfCall = true;
    for (const MirExprPtr& argument : expr.operands) {
      if (exprHasSideEffects(*argument)) return false;
    }
    return true;
  }
  if (expr.address) {
    for (const MirExprPtr& index : expr.address->indices) {
      if (!validateTailInlineExpr(*index, functionName, false, hasSelfCall)) return false;
    }
  }
  for (const MirExprPtr& operand : expr.operands) {
    if (!validateTailInlineExpr(*operand, functionName, false, hasSelfCall)) return false;
  }
  return true;
}

bool validateTailInlineStmt(const MirStmt& stmt, const std::string& functionName,
                            bool& hasSelfCall, std::size_t& statementCount) {
  if (++statementCount > 40) return false;
  if (stmt.kind == MirStmtKind::Local || stmt.kind == MirStmtKind::Store ||
      stmt.kind == MirStmtKind::Eval || stmt.kind == MirStmtKind::While ||
      stmt.kind == MirStmtKind::Break || stmt.kind == MirStmtKind::Continue ||
      stmt.kind == MirStmtKind::VectorMulAdd || stmt.kind == MirStmtKind::VectorFill) {
    return false;
  }
  if (stmt.condition &&
      !validateTailInlineExpr(*stmt.condition, functionName, false, hasSelfCall)) {
    return false;
  }
  if (stmt.kind == MirStmtKind::Return) {
    return stmt.expr && validateTailInlineExpr(*stmt.expr, functionName, true, hasSelfCall);
  }
  if (stmt.thenStmt &&
      !validateTailInlineStmt(*stmt.thenStmt, functionName, hasSelfCall, statementCount)) {
    return false;
  }
  if (stmt.elseStmt &&
      !validateTailInlineStmt(*stmt.elseStmt, functionName, hasSelfCall, statementCount)) {
    return false;
  }
  for (const MirStmtPtr& child : stmt.statements) {
    if (!validateTailInlineStmt(*child, functionName, hasSelfCall, statementCount)) return false;
  }
  return true;
}

void renameTailInlineExpr(MirExpr& expr,
                          const std::unordered_map<std::string, std::string>& names) {
  if (expr.address) {
    auto found = names.find(expr.address->name);
    if (found != names.end()) expr.address->name = found->second;
    for (MirExprPtr& index : expr.address->indices) renameTailInlineExpr(*index, names);
  }
  for (MirExprPtr& operand : expr.operands) renameTailInlineExpr(*operand, names);
}

void renameTailInlineStmt(MirStmt& stmt,
                          const std::unordered_map<std::string, std::string>& names) {
  if (stmt.address) {
    auto found = names.find(stmt.address->name);
    if (found != names.end()) stmt.address->name = found->second;
    for (MirExprPtr& index : stmt.address->indices) renameTailInlineExpr(*index, names);
  }
  if (stmt.expr) renameTailInlineExpr(*stmt.expr, names);
  if (stmt.condition) renameTailInlineExpr(*stmt.condition, names);
  if (stmt.thenStmt) renameTailInlineStmt(*stmt.thenStmt, names);
  if (stmt.elseStmt) renameTailInlineStmt(*stmt.elseStmt, names);
  if (stmt.body) renameTailInlineStmt(*stmt.body, names);
  for (MirStmtPtr& child : stmt.statements) renameTailInlineStmt(*child, names);
}

MirStmtPtr makeInitializedScalarLocal(SourceLocation loc, const std::string& name,
                                      const Type& type, MirExprPtr value) {
  auto local = std::make_unique<MirStmt>();
  local->kind = MirStmtKind::Local;
  local->loc = loc;
  local->local.loc = loc;
  local->local.name = name;
  local->local.type = type;
  local->local.init = std::make_unique<MirInit>();
  local->local.init->kind = MirInitKind::Expr;
  local->local.init->loc = loc;
  local->local.init->expr = std::move(value);
  return local;
}

void rewriteTailInlineReturns(MirStmtPtr& stmt, const MirFunction& function,
                              const std::vector<std::string>& parameters,
                              const std::string& result, std::size_t& temporary) {
  if (!stmt) return;
  if (stmt->kind == MirStmtKind::Return && stmt->expr) {
    SourceLocation loc = stmt->loc;
    auto block = std::make_unique<MirStmt>();
    block->kind = MirStmtKind::Block;
    block->loc = loc;
    if (stmt->expr->kind == MirExprKind::Call && stmt->expr->callee == function.name) {
      std::vector<std::string> values;
      for (std::size_t i = 0; i < parameters.size(); ++i) {
        std::string name = result + "_next_" + std::to_string(temporary++) + "_" +
                           std::to_string(i);
        values.push_back(name);
        block->statements.push_back(makeInitializedScalarLocal(
            loc, name, function.params[i].type, std::move(stmt->expr->operands[i])));
      }
      for (std::size_t i = 0; i < parameters.size(); ++i) {
        block->statements.push_back(makeScalarStore(
            loc, parameters[i], function.params[i].type,
            makeScalarLoad(loc, values[i], function.params[i].type)));
      }
      auto nextIteration = std::make_unique<MirStmt>();
      nextIteration->kind = MirStmtKind::Continue;
      nextIteration->loc = loc;
      block->statements.push_back(std::move(nextIteration));
      block->metadata["tail_recursion"] = "backedge";
    } else {
      block->statements.push_back(
          makeScalarStore(loc, result, function.returnType, std::move(stmt->expr)));
      auto exit = std::make_unique<MirStmt>();
      exit->kind = MirStmtKind::Break;
      exit->loc = loc;
      block->statements.push_back(std::move(exit));
    }
    stmt = std::move(block);
    return;
  }
  if (stmt->thenStmt) rewriteTailInlineReturns(stmt->thenStmt, function, parameters, result, temporary);
  if (stmt->elseStmt) rewriteTailInlineReturns(stmt->elseStmt, function, parameters, result, temporary);
  for (MirStmtPtr& child : stmt->statements) {
    rewriteTailInlineReturns(child, function, parameters, result, temporary);
  }
}


MC_DEFINE_MIR_PASS_FACTORY(MemoizePureRecursionPass)
MC_DEFINE_MIR_PASS_FACTORY(TailRecursionPass)
MC_DEFINE_MIR_PASS_FACTORY(CollapseEvenRunsPass)

}  // namespace mc::mir_detail
