#include "mir_pass_support.h"

namespace mc::mir_detail {

MirExprPtr loadFromAddress(std::unique_ptr<MirAddress> address) {
  auto load = std::make_unique<MirExpr>();
  load->kind = MirExprKind::Load;
  load->loc = address->loc;
  load->type = Type::intType();
  load->address = std::move(address);
  return load;
}

bool tryInterchangeRowUpdate(MirStmt& block, std::size_t loopIndex,
                             const MirStmt& outerLoop) {
  auto canonical = outerLoop.metadata.find("canonical");
  auto lower = outerLoop.metadata.find("lower");
  auto step = outerLoop.metadata.find("step");
  auto boundOp = outerLoop.metadata.find("bound_op");
  auto induction = outerLoop.metadata.find("induction");
  if (block.kind != MirStmtKind::Block || loopIndex == 0 ||
      outerLoop.kind != MirStmtKind::While ||
      canonical == outerLoop.metadata.end() || canonical->second != "true" ||
      lower == outerLoop.metadata.end() || lower->second != "0" ||
      step == outerLoop.metadata.end() || step->second != "1" ||
      boundOp == outerLoop.metadata.end() || boundOp->second != "<" ||
      induction == outerLoop.metadata.end() || induction->second.empty() ||
      !outerLoop.condition || outerLoop.condition->kind != MirExprKind::Binary ||
      outerLoop.condition->operands.size() != 2) {
    return false;
  }
  MirStmt& rowLoop = *block.statements[loopIndex];
  MirStmt& columnInit = *block.statements[loopIndex - 1];
  const std::string& row = induction->second;
  if (rowLoop.kind != MirStmtKind::While ||
      rowLoop.metadata["canonical"] != "true" ||
      rowLoop.metadata["step"] != "1" ||
      rowLoop.metadata["bound_op"] != "<" ||
      !rowLoop.condition || rowLoop.condition->kind != MirExprKind::Binary ||
      rowLoop.condition->operands.size() != 2 || !rowLoop.body ||
      rowLoop.body->kind != MirStmtKind::Block ||
      rowLoop.body->statements.size() != 5 ||
      columnInit.kind != MirStmtKind::Store || !columnInit.address ||
      !columnInit.address->indices.empty() ||
      !isLoadOf(columnInit.expr.get(), row)) {
    return false;
  }
  const std::string column = rowLoop.metadata["induction"];
  if (column.empty() || columnInit.address->name != column ||
      !isLoadOf(rowLoop.condition->operands[0].get(), column) ||
      exprSummary(*rowLoop.condition->operands[1]) !=
          exprSummary(*outerLoop.condition->operands[1])) {
    return false;
  }

  MirStmt& accumulatorInit = *rowLoop.body->statements[0];
  MirStmt& reductionInit = *rowLoop.body->statements[1];
  MirStmt& reductionLoop = *rowLoop.body->statements[2];
  MirStmt& outputStore = *rowLoop.body->statements[3];
  MirStmt& columnUpdate = *rowLoop.body->statements[4];
  if (accumulatorInit.kind != MirStmtKind::Store ||
      !accumulatorInit.address || !accumulatorInit.address->indices.empty() ||
      !accumulatorInit.expr || accumulatorInit.expr->kind != MirExprKind::Load ||
      !accumulatorInit.expr->address ||
      reductionInit.kind != MirStmtKind::Store || !reductionInit.address ||
      !reductionInit.address->indices.empty() ||
      !isIntegerConstant(reductionInit.expr.get(), 0) ||
      reductionLoop.kind != MirStmtKind::While ||
      reductionLoop.metadata["canonical"] != "true" ||
      reductionLoop.metadata["lower"] != "0" ||
      reductionLoop.metadata["step"] != "1" ||
      reductionLoop.metadata["bound_op"] != "<" ||
      !reductionLoop.condition ||
      reductionLoop.condition->kind != MirExprKind::Binary ||
      reductionLoop.condition->operands.size() != 2 ||
      !isLoadOf(reductionLoop.condition->operands[1].get(), row) ||
      !reductionLoop.body || reductionLoop.body->kind != MirStmtKind::Block ||
      reductionLoop.body->statements.size() != 2 ||
      outputStore.kind != MirStmtKind::Store || !outputStore.address ||
      !outputStore.expr ||
      !isLoadOf(outputStore.expr.get(), accumulatorInit.address->name)) {
    return false;
  }
  const std::string reduction = reductionLoop.metadata["induction"];
  if (reduction.empty() || reductionInit.address->name != reduction ||
      !isLoadOf(reductionLoop.condition->operands[0].get(), reduction)) {
    return false;
  }
  std::string reductionStep;
  std::string columnStep;
  MirStmt& recurrence = *reductionLoop.body->statements[0];
  MirStmt& reductionUpdate = *reductionLoop.body->statements[1];
  if (!matchStepExpr(reductionUpdate.expr.get(), reduction, reductionStep) ||
      reductionStep != "1" ||
      !matchStepExpr(columnUpdate.expr.get(), column, columnStep) ||
      columnStep != "1" ||
      recurrence.kind != MirStmtKind::Store || !recurrence.address ||
      !recurrence.address->indices.empty() ||
      recurrence.address->name != accumulatorInit.address->name ||
      !recurrence.expr || recurrence.expr->kind != MirExprKind::Binary ||
      (recurrence.expr->op != "+" && recurrence.expr->op != "-") ||
      recurrence.expr->operands.size() != 2) {
    return false;
  }

  const MirExpr* product = nullptr;
  std::string operation = recurrence.expr->op;
  if (operation == "-") {
    if (!isLoadOf(recurrence.expr->operands[0].get(),
                  accumulatorInit.address->name)) {
      return false;
    }
    product = recurrence.expr->operands[1].get();
  } else {
    if (isLoadOf(recurrence.expr->operands[0].get(),
                 accumulatorInit.address->name)) {
      product = recurrence.expr->operands[1].get();
    } else if (isLoadOf(recurrence.expr->operands[1].get(),
                        accumulatorInit.address->name)) {
      product = recurrence.expr->operands[0].get();
    }
  }
  if (!product || product->kind != MirExprKind::Binary || product->op != "*" ||
      product->operands.size() != 2) {
    return false;
  }
  const MirAddress* coefficient = nullptr;
  const MirAddress* source = nullptr;
  for (int side = 0; side < 2; ++side) {
    const MirAddress* candidateCoefficient =
        loadedVectorAddress(product->operands[side].get());
    const MirAddress* candidateSource =
        loadedVectorAddress(product->operands[1 - side].get());
    if (candidateCoefficient && candidateSource &&
        addressHasTwoScalarIndices(*candidateCoefficient, row, reduction) &&
        addressHasTwoScalarIndices(*candidateSource, reduction, column)) {
      coefficient = candidateCoefficient;
      source = candidateSource;
      break;
    }
  }
  const MirAddress& destination = *accumulatorInit.expr->address;
  if (!coefficient || !source ||
      !addressHasTwoScalarIndices(destination, row, column) ||
      !addressHasTwoScalarIndices(*outputStore.address, row, column) ||
      !sameVectorAddress(destination, *outputStore.address) ||
      destination.name != coefficient->name || destination.name != source->name ||
      destination.type.scalar != ScalarKind::Int) {
    return false;
  }

  SourceLocation loc = rowLoop.loc;
  auto vector = std::make_unique<MirStmt>();
  vector->kind = MirStmtKind::VectorAxpy;
  vector->loc = loc;
  vector->address = cloneMirAddress(destination);
  vector->address->indices[1] =
      makeScalarLoad(loc, row, Type::intType());
  vector->sourceAddress = cloneMirAddress(*source);
  vector->sourceAddress->indices[1] =
      makeScalarLoad(loc, row, Type::intType());
  vector->condition = loadFromAddress(cloneMirAddress(*coefficient));
  vector->expr = makeBinaryExpr(
      loc, "-", cloneMirExpr(*rowLoop.condition->operands[1]),
      makeScalarLoad(loc, row, Type::intType()));
  vector->metadata["operation"] = operation;
  vector->metadata["element_type"] = "i32";
  vector->metadata["alias_guard"] = "runtime";
  vector->metadata["row_update_interchange"] = "k_outer";

  MirStmtPtr exchangedLoop = cloneMirStmt(reductionLoop);
  exchangedLoop->body->statements.clear();
  exchangedLoop->body->statements.push_back(std::move(vector));
  exchangedLoop->body->statements.push_back(cloneMirStmt(reductionUpdate));
  exchangedLoop->metadata["row_update_interchange"] = "k_outer";

  auto replacement = std::make_unique<MirStmt>();
  replacement->kind = MirStmtKind::Block;
  replacement->loc = loc;
  replacement->metadata["row_update_interchange"] = "k_outer";
  replacement->statements.push_back(cloneMirStmt(reductionInit));
  replacement->statements.push_back(std::move(exchangedLoop));

  auto finalAddress = cloneMirAddress(destination);
  finalAddress->indices[1] = makeBinaryExpr(
      loc, "-", cloneMirExpr(*rowLoop.condition->operands[1]),
      makeIntConst(loc, 1));
  replacement->statements.push_back(makeScalarStore(
      loc, accumulatorInit.address->name, Type::intType(),
      loadFromAddress(std::move(finalAddress))));
  replacement->statements.push_back(makeScalarStore(
      loc, column, Type::intType(),
      cloneMirExpr(*rowLoop.condition->operands[1])));
  block.statements[loopIndex] = std::move(replacement);
  return true;
}

bool interchangeRowUpdates(MirStmt& stmt, const MirStmt* enclosingLoop = nullptr) {
  bool changed = false;
  if (stmt.kind == MirStmtKind::Block) {
    for (std::size_t index = 0; index < stmt.statements.size(); ++index) {
      if (enclosingLoop) {
        changed |= tryInterchangeRowUpdate(stmt, index, *enclosingLoop);
      }
      MirStmt* child = stmt.statements[index].get();
      changed |= interchangeRowUpdates(
          *child, child->kind == MirStmtKind::While ? child : enclosingLoop);
    }
    return changed;
  }
  if (stmt.thenStmt) changed |= interchangeRowUpdates(*stmt.thenStmt, enclosingLoop);
  if (stmt.elseStmt) changed |= interchangeRowUpdates(*stmt.elseStmt, enclosingLoop);
  if (stmt.body) {
    changed |= interchangeRowUpdates(
        *stmt.body, stmt.kind == MirStmtKind::While ? &stmt : enclosingLoop);
  }
  return changed;
}

class RowUpdateInterchangePass final : public MirPass {
 public:
  std::string name() const override { return "row-update-interchange"; }
  bool run(MirModule& module) override {
    bool changed = false;
    for (MirFunction& function : module.functions) {
      if (function.body) changed |= interchangeRowUpdates(*function.body);
    }
    return changed;
  }
};

bool tryVectorizeDivAdd(MirStmtPtr& loop) {
  std::string induction;
  MirStmt* store = nullptr;
  MirExpr* upper = nullptr;
  if (!matchCanonicalVectorLoop(loop, induction, store, upper) ||
      store->expr->type.scalar != ScalarKind::Float || !store->expr->type.dims.empty()) {
    return false;
  }
  const MirExpr* add = store->expr.get();
  if (add->kind != MirExprKind::Binary || add->op != "+" || add->operands.size() != 2) {
    return false;
  }
  const MirExpr* division = nullptr;
  const MirExpr* addend = nullptr;
  for (int side = 0; side < 2; ++side) {
    if (add->operands[side]->kind == MirExprKind::Binary &&
        add->operands[side]->op == "/") {
      division = add->operands[side].get();
      addend = add->operands[1 - side].get();
      break;
    }
  }
  if (!division || division->operands.size() != 2 || !addend ||
      exprReadsName(addend, induction) || exprHasSideEffects(*addend)) {
    return false;
  }
  const MirAddress* loaded = loadedVectorAddress(division->operands[0].get());
  const MirExpr* divisor = division->operands[1].get();
  if (!loaded || !sameVectorAddress(*loaded, *store->address) || !divisor ||
      exprReadsName(divisor, induction) || exprHasSideEffects(*divisor)) {
    return false;
  }
  MirStmtPtr vector = std::make_unique<MirStmt>();
  vector->kind = MirStmtKind::VectorDivAdd;
  vector->loc = loop->loc;
  vector->address = vectorBaseAddress(*store->address);
  vector->condition = cloneMirExpr(*divisor);
  vector->secondaryExpr = cloneMirExpr(*addend);
  vector->expr = cloneMirExpr(*upper);
  vector->metadata["induction"] = induction;
  vector->metadata["element_type"] = "f32";
  loop = std::move(vector);
  return true;
}

bool vectorizeDivAddStmt(MirStmtPtr& stmt) {
  if (!stmt) return false;
  bool changed = false;
  if (stmt->thenStmt) changed |= vectorizeDivAddStmt(stmt->thenStmt);
  if (stmt->elseStmt) changed |= vectorizeDivAddStmt(stmt->elseStmt);
  if (stmt->body) changed |= vectorizeDivAddStmt(stmt->body);
  for (MirStmtPtr& child : stmt->statements) changed |= vectorizeDivAddStmt(child);
  return tryVectorizeDivAdd(stmt) || changed;
}

class VectorizeDivAddPass final : public MirPass {
 public:
  std::string name() const override { return "vectorize-divadd"; }
  bool run(MirModule& module) override {
    bool changed = false;
    for (MirFunction& function : module.functions) changed |= vectorizeDivAddStmt(function.body);
    return changed;
  }
};


MC_DEFINE_MIR_PASS_FACTORY(RowUpdateInterchangePass)
MC_DEFINE_MIR_PASS_FACTORY(VectorizeDivAddPass)

}  // namespace mc::mir_detail
