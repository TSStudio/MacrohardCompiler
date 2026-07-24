#include "mir_pass_support.h"

namespace mc::mir_detail {

void collectLoadAddresses(const MirExpr* expr, std::vector<const MirAddress*>& addresses) {
  if (!expr) return;
  if (expr->kind == MirExprKind::Load && expr->address && !expr->address->indices.empty()) {
    addresses.push_back(expr->address.get());
  }
  if (expr->address) {
    for (const MirExprPtr& index : expr->address->indices) {
      collectLoadAddresses(index.get(), addresses);
    }
  }
  for (const MirExprPtr& operand : expr->operands) {
    collectLoadAddresses(operand.get(), addresses);
  }
}

bool jamAccessDisjoint(const MirAddress& load, const MirAddress& output,
                       const std::string& outer, const std::string& inner,
                       const std::string& innerUpper) {
  if (load.name != output.name) return true;
  if (load.indices.size() != output.indices.size()) return false;
  for (std::size_t dimension = 0; dimension < load.indices.size(); ++dimension) {
    const std::string* loadName = scalarLoadName(load.indices[dimension].get());
    const std::string* outputName = scalarLoadName(output.indices[dimension].get());
    if (!loadName || *loadName != inner) continue;
    if ((outputName && *outputName == outer) ||
        exprSummary(*output.indices[dimension]) == innerUpper) {
      return true;
    }
  }
  return false;
}

bool tryUnrollAndJamReduction(MirStmt& outer, std::set<std::string>& usedNames,
                              std::size_t& nextId) {
  if (outer.kind != MirStmtKind::While || outer.metadata["canonical"] != "true" ||
      outer.metadata["step"] != "1" || outer.metadata["bound_op"] != "<" ||
      !outer.condition || outer.condition->kind != MirExprKind::Binary ||
      outer.condition->op != "<" || outer.condition->operands.size() != 2 ||
      !outer.body || outer.body->kind != MirStmtKind::Block ||
      outer.body->statements.size() != 5 || stmtHasCall(*outer.body) ||
      stmtHasBreakOrContinue(*outer.body)) {
    return false;
  }
  const std::string outerName = outer.metadata["induction"];
  MirStmt& accumulatorInit = *outer.body->statements[0];
  MirStmt& innerInit = *outer.body->statements[1];
  MirStmt& inner = *outer.body->statements[2];
  MirStmt& output = *outer.body->statements[3];
  MirStmt& outerUpdate = *outer.body->statements[4];
  if (accumulatorInit.kind != MirStmtKind::Store || !accumulatorInit.address ||
      !accumulatorInit.address->indices.empty() || !accumulatorInit.expr ||
      accumulatorInit.address->type.scalar != ScalarKind::Int ||
      innerInit.kind != MirStmtKind::Store || !innerInit.address ||
      !innerInit.address->indices.empty() || !innerInit.expr ||
      inner.kind != MirStmtKind::While || inner.metadata["canonical"] != "true" ||
      inner.metadata["step"] != "1" || inner.metadata["bound_op"] != "<" ||
      !inner.body || inner.body->kind != MirStmtKind::Block ||
      inner.body->statements.size() != 2 || output.kind != MirStmtKind::Store ||
      !output.address || output.address->indices.empty() || !output.expr ||
      outerUpdate.kind != MirStmtKind::Store ||
      !isScalarAddressOf(outerUpdate.address.get(), outerName)) {
    return false;
  }
  const std::string accumulator = accumulatorInit.address->name;
  const std::string innerName = inner.metadata["induction"];
  const std::string innerUpper = inner.metadata["upper"];
  if (innerName.empty() || innerInit.address->name != innerName ||
      outer.metadata["lower"] != innerUpper || exprReadsName(inner.condition.get(), outerName) ||
      !isLoadOf(output.expr.get(), accumulator)) {
    return false;
  }
  MirStmt& accumulatorUpdate = *inner.body->statements[0];
  MirStmt& innerUpdate = *inner.body->statements[1];
  if (accumulatorUpdate.kind != MirStmtKind::Store ||
      !isScalarAddressOf(accumulatorUpdate.address.get(), accumulator) ||
      !accumulatorUpdate.expr || scalarStoreCount(*inner.body, accumulator) != 1 ||
      !isScalarAddressOf(innerUpdate.address.get(), innerName) ||
      !exprReadsName(accumulatorUpdate.expr.get(), accumulator)) {
    return false;
  }
  std::vector<const MirAddress*> loads;
  std::vector<const MirAddress*> initialLoads;
  collectLoadAddresses(accumulatorInit.expr.get(), initialLoads);
  if (initialLoads.size() != 1 ||
      !sameVectorAddress(*initialLoads.front(), *output.address)) {
    return false;
  }
  collectLoadAddresses(accumulatorUpdate.expr.get(), loads);
  for (const MirAddress* load : loads) {
    if (!jamAccessDisjoint(*load, *output.address, outerName, innerName, innerUpper)) {
      return false;
    }
  }
  bool outputUsesOuter = false;
  for (const MirExprPtr& index : output.address->indices) {
    const std::string* indexName = scalarLoadName(index.get());
    outputUsesOuter |= indexName && *indexName == outerName;
  }
  if (!outputUsesOuter) return false;

  std::string secondAccumulator;
  do {
    secondAccumulator = "__mc_jam_acc_" + std::to_string(nextId++);
  } while (usedNames.find(secondAccumulator) != usedNames.end());
  usedNames.insert(secondAccumulator);
  SourceLocation loc = outer.loc;
  MirExprPtr nextOuter = makeBinaryExpr(
      loc, "+", makeScalarLoad(loc, outerName, Type::intType()), makeIntConst(loc, 1));
  std::unordered_map<std::string, MirExprPtr> outerReplacement;
  outerReplacement[outerName] = cloneMirExpr(*nextOuter);
  std::unordered_map<std::string, MirExprPtr> secondReplacement;
  secondReplacement[outerName] = cloneMirExpr(*nextOuter);
  secondReplacement[accumulator] =
      makeScalarLoad(loc, secondAccumulator, Type::intType());

  MirStmtPtr tail = cloneMirStmt(outer);
  auto mainLoop = std::make_unique<MirStmt>(std::move(outer));
  std::vector<MirStmtPtr>& statements = mainLoop->body->statements;
  MirStmtPtr firstInit = std::move(statements[0]);
  MirStmtPtr sharedInnerInit = std::move(statements[1]);
  MirStmtPtr jammedInner = std::move(statements[2]);
  MirStmtPtr firstOutput = std::move(statements[3]);

  auto secondInit = std::make_unique<MirStmt>();
  secondInit->kind = MirStmtKind::Local;
  secondInit->loc = loc;
  secondInit->local.loc = loc;
  secondInit->local.name = secondAccumulator;
  secondInit->local.type = Type::intType();
  secondInit->local.init = std::make_unique<MirInit>();
  secondInit->local.init->kind = MirInitKind::Expr;
  secondInit->local.init->loc = accumulatorInit.loc;
  secondInit->local.init->expr = substituteExpr(*accumulatorInit.expr, outerReplacement);

  MirStmtPtr secondUpdate = cloneMirStmt(*jammedInner->body->statements[0]);
  secondUpdate->address->name = secondAccumulator;
  substituteScalarExpressions(*secondUpdate, secondReplacement);
  jammedInner->body->statements.insert(jammedInner->body->statements.begin() + 1,
                                       std::move(secondUpdate));

  MirStmtPtr secondOutput = cloneMirStmt(*firstOutput);
  substituteScalarExpressions(*secondOutput, secondReplacement);
  auto updateByTwo = makeScalarStore(
      loc, outerName, Type::intType(),
      makeBinaryExpr(loc, "+", makeScalarLoad(loc, outerName, Type::intType()),
                     makeIntConst(loc, 2)));

  statements.clear();
  statements.push_back(std::move(firstInit));
  statements.push_back(std::move(secondInit));
  statements.push_back(std::move(sharedInnerInit));
  statements.push_back(std::move(jammedInner));
  statements.push_back(std::move(firstOutput));
  statements.push_back(std::move(secondOutput));
  statements.push_back(std::move(updateByTwo));
  mainLoop->condition = makeBinaryExpr(
      loc, "<", std::move(nextOuter), cloneMirExpr(*mainLoop->condition->operands[1]));
  mainLoop->metadata["unroll_jam"] = "2-main";
  tail->metadata["unroll_jam"] = "2-tail";

  MirStmt replacement;
  replacement.kind = MirStmtKind::Block;
  replacement.loc = loc;
  replacement.metadata["unroll_jam"] = "2-main-tail";
  replacement.statements.push_back(std::move(mainLoop));
  replacement.statements.push_back(std::move(tail));
  outer = std::move(replacement);
  return true;
}

bool unrollAndJamStmt(MirStmt& stmt, std::set<std::string>& usedNames,
                      std::size_t& nextId) {
  bool changed = false;
  if (stmt.thenStmt) changed |= unrollAndJamStmt(*stmt.thenStmt, usedNames, nextId);
  if (stmt.elseStmt) changed |= unrollAndJamStmt(*stmt.elseStmt, usedNames, nextId);
  if (stmt.body) changed |= unrollAndJamStmt(*stmt.body, usedNames, nextId);
  for (MirStmtPtr& child : stmt.statements) {
    changed |= unrollAndJamStmt(*child, usedNames, nextId);
  }
  changed |= tryUnrollAndJamReduction(stmt, usedNames, nextId);
  return changed;
}

class UnrollAndJamPass final : public MirPass {
 public:
  std::string name() const override { return "unroll-and-jam"; }
  bool run(MirModule& module) override {
    bool changed = false;
    for (MirFunction& function : module.functions) {
      if (!function.body) continue;
      std::set<std::string> usedNames;
      collectFunctionLocalNames(*function.body, usedNames);
      for (const ParameterInfo& parameter : function.params) usedNames.insert(parameter.name);
      std::size_t nextId = 0;
      changed |= unrollAndJamStmt(*function.body, usedNames, nextId);
    }
    return changed;
  }
};


MC_DEFINE_MIR_PASS_FACTORY(UnrollAndJamPass)

}  // namespace mc::mir_detail
