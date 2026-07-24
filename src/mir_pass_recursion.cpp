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
        continue;
      }

      std::set<std::string> writableNames;
      for (const ParameterInfo& parameter : function.params) writableNames.insert(parameter.name);
      collectDeclaredNames(*function.body, writableNames);
      if (!memoPureStmt(*function.body, function.name, writableNames)) continue;

      std::vector<const MirExpr*> recursiveCalls;
      bool onlySelf = true;
      collectMemoCallsStmt(*function.body, function.name, recursiveCalls, onlySelf);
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
      std::int64_t tableSize = memoTableSizeForArity(function.params.size());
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
    SourceLocation loc = stmt->loc;
    auto replacement = std::make_unique<MirStmt>();
    replacement->kind = MirStmtKind::Block;
    replacement->loc = loc;
    std::vector<std::string> temporaries;
    temporaries.reserve(function.params.size());
    for (std::size_t i = 0; i < function.params.size(); ++i) {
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
      replacement->statements.push_back(std::move(local));
    }
    for (std::size_t i = 0; i < function.params.size(); ++i) {
      replacement->statements.push_back(
          makeScalarStore(loc, function.params[i].name, function.params[i].type,
                          makeScalarLoad(loc, temporaries[i], function.params[i].type)));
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

bool classifyOddTest(const MirExpr* expr, const std::string& value,
                     bool& trueMeansOdd);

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

bool collapseEvenTailBackedge(MirStmt& stmt) {
  if (stmt.kind != MirStmtKind::If || !stmt.condition || !stmt.thenStmt ||
      stmt.thenStmt->kind != MirStmtKind::Block ||
      stmt.thenStmt->metadata["tail_recursion"] != "backedge" ||
      stmt.thenStmt->metadata["even_run_fallback"] == "true") {
    return false;
  }
  MirStmt& block = *stmt.thenStmt;
  if (block.statements.size() != 5 ||
      block.statements[0]->kind != MirStmtKind::Local ||
      block.statements[1]->kind != MirStmtKind::Local ||
      block.statements[2]->kind != MirStmtKind::Store ||
      block.statements[3]->kind != MirStmtKind::Store ||
      block.statements[4]->kind != MirStmtKind::Continue) {
    return false;
  }

  MirStmt& valueLocal = *block.statements[0];
  MirStmt& countLocal = *block.statements[1];
  MirStmt& valueStore = *block.statements[2];
  MirStmt& countStore = *block.statements[3];
  if (!valueLocal.local.init || !valueLocal.local.init->expr ||
      !countLocal.local.init || !countLocal.local.init->expr ||
      !valueStore.address || !valueStore.expr || !countStore.address ||
      !countStore.expr || !valueStore.address->indices.empty() ||
      !countStore.address->indices.empty() ||
      !isScalarLoadNamed(valueStore.expr.get(), valueLocal.local.name) ||
      !isScalarLoadNamed(countStore.expr.get(), countLocal.local.name)) {
    return false;
  }

  const MirExpr& division = *valueLocal.local.init->expr;
  if (division.kind != MirExprKind::Binary || division.op != "/" ||
      division.operands.size() != 2 || !isIntegerConstant(division.operands[1].get(), 2)) {
    return false;
  }
  const std::string* loadedValueName = scalarLoadName(division.operands[0].get());
  if (!loadedValueName || *loadedValueName != valueStore.address->name) return false;
  const std::string valueName = *loadedValueName;

  const MirExpr* increment = binaryOtherOperand(
      countLocal.local.init->expr.get(), "+", countStore.address->name);
  if (!increment || !isIntegerConstant(increment, 1)) return false;

  bool trueMeansOdd = false;
  if (!classifyOddTest(stmt.condition.get(), valueName, trueMeansOdd) || trueMeansOdd) {
    return false;
  }

  SourceLocation loc = valueLocal.loc;
  MirStmtPtr zeroFallback = cloneMirStmt(block);
  zeroFallback->metadata["even_run_fallback"] = "true";
  auto trailingZeros = std::make_unique<MirExpr>();
  trailingZeros->kind = MirExprKind::CountTrailingZeros;
  trailingZeros->loc = loc;
  trailingZeros->type = Type::intType();
  trailingZeros->operands.push_back(
      makeScalarLoad(loc, valueName, Type::intType()));

  valueLocal.local.init->expr = std::move(trailingZeros);

  countLocal.local.init->expr = makeBinaryExpr(
      loc, "+", makeScalarLoad(loc, countStore.address->name, Type::intType()),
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
  nonzeroGuard->thenStmt = std::move(stmt.thenStmt);
  nonzeroGuard->elseStmt = std::move(zeroFallback);
  nonzeroGuard->metadata["collapsed_even_run_guard"] = "nonzero";
  stmt.thenStmt = std::move(nonzeroGuard);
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
