#include "mir_pass_support.h"

#include "parallel_config.h"

namespace mc::mir_detail {
namespace {

struct FusionRoles {
  MirStmt* innerLocal = nullptr;
  MirStmt* parallel = nullptr;
  MirStmt* latch = nullptr;
  bool invalid = false;
};

void collectLocalScalarNames(const MirStmt& stmt,
                             std::set<std::string>& names) {
  if (stmt.kind == MirStmtKind::Local && stmt.local.type.isScalar()) {
    names.insert(stmt.local.name);
  }
  if (stmt.thenStmt) collectLocalScalarNames(*stmt.thenStmt, names);
  if (stmt.elseStmt) collectLocalScalarNames(*stmt.elseStmt, names);
  if (stmt.body) collectLocalScalarNames(*stmt.body, names);
  for (const MirStmtPtr& child : stmt.statements) {
    collectLocalScalarNames(*child, names);
  }
}

void collectFusionRoles(MirStmt& stmt, const std::string& outer,
                        FusionRoles& roles) {
  if (roles.invalid || stmt.kind == MirStmtKind::Nop) return;
  if (stmt.kind == MirStmtKind::Block) {
    for (MirStmtPtr& child : stmt.statements) {
      collectFusionRoles(*child, outer, roles);
    }
    return;
  }
  if (stmt.kind == MirStmtKind::Local && stmt.local.type.isScalar() &&
      stmt.local.init && stmt.local.init->kind == MirInitKind::Expr &&
      stmt.local.init->expr) {
    if (roles.innerLocal) {
      roles.invalid = true;
    } else {
      roles.innerLocal = &stmt;
    }
    return;
  }
  if (stmt.kind == MirStmtKind::ParallelFor) {
    if (roles.parallel) {
      roles.invalid = true;
    } else {
      roles.parallel = &stmt;
    }
    return;
  }
  if (stmt.kind == MirStmtKind::Store &&
      isScalarAddressOf(stmt.address.get(), outer) &&
      matchCommutativeLoadConstBinary(stmt.expr.get(), "+", outer, 1)) {
    if (roles.latch) {
      roles.invalid = true;
    } else {
      roles.latch = &stmt;
    }
    return;
  }
  roles.invalid = true;
}

MirExprPtr makeSelect(SourceLocation loc, MirExprPtr condition,
                      MirExprPtr trueValue, MirExprPtr falseValue) {
  auto select = std::make_unique<MirExpr>();
  select->kind = MirExprKind::Select;
  select->loc = loc;
  select->type = Type::intType();
  select->operands.push_back(std::move(condition));
  select->operands.push_back(std::move(trueValue));
  select->operands.push_back(std::move(falseValue));
  return select;
}

MirExprPtr makeCall(SourceLocation loc, const std::string& callee,
                    std::vector<MirExprPtr> arguments) {
  auto call = std::make_unique<MirExpr>();
  call->kind = MirExprKind::Call;
  call->loc = loc;
  call->type = Type::intType();
  call->callee = callee;
  call->operands = std::move(arguments);
  return call;
}

MirStmtPtr makeEval(SourceLocation loc, MirExprPtr expression) {
  auto eval = std::make_unique<MirStmt>();
  eval->kind = MirStmtKind::Eval;
  eval->loc = loc;
  eval->expr = std::move(expression);
  return eval;
}

MirStmtPtr makeReturnZero(SourceLocation loc) {
  auto returned = std::make_unique<MirStmt>();
  returned->kind = MirStmtKind::Return;
  returned->loc = loc;
  returned->expr = makeIntConst(loc, 0);
  return returned;
}

std::string freshName(std::set<std::string>& names,
                      const std::string& stem) {
  std::string result = stem;
  while (names.find(result) != names.end()) result += '_';
  names.insert(result);
  return result;
}

bool expressionReadsAny(const MirExpr& expression,
                        const std::set<std::string>& names) {
  std::set<std::string> reads;
  collectExprReads(expression, reads);
  for (const std::string& name : names) {
    if (reads.find(name) != reads.end()) return true;
  }
  return false;
}

MirExprPtr makeChunkBoundary(SourceLocation loc, const std::string& lower,
                             const std::string& upper,
                             const std::string& thread, bool next) {
  MirExprPtr trip = makeBinaryExpr(
      loc, "-", makeScalarLoad(loc, upper, Type::intType()),
      makeScalarLoad(loc, lower, Type::intType()));
  MirExprPtr quotient =
      makeBinaryExpr(loc, "/", cloneMirExpr(*trip),
                     makeIntConst(loc, kParallelThreadCount));
  MirExprPtr remainder =
      makeBinaryExpr(loc, "%", std::move(trip),
                     makeIntConst(loc, kParallelThreadCount));
  MirExprPtr index = makeScalarLoad(loc, thread, Type::intType());
  if (next) {
    index = makeBinaryExpr(loc, "+", std::move(index), makeIntConst(loc, 1));
  }
  MirExprPtr limited = makeSelect(
      loc, makeBinaryExpr(loc, "<", cloneMirExpr(*index),
                          cloneMirExpr(*remainder)),
      cloneMirExpr(*index), std::move(remainder));
  return makeBinaryExpr(
      loc, "+",
      makeBinaryExpr(
          loc, "+", makeScalarLoad(loc, lower, Type::intType()),
          makeBinaryExpr(loc, "*", std::move(index), std::move(quotient))),
      std::move(limited));
}

std::vector<MirExprPtr> makeInnerCallArguments(
    SourceLocation loc, const std::string& originalWorker,
    const std::string& innerLower, const std::string& innerUpper,
    const std::string& outer, const std::string& thread,
    const std::vector<ParameterInfo>& forwarded,
    std::size_t dynamicOuterCapture, bool parallel) {
  std::vector<MirExprPtr> arguments;
  if (parallel) {
    arguments.push_back(
        makeChunkBoundary(loc, innerLower, innerUpper, thread, false));
    arguments.push_back(
        makeChunkBoundary(loc, innerLower, innerUpper, thread, true));
  } else {
    arguments.push_back(
        makeScalarLoad(loc, innerLower, Type::intType()));
    arguments.push_back(
        makeScalarLoad(loc, innerUpper, Type::intType()));
  }
  for (std::size_t index = 0; index < forwarded.size(); ++index) {
    if (index == dynamicOuterCapture) {
      arguments.push_back(makeScalarLoad(loc, outer, Type::intType()));
    } else {
      arguments.push_back(makeCapturedValue(loc, forwarded[index]));
    }
  }
  (void)originalWorker;
  return arguments;
}

MirStmtPtr makePersistentLoop(
    SourceLocation loc, const std::string& originalWorker,
    const std::string& outer, const std::string& outerLower,
    const std::string& outerUpper, const std::string& innerLower,
    const std::string& innerUpper, const std::string& thread,
    const std::vector<ParameterInfo>& forwarded,
    std::size_t dynamicOuterCapture, bool parallel, bool barrier) {
  auto block = std::make_unique<MirStmt>();
  block->kind = MirStmtKind::Block;
  block->loc = loc;
  block->statements.push_back(makeInitializedScalarLocal(
      loc, outer, Type::intType(),
      makeScalarLoad(loc, outerLower, Type::intType())));

  auto loop = std::make_unique<MirStmt>();
  loop->kind = MirStmtKind::While;
  loop->loc = loc;
  loop->condition = makeBinaryExpr(
      loc, "<", makeScalarLoad(loc, outer, Type::intType()),
      makeScalarLoad(loc, outerUpper, Type::intType()));
  loop->metadata["canonical"] = "true";
  loop->metadata["induction"] = outer;
  loop->metadata["lower"] = outerLower;
  loop->metadata["upper"] = outerUpper;
  loop->metadata["step"] = "1";
  loop->metadata["bound_op"] = "<";
  loop->metadata["persistent_parallel_outer"] =
      parallel ? (barrier ? "barrier" : "partition_independent")
               : "sequential_fallback";
  loop->body = std::make_unique<MirStmt>();
  loop->body->kind = MirStmtKind::Block;
  loop->body->loc = loc;
  loop->body->statements.push_back(makeEval(
      loc, makeCall(loc, originalWorker,
                    makeInnerCallArguments(
                        loc, originalWorker, innerLower, innerUpper, outer,
                        thread, forwarded, dynamicOuterCapture, parallel))));
  if (parallel && barrier) {
    loop->body->statements.push_back(makeEval(
        loc, makeCall(loc, "__macrohard_parallel_barrier", {})));
  }
  loop->body->statements.push_back(makeScalarStore(
      loc, outer, Type::intType(),
      makeBinaryExpr(loc, "+", makeScalarLoad(loc, outer, Type::intType()),
                     makeIntConst(loc, 1))));
  block->statements.push_back(std::move(loop));
  return block;
}

MirFunction makePersistentWorker(
    SourceLocation loc, const std::string& name,
    const std::string& originalWorker,
    const std::vector<ParameterInfo>& captures,
    const std::vector<ParameterInfo>& forwarded,
    std::size_t dynamicOuterCapture, bool barrier,
    std::set<std::string>& names) {
  MirFunction worker;
  worker.loc = loc;
  worker.name = name;
  worker.returnType = Type::intType();
  const std::string begin = freshName(names, "__macrohard_persistent_begin");
  const std::string end = freshName(names, "__macrohard_persistent_end");
  worker.params.push_back({begin, Type::intType()});
  worker.params.push_back({end, Type::intType()});
  worker.params.insert(worker.params.end(), captures.begin(), captures.end());
  worker.metadata["parallel_worker"] = "true";
  worker.metadata["persistent_parallel_worker"] =
      barrier ? "ordered-outer-barrier-v1"
              : "partition-independent-v1";
  worker.metadata["persistent_outer_lower"] = "proven-zero";

  const std::string outer =
      freshName(names, "__macrohard_persistent_outer");
  const std::string thread =
      freshName(names, "__macrohard_persistent_thread");
  const std::string& outerLower = captures[0].name;
  const std::string& outerUpper = captures[1].name;
  const std::string& innerLower = captures[2].name;
  const std::string& innerUpper = captures[3].name;

  worker.body = std::make_unique<MirStmt>();
  worker.body->kind = MirStmtKind::Block;
  worker.body->loc = loc;
  worker.body->statements.push_back(makeInitializedScalarLocal(
      loc, thread, Type::intType(),
      makeScalarLoad(loc, begin, Type::intType())));

  auto mode = std::make_unique<MirStmt>();
  mode->kind = MirStmtKind::If;
  mode->loc = loc;
  mode->condition = makeBinaryExpr(
      loc, "==",
      makeBinaryExpr(loc, "-", makeScalarLoad(loc, end, Type::intType()),
                     makeScalarLoad(loc, begin, Type::intType())),
      makeIntConst(loc, 1));
  mode->thenStmt = makePersistentLoop(
      loc, originalWorker, outer, outerLower, outerUpper, innerLower,
      innerUpper, thread, forwarded, dynamicOuterCapture, true, barrier);
  mode->elseStmt = makePersistentLoop(
      loc, originalWorker, outer, outerLower, outerUpper, innerLower,
      innerUpper, thread, forwarded, dynamicOuterCapture, false, false);
  worker.body->statements.push_back(std::move(mode));
  worker.body->statements.push_back(makeReturnZero(loc));
  return worker;
}

bool findWorkerWrites(const MirFunction& worker,
                      std::set<std::string>& writes) {
  if (!worker.body) return false;
  std::set<std::string> reads;
  collectStmtReadsWrites(*worker.body, reads, writes);
  return true;
}

const MirStmt* findReachingZeroDefinition(const MirStmt& block,
                                          std::size_t loopPosition,
                                          const std::string& name) {
  if (block.kind != MirStmtKind::Block) return nullptr;
  for (std::size_t position = loopPosition; position > 0; --position) {
    const MirStmt& statement = *block.statements[position - 1];
    if (statement.kind == MirStmtKind::Local &&
        statement.local.name == name) {
      return scalarZeroDefinition(statement, name) ? &statement : nullptr;
    }
    if (stmtStoresScalarName(statement, name)) {
      return scalarZeroDefinition(statement, name) ? &statement : nullptr;
    }
  }
  return nullptr;
}

bool fuseOuterLoop(MirStmtPtr& loopPtr, const MirStmt& initialization,
                   const std::unordered_map<std::string, MirFunction*>& functions,
                   const std::unordered_map<std::string, std::set<std::string>>&
                       distinctArrayParameters,
                   std::set<std::string>& names,
                   std::vector<MirFunction>& generated,
                   std::size_t& nextWorker,
                   bool requirePartitionProof) {
  if (!loopPtr || loopPtr->kind != MirStmtKind::While || !loopPtr->body ||
      loopPtr->body->kind != MirStmtKind::Block ||
      loopPtr->metadata["canonical"] != "true" ||
      loopPtr->metadata["step"] != "1" ||
      loopPtr->metadata["bound_op"] != "<" || !loopPtr->condition ||
      loopPtr->condition->kind != MirExprKind::Binary ||
      loopPtr->condition->op != "<" ||
      loopPtr->condition->operands.size() != 2) {
    return false;
  }
  const std::string outer = loopPtr->metadata["induction"];
  if (outer.empty() || !scalarZeroDefinition(initialization, outer) ||
      !isLoadOf(loopPtr->condition->operands[0].get(), outer) ||
      exprHasSideEffects(*loopPtr->condition->operands[1]) ||
      exprReadsName(loopPtr->condition->operands[1].get(), outer)) {
    return false;
  }

  FusionRoles roles;
  collectFusionRoles(*loopPtr->body, outer, roles);
  if (roles.invalid || !roles.innerLocal || !roles.parallel || !roles.latch ||
      roles.innerLocal->local.type.scalar != ScalarKind::Int ||
      !roles.innerLocal->local.type.dims.empty() ||
      !isIntegerConstant(roles.innerLocal->local.init->expr.get(), 0)) {
    return false;
  }
  MirStmt& parallel = *roles.parallel;
  const std::string inner = parallel.metadata["induction"];
  if (parallel.metadata["parallel_outlined"] != "true" ||
      !parallel.metadata["parallel_reduction_op"].empty() ||
      parallel.address || parallel.condition || inner.empty() ||
      roles.innerLocal->local.name != inner || !parallel.expr ||
      !parallel.secondaryExpr || !isLoadOf(parallel.expr.get(), inner) ||
      exprHasSideEffects(*parallel.secondaryExpr) ||
      expressionReadsAny(*parallel.secondaryExpr, {outer, inner}) ||
      parallel.operands.size() != parallel.captures.size()) {
    return false;
  }

  auto workerName = parallel.metadata.find("worker");
  if (workerName == parallel.metadata.end()) return false;
  auto worker = functions.find(workerName->second);
  if (worker == functions.end()) return false;
  static const std::set<std::string> noDistinctParameters;
  auto distinct = distinctArrayParameters.find(worker->second->name);
  const bool partitionPreserving =
      !worker->second->params.empty() &&
      provePartitionPreservingWorker(*worker->second,
                                     worker->second->params.front().name,
                                     distinct == distinctArrayParameters.end()
                                         ? noDistinctParameters
                                         : distinct->second);
  if (requirePartitionProof && !partitionPreserving) return false;
  std::set<std::string> workerWrites;
  if (!findWorkerWrites(*worker->second, workerWrites)) return false;

  std::size_t dynamicOuterCapture = parallel.operands.size();
  for (std::size_t index = 0; index < parallel.operands.size(); ++index) {
    const MirExpr& operand = *parallel.operands[index];
    if (isLoadOf(&operand, outer)) {
      if (dynamicOuterCapture != parallel.operands.size() ||
          parallel.captures[index].type.scalar != ScalarKind::Int ||
          !parallel.captures[index].type.dims.empty()) {
        return false;
      }
      dynamicOuterCapture = index;
      continue;
    }
    if (exprHasSideEffects(operand) ||
        expressionReadsAny(operand, {outer, inner})) {
      return false;
    }
    if (parallel.captures[index].type.isScalar()) {
      std::set<std::string> reads;
      collectExprReads(operand, reads);
      for (const std::string& read : reads) {
        if (workerWrites.find(read) != workerWrites.end()) return false;
      }
    }
  }
  if (dynamicOuterCapture == parallel.operands.size()) return false;

  std::set<std::string> invariantReads;
  collectExprReads(*loopPtr->condition->operands[1], invariantReads);
  collectExprReads(*parallel.secondaryExpr, invariantReads);
  for (const std::string& read : invariantReads) {
    if (workerWrites.find(read) != workerWrites.end()) return false;
  }

  std::vector<ParameterInfo> captures;
  std::vector<MirExprPtr> operands;
  auto addCapture = [&](const std::string& stem, const Type& type,
                        MirExprPtr operand) {
    captures.push_back({freshName(names, stem), type});
    operands.push_back(std::move(operand));
  };
  addCapture("__macrohard_outer_lower", Type::intType(),
             makeScalarLoad(loopPtr->loc, outer, Type::intType()));
  addCapture("__macrohard_outer_upper", Type::intType(),
             cloneMirExpr(*loopPtr->condition->operands[1]));
  addCapture("__macrohard_inner_lower", Type::intType(),
             cloneMirExpr(*roles.innerLocal->local.init->expr));
  addCapture("__macrohard_inner_upper", Type::intType(),
             cloneMirExpr(*parallel.secondaryExpr));

  std::vector<ParameterInfo> forwarded;
  forwarded.reserve(parallel.captures.size());
  for (std::size_t index = 0; index < parallel.captures.size(); ++index) {
    ParameterInfo forwardedCapture = parallel.captures[index];
    if (index != dynamicOuterCapture) {
      addCapture("__macrohard_forward_" + std::to_string(index),
                 forwardedCapture.type,
                 cloneMirExpr(*parallel.operands[index]));
      forwardedCapture.name = captures.back().name;
    } else {
      forwardedCapture.name = outer;
    }
    forwarded.push_back(std::move(forwardedCapture));
  }

  std::size_t gprs = 2;
  std::size_t fprs = 0;
  for (const ParameterInfo& capture : captures) {
    if (capture.type.scalar == ScalarKind::Float && capture.type.dims.empty()) {
      ++fprs;
    } else {
      ++gprs;
    }
  }
  if (gprs > 8 || fprs > 8) return false;

  const std::string workerStem = partitionPreserving
                                     ? "__macrohard_partition_worker_"
                                     : "__macrohard_persistent_worker_";
  const std::string persistentName =
      freshName(names, workerStem + std::to_string(nextWorker++));
  generated.push_back(makePersistentWorker(
      loopPtr->loc, persistentName, workerName->second, captures, forwarded,
      dynamicOuterCapture, !partitionPreserving, names));

  auto persistent = std::make_unique<MirStmt>();
  persistent->kind = MirStmtKind::ParallelFor;
  persistent->loc = loopPtr->loc;
  persistent->expr = makeIntConst(loopPtr->loc, 0);
  persistent->secondaryExpr =
      makeIntConst(loopPtr->loc, kParallelThreadCount);
  persistent->captures = captures;
  persistent->operands = std::move(operands);
  persistent->metadata["worker"] = persistentName;
  persistent->metadata["induction"] = outer;
  persistent->metadata["parallel_min_trip"] = "1";
  persistent->metadata["parallel_outlined"] = "true";
  persistent->metadata["parallel_persistent"] =
      partitionPreserving ? "partition-independent-v1"
                          : "ordered-outer-barrier-v1";

  auto fast = std::make_unique<MirStmt>();
  fast->kind = MirStmtKind::Block;
  fast->loc = loopPtr->loc;
  fast->statements.push_back(std::move(persistent));
  fast->statements.push_back(makeScalarStore(
      loopPtr->loc, outer, Type::intType(),
      cloneMirExpr(*loopPtr->condition->operands[1])));

  auto version = std::make_unique<MirStmt>();
  version->kind = MirStmtKind::If;
  version->loc = loopPtr->loc;
  version->condition = makeBinaryExpr(
      loopPtr->loc, "&&",
      makeBinaryExpr(loopPtr->loc, ">",
                     cloneMirExpr(*loopPtr->condition->operands[1]),
                     makeIntConst(loopPtr->loc, 1)),
      makeBinaryExpr(loopPtr->loc, ">",
                     cloneMirExpr(*parallel.secondaryExpr),
                     makeIntConst(loopPtr->loc, 63)));
  version->thenStmt = std::move(fast);
  version->elseStmt = cloneMirStmt(*loopPtr);
  version->metadata["persistent_parallel_fusion"] =
      partitionPreserving ? "partition-independent-v1"
                          : "ordered-outer-barrier-v1";
  loopPtr = std::move(version);
  return true;
}

bool fuseInBlock(MirStmt& stmt,
                 const std::unordered_map<std::string, MirFunction*>& functions,
                 const std::unordered_map<std::string, std::set<std::string>>&
                     distinctArrayParameters,
                 const std::set<std::string>& localScalars,
                 std::set<std::string>& names,
                 std::vector<MirFunction>& generated,
                 std::size_t& nextWorker,
                 bool requirePartitionProof) {
  bool changed = false;
  if (stmt.kind == MirStmtKind::Block) {
    for (std::size_t index = 0; index < stmt.statements.size(); ++index) {
      MirStmt& candidate = *stmt.statements[index];
      if (candidate.kind == MirStmtKind::While) {
        auto induction = candidate.metadata.find("induction");
        if (induction != candidate.metadata.end() &&
            localScalars.find(induction->second) != localScalars.end()) {
          const MirStmt* initialization =
              findReachingZeroDefinition(stmt, index, induction->second);
          if (initialization) {
            changed |= fuseOuterLoop(
                stmt.statements[index], *initialization, functions,
                distinctArrayParameters, names, generated, nextWorker,
                requirePartitionProof);
          }
        }
      }
      changed |= fuseInBlock(*stmt.statements[index], functions,
                             distinctArrayParameters, localScalars, names,
                             generated, nextWorker, requirePartitionProof);
    }
  }
  if (stmt.thenStmt) {
    changed |= fuseInBlock(*stmt.thenStmt, functions, distinctArrayParameters,
                           localScalars, names, generated,
                           nextWorker, requirePartitionProof);
  }
  if (stmt.elseStmt) {
    changed |= fuseInBlock(*stmt.elseStmt, functions, distinctArrayParameters,
                           localScalars, names, generated,
                           nextWorker, requirePartitionProof);
  }
  if (stmt.body) {
    changed |= fuseInBlock(*stmt.body, functions, distinctArrayParameters,
                           localScalars, names, generated,
                           nextWorker, requirePartitionProof);
  }
  return changed;
}

class PersistentParallelFusionPass final : public MirPass {
 public:
  std::string name() const override {
    return "persistent-parallel-fusion";
  }

