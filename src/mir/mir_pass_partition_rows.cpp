#include "mir_pass_support.h"

namespace mc::mir_detail {
namespace {

const MirStmt* dotRowStatement(const MirFunction& function) {
  if (!function.body || function.body->kind != MirStmtKind::Block) return nullptr;
  const MirStmt* result = nullptr;
  for (const MirStmtPtr& statement : function.body->statements) {
    auto mode = statement->metadata.find("mode");
    if (statement->kind == MirStmtKind::VectorMulAdd &&
        mode != statement->metadata.end() && mode->second == "dot-row-i32") {
      if (result || !statement->address || !statement->sourceAddress ||
          !statement->coefficientAddress || !statement->expr ||
          !statement->secondaryExpr || statement->operands.size() != 1) {
        return nullptr;
      }
      result = statement.get();
      continue;
    }
    if (statement->kind == MirStmtKind::Return) {
      if (statement->expr && exprHasSideEffects(*statement->expr)) return nullptr;
      continue;
    }
    if (statement->kind != MirStmtKind::Nop) {
      return nullptr;
    }
  }
  return result;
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
      function.metadata["persistent_outer_lower"] != "proven-zero" ||
      !function.body || function.body->kind != MirStmtKind::Block) {
    return false;
  }
  MirStmt* version = nullptr;
  for (MirStmtPtr& statement : function.body->statements) {
    if (statement->kind == MirStmtKind::If && statement->thenStmt &&
        statement->thenStmt->kind == MirStmtKind::Block) {
      if (version) return false;
      version = statement.get();
    } else if (statement->kind != MirStmtKind::Nop &&
               statement->kind != MirStmtKind::Local &&
               statement->kind != MirStmtKind::Return) {
      return false;
    }
  }
  if (!version) {
    return false;
  }

  MirStmt* outerLoop = nullptr;
  std::size_t outerLoopPosition = 0;
  for (std::size_t index = 0; index < version->thenStmt->statements.size();
       ++index) {
    MirStmt& statement = *version->thenStmt->statements[index];
    if (statement.kind == MirStmtKind::While &&
        statement.metadata["persistent_parallel_outer"] ==
            "partition_independent") {
      if (outerLoop) return false;
      outerLoop = &statement;
      outerLoopPosition = index;
    }
  }
  if (!outerLoop || outerLoop->metadata["step"] != "1" ||
      !outerLoop->condition ||
      outerLoop->condition->kind != MirExprKind::Binary ||
      outerLoop->condition->op != "<" ||
      outerLoop->condition->operands.size() != 2 || !outerLoop->body ||
      outerLoop->body->kind != MirStmtKind::Block) {
    return false;
  }

  const std::string outerName = outerLoop->metadata["induction"];
  MirStmt* outerLocal = nullptr;
  std::size_t outerLocalPosition = version->thenStmt->statements.size();
  for (std::size_t index = 0; index < version->thenStmt->statements.size();
       ++index) {
    MirStmtPtr& statement = version->thenStmt->statements[index];
    if (statement->kind == MirStmtKind::Local &&
        statement->local.name == outerName) {
      if (outerLocal) return false;
      outerLocal = statement.get();
      outerLocalPosition = index;
    }
  }
  if (!outerLocal || !outerLocal->local.init ||
      outerLocal->local.init->kind != MirInitKind::Expr ||
      !outerLocal->local.init->expr ||
      outerLocalPosition >= outerLoopPosition) {
    return false;
  }
  for (std::size_t index = outerLocalPosition + 1; index < outerLoopPosition;
       ++index) {
    if (stmtStoresScalarName(*version->thenStmt->statements[index], outerName)) {
      return false;
    }
  }

  MirStmt* callStatement = nullptr;
  MirStmt* latch = nullptr;
  for (MirStmtPtr& statement : outerLoop->body->statements) {
    if (statement->kind == MirStmtKind::Eval && statement->expr &&
        statement->expr->kind == MirExprKind::Call) {
      if (callStatement) return false;
      callStatement = statement.get();
    } else if (statement->kind == MirStmtKind::Store &&
               isScalarAddressOf(statement->address.get(), outerName) &&
               matchCommutativeLoadConstBinary(statement->expr.get(), "+",
                                               outerName, 1)) {
      if (latch) return false;
      latch = statement.get();
    } else if (statement->kind != MirStmtKind::Nop) {
      return false;
    }
  }
  if (!callStatement || !latch) {
    return false;
  }

