#include "mir_pass_support.h"

namespace mc::mir_detail {

bool addressReadsName(const MirAddress& address, const std::string& name) {
  for (const MirExprPtr& index : address.indices) {
    if (exprReadsName(index.get(), name)) return true;
  }
  return false;
}

MirStmtPtr makeArrayElementStore(SourceLocation loc, const std::string& name,
                                 const Type& arrayType, MirExprPtr index,
                                 MirExprPtr value) {
  auto store = std::make_unique<MirStmt>();
  store->kind = MirStmtKind::Store;
  store->loc = loc;
  store->address = std::make_unique<MirAddress>();
  store->address->loc = loc;
  store->address->name = name;
  store->address->type = arrayType;
  store->address->indices.push_back(std::move(index));
  store->expr = std::move(value);
  return store;
}

MirExprPtr makeArrayElementLoad(SourceLocation loc, const std::string& name,
                                const Type& arrayType, const Type& elementType,
                                MirExprPtr index) {
  auto load = std::make_unique<MirExpr>();
  load->kind = MirExprKind::Load;
  load->loc = loc;
  load->type = elementType;
  load->address = std::make_unique<MirAddress>();
  load->address->loc = loc;
  load->address->name = name;
  load->address->type = arrayType;
  load->address->indices.push_back(std::move(index));
  return load;
}

std::string uniqueMirName(const std::unordered_map<std::string, Type>& types,
                          std::string name) {
  while (types.find(name) != types.end()) name += '_';
  return name;
}

struct OrderedStatement {
  MirStmt* statement = nullptr;
  std::size_t order = 0;
};

bool collectTransparentStatements(MirStmt& block,
                                  std::vector<OrderedStatement>& statements,
                                  std::size_t& nextOrder) {
  if (block.kind != MirStmtKind::Block) return false;
  for (MirStmtPtr& child : block.statements) {
    if (child->kind == MirStmtKind::Nop) continue;
    if (child->kind == MirStmtKind::Block) {
      if (!collectTransparentStatements(*child, statements, nextOrder)) return false;
      continue;
    }
    statements.push_back({child.get(), nextOrder++});
  }
  return true;
}

bool claimUniqueRole(OrderedStatement& role,
                     const OrderedStatement& candidate) {
  if (role.statement) return false;
  role = candidate;
  return true;
}

bool zeroInitializedLocal(const MirStmt& statement) {
  return statement.kind == MirStmtKind::Local &&
         statement.local.type.isScalar() && statement.local.init &&
         statement.local.init->kind == MirInitKind::Expr &&
         statement.local.init->expr && isZero(*statement.local.init->expr);
}

bool matchScalarAccumulation(MirStmt& statement, std::string& accumulator,
                             const MirExpr*& contribution) {
  if (statement.kind != MirStmtKind::Store || !statement.address ||
      !statement.address->indices.empty() || !statement.expr ||
      statement.expr->kind != MirExprKind::Binary ||
      statement.expr->op != "+" || statement.expr->operands.size() != 2) {
    return false;
  }
  accumulator = statement.address->name;
  const bool leftAccumulator =
      isLoadOf(statement.expr->operands[0].get(), accumulator);
  const bool rightAccumulator =
      isLoadOf(statement.expr->operands[1].get(), accumulator);
  if (leftAccumulator == rightAccumulator) return false;
  contribution = statement.expr->operands[leftAccumulator ? 1 : 0].get();
  return true;
}

bool interchangeParallelRowWorker(MirFunction& function,
                                  const std::unordered_map<std::string, Type>& globalTypes) {
  if (function.metadata["parallel_worker"] != "true" || !function.body ||
      function.body->kind != MirStmtKind::Block) {
    return false;
  }

  std::vector<OrderedStatement> workerStatements;
  std::size_t workerOrder = 0;
  if (!collectTransparentStatements(*function.body, workerStatements,
                                    workerOrder)) {
    return false;
  }
  OrderedStatement columnLoopRole;
  OrderedStatement returnRole;
  for (const OrderedStatement& candidate : workerStatements) {
    MirStmt& statement = *candidate.statement;
    if (statement.kind == MirStmtKind::While &&
        statement.metadata["parallel_worker_loop"] == "true") {
      if (!claimUniqueRole(columnLoopRole, candidate)) return false;
    } else if (statement.kind == MirStmtKind::Return) {
      if (!claimUniqueRole(returnRole, candidate)) return false;
    } else {
      return false;
    }
  }
  if (!columnLoopRole.statement || !returnRole.statement ||
      columnLoopRole.order >= returnRole.order) {
    return false;
  }

  MirStmt& columnLoop = *columnLoopRole.statement;
  if (columnLoop.kind != MirStmtKind::While ||
      columnLoop.metadata["parallel_worker_loop"] != "true" ||
      columnLoop.metadata["step"] != "1" || !columnLoop.condition || !columnLoop.body ||
      columnLoop.condition->kind != MirExprKind::Binary ||
      columnLoop.condition->op != "<" || columnLoop.condition->operands.size() != 2 ||
      columnLoop.body->kind != MirStmtKind::Block) {
    return false;
  }
  const std::string column = columnLoop.metadata["induction"];
  if (column.empty() ||
      !isLoadOf(columnLoop.condition->operands[0].get(), column) ||
      exprHasSideEffects(*columnLoop.condition->operands[1]) ||
      exprReadsName(columnLoop.condition->operands[1].get(), column)) {
    return false;
  }

  std::vector<OrderedStatement> columnStatements;
  std::size_t columnOrder = 0;
  if (!collectTransparentStatements(*columnLoop.body, columnStatements,
                                    columnOrder)) {
    return false;
  }
  OrderedStatement reductionLoopRole;
  for (const OrderedStatement& candidate : columnStatements) {
    if (candidate.statement->kind == MirStmtKind::While &&
        !claimUniqueRole(reductionLoopRole, candidate)) {
      return false;
    }
  }
  if (!reductionLoopRole.statement) return false;

  MirStmt& reductionLoop = *reductionLoopRole.statement;
  if (reductionLoop.kind != MirStmtKind::While ||
      reductionLoop.metadata["canonical"] != "true" ||
      reductionLoop.metadata["step"] != "1" || !reductionLoop.condition ||
      reductionLoop.condition->kind != MirExprKind::Binary ||
      reductionLoop.condition->op != "<" ||
      reductionLoop.condition->operands.size() != 2 ||
      !reductionLoop.body || reductionLoop.body->kind != MirStmtKind::Block) {
    return false;
  }
  const std::string reduction = reductionLoop.metadata["induction"];
  if (reduction.empty() ||
      !isLoadOf(reductionLoop.condition->operands[0].get(), reduction) ||
      exprHasSideEffects(*reductionLoop.condition->operands[1]) ||
      exprReadsName(reductionLoop.condition->operands[1].get(), column) ||
      exprReadsName(reductionLoop.condition->operands[1].get(), reduction)) {
    return false;
  }

  std::vector<OrderedStatement> reductionStatements;
  std::size_t reductionOrder = 0;
  if (!collectTransparentStatements(*reductionLoop.body, reductionStatements,
                                    reductionOrder)) {
    return false;
  }
  OrderedStatement accumulationRole;
  OrderedStatement reductionUpdateRole;
  std::string accumulator;
  const MirExpr* product = nullptr;
  for (const OrderedStatement& candidate : reductionStatements) {
    MirStmt& statement = *candidate.statement;
    std::string step;
    if (statement.kind == MirStmtKind::Store &&
        isScalarAddressOf(statement.address.get(), reduction) &&
        matchStepExpr(statement.expr.get(), reduction, step) && step == "1") {
      if (!claimUniqueRole(reductionUpdateRole, candidate)) return false;
      continue;
    }
    std::string candidateAccumulator;
    const MirExpr* candidateProduct = nullptr;
    if (!matchScalarAccumulation(statement, candidateAccumulator,
                                 candidateProduct) ||
        !claimUniqueRole(accumulationRole, candidate)) {
      return false;
    }
    accumulator = std::move(candidateAccumulator);
    product = candidateProduct;
  }
  if (!accumulationRole.statement || !reductionUpdateRole.statement ||
      accumulationRole.order >= reductionUpdateRole.order ||
      accumulator == column || accumulator == reduction) {
    return false;
  }
  if (exprReadsName(reductionLoop.condition->operands[1].get(),
                    accumulator)) {
    return false;
  }

  if (!product || product->kind != MirExprKind::Binary || product->op != "*" ||
      product->operands.size() != 2 || exprHasSideEffects(*product)) {
    return false;
  }

  OrderedStatement kLocalRole;
  OrderedStatement sumLocalRole;
  OrderedStatement outputStoreRole;
  OrderedStatement columnUpdateRole;
  for (const OrderedStatement& candidate : columnStatements) {
    MirStmt& statement = *candidate.statement;
    if (&statement == &reductionLoop) continue;
    if (statement.kind == MirStmtKind::Local) {
      if (statement.local.name == reduction &&
          zeroInitializedLocal(statement)) {
        if (!claimUniqueRole(kLocalRole, candidate)) return false;
        continue;
      }
      if (statement.local.name == accumulator &&
          zeroInitializedLocal(statement)) {
        if (!claimUniqueRole(sumLocalRole, candidate)) return false;
        continue;
      }
      return false;
    }
    if (statement.kind == MirStmtKind::Store) {
      std::string step;
      if (isScalarAddressOf(statement.address.get(), column) &&
          matchStepExpr(statement.expr.get(), column, step) && step == "1") {
        if (!claimUniqueRole(columnUpdateRole, candidate)) return false;
        continue;
      }
      if (statement.address && statement.expr &&
          isLoadOf(statement.expr.get(), accumulator) &&
          continuousVectorAddress(*statement.address, column)) {
        if (!claimUniqueRole(outputStoreRole, candidate)) return false;
        continue;
      }
    }
    return false;
  }
  if (!kLocalRole.statement || !sumLocalRole.statement ||
      !outputStoreRole.statement || !columnUpdateRole.statement ||
      kLocalRole.order >= reductionLoopRole.order ||
      sumLocalRole.order >= reductionLoopRole.order ||
      reductionLoopRole.order >= outputStoreRole.order ||
      outputStoreRole.order >= columnUpdateRole.order) {
    return false;
  }

  MirStmt& kLocal = *kLocalRole.statement;
  MirStmt& sumLocal = *sumLocalRole.statement;
  MirStmt& outputStore = *outputStoreRole.statement;
  MirStmt& columnUpdate = *columnUpdateRole.statement;
  MirStmt& reductionUpdate = *reductionUpdateRole.statement;
  MirStmt& workerReturn = *returnRole.statement;
  if (kLocal.local.type.scalar != ScalarKind::Int ||
      !kLocal.local.type.dims.empty() ||
      sumLocal.local.type.scalar != outputStore.expr->type.scalar ||
      !sumLocal.local.type.dims.empty()) {
    return false;
  }

  const MirAddress* source = nullptr;
  const MirExpr* coefficient = nullptr;
  for (int side = 0; side < 2; ++side) {
    const MirAddress* candidate = loadedVectorAddress(product->operands[side].get());
    const MirExpr* other = product->operands[1 - side].get();
    if (candidate && continuousVectorAddress(*candidate, column) &&
        addressReadsName(*candidate, reduction) &&
        !addressReadsName(*candidate, accumulator) &&
        !exprReadsName(other, column) &&
        !exprReadsName(other, accumulator) && !exprHasSideEffects(*other)) {
      source = candidate;
      coefficient = other;
      break;
    }
  }
  if (!source || !coefficient || !exprReadsName(coefficient, reduction) ||
      !outputStore.address ||
      addressReadsName(*outputStore.address, accumulator) ||
      outputStore.expr->type.scalar != source->type.scalar ||
      (outputStore.expr->type.scalar != ScalarKind::Int &&
       outputStore.expr->type.scalar != ScalarKind::Float)) {
    return false;
  }

  std::unordered_map<std::string, Type> types = globalTypes;
  for (const ParameterInfo& parameter : function.params) types[parameter.name] = parameter.type;
  collectFunctionTypes(*function.body, types);
  auto sourceType = types.find(source->name);
  if (sourceType == types.end() || sourceType->second.dims.empty() ||
      sourceType->second.dims.back() <= 0) {
    return false;
  }
  Type elementType = outputStore.expr->type;
  const MirAddress* coefficientAddress = loadedVectorAddress(coefficient);
  if (elementType.scalar == ScalarKind::Int && outputStore.address && coefficientAddress &&
      continuousVectorAddress(*coefficientAddress, reduction) &&
      !exprReadsName(coefficient, outputStore.address->name)) {
    SourceLocation loc = columnLoop.loc;
    std::unordered_map<std::string, MirExprPtr> substitutions;
    substitutions[reduction] = makeIntConst(loc, 0);
    auto dot = std::make_unique<MirStmt>();
    dot->kind = MirStmtKind::VectorMulAdd;
    dot->loc = loc;
    dot->address = cloneMirAddress(*outputStore.address);
    dot->sourceAddress = substituteAddress(*source, substitutions);
    dot->coefficientAddress = substituteAddress(*coefficientAddress, substitutions);
    dot->expr = makeBinaryExpr(
        loc, "-", cloneMirExpr(*columnLoop.condition->operands[1]),
        makeScalarLoad(loc, column, Type::intType()));
    dot->secondaryExpr = cloneMirExpr(*reductionLoop.condition->operands[1]);
    dot->operands.push_back(
        makeIntConst(loc, static_cast<std::int64_t>(sourceType->second.dims.back())));
    dot->metadata["mode"] = "dot-row-i32";
    dot->metadata["register_block"] = "8";
    dot->metadata["source_stride_elements"] =
        std::to_string(sourceType->second.dims.back());

    std::vector<MirStmtPtr> replacement;
    replacement.push_back(std::move(dot));
    replacement.push_back(cloneMirStmt(workerReturn));
    function.body->statements = std::move(replacement);
    function.metadata["parallel_row_interchange"] = "neon_dot_row_8";
    return true;
  }

  Type rowType = elementType;
  rowType.dims = {sourceType->second.dims.back()};
  const std::string beginName = uniqueMirName(types, "__mc_row_begin");
  types[beginName] = Type::intType();
  const std::string temporaryName = uniqueMirName(types, "__mc_row_accum");
  SourceLocation loc = columnLoop.loc;

  auto beginLocal = makeUninitializedLocal(loc, beginName, Type::intType());
  beginLocal->local.init = std::make_unique<MirInit>();
  beginLocal->local.init->kind = MirInitKind::Expr;
  beginLocal->local.init->loc = loc;
  beginLocal->local.init->expr = makeScalarLoad(loc, column, Type::intType());
  auto temporary = makeUninitializedLocal(loc, temporaryName, rowType);

  MirStmtPtr initialize = cloneMirStmt(columnLoop);
  initialize->metadata["row_interchange_phase"] = "initialize";
  initialize->body = std::make_unique<MirStmt>();
  initialize->body->kind = MirStmtKind::Block;
  initialize->body->loc = loc;
  initialize->body->statements.push_back(makeArrayElementStore(
      loc, temporaryName, rowType, makeScalarLoad(loc, column, Type::intType()),
      cloneMirExpr(*sumLocal.local.init->expr)));
  initialize->body->statements.push_back(cloneMirStmt(columnUpdate));

  std::unordered_map<std::string, MirExprPtr> substitutions;
  substitutions[column] = makeScalarLoad(loc, beginName, Type::intType());
  auto vector = std::make_unique<MirStmt>();
  vector->kind = MirStmtKind::VectorAxpy;
  vector->loc = loc;
  vector->address = std::make_unique<MirAddress>();
  vector->address->loc = loc;
  vector->address->name = temporaryName;
  vector->address->type = rowType;
  vector->address->indices.push_back(makeScalarLoad(loc, beginName, Type::intType()));
  vector->sourceAddress = substituteAddress(*source, substitutions);
  vector->condition = cloneMirExpr(*coefficient);
  vector->expr = makeBinaryExpr(
      loc, "-", cloneMirExpr(*columnLoop.condition->operands[1]),
      makeScalarLoad(loc, beginName, Type::intType()));
  vector->metadata["operation"] = "+";
  vector->metadata["element_type"] =
      elementType.scalar == ScalarKind::Float ? "f32" : "i32";
  vector->metadata["alias_guard"] = "private_row";
  vector->metadata["row_interchange"] = "true";

  MirStmtPtr exchangedReduction = cloneMirStmt(reductionLoop);
  exchangedReduction->metadata["row_interchange"] = "k_outer";
  exchangedReduction->body = std::make_unique<MirStmt>();
  exchangedReduction->body->kind = MirStmtKind::Block;
  exchangedReduction->body->loc = reductionLoop.body->loc;
  exchangedReduction->body->statements.push_back(std::move(vector));
  exchangedReduction->body->statements.push_back(cloneMirStmt(reductionUpdate));

  MirStmtPtr resetColumn = makeScalarStore(
      loc, column, Type::intType(), makeScalarLoad(loc, beginName, Type::intType()));
  MirStmtPtr copyBack = cloneMirStmt(columnLoop);
  copyBack->metadata["row_interchange_phase"] = "copy_back";
  copyBack->body = std::make_unique<MirStmt>();
  copyBack->body->kind = MirStmtKind::Block;
  copyBack->body->loc = loc;
  MirStmtPtr copiedStore = cloneMirStmt(outputStore);
  copiedStore->expr = makeArrayElementLoad(
      loc, temporaryName, rowType, elementType,
      makeScalarLoad(loc, column, Type::intType()));
  copyBack->body->statements.push_back(std::move(copiedStore));
  copyBack->body->statements.push_back(cloneMirStmt(columnUpdate));

  std::vector<MirStmtPtr> replacement;
  replacement.push_back(std::move(beginLocal));
  replacement.push_back(std::move(temporary));
  replacement.push_back(std::move(initialize));
  replacement.push_back(cloneMirStmt(kLocal));
  replacement.push_back(std::move(exchangedReduction));
  replacement.push_back(std::move(resetColumn));
  replacement.push_back(std::move(copyBack));
  replacement.push_back(cloneMirStmt(workerReturn));
  function.body->statements = std::move(replacement);
  function.metadata["parallel_row_interchange"] = "private_row_k_outer";
  return true;
}

class ParallelRowInterchangePass final : public MirPass {
 public:
  std::string name() const override { return "parallel-row-interchange"; }

  bool run(MirModule& module) override {
    std::unordered_map<std::string, Type> globalTypes;
    for (const MirDecl& global : module.globals) globalTypes[global.name] = global.type;
    bool changed = false;
    for (MirFunction& function : module.functions) {
      changed |= interchangeParallelRowWorker(function, globalTypes);
    }
    return changed;
  }
};


MC_DEFINE_MIR_PASS_FACTORY(ParallelRowInterchangePass)

}  // namespace mc::mir_detail
