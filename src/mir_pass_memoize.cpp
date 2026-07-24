#include "mir_pass_support.h"

namespace mc::mir_detail {

constexpr std::int64_t kMemoMaxProbes = 16;
constexpr std::size_t kMemoCacheBudgetWords = 65536;
constexpr std::int64_t kMemoMaxTableSize = 8192;
constexpr std::int64_t kMemoMinTableSize = 256;

std::int64_t memoTableSizeForArity(std::size_t parameterCount) {
  // state, generation tag and value consume three words per entry in addition to keys.
  std::size_t wordsPerEntry = parameterCount + 3;
  std::int64_t size = kMemoMaxTableSize;
  while (size >= kMemoMinTableSize &&
         static_cast<std::size_t>(size) * wordsPerEntry > kMemoCacheBudgetWords) {
    size /= 2;
  }
  return size >= kMemoMinTableSize ? size : 0;
}

void collectDeclaredNames(const MirStmt& stmt, std::set<std::string>& names);

void collectMemoCallsExpr(const MirExpr& expr, const std::string& callee,
                          std::vector<const MirExpr*>& calls, bool& onlyCallee) {
  if (expr.kind == MirExprKind::Call) {
    if (expr.callee != callee) {
      onlyCallee = false;
    } else {
      calls.push_back(&expr);
    }
  }
  if (expr.address) {
    for (const MirExprPtr& index : expr.address->indices) {
      collectMemoCallsExpr(*index, callee, calls, onlyCallee);
    }
  }
  for (const MirExprPtr& operand : expr.operands) {
    collectMemoCallsExpr(*operand, callee, calls, onlyCallee);
  }
}

void collectMemoCallsInit(const MirInit& init, const std::string& callee,
                          std::vector<const MirExpr*>& calls, bool& onlyCallee) {
  if (init.expr) collectMemoCallsExpr(*init.expr, callee, calls, onlyCallee);
  for (const MirInitPtr& child : init.children) {
    collectMemoCallsInit(*child, callee, calls, onlyCallee);
  }
}

void collectMemoCallsStmt(const MirStmt& stmt, const std::string& callee,
                          std::vector<const MirExpr*>& calls, bool& onlyCallee) {
  if (stmt.local.init) collectMemoCallsInit(*stmt.local.init, callee, calls, onlyCallee);
  if (stmt.address) {
    for (const MirExprPtr& index : stmt.address->indices) {
      collectMemoCallsExpr(*index, callee, calls, onlyCallee);
    }
  }
  if (stmt.sourceAddress) {
    for (const MirExprPtr& index : stmt.sourceAddress->indices) {
      collectMemoCallsExpr(*index, callee, calls, onlyCallee);
    }
  }
  if (stmt.coefficientAddress) {
    for (const MirExprPtr& index : stmt.coefficientAddress->indices) {
      collectMemoCallsExpr(*index, callee, calls, onlyCallee);
    }
  }
  if (stmt.expr) collectMemoCallsExpr(*stmt.expr, callee, calls, onlyCallee);
  if (stmt.secondaryExpr) {
    collectMemoCallsExpr(*stmt.secondaryExpr, callee, calls, onlyCallee);
  }
  if (stmt.condition) collectMemoCallsExpr(*stmt.condition, callee, calls, onlyCallee);
  if (stmt.thenStmt) collectMemoCallsStmt(*stmt.thenStmt, callee, calls, onlyCallee);
  if (stmt.elseStmt) collectMemoCallsStmt(*stmt.elseStmt, callee, calls, onlyCallee);
  if (stmt.body) collectMemoCallsStmt(*stmt.body, callee, calls, onlyCallee);
  for (const MirStmtPtr& child : stmt.statements) {
    collectMemoCallsStmt(*child, callee, calls, onlyCallee);
  }
}

bool memoPureStmt(const MirStmt& stmt, const std::string& functionName,
                  const std::set<std::string>& writableNames) {
  if (stmt.kind == MirStmtKind::VectorMulAdd || stmt.kind == MirStmtKind::VectorFill ||
      stmt.kind == MirStmtKind::While || stmt.kind == MirStmtKind::Break ||
      stmt.kind == MirStmtKind::Continue) {
    return false;
  }
  if (stmt.kind == MirStmtKind::Local && !stmt.local.type.isScalar()) return false;
  if (stmt.kind == MirStmtKind::Store &&
      (!stmt.address || !stmt.address->indices.empty() ||
       writableNames.find(stmt.address->name) == writableNames.end())) {
    return false;
  }
  std::vector<const MirExpr*> calls;
  bool onlySelf = true;
  collectMemoCallsStmt(stmt, functionName, calls, onlySelf);
  if (!onlySelf) return false;
  if (stmt.thenStmt && !memoPureStmt(*stmt.thenStmt, functionName, writableNames)) return false;
  if (stmt.elseStmt && !memoPureStmt(*stmt.elseStmt, functionName, writableNames)) return false;
  if (stmt.body && !memoPureStmt(*stmt.body, functionName, writableNames)) return false;
  for (const MirStmtPtr& child : stmt.statements) {
    if (!memoPureStmt(*child, functionName, writableNames)) return false;
  }
  return true;
}

bool matchesParameterLoad(const MirExpr& expr, const std::string& parameter) {
  const std::string* loaded = scalarLoadName(&expr);
  return loaded && *loaded == parameter;
}

bool matchesStrictParameterDecrease(const MirExpr& expr, const std::string& parameter) {
  if (expr.kind != MirExprKind::Binary || expr.operands.size() != 2) return false;
  if (expr.op == "-" && matchesParameterLoad(*expr.operands[0], parameter) &&
      isScalarConst(*expr.operands[1]) && intValue(*expr.operands[1]) > 0) {
    return true;
  }
  if (expr.op != "+") return false;
  const MirExpr* constant = nullptr;
  if (matchesParameterLoad(*expr.operands[0], parameter)) constant = expr.operands[1].get();
  if (matchesParameterLoad(*expr.operands[1], parameter)) constant = expr.operands[0].get();
  return constant && isScalarConst(*constant) && intValue(*constant) < 0;
}

bool matchesNonincreasingParameter(const MirExpr& expr, const std::string& parameter) {
  if (matchesParameterLoad(expr, parameter) || matchesStrictParameterDecrease(expr, parameter)) {
    return true;
  }
  return expr.kind == MirExprKind::Binary && expr.op == "-" && expr.operands.size() == 2 &&
         matchesParameterLoad(*expr.operands[0], parameter) &&
         !exprHasSideEffects(*expr.operands[1]);
}

MirExprPtr makeArrayLoad(SourceLocation loc, const std::string& name, const Type& arrayType,
                         MirExprPtr index) {
  auto address = std::make_unique<MirAddress>();
  address->loc = loc;
  address->name = name;
  address->type = arrayType;
  address->indices.push_back(std::move(index));
  auto expr = std::make_unique<MirExpr>();
  expr->kind = MirExprKind::Load;
  expr->loc = loc;
  expr->type = Type::intType();
  expr->address = std::move(address);
  return expr;
}

MirStmtPtr makeArrayStore(SourceLocation loc, const std::string& name, const Type& arrayType,
                          MirExprPtr index, MirExprPtr value) {
  auto stmt = std::make_unique<MirStmt>();
  stmt->kind = MirStmtKind::Store;
  stmt->loc = loc;
  stmt->address = std::make_unique<MirAddress>();
  stmt->address->loc = loc;
  stmt->address->name = name;
  stmt->address->type = arrayType;
  stmt->address->indices.push_back(std::move(index));
  stmt->expr = std::move(value);
  return stmt;
}

MirStmtPtr makeMemoLocal(SourceLocation loc, const std::string& name, MirExprPtr value) {
  auto stmt = std::make_unique<MirStmt>();
  stmt->kind = MirStmtKind::Local;
  stmt->loc = loc;
  stmt->local.loc = loc;
  stmt->local.name = name;
  stmt->local.type = Type::intType();
  stmt->local.init = std::make_unique<MirInit>();
  stmt->local.init->kind = MirInitKind::Expr;
  stmt->local.init->loc = loc;
  stmt->local.init->expr = std::move(value);
  return stmt;
}

MirStmtPtr makeMemoBlock(SourceLocation loc) {
  auto stmt = std::make_unique<MirStmt>();
  stmt->kind = MirStmtKind::Block;
  stmt->loc = loc;
  return stmt;
}

MirStmtPtr makeMemoIf(SourceLocation loc, MirExprPtr condition, MirStmtPtr thenStmt) {
  auto stmt = std::make_unique<MirStmt>();
  stmt->kind = MirStmtKind::If;
  stmt->loc = loc;
  stmt->condition = std::move(condition);
  stmt->thenStmt = std::move(thenStmt);
  return stmt;
}

MirExprPtr memoAnd(SourceLocation loc, MirExprPtr lhs, MirExprPtr rhs) {
  return makeBinaryExpr(loc, "&&", std::move(lhs), std::move(rhs));
}

void rewriteMemoReturns(MirStmtPtr& stmt, const Type& tableType, const std::string& slotName,
                        const std::string& reservedName, const std::string& validTable,
                        const std::string& valueTable, const std::string& depthGlobal,
                        const std::string& resultPrefix, std::size_t& nextResult) {
  if (!stmt) return;
  if (stmt->kind == MirStmtKind::Return && stmt->expr) {
    SourceLocation loc = stmt->loc;
    std::string resultName = resultPrefix + "_result_" + std::to_string(nextResult++);
    auto replacement = makeMemoBlock(loc);
    replacement->statements.push_back(makeMemoLocal(loc, resultName, std::move(stmt->expr)));

    auto commit = makeMemoBlock(loc);
    commit->statements.push_back(makeArrayStore(
        loc, valueTable, tableType, makeScalarLoad(loc, slotName, Type::intType()),
        makeScalarLoad(loc, resultName, Type::intType())));
    commit->statements.push_back(makeArrayStore(
        loc, validTable, tableType, makeScalarLoad(loc, slotName, Type::intType()),
        makeIntConst(loc, 1)));
    replacement->statements.push_back(makeMemoIf(
        loc, makeBinaryExpr(loc, "!=", makeScalarLoad(loc, reservedName, Type::intType()),
                            makeIntConst(loc, 0)),
        std::move(commit)));
    replacement->statements.push_back(makeScalarStore(
        loc, depthGlobal, Type::intType(),
        makeBinaryExpr(loc, "-", makeScalarLoad(loc, depthGlobal, Type::intType()),
                       makeIntConst(loc, 1))));

    auto returned = std::make_unique<MirStmt>();
    returned->kind = MirStmtKind::Return;
    returned->loc = loc;
    returned->expr = makeScalarLoad(loc, resultName, Type::intType());
    replacement->statements.push_back(std::move(returned));
    replacement->metadata["memoize"] = "commit";
    stmt = std::move(replacement);
    return;
  }
  rewriteMemoReturns(stmt->thenStmt, tableType, slotName, reservedName, validTable,
                     valueTable, depthGlobal, resultPrefix, nextResult);
  rewriteMemoReturns(stmt->elseStmt, tableType, slotName, reservedName, validTable,
                     valueTable, depthGlobal, resultPrefix, nextResult);
  rewriteMemoReturns(stmt->body, tableType, slotName, reservedName, validTable, valueTable,
                     depthGlobal, resultPrefix, nextResult);
  for (MirStmtPtr& child : stmt->statements) {
    rewriteMemoReturns(child, tableType, slotName, reservedName, validTable, valueTable,
                       depthGlobal, resultPrefix, nextResult);
  }
}

std::string uniqueMemoPrefix(const MirModule& module, const MirFunction& target) {
  std::set<std::string> names;
  for (const MirDecl& global : module.globals) names.insert(global.name);
  for (const MirFunction& function : module.functions) names.insert(function.name);
  for (const ParameterInfo& parameter : target.params) names.insert(parameter.name);
  if (target.body) collectDeclaredNames(*target.body, names);
  std::string base = "__mc_memo_" + target.name;
  std::string candidate = base;
  for (std::size_t suffix = 0;; ++suffix) {
    bool clashes = std::any_of(names.begin(), names.end(), [&](const std::string& name) {
      return name == candidate || name.rfind(candidate + "_", 0) == 0;
    });
    if (!clashes) break;
    candidate = base + "_" + std::to_string(suffix + 1);
  }
  return candidate;
}

void addMemoGlobal(MirModule& module, SourceLocation loc, const std::string& name,
                   const Type& tableType) {
  MirDecl global;
  global.loc = loc;
  global.name = name;
  global.type = tableType;
  global.metadata["memoize"] = "cache";
  module.globals.push_back(std::move(global));
}

bool memoizeRecursiveFunction(MirModule& module, MirFunction& function,
                              const std::vector<const MirExpr*>& recursiveCalls,
                              std::int64_t tableSize) {
  SourceLocation loc = function.loc;
  Type tableType = Type::intType();
  tableType.dims.push_back(tableSize);
  std::string prefix = uniqueMemoPrefix(module, function);
  std::string validTable = prefix + "_valid";
  std::string tagTable = prefix + "_tag";
  std::string valueTable = prefix + "_value";
  std::string depthGlobal = prefix + "_depth";
  std::string generationGlobal = prefix + "_generation";
  std::vector<std::string> keyTables;
  for (std::size_t i = 0; i < function.params.size(); ++i) {
    keyTables.push_back(prefix + "_key" + std::to_string(i));
  }
  addMemoGlobal(module, loc, validTable, tableType);
  addMemoGlobal(module, loc, tagTable, tableType);
  addMemoGlobal(module, loc, valueTable, tableType);
  for (const std::string& key : keyTables) addMemoGlobal(module, loc, key, tableType);
  addMemoGlobal(module, loc, depthGlobal, Type::intType());
  addMemoGlobal(module, loc, generationGlobal, Type::intType());

  std::string hashName = prefix + "_hash";
  std::string slotName = prefix + "_slot";
  std::string probeName = prefix + "_probe";
  std::string reservedName = prefix + "_reserved";
  std::string rootName = prefix + "_root";
  std::string clearName = prefix + "_clear";

  std::size_t nextResult = 0;
  rewriteMemoReturns(function.body, tableType, slotName, reservedName, validTable,
                     valueTable, depthGlobal, prefix, nextResult);

  auto outer = makeMemoBlock(loc);
  outer->statements.push_back(makeMemoLocal(
      loc, rootName,
      makeBinaryExpr(loc, "==", makeScalarLoad(loc, depthGlobal, Type::intType()),
                     makeIntConst(loc, 0))));

  auto startGeneration = makeMemoBlock(loc);
  auto resetGeneration = makeMemoBlock(loc);
  resetGeneration->statements.push_back(
      makeMemoLocal(loc, clearName, makeIntConst(loc, 0)));
  auto clearLoop = std::make_unique<MirStmt>();
  clearLoop->kind = MirStmtKind::While;
  clearLoop->loc = loc;
  clearLoop->condition = makeBinaryExpr(
      loc, "<", makeScalarLoad(loc, clearName, Type::intType()),
      makeIntConst(loc, tableSize));
  auto clearBody = makeMemoBlock(loc);
  clearBody->statements.push_back(makeArrayStore(
      loc, tagTable, tableType, makeScalarLoad(loc, clearName, Type::intType()),
      makeIntConst(loc, 0)));
  clearBody->statements.push_back(makeScalarStore(
      loc, clearName, Type::intType(),
      makeBinaryExpr(loc, "+", makeScalarLoad(loc, clearName, Type::intType()),
                     makeIntConst(loc, 1))));
  clearLoop->body = std::move(clearBody);
  clearLoop->metadata["memoize"] = "generation_wrap_clear";
  resetGeneration->statements.push_back(std::move(clearLoop));
  resetGeneration->statements.push_back(makeScalarStore(
      loc, generationGlobal, Type::intType(), makeIntConst(loc, 1)));

  auto incrementGeneration = makeMemoBlock(loc);
  incrementGeneration->statements.push_back(makeScalarStore(
      loc, generationGlobal, Type::intType(),
      makeBinaryExpr(loc, "+", makeScalarLoad(loc, generationGlobal, Type::intType()),
                     makeIntConst(loc, 1))));
  auto generationLimit = std::make_unique<MirStmt>();
  generationLimit->kind = MirStmtKind::If;
  generationLimit->loc = loc;
  generationLimit->condition = makeBinaryExpr(
      loc, "==", makeScalarLoad(loc, generationGlobal, Type::intType()),
      makeIntConst(loc, std::numeric_limits<std::int32_t>::max()));
  generationLimit->thenStmt = std::move(resetGeneration);
  generationLimit->elseStmt = std::move(incrementGeneration);
  startGeneration->statements.push_back(std::move(generationLimit));
  outer->statements.push_back(makeMemoIf(
      loc, makeBinaryExpr(loc, "!=", makeScalarLoad(loc, rootName, Type::intType()),
                          makeIntConst(loc, 0)),
      std::move(startGeneration)));
  outer->statements.push_back(makeScalarStore(
      loc, depthGlobal, Type::intType(),
      makeBinaryExpr(loc, "+", makeScalarLoad(loc, depthGlobal, Type::intType()),
                     makeIntConst(loc, 1))));

  MirExprPtr hash = makeIntConst(loc, -2128831035);
  for (const ParameterInfo& parameter : function.params) {
    hash = makeBinaryExpr(
        loc, "*",
        makeBinaryExpr(loc, "^", std::move(hash),
                       makeScalarLoad(loc, parameter.name, parameter.type)),
        makeIntConst(loc, 16777619));
  }
  outer->statements.push_back(makeMemoLocal(loc, hashName, std::move(hash)));
  outer->statements.push_back(makeMemoLocal(
      loc, slotName,
      makeBinaryExpr(loc, "&", makeScalarLoad(loc, hashName, Type::intType()),
                     makeIntConst(loc, tableSize - 1))));
  outer->statements.push_back(makeMemoLocal(loc, probeName, makeIntConst(loc, 0)));
  outer->statements.push_back(makeMemoLocal(loc, reservedName, makeIntConst(loc, 0)));

  auto loop = std::make_unique<MirStmt>();
  loop->kind = MirStmtKind::While;
  loop->loc = loc;
  loop->condition = makeBinaryExpr(
      loc, "<", makeScalarLoad(loc, probeName, Type::intType()),
      makeIntConst(loc, kMemoMaxProbes));
  auto loopBody = makeMemoBlock(loc);

  auto reserve = makeMemoBlock(loc);
  reserve->statements.push_back(makeArrayStore(
      loc, tagTable, tableType, makeScalarLoad(loc, slotName, Type::intType()),
      makeScalarLoad(loc, generationGlobal, Type::intType())));
  for (std::size_t i = 0; i < function.params.size(); ++i) {
    reserve->statements.push_back(makeArrayStore(
        loc, keyTables[i], tableType, makeScalarLoad(loc, slotName, Type::intType()),
        makeScalarLoad(loc, function.params[i].name, function.params[i].type)));
  }
  reserve->statements.push_back(makeArrayStore(
      loc, validTable, tableType, makeScalarLoad(loc, slotName, Type::intType()),
      makeIntConst(loc, 2)));
  reserve->statements.push_back(
      makeScalarStore(loc, reservedName, Type::intType(), makeIntConst(loc, 1)));
  auto reserveBreak = std::make_unique<MirStmt>();
  reserveBreak->kind = MirStmtKind::Break;
  reserveBreak->loc = loc;
  reserve->statements.push_back(std::move(reserveBreak));
  MirExprPtr slotFromOlderGeneration = makeBinaryExpr(
      loc, "!=",
      makeArrayLoad(loc, tagTable, tableType,
                    makeScalarLoad(loc, slotName, Type::intType())),
      makeScalarLoad(loc, generationGlobal, Type::intType()));
  MirExprPtr slotUnused = makeBinaryExpr(
      loc, "==",
      makeArrayLoad(loc, validTable, tableType,
                    makeScalarLoad(loc, slotName, Type::intType())),
      makeIntConst(loc, 0));
  loopBody->statements.push_back(makeMemoIf(
      loc, makeBinaryExpr(loc, "||", std::move(slotFromOlderGeneration),
                          std::move(slotUnused)),
      std::move(reserve)));

  MirExprPtr cacheHit = memoAnd(
      loc,
      makeBinaryExpr(loc, "==",
                     makeArrayLoad(loc, tagTable, tableType,
                                   makeScalarLoad(loc, slotName, Type::intType())),
                     makeScalarLoad(loc, generationGlobal, Type::intType())),
      makeBinaryExpr(loc, "==",
                     makeArrayLoad(loc, validTable, tableType,
                                   makeScalarLoad(loc, slotName, Type::intType())),
                     makeIntConst(loc, 1)));
  for (std::size_t i = 0; i < function.params.size(); ++i) {
    cacheHit = memoAnd(
        loc, std::move(cacheHit),
        makeBinaryExpr(
            loc, "==",
            makeArrayLoad(loc, keyTables[i], tableType,
                          makeScalarLoad(loc, slotName, Type::intType())),
            makeScalarLoad(loc, function.params[i].name, function.params[i].type)));
  }
  auto cachedReturnBlock = makeMemoBlock(loc);
  std::string cachedName = prefix + "_cached";
  cachedReturnBlock->statements.push_back(makeMemoLocal(
      loc, cachedName,
      makeArrayLoad(loc, valueTable, tableType,
                    makeScalarLoad(loc, slotName, Type::intType()))));
  cachedReturnBlock->statements.push_back(makeScalarStore(
      loc, depthGlobal, Type::intType(),
      makeBinaryExpr(loc, "-", makeScalarLoad(loc, depthGlobal, Type::intType()),
                     makeIntConst(loc, 1))));
  auto cachedReturn = std::make_unique<MirStmt>();
  cachedReturn->kind = MirStmtKind::Return;
  cachedReturn->loc = loc;
  cachedReturn->expr = makeScalarLoad(loc, cachedName, Type::intType());
  cachedReturnBlock->statements.push_back(std::move(cachedReturn));
  loopBody->statements.push_back(
      makeMemoIf(loc, std::move(cacheHit), std::move(cachedReturnBlock)));
  loopBody->statements.push_back(makeScalarStore(
      loc, slotName, Type::intType(),
      makeBinaryExpr(
          loc, "&",
          makeBinaryExpr(loc, "+", makeScalarLoad(loc, slotName, Type::intType()),
                         makeIntConst(loc, 1)),
          makeIntConst(loc, tableSize - 1))));
  loopBody->statements.push_back(makeScalarStore(
      loc, probeName, Type::intType(),
      makeBinaryExpr(loc, "+", makeScalarLoad(loc, probeName, Type::intType()),
                     makeIntConst(loc, 1))));
  loop->body = std::move(loopBody);
  loop->metadata["memoize"] = "lookup";
  outer->statements.push_back(std::move(loop));
  outer->statements.push_back(std::move(function.body));
  outer->metadata["memoize"] = "bounded_open_addressing";
  function.body = std::move(outer);
  function.metadata["memoize"] = "pure_recursive";
  function.metadata["memo_cache_scope"] = "dynamic_outermost_invocation";
  function.metadata["memo_table_size"] = std::to_string(tableSize);
  function.metadata["memo_recursive_calls"] = std::to_string(recursiveCalls.size());
  return true;
}


}  // namespace mc::mir_detail