  bool run(MirModule& module) override {
    const auto distinctArrayParameters =
        computeDistinctArrayParameterPairs(module);
    std::unordered_map<std::string, MirFunction*> functions;
    std::set<std::string> names;
    for (MirDecl& global : module.globals) names.insert(global.name);
    for (MirFunction& function : module.functions) {
      functions[function.name] = &function;
      names.insert(function.name);
      for (const ParameterInfo& parameter : function.params) {
        names.insert(parameter.name);
      }
      if (function.body) collectDeclaredNames(*function.body, names);
    }

    std::vector<MirFunction> generated;
    std::size_t nextWorker = 0;
    bool changed = false;
    const std::size_t sourceFunctions = module.functions.size();
    for (std::size_t index = 0; index < sourceFunctions; ++index) {
      MirFunction& function = module.functions[index];
      if (function.metadata["parallel_worker"] == "true" || !function.body) {
        continue;
      }
      std::set<std::string> localScalars;
      collectLocalScalarNames(*function.body, localScalars);
      changed |= fuseInBlock(*function.body, functions,
                             distinctArrayParameters, localScalars, names,
                             generated, nextWorker, false);
    }
    if (!changed) return false;

    bool hasBarrier = false;
    for (const FunctionInfo& external : module.externals) {
      hasBarrier |= external.name == "__macrohard_parallel_barrier";
    }
    if (!hasBarrier) {
      FunctionInfo barrier;
      barrier.name = "__macrohard_parallel_barrier";
      barrier.returnType = Type::intType();
      barrier.builtin = true;
      module.externals.push_back(std::move(barrier));
    }
    for (MirFunction& worker : generated) {
      module.functions.push_back(std::move(worker));
    }
    module.metadata["persistent_parallel_fusion"] =
        "ordered-outer-barrier-v1";
    return true;
  }
};

class PartitionedParallelFusionPass final : public MirPass {
 public:
  std::string name() const override {
    return "partitioned-parallel-fusion";
  }

