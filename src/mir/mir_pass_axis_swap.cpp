#include "mir_pass_support.h"

namespace mc::mir_detail {

struct MatrixAxisSwapRelation {
  std::string swapped;
  std::string original;
  MirExprPtr extent;
};

bool sameLoopExtent(const MirStmt& lhs, const MirStmt& rhs) {
  return lhs.condition && rhs.condition &&
         lhs.condition->kind == MirExprKind::Binary &&
         rhs.condition->kind == MirExprKind::Binary &&
         lhs.condition->operands.size() == 2 && rhs.condition->operands.size() == 2 &&
         sameVectorExpr(*lhs.condition->operands[1], *rhs.condition->operands[1]);
}

bool appendAxisSwapSemanticStatements(MirStmt& statement,
                                      std::vector<MirStmt*>& statements) {
  if (statement.kind == MirStmtKind::Nop) return true;
  if (statement.kind != MirStmtKind::Block) {
    statements.push_back(&statement);
    return true;
  }
  if (std::any_of(statement.metadata.begin(), statement.metadata.end(),
                  [](const auto& entry) { return !entry.second.empty(); })) {
    return false;
  }
  for (MirStmtPtr& child : statement.statements) {
    if (!child || !appendAxisSwapSemanticStatements(*child, statements)) {
      return false;
    }
  }
  return true;
}

bool axisSwapSemanticStatements(MirStmt& block,
                                std::vector<MirStmt*>& statements) {
  if (block.kind != MirStmtKind::Block) return false;
  for (MirStmtPtr& child : block.statements) {
    if (!child || !appendAxisSwapSemanticStatements(*child, statements)) {
      return false;
    }
  }
  return true;
}

bool axisSwapUnitLatch(const MirStmt& statement,
                       const std::string& induction) {
  std::string step;
  return statement.kind == MirStmtKind::Store &&
         isScalarAddressOf(statement.address.get(), induction) &&
         statement.expr &&
         matchStepExpr(statement.expr.get(), induction, step) && step == "1";
}

bool allAxisSwapRolesConsumed(
    const std::vector<MirStmt*>& statements,
    std::initializer_list<const MirStmt*> consumed) {
  std::set<const MirStmt*> roles(consumed);
  return roles.size() == statements.size() &&
         std::all_of(statements.begin(), statements.end(),
                     [&](const MirStmt* statement) {
                       return roles.find(statement) != roles.end();
                     });
}

std::size_t axisSwapRolePosition(const std::vector<MirStmt*>& statements,
                                 const MirStmt* role) {
  auto position = std::find(statements.begin(), statements.end(), role);
  return position == statements.end()
             ? statements.size()
             : static_cast<std::size_t>(position - statements.begin());
}

MirStmt* uniqueCanonicalAxisSwapLoop(const std::vector<MirStmt*>& statements,
                                     std::string& induction) {
  MirStmt* result = nullptr;
  for (MirStmt* statement : statements) {
    std::string candidate;
    if (!canonicalZeroBasedUnitLoop(*statement, candidate)) continue;
    if (result) return nullptr;
    result = statement;
    induction = std::move(candidate);
  }
  return result;
}

MirStmt* uniqueZeroDefinition(const std::vector<MirStmt*>& statements,
                              const std::string& name,
                              const MirStmt* excluded = nullptr) {
  MirStmt* result = nullptr;
  for (MirStmt* statement : statements) {
    if (statement == excluded || !scalarZeroDefinition(*statement, name)) {
      continue;
    }
    if (result) return nullptr;
    result = statement;
  }
  return result;
}

MirStmt* uniqueAxisSwapLatch(const std::vector<MirStmt*>& statements,
                             const std::string& induction) {
  MirStmt* result = nullptr;
  for (MirStmt* statement : statements) {
    if (!axisSwapUnitLatch(*statement, induction)) continue;
    if (result) return nullptr;
    result = statement;
  }
  return result;
}

MirStmt* singleAxisSwapSemanticStatement(MirStmt* statement) {
  if (!statement) return nullptr;
  if (statement->kind != MirStmtKind::Block) {
    return statement->kind == MirStmtKind::Nop ? nullptr : statement;
  }
  std::vector<MirStmt*> statements;
  if (!appendAxisSwapSemanticStatements(*statement, statements) ||
      statements.empty() || std::next(statements.begin()) != statements.end()) {
    return nullptr;
  }
  return statements.front();
}

const MirStmt* findAxisSwapReachingZeroDefinition(
    MirStmt& block, std::size_t loopPosition, const std::string& induction) {
  if (block.kind != MirStmtKind::Block) return nullptr;
  for (std::size_t position = loopPosition; position > 0; --position) {
    MirStmt& statement = *block.statements[position - 1];
    std::vector<MirStmt*> semantic;
    if (!appendAxisSwapSemanticStatements(statement, semantic)) return nullptr;
    for (auto item = semantic.rbegin(); item != semantic.rend(); ++item) {
      if (scalarZeroDefinition(**item, induction)) return *item;
      if (stmtHasCall(**item)) return nullptr;
      if (stmtStoresScalarName(**item, induction)) return nullptr;
    }
  }
  return nullptr;
}

bool matrixElementAddress(const MirAddress* address, const std::string& matrix,
                          const std::string& first, const std::string& second) {
  return address && address->name == matrix && address->indices.size() == 2 &&
         isLoadOf(address->indices[0].get(), first) &&
         isLoadOf(address->indices[1].get(), second);
}

bool matchCompleteMatrixAxisSwap(
    const MirStmt& initialization, MirStmt& outer,
    const std::unordered_map<std::string, Type>& globalTypes,
    MatrixAxisSwapRelation& relation) {
  std::string row;
  if (!canonicalZeroBasedUnitLoop(outer, row) ||
      !scalarZeroDefinition(initialization, row)) {
    return false;
  }
  std::vector<MirStmt*> outerStatements;
  if (!axisSwapSemanticStatements(*outer.body, outerStatements)) return false;
  std::string column;
  MirStmt* inner = uniqueCanonicalAxisSwapLoop(outerStatements, column);
  MirStmt* columnInit =
      inner ? uniqueZeroDefinition(outerStatements, column, inner) : nullptr;
  MirStmt* rowUpdate = uniqueAxisSwapLatch(outerStatements, row);
  if (!inner || !columnInit || !rowUpdate ||
      !sameLoopExtent(outer, *inner) ||
      !allAxisSwapRolesConsumed(outerStatements,
                                {columnInit, inner, rowUpdate}) ||
      axisSwapRolePosition(outerStatements, columnInit) >=
          axisSwapRolePosition(outerStatements, inner) ||
      axisSwapRolePosition(outerStatements, inner) >=
          axisSwapRolePosition(outerStatements, rowUpdate)) {
    return false;
  }
  std::vector<MirStmt*> innerStatements;
  if (!axisSwapSemanticStatements(*inner->body, innerStatements)) return false;
  MirStmt* columnUpdate = uniqueAxisSwapLatch(innerStatements, column);
  MirStmt* copy = nullptr;
  for (MirStmt* statement : innerStatements) {
    const MirAddress* source =
        statement->expr && statement->expr->kind == MirExprKind::Load
            ? statement->expr->address.get()
            : nullptr;
    if (statement->kind == MirStmtKind::Store && statement->address && source) {
      if (copy) return false;
      copy = statement;
    }
  }
  if (!copy || !columnUpdate ||
      !allAxisSwapRolesConsumed(innerStatements, {copy, columnUpdate}) ||
      axisSwapRolePosition(innerStatements, copy) >=
          axisSwapRolePosition(innerStatements, columnUpdate)) {
    return false;
  }
  const MirAddress* source =
      copy->expr && copy->expr->kind == MirExprKind::Load
          ? copy->expr->address.get()
          : nullptr;
  if (!source || copy->address->name == source->name ||
      !matrixElementAddress(copy->address.get(), copy->address->name, row, column) ||
      !matrixElementAddress(source, source->name, column, row)) {
    return false;
  }
  auto destinationType = globalTypes.find(copy->address->name);
  auto sourceType = globalTypes.find(source->name);
  if (destinationType == globalTypes.end() || sourceType == globalTypes.end() ||
      destinationType->second.dims.size() != 2 ||
      sourceType->second.dims.size() != 2 ||
      destinationType->second.dims[0] != sourceType->second.dims[1] ||
      destinationType->second.dims[1] != sourceType->second.dims[0] ||
      !outer.condition || !outer.condition->operands[1] ||
      !isScalarConst(*outer.condition->operands[1]) ||
      intValue(*outer.condition->operands[1]) !=
          static_cast<std::int64_t>(destinationType->second.dims[0]) ||
      !isScalarConst(*inner->condition->operands[1]) ||
      intValue(*inner->condition->operands[1]) !=
          static_cast<std::int64_t>(destinationType->second.dims[1])) {
    return false;
  }
  relation.swapped = copy->address->name;
  relation.original = source->name;
  relation.extent = cloneMirExpr(*outer.condition->operands[1]);
  return true;
}

const MirAddress* loadedAddress(const MirExpr* expr) {
  return expr && expr->kind == MirExprKind::Load && expr->address
             ? expr->address.get()
             : nullptr;
}

bool matchEvenProductCondition(const MirExpr* condition,
                               const MirAddress*& lhs,
                               const MirAddress*& rhs) {
  if (!condition || condition->kind != MirExprKind::Binary ||
      condition->op != "==" || condition->operands.size() != 2) {
    return false;
  }
  const MirExpr* remainder = nullptr;
  if (isScalarConst(*condition->operands[0]) &&
      intValue(*condition->operands[0]) == 0) {
    remainder = condition->operands[1].get();
  } else if (isScalarConst(*condition->operands[1]) &&
             intValue(*condition->operands[1]) == 0) {
    remainder = condition->operands[0].get();
  }
  if (!remainder || remainder->kind != MirExprKind::Binary ||
      remainder->op != "%" || remainder->operands.size() != 2 ||
      !isScalarConst(*remainder->operands[1]) ||
      intValue(*remainder->operands[1]) != 2) {
    return false;
  }
  const MirExpr* product = remainder->operands[0].get();
  if (!product || product->kind != MirExprKind::Binary ||
      product->op != "*" || product->operands.size() != 2) {
    return false;
  }
  lhs = loadedAddress(product->operands[0].get());
  rhs = loadedAddress(product->operands[1].get());
  return lhs && rhs;
}

std::unique_ptr<MirAddress> continuousMatrixBase(
    const MirAddress& address, const std::string& reduction,
    const std::unordered_map<std::string, std::string>& axisSwaps) {
  if (address.indices.size() != 2) return nullptr;
  if (isLoadOf(address.indices[1].get(), reduction) &&
      !exprReadsName(address.indices[0].get(), reduction)) {
    std::unique_ptr<MirAddress> result = cloneMirAddress(address);
    result->indices[1] = makeIntConst(address.loc, 0);
    return result;
  }
  if (!isLoadOf(address.indices[0].get(), reduction) ||
      exprReadsName(address.indices[1].get(), reduction)) {
    return nullptr;
  }
  auto relation = axisSwaps.find(address.name);
  if (relation == axisSwaps.end()) return nullptr;
  std::unique_ptr<MirAddress> result = cloneMirAddress(address);
  result->name = relation->second;
  result->indices[0] = cloneMirExpr(*address.indices[1]);
  result->indices[1] = makeIntConst(address.loc, 0);
  return result;
}

MirExprPtr makeAddressExpr(std::unique_ptr<MirAddress> address) {
  auto expr = std::make_unique<MirExpr>();
  expr->kind = MirExprKind::Address;
  expr->loc = address->loc;
  expr->type = address->type;
  expr->address = std::move(address);
  return expr;
}

bool addressUsesIndices(const MirAddress& address, const std::string& first,
                        const std::string& second) {
  return address.indices.size() == 2 &&
         isLoadOf(address.indices[0].get(), first) &&
         isLoadOf(address.indices[1].get(), second);
}

bool splitConditionalRowOperands(const MirAddress& lhs, const MirAddress& rhs,
                                 const std::string& row, const std::string& column,
                                 const std::string& reduction,
                                 const MirAddress*& scalarRow,
                                 const MirAddress*& matrixRows) {
  if (addressUsesIndices(lhs, row, reduction) &&
      addressUsesIndices(rhs, reduction, column)) {
    scalarRow = &lhs;
    matrixRows = &rhs;
    return true;
  }
  if (addressUsesIndices(rhs, row, reduction) &&
      addressUsesIndices(lhs, reduction, column)) {
    scalarRow = &rhs;
    matrixRows = &lhs;
    return true;
  }
  return false;
}

std::unique_ptr<MirAddress> matrixOrigin(const MirAddress& address) {
  std::unique_ptr<MirAddress> result = cloneMirAddress(address);
  result->indices[0] = makeIntConst(address.loc, 0);
  result->indices[1] = makeIntConst(address.loc, 0);
  return result;
}

std::unique_ptr<MirAddress> scalarRowBase(const MirAddress& address) {
  std::unique_ptr<MirAddress> result = cloneMirAddress(address);
  result->indices[1] = makeIntConst(address.loc, 0);
  return result;
}

bool tryVectorizeAxisSwapConditionalDot(
    const MirStmt& initialization, MirStmt& outer,
    const std::unordered_map<std::string, std::string>& axisSwaps,
    const std::unordered_map<std::string, Type>& globalTypes,
    const std::set<std::string>& globalScalars,
    bool allowRowKernel) {
  std::string row;
  if (!canonicalZeroBasedUnitLoop(outer, row) ||
      !scalarZeroDefinition(initialization, row) ||
      globalScalars.count(row) != 0) {
    return false;
  }
  std::vector<MirStmt*> outerStatements;
  if (!axisSwapSemanticStatements(*outer.body, outerStatements)) return false;
  std::string column;
  MirStmt* columnLoop =
      uniqueCanonicalAxisSwapLoop(outerStatements, column);
  MirStmt* columnInit =
      columnLoop ? uniqueZeroDefinition(outerStatements, column, columnLoop)
                 : nullptr;
  MirStmt* rowUpdate = uniqueAxisSwapLatch(outerStatements, row);
  if (!columnLoop || !columnInit || !rowUpdate ||
      !allAxisSwapRolesConsumed(outerStatements,
                                {columnInit, columnLoop, rowUpdate}) ||
      axisSwapRolePosition(outerStatements, columnInit) >=
          axisSwapRolePosition(outerStatements, columnLoop) ||
      axisSwapRolePosition(outerStatements, columnLoop) >=
          axisSwapRolePosition(outerStatements, rowUpdate)) {
    return false;
  }
  std::vector<MirStmt*> columnStatements;
  if (!axisSwapSemanticStatements(*columnLoop->body, columnStatements)) {
    return false;
  }
  std::string reduction;
  MirStmt* reductionLoop =
      uniqueCanonicalAxisSwapLoop(columnStatements, reduction);
  MirStmt* reductionInit =
      reductionLoop
          ? uniqueZeroDefinition(columnStatements, reduction, reductionLoop)
          : nullptr;
  MirStmt* columnUpdate = uniqueAxisSwapLatch(columnStatements, column);
  MirStmt* sumLocal = nullptr;
  MirStmt* outputStore = nullptr;
  for (MirStmt* candidate : columnStatements) {
    if (candidate->kind != MirStmtKind::Local ||
        candidate->local.name == reduction ||
        !scalarZeroDefinition(*candidate, candidate->local.name)) {
      continue;
    }
    MirStmt* candidateOutput = nullptr;
    for (MirStmt* statement : columnStatements) {
      if (statement->kind == MirStmtKind::Store && statement->address &&
          statement->expr &&
          isLoadOf(statement->expr.get(), candidate->local.name)) {
        if (candidateOutput) {
          candidateOutput = nullptr;
          break;
        }
        candidateOutput = statement;
      }
    }
    if (!candidateOutput) continue;
    if (sumLocal || outputStore) return false;
    sumLocal = candidate;
    outputStore = candidateOutput;
  }
  if (!reductionLoop || !reductionInit || !columnUpdate || !sumLocal ||
      !outputStore || !sameLoopExtent(outer, *columnLoop) ||
      !sameLoopExtent(outer, *reductionLoop) ||
      globalScalars.count(column) != 0 ||
      globalScalars.count(reduction) != 0 ||
      globalScalars.count(sumLocal->local.name) != 0 ||
      !allAxisSwapRolesConsumed(
          columnStatements,
          {reductionInit, sumLocal, reductionLoop, outputStore, columnUpdate}) ||
      axisSwapRolePosition(columnStatements, reductionInit) >=
          axisSwapRolePosition(columnStatements, reductionLoop) ||
      axisSwapRolePosition(columnStatements, sumLocal) >=
          axisSwapRolePosition(columnStatements, reductionLoop) ||
      axisSwapRolePosition(columnStatements, reductionLoop) >=
          axisSwapRolePosition(columnStatements, outputStore) ||
      axisSwapRolePosition(columnStatements, outputStore) >=
          axisSwapRolePosition(columnStatements, columnUpdate)) {
    return false;
  }
  std::vector<MirStmt*> reductionStatements;
  if (!axisSwapSemanticStatements(*reductionLoop->body, reductionStatements)) {
    return false;
  }
  MirStmt* reductionUpdate =
      uniqueAxisSwapLatch(reductionStatements, reduction);
  MirStmt* guarded = nullptr;
  for (MirStmt* statement : reductionStatements) {
    if (statement->kind != MirStmtKind::If || !statement->condition ||
        !statement->thenStmt || statement->elseStmt) {
      continue;
    }
    if (guarded) return false;
    guarded = statement;
  }
  if (!guarded || !reductionUpdate ||
      !allAxisSwapRolesConsumed(reductionStatements,
                                {guarded, reductionUpdate}) ||
      axisSwapRolePosition(reductionStatements, guarded) >=
          axisSwapRolePosition(reductionStatements, reductionUpdate)) {
    return false;
  }
  MirStmt* accumulation =
      singleAxisSwapSemanticStatement(guarded->thenStmt.get());
  if (!accumulation || accumulation->kind != MirStmtKind::Store ||
      !isScalarAddressOf(accumulation->address.get(), sumLocal->local.name) ||
      !accumulation->expr || accumulation->expr->kind != MirExprKind::Binary ||
      accumulation->expr->op != "+" || accumulation->expr->operands.size() != 2) {
    return false;
  }
  const MirExpr* product = nullptr;
  if (isLoadOf(accumulation->expr->operands[0].get(), sumLocal->local.name)) {
    product = accumulation->expr->operands[1].get();
  } else if (isLoadOf(accumulation->expr->operands[1].get(),
                      sumLocal->local.name)) {
    product = accumulation->expr->operands[0].get();
  }
  if (!product || product->kind != MirExprKind::Binary ||
      product->op != "*" || product->operands.size() != 2) {
    return false;
  }
  const MirAddress* maskLhs = nullptr;
  const MirAddress* maskRhs = nullptr;
  if (!matchEvenProductCondition(guarded->condition.get(), maskLhs, maskRhs)) {
    return false;
  }
  const MirAddress* productLhs = loadedAddress(product->operands[0].get());
  const MirAddress* productRhs = loadedAddress(product->operands[1].get());
  if (!productLhs || !productRhs) return false;

  const MirAddress* maskScalar = nullptr;
  const MirAddress* maskMatrix = nullptr;
  const MirAddress* productScalar = nullptr;
  const MirAddress* productMatrix = nullptr;
  auto outputType = globalTypes.find(outputStore->address->name);
  if (allowRowKernel &&
      splitConditionalRowOperands(*maskLhs, *maskRhs, row, column, reduction,
                                  maskScalar, maskMatrix) &&
      splitConditionalRowOperands(*productLhs, *productRhs, row, column, reduction,
                                  productScalar, productMatrix) &&
      outputStore->address->indices.size() == 2 &&
      addressUsesIndices(*outputStore->address, row, column) &&
      outputStore->address->name != maskScalar->name &&
      outputStore->address->name != maskMatrix->name &&
      outputStore->address->name != productScalar->name &&
      outputStore->address->name != productMatrix->name &&
      outputType != globalTypes.end() && outputType->second.dims.size() == 2) {
    auto maskType = globalTypes.find(maskMatrix->name);
    auto productType = globalTypes.find(productMatrix->name);
    if (maskType != globalTypes.end() && productType != globalTypes.end() &&
        maskType->second.dims == outputType->second.dims &&
        productType->second.dims == outputType->second.dims) {
      auto vector = std::make_unique<MirStmt>();
      vector->kind = MirStmtKind::VectorMulAdd;
      vector->loc = reductionLoop->loc;
      vector->address = cloneMirAddress(*outputStore->address);
      vector->address->indices[1] = makeIntConst(outputStore->loc, 0);
      vector->sourceAddress = matrixOrigin(*maskMatrix);
      vector->coefficientAddress = matrixOrigin(*productMatrix);
      vector->condition = makeAddressExpr(scalarRowBase(*maskScalar));
      vector->secondaryExpr = makeAddressExpr(scalarRowBase(*productScalar));
      vector->expr = cloneMirExpr(*columnLoop->condition->operands[1]);
      vector->operands.push_back(
          cloneMirExpr(*reductionLoop->condition->operands[1]));
      vector->operands.push_back(makeIntConst(
          vector->loc, static_cast<std::int64_t>(outputType->second.dims[1])));
      vector->metadata["mode"] = "conditional-dot-row-i32";
      vector->metadata["vector_width"] = "8";
      vector->metadata["axis_swap_relation"] =
          "proven_complete_no_intervening_write";
      MirStmtPtr preservedRowUpdate = cloneMirStmt(*rowUpdate);
      outer.body->statements.clear();
      outer.body->statements.push_back(std::move(vector));
      outer.body->statements.push_back(std::move(preservedRowUpdate));
      outer.metadata["axis_swap_conditional_dot"] = "row-kernel";
      return true;
    }
  }

  auto maskLhsBase = continuousMatrixBase(*maskLhs, reduction, axisSwaps);
  auto maskRhsBase = continuousMatrixBase(*maskRhs, reduction, axisSwaps);
  auto productLhsBase = continuousMatrixBase(*productLhs, reduction, axisSwaps);
  auto productRhsBase = continuousMatrixBase(*productRhs, reduction, axisSwaps);
  if (!maskLhsBase || !maskRhsBase || !productLhsBase || !productRhsBase) {
    return false;
  }

  auto vector = std::make_unique<MirStmt>();
  vector->kind = MirStmtKind::VectorMulAdd;
  vector->loc = reductionLoop->loc;
  vector->address = std::move(maskLhsBase);
  vector->sourceAddress = std::move(maskRhsBase);
  vector->coefficientAddress = std::move(productLhsBase);
  vector->condition = makeAddressExpr(std::move(productRhsBase));
  vector->expr = cloneMirExpr(*reductionLoop->condition->operands[1]);
  vector->metadata["mode"] = "conditional-dot-i32";
  vector->metadata["reduction"] = sumLocal->local.name;
  vector->metadata["vector_width"] = "8";
  vector->metadata["axis_swap_relation"] = "proven_complete_no_intervening_write";

  std::vector<MirStmtPtr> replacement;
  replacement.push_back(cloneMirStmt(*sumLocal));
  replacement.push_back(std::move(vector));
  replacement.push_back(cloneMirStmt(*outputStore));
  replacement.push_back(cloneMirStmt(*columnUpdate));
  columnLoop->body->statements = std::move(replacement);
  outer.metadata["axis_swap_conditional_dot"] = "true";
  return true;
}

void invalidateAxisSwapRelations(
    const MirStmt& stmt,
    std::unordered_map<std::string, std::string>& axisSwaps) {
  if (stmtHasCall(stmt)) {
    axisSwaps.clear();
    return;
  }
  std::set<std::string> reads;
  std::set<std::string> writes;
  collectStmtReadsWrites(stmt, reads, writes);
  for (auto it = axisSwaps.begin(); it != axisSwaps.end();) {
    if (writes.find(it->first) != writes.end() ||
        writes.find(it->second) != writes.end()) {
      it = axisSwaps.erase(it);
    } else {
      ++it;
    }
  }
}

bool vectorizeAxisSwapConditionalDots(
    MirStmt& stmt, const std::unordered_map<std::string, Type>& globalTypes,
    const std::set<std::string>& globalScalars,
    bool allowRowKernel) {
  if (stmt.kind != MirStmtKind::Block) return false;
  bool changed = false;
  std::unordered_map<std::string, std::string> axisSwaps;
  for (std::size_t index = 0; index < stmt.statements.size(); ++index) {
    MirStmt& current = *stmt.statements[index];
    std::string induction;
    const MirStmt* initialization = nullptr;
    if (canonicalZeroBasedUnitLoop(current, induction)) {
      initialization =
          findAxisSwapReachingZeroDefinition(stmt, index, induction);
    }
    if (initialization) {
      changed |= tryVectorizeAxisSwapConditionalDot(
          *initialization, current, axisSwaps, globalTypes, globalScalars,
          allowRowKernel);
    }

    invalidateAxisSwapRelations(current, axisSwaps);
    if (initialization) {
      MatrixAxisSwapRelation relation;
      if (matchCompleteMatrixAxisSwap(*initialization, current,
                                      globalTypes, relation)) {
        axisSwaps[relation.swapped] = relation.original;
        axisSwaps[relation.original] = relation.swapped;
      }
    }
  }
  return changed;
}

class AxisSwapConditionalDotPass final : public MirPass {
 public:
  std::string name() const override { return "axis-swap-conditional-dot"; }

