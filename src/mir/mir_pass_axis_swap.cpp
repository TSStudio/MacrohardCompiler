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

bool matrixElementAddress(const MirAddress* address, const std::string& matrix,
                          const std::string& first, const std::string& second) {
  return address && address->name == matrix && address->indices.size() == 2 &&
         isLoadOf(address->indices[0].get(), first) &&
         isLoadOf(address->indices[1].get(), second);
}

bool matchCompleteMatrixAxisSwap(
    const MirStmt& previous, const MirStmt& outer,
    const std::unordered_map<std::string, Type>& globalTypes,
    MatrixAxisSwapRelation& relation) {
  std::string row;
  if (!canonicalZeroBasedUnitLoop(outer, row) ||
      !scalarZeroDefinition(previous, row) || outer.body->statements.size() != 3) {
    return false;
  }
  const MirStmt& columnInit = *outer.body->statements[0];
  const MirStmt& inner = *outer.body->statements[1];
  const MirStmt& rowUpdate = *outer.body->statements[2];
  std::string column;
  std::string rowStep;
  if (!canonicalZeroBasedUnitLoop(inner, column) ||
      !scalarZeroDefinition(columnInit, column) || !sameLoopExtent(outer, inner) ||
      !matchStepExpr(rowUpdate.expr.get(), row, rowStep) || rowStep != "1" ||
      inner.body->statements.size() != 2) {
    return false;
  }
  const MirStmt& copy = *inner.body->statements[0];
  const MirStmt& columnUpdate = *inner.body->statements[1];
  std::string columnStep;
  const MirAddress* source =
      copy.expr && copy.expr->kind == MirExprKind::Load ? copy.expr->address.get() : nullptr;
  if (copy.kind != MirStmtKind::Store || !copy.address || !source ||
      !matchStepExpr(columnUpdate.expr.get(), column, columnStep) ||
      columnStep != "1" || copy.address->name == source->name ||
      !matrixElementAddress(copy.address.get(), copy.address->name, row, column) ||
      !matrixElementAddress(source, source->name, column, row)) {
    return false;
  }
  auto destinationType = globalTypes.find(copy.address->name);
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
      intValue(*inner.condition->operands[1]) !=
          static_cast<std::int64_t>(destinationType->second.dims[1])) {
    return false;
  }
  relation.swapped = copy.address->name;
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
    MirStmt& previous, MirStmt& outer,
    const std::unordered_map<std::string, std::string>& axisSwaps,
    const std::unordered_map<std::string, Type>& globalTypes,
    bool allowRowKernel) {
  std::string row;
  if (!canonicalZeroBasedUnitLoop(outer, row) ||
      !scalarZeroDefinition(previous, row) || outer.body->statements.size() != 3) {
    return false;
  }
  MirStmt& columnInit = *outer.body->statements[0];
  MirStmt& columnLoop = *outer.body->statements[1];
  MirStmt& rowUpdate = *outer.body->statements[2];
  std::string column;
  std::string rowStep;
  if (!canonicalZeroBasedUnitLoop(columnLoop, column) ||
      !scalarZeroDefinition(columnInit, column) ||
      !matchStepExpr(rowUpdate.expr.get(), row, rowStep) || rowStep != "1" ||
      columnLoop.body->statements.size() != 5) {
    return false;
  }
  MirStmt& reductionInit = *columnLoop.body->statements[0];
  MirStmt& sumLocal = *columnLoop.body->statements[1];
  MirStmt& reductionLoop = *columnLoop.body->statements[2];
  MirStmt& outputStore = *columnLoop.body->statements[3];
  MirStmt& columnUpdate = *columnLoop.body->statements[4];
  std::string reduction;
  std::string columnStep;
  if (!canonicalZeroBasedUnitLoop(reductionLoop, reduction) ||
      !scalarZeroDefinition(reductionInit, reduction) ||
      !scalarZeroDefinition(sumLocal, sumLocal.local.name) ||
      sumLocal.kind != MirStmtKind::Local ||
      !sameLoopExtent(outer, columnLoop) ||
      !sameLoopExtent(outer, reductionLoop) ||
      !matchStepExpr(columnUpdate.expr.get(), column, columnStep) ||
      columnStep != "1" || reductionLoop.body->statements.size() != 2 ||
      outputStore.kind != MirStmtKind::Store || !outputStore.address ||
      !isLoadOf(outputStore.expr.get(), sumLocal.local.name)) {
    return false;
  }
  MirStmt& guarded = *reductionLoop.body->statements[0];
  MirStmt& reductionUpdate = *reductionLoop.body->statements[1];
  std::string reductionStep;
  if (guarded.kind != MirStmtKind::If || !guarded.condition ||
      !guarded.thenStmt || guarded.elseStmt ||
      !matchStepExpr(reductionUpdate.expr.get(), reduction, reductionStep) ||
      reductionStep != "1") {
    return false;
  }
  MirStmt* accumulation = guarded.thenStmt.get();
  if (accumulation->kind == MirStmtKind::Block &&
      accumulation->statements.size() == 1) {
    accumulation = accumulation->statements[0].get();
  }
  if (accumulation->kind != MirStmtKind::Store ||
      !isScalarAddressOf(accumulation->address.get(), sumLocal.local.name) ||
      !accumulation->expr || accumulation->expr->kind != MirExprKind::Binary ||
      accumulation->expr->op != "+" || accumulation->expr->operands.size() != 2) {
    return false;
  }
  const MirExpr* product = nullptr;
  if (isLoadOf(accumulation->expr->operands[0].get(), sumLocal.local.name)) {
    product = accumulation->expr->operands[1].get();
  } else if (isLoadOf(accumulation->expr->operands[1].get(), sumLocal.local.name)) {
    product = accumulation->expr->operands[0].get();
  }
  if (!product || product->kind != MirExprKind::Binary ||
      product->op != "*" || product->operands.size() != 2) {
    return false;
  }
  const MirAddress* maskLhs = nullptr;
  const MirAddress* maskRhs = nullptr;
  if (!matchEvenProductCondition(guarded.condition.get(), maskLhs, maskRhs)) {
    return false;
  }
  const MirAddress* productLhs = loadedAddress(product->operands[0].get());
  const MirAddress* productRhs = loadedAddress(product->operands[1].get());
  if (!productLhs || !productRhs) return false;

  const MirAddress* maskScalar = nullptr;
  const MirAddress* maskMatrix = nullptr;
  const MirAddress* productScalar = nullptr;
  const MirAddress* productMatrix = nullptr;
  auto outputType = globalTypes.find(outputStore.address->name);
  if (allowRowKernel &&
      splitConditionalRowOperands(*maskLhs, *maskRhs, row, column, reduction,
                                  maskScalar, maskMatrix) &&
      splitConditionalRowOperands(*productLhs, *productRhs, row, column, reduction,
                                  productScalar, productMatrix) &&
      outputStore.address->indices.size() == 2 &&
      addressUsesIndices(*outputStore.address, row, column) &&
      outputStore.address->name != maskScalar->name &&
      outputStore.address->name != maskMatrix->name &&
      outputStore.address->name != productScalar->name &&
      outputStore.address->name != productMatrix->name &&
      outputType != globalTypes.end() && outputType->second.dims.size() == 2) {
    auto maskType = globalTypes.find(maskMatrix->name);
    auto productType = globalTypes.find(productMatrix->name);
    if (maskType != globalTypes.end() && productType != globalTypes.end() &&
        maskType->second.dims == outputType->second.dims &&
        productType->second.dims == outputType->second.dims) {
      auto vector = std::make_unique<MirStmt>();
      vector->kind = MirStmtKind::VectorMulAdd;
      vector->loc = reductionLoop.loc;
      vector->address = cloneMirAddress(*outputStore.address);
      vector->address->indices[1] = makeIntConst(outputStore.loc, 0);
      vector->sourceAddress = matrixOrigin(*maskMatrix);
      vector->coefficientAddress = matrixOrigin(*productMatrix);
      vector->condition = makeAddressExpr(scalarRowBase(*maskScalar));
      vector->secondaryExpr = makeAddressExpr(scalarRowBase(*productScalar));
      vector->expr = cloneMirExpr(*columnLoop.condition->operands[1]);
      vector->operands.push_back(
          cloneMirExpr(*reductionLoop.condition->operands[1]));
      vector->operands.push_back(makeIntConst(
          vector->loc, static_cast<std::int64_t>(outputType->second.dims[1])));
      vector->metadata["mode"] = "conditional-dot-row-i32";
      vector->metadata["vector_width"] = "8";
      vector->metadata["axis_swap_relation"] =
          "proven_complete_no_intervening_write";
      MirStmtPtr preservedRowUpdate = std::move(outer.body->statements[2]);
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
  vector->loc = reductionLoop.loc;
  vector->address = std::move(maskLhsBase);
  vector->sourceAddress = std::move(maskRhsBase);
  vector->coefficientAddress = std::move(productLhsBase);
  vector->condition = makeAddressExpr(std::move(productRhsBase));
  vector->expr = cloneMirExpr(*reductionLoop.condition->operands[1]);
  vector->metadata["mode"] = "conditional-dot-i32";
  vector->metadata["reduction"] = sumLocal.local.name;
  vector->metadata["vector_width"] = "8";
  vector->metadata["axis_swap_relation"] = "proven_complete_no_intervening_write";

  auto& body = columnLoop.body->statements;
  body.erase(body.begin());
  body[1] = std::move(vector);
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
    bool allowRowKernel) {
  if (stmt.kind != MirStmtKind::Block) return false;
  bool changed = false;
  std::unordered_map<std::string, std::string> axisSwaps;
  for (std::size_t index = 0; index < stmt.statements.size(); ++index) {
    MirStmt& current = *stmt.statements[index];
    if (index != 0) {
      changed |= tryVectorizeAxisSwapConditionalDot(
          *stmt.statements[index - 1], current, axisSwaps, globalTypes,
          allowRowKernel);
    }

    invalidateAxisSwapRelations(current, axisSwaps);
    if (index != 0) {
      MatrixAxisSwapRelation relation;
      if (matchCompleteMatrixAxisSwap(*stmt.statements[index - 1], current,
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
    for (const MirDecl& global : module.globals) {
      if (global.type.dims.size() == 2) globalTypes[global.name] = global.type;
    }
    bool changed = false;
    for (MirFunction& function : module.functions) {
      if (function.body) {
        changed |= vectorizeAxisSwapConditionalDots(*function.body, globalTypes,
                                                    false);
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
    for (const MirDecl& global : module.globals) {
      if (global.type.dims.size() == 2) globalTypes[global.name] = global.type;
    }
    bool changed = false;
    for (MirFunction& function : module.functions) {
      if (function.body) {
        changed |= vectorizeAxisSwapConditionalDots(*function.body, globalTypes,
                                                    true);
      }
    }
    return changed;
  }
};


MC_DEFINE_MIR_PASS_FACTORY(AxisSwapConditionalDotPass)
MC_DEFINE_MIR_PASS_FACTORY(AxisSwapConditionalRowPass)

}  // namespace mc::mir_detail