  bool run(MirModule& module) override {
    const auto distinctArrayParameters =
        computeDistinctArrayParameterPairs(module);
    std::unordered_map<std::string, MirFunction*> functions;
    std::set<std::string> names;
    for (MirDecl& global : module.globals) names.insert(global.name);
    for (MirFunction& function : module.functions) {
      functions[function.name] = &function;
      names.insert(function.name);
      for (const ParameterInfo& parameter : function.params) {
        names.insert(parameter.name);
      }
      if (function.body) collectDeclaredNames(*function.body, names);
    }

    std::vector<MirFunction> generated;
    std::size_t nextWorker = 0;
    bool changed = false;
    const std::size_t sourceFunctions = module.functions.size();
    for (std::size_t index = 0; index < sourceFunctions; ++index) {
      MirFunction& function = module.functions[index];
      if (function.metadata["parallel_worker"] == "true" || !function.body) {
        continue;
      }
      std::set<std::string> localScalars;
      collectLocalScalarNames(*function.body, localScalars);
      changed |= fuseInBlock(*function.body, functions,
                             distinctArrayParameters, localScalars, names,
                             generated, nextWorker, true);
    }
    if (!changed) return false;

    for (MirFunction& worker : generated) {
      module.functions.push_back(std::move(worker));
    }
    module.metadata["partitioned_parallel_fusion"] =
        "partition-independent-v1";
    return true;
  }
};

}  // namespace

MC_DEFINE_MIR_PASS_FACTORY(PersistentParallelFusionPass)
MC_DEFINE_MIR_PASS_FACTORY(PartitionedParallelFusionPass)

}  // namespace mc::mir_detail
