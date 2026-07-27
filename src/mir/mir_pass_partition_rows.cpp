#include "mir_pass_support.h"

namespace mc::mir_detail {
namespace {

const MirStmt* dotRowStatement(const MirFunction& function) {
  if (!function.body || function.body->kind != MirStmtKind::Block ||
      function.body->statements.size() != 2) {
    return nullptr;
  }
  const MirStmt& vector = *function.body->statements.front();
  auto mode = vector.metadata.find("mode");
  if (vector.kind != MirStmtKind::VectorMulAdd ||
      mode == vector.metadata.end() || mode->second != "dot-row-i32" ||
      !vector.address || !vector.sourceAddress || !vector.coefficientAddress ||
      !vector.expr || !vector.secondaryExpr || vector.operands.size() != 1) {
    return nullptr;
  }
  return &vector;
}

MirExprPtr roundDownFour(SourceLocation loc, const MirExpr& value) {
  return makeBinaryExpr(
      loc, "-", cloneMirExpr(value),
      makeBinaryExpr(loc, "%", cloneMirExpr(value), makeIntConst(loc, 4)));
}

bool blockPartitionWorker(
    MirFunction& function,
    const std::unordered_map<std::string, const MirFunction*>& functions,
    const std::unordered_map<std::string, Type>& globalTypes) {
  if (function.metadata["persistent_parallel_worker"] !=
          "partition-independent-v1" ||
      !function.body || function.body->kind != MirStmtKind::Block ||
      function.body->statements.size() != 3) {
    return false;
  }
  MirStmt& version = *function.body->statements[1];
  if (version.kind != MirStmtKind::If || !version.thenStmt ||
      version.thenStmt->kind != MirStmtKind::Block ||
      version.thenStmt->statements.size() != 2) {
    return false;
  }
  MirStmt& outerLocal = *version.thenStmt->statements[0];
  MirStmt& outerLoop = *version.thenStmt->statements[1];
  if (outerLocal.kind != MirStmtKind::Local || !outerLocal.local.init ||
      outerLocal.local.init->kind != MirInitKind::Expr ||
      !outerLocal.local.init->expr || outerLoop.kind != MirStmtKind::While ||
      outerLoop.metadata["persistent_parallel_outer"] !=
          "partition_independent" ||
      outerLoop.metadata["step"] != "1" || !outerLoop.condition ||
      outerLoop.condition->kind != MirExprKind::Binary ||
      outerLoop.condition->op != "<" ||
      outerLoop.condition->operands.size() != 2 || !outerLoop.body ||
      outerLoop.body->kind != MirStmtKind::Block ||
      outerLoop.body->statements.size() != 2) {
    return false;
  }
  MirStmt& callStatement = *outerLoop.body->statements[0];
  MirStmt& latch = *outerLoop.body->statements[1];
  if (callStatement.kind != MirStmtKind::Eval || !callStatement.expr ||
      callStatement.expr->kind != MirExprKind::Call ||
      callStatement.expr->operands.size() != 4 ||
      latch.kind != MirStmtKind::Store ||
      !isScalarAddressOf(latch.address.get(), outerLocal.local.name) ||
      !matchCommutativeLoadConstBinary(
          latch.expr.get(), "+", outerLocal.local.name, 1)) {
    return false;
  }

  auto callee = functions.find(callStatement.expr->callee);
  if (callee == functions.end() || callee->second->params.size() != 4) {
    return false;
  }
  const MirStmt* dot = dotRowStatement(*callee->second);
  if (!dot || dot->address->name != dot->sourceAddress->name ||
      dot->address->name == dot->coefficientAddress->name ||
      dot->address->type.scalar != ScalarKind::Int ||
      dot->coefficientAddress->type.scalar != ScalarKind::Int ||
      dot->address->indices.empty()) {
    return false;
  }
  auto coefficientType = globalTypes.find(dot->coefficientAddress->name);
  if (coefficientType == globalTypes.end() ||
      coefficientType->second.dims.empty() ||
      coefficientType->second.dims.back() <= 0) {
    return false;
  }
  const std::string* outputRow =
      scalarLoadName(dot->address->indices.front().get());
  if (!outputRow) return false;

  std::unordered_map<std::string, MirExprPtr> substitutions;
  std::size_t outputParameterIndex = callee->second->params.size();
  for (std::size_t index = 0; index < callee->second->params.size(); ++index) {
    substitutions[callee->second->params[index].name] =
        cloneMirExpr(*callStatement.expr->operands[index]);
    if (callee->second->params[index].name == *outputRow) {
      outputParameterIndex = index;
    }
  }
  if (outputParameterIndex == callee->second->params.size() ||
      !isLoadOf(callStatement.expr->operands[outputParameterIndex].get(),
                outerLocal.local.name)) {
    return false;
  }
  substitutions[*outputRow] = makeIntConst(outerLoop.loc, 0);

  auto blocked = std::make_unique<MirStmt>();
  blocked->kind = MirStmtKind::VectorMulAdd;
  blocked->loc = outerLoop.loc;
  blocked->address = substituteAddress(*dot->address, substitutions);
  blocked->sourceAddress =
      substituteAddress(*dot->sourceAddress, substitutions);
  blocked->coefficientAddress =
      substituteAddress(*dot->coefficientAddress, substitutions);
  blocked->expr = substituteExpr(*dot->expr, substitutions);
  blocked->secondaryExpr =
      roundDownFour(outerLoop.loc, *outerLoop.condition->operands[1]);
  blocked->operands.push_back(
      substituteExpr(*dot->secondaryExpr, substitutions));
  blocked->operands.push_back(substituteExpr(*dot->operands[0], substitutions));
  blocked->operands.push_back(makeIntConst(
      outerLoop.loc, coefficientType->second.dims.back()));
  blocked->metadata["mode"] = "partitioned-row-recurrence-block-i32";
  blocked->metadata["block_rows"] = "4";
  blocked->metadata["proof"] =
      "partition-closed-inplace-linear-row-recurrence-v1";

  MirExprPtr blockRows = cloneMirExpr(*blocked->secondaryExpr);
  auto fastBlock = std::make_unique<MirStmt>();
  fastBlock->kind = MirStmtKind::Block;
  fastBlock->loc = outerLoop.loc;
  fastBlock->statements.push_back(std::move(blocked));
  fastBlock->statements.push_back(makeScalarStore(
      outerLoop.loc, outerLocal.local.name, Type::intType(),
      std::move(blockRows)));

  auto versioned = std::make_unique<MirStmt>();
  versioned->kind = MirStmtKind::If;
  versioned->loc = outerLoop.loc;
  versioned->condition = makeBinaryExpr(
      outerLoop.loc, "==",
      makeBinaryExpr(outerLoop.loc, "%",
                     cloneMirExpr(*fastBlock->statements.front()->expr),
                     makeIntConst(outerLoop.loc, 4)),
      makeIntConst(outerLoop.loc, 0));
  versioned->thenStmt = std::move(fastBlock);
  versioned->metadata["partitioned_row_block_guard"] =
      "column-count-multiple-of-four";
  version.thenStmt->statements.insert(
      version.thenStmt->statements.begin() + 1, std::move(versioned));
  function.metadata["partitioned_row_recurrence_block"] =
      "four-row-delta-correction-v1";
  return true;
}

class PartitionedRowRecurrenceBlockPass final : public MirPass {
 public:
  std::string name() const override {
    return "partitioned-row-recurrence-block";
  }

  bool run(MirModule& module) override {
    std::unordered_map<std::string, const MirFunction*> functions;
    std::unordered_map<std::string, Type> globalTypes;
    for (const MirDecl& global : module.globals) {
      globalTypes[global.name] = global.type;
    }
    for (const MirFunction& function : module.functions) {
      functions[function.name] = &function;
    }
    bool changed = false;
    for (MirFunction& function : module.functions) {
      changed |= blockPartitionWorker(function, functions, globalTypes);
    }
    if (changed) {
      module.metadata["partitioned_row_recurrence_block"] =
          "four-row-delta-correction-v1";
    }
    return changed;
  }
};

}  // namespace

MC_DEFINE_MIR_PASS_FACTORY(PartitionedRowRecurrenceBlockPass)

}  // namespace mc::mir_detail