  bool run(MirModule& module) override {
    std::unordered_map<std::string, Type> globalTypes;
    std::set<std::string> globalScalars;
    for (const MirDecl& global : module.globals) {
      if (global.type.dims.size() == 2) globalTypes[global.name] = global.type;
      if (global.type.isScalar()) globalScalars.insert(global.name);
    }
    bool changed = false;
    for (MirFunction& function : module.functions) {
      if (function.body) {
        changed |= vectorizeAxisSwapConditionalDots(
            *function.body, globalTypes, globalScalars, false);
      }
    }
    return changed;
  }
};

class AxisSwapConditionalRowPass final : public MirPass {
 public:
  std::string name() const override { return "axis-swap-conditional-row"; }

  bool run(MirModule& module) override {
    std::unordered_map<std::string, Type> globalTypes;
    std::set<std::string> globalScalars;
    for (const MirDecl& global : module.globals) {
      if (global.type.dims.size() == 2) globalTypes[global.name] = global.type;
      if (global.type.isScalar()) globalScalars.insert(global.name);
    }
    bool changed = false;
    for (MirFunction& function : module.functions) {
      if (function.body) {
        changed |= vectorizeAxisSwapConditionalDots(
            *function.body, globalTypes, globalScalars, true);
      }
    }
    return changed;
  }
};


MC_DEFINE_MIR_PASS_FACTORY(AxisSwapConditionalDotPass)
MC_DEFINE_MIR_PASS_FACTORY(AxisSwapConditionalRowPass)

}  // namespace mc::mir_detail