  auto callee = functions.find(callStatement->expr->callee);
  if (callee == functions.end() ||
      callStatement->expr->operands.size() != callee->second->params.size()) {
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
  Type coefficientType;
  bool foundCoefficientType = false;
  auto globalCoefficient = globalTypes.find(dot->coefficientAddress->name);
  if (globalCoefficient != globalTypes.end()) {
    coefficientType = globalCoefficient->second;
    foundCoefficientType = true;
  }
  for (const ParameterInfo& parameter : callee->second->params) {
    if (parameter.name == dot->coefficientAddress->name) {
      coefficientType = parameter.type;
      foundCoefficientType = true;
      break;
    }
  }
  if (!foundCoefficientType || coefficientType.dims.empty() ||
      coefficientType.dims.back() <= 0) {
    return false;
  }
  const std::string* outputRow =
      scalarLoadName(dot->address->indices.front().get());
  if (!outputRow) return false;

  std::unordered_map<std::string, MirExprPtr> substitutions;
  std::size_t outputParameterIndex = callee->second->params.size();
  for (std::size_t index = 0; index < callee->second->params.size(); ++index) {
    substitutions[callee->second->params[index].name] =
        cloneMirExpr(*callStatement->expr->operands[index]);
    if (callee->second->params[index].name == *outputRow) {
      outputParameterIndex = index;
    }
  }
  if (outputParameterIndex == callee->second->params.size() ||
      !isLoadOf(callStatement->expr->operands[outputParameterIndex].get(),
                outerName)) {
    return false;
  }
  substitutions[*outputRow] = makeIntConst(outerLoop->loc, 0);

  auto blocked = std::make_unique<MirStmt>();
  blocked->kind = MirStmtKind::VectorMulAdd;
  blocked->loc = outerLoop->loc;
  blocked->address = substituteAddress(*dot->address, substitutions);
  blocked->sourceAddress =
      substituteAddress(*dot->sourceAddress, substitutions);
  blocked->coefficientAddress =
      substituteAddress(*dot->coefficientAddress, substitutions);
  blocked->expr = substituteExpr(*dot->expr, substitutions);
  blocked->secondaryExpr =
      roundDownFour(outerLoop->loc, *outerLoop->condition->operands[1]);
  blocked->operands.push_back(
      substituteExpr(*dot->secondaryExpr, substitutions));
  blocked->operands.push_back(substituteExpr(*dot->operands[0], substitutions));
  blocked->operands.push_back(makeIntConst(
      outerLoop->loc, coefficientType.dims.back()));
  blocked->metadata["mode"] = "partitioned-row-recurrence-block-i32";
  blocked->metadata["block_rows"] = "4";
  blocked->metadata["proof"] =
      "partition-closed-inplace-linear-row-recurrence-v1";

  MirExprPtr blockRows = cloneMirExpr(*blocked->secondaryExpr);
  auto fastBlock = std::make_unique<MirStmt>();
  fastBlock->kind = MirStmtKind::Block;
  fastBlock->loc = outerLoop->loc;
  fastBlock->statements.push_back(std::move(blocked));
  fastBlock->statements.push_back(makeScalarStore(
      outerLoop->loc, outerName, Type::intType(),
      std::move(blockRows)));

  auto versioned = std::make_unique<MirStmt>();
  versioned->kind = MirStmtKind::If;
  versioned->loc = outerLoop->loc;
  versioned->condition = makeBinaryExpr(
      outerLoop->loc, "==",
      makeBinaryExpr(outerLoop->loc, "%",
                     cloneMirExpr(*fastBlock->statements.front()->expr),
                     makeIntConst(outerLoop->loc, 4)),
      makeIntConst(outerLoop->loc, 0));
  versioned->thenStmt = std::move(fastBlock);
  versioned->metadata["partitioned_row_block_guard"] =
      "column-count-multiple-of-four";
  version->thenStmt->statements.insert(
      version->thenStmt->statements.begin() +
          static_cast<std::ptrdiff_t>(outerLoopPosition),
      std::move(versioned));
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
