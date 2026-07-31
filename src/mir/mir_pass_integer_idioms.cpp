#include "mir_pass_support.h"

namespace mc::mir_detail {

const std::string* scalarLoadName(const MirExpr* expr) {
  if (!expr || expr->kind != MirExprKind::Load || !expr->address ||
      !expr->address->indices.empty()) {
    return nullptr;
  }
  return &expr->address->name;
}

bool isIntegerConstant(const MirExpr* expr, std::int64_t value) {
  return expr && isScalarConst(*expr) && intValue(*expr) == value;
}

bool matchLoadConstBinary(const MirExpr* expr, const std::string& op,
                          const std::string& name, std::int64_t constant) {
  return expr && expr->kind == MirExprKind::Binary && expr->op == op &&
         expr->operands.size() == 2 && scalarLoadName(expr->operands[0].get()) &&
         *scalarLoadName(expr->operands[0].get()) == name &&
         isIntegerConstant(expr->operands[1].get(), constant);
}

bool matchCommutativeLoadConstBinary(const MirExpr* expr, const std::string& op,
                                     const std::string& name, std::int64_t constant) {
  if (!expr || expr->kind != MirExprKind::Binary || expr->op != op ||
      expr->operands.size() != 2) {
    return false;
  }
  const std::string* lhs = scalarLoadName(expr->operands[0].get());
  const std::string* rhs = scalarLoadName(expr->operands[1].get());
  return (lhs && *lhs == name && isIntegerConstant(expr->operands[1].get(), constant)) ||
         (rhs && *rhs == name && isIntegerConstant(expr->operands[0].get(), constant));
}

bool positivePowerOfTwo(std::int64_t value) {
  const std::uint64_t bits = static_cast<std::uint64_t>(value);
  return value > 0 && (bits & (bits - 1U)) == 0;
}

bool matchExactDivisibilityCondition(const MirExpr* condition,
                                     std::string& dividend,
                                     std::int64_t& divisor) {
  if (!condition || condition->kind != MirExprKind::Binary ||
      condition->op != "==" || condition->operands.size() != 2) {
    return false;
  }
  const MirExpr* remainder = nullptr;
  if (isIntegerConstant(condition->operands[0].get(), 0)) {
    remainder = condition->operands[1].get();
  } else if (isIntegerConstant(condition->operands[1].get(), 0)) {
    remainder = condition->operands[0].get();
  }
  if (!remainder || remainder->kind != MirExprKind::Binary ||
      remainder->op != "%" || remainder->operands.size() != 2 ||
      !isScalarConst(*remainder->operands[1])) {
    return false;
  }
  const std::string* name = scalarLoadName(remainder->operands[0].get());
  const std::int64_t candidate = intValue(*remainder->operands[1]);
  if (!name || !positivePowerOfTwo(candidate)) return false;
  dividend = *name;
  divisor = candidate;
  return true;
}

bool markExactDivisionExpr(MirExprPtr& expr, const std::string& dividend,
                           std::int64_t divisor) {
  if (!expr) return false;
  bool changed = false;
  const std::string* loaded =
      expr->kind == MirExprKind::Binary && expr->operands.size() == 2
          ? scalarLoadName(expr->operands[0].get())
          : nullptr;
  if (expr->kind == MirExprKind::Binary && expr->op == "/" && loaded &&
      *loaded == dividend &&
      isIntegerConstant(expr->operands[1].get(), divisor)) {
    expr->metadata["exact_power_of_two_division"] = "true";
    changed = true;
  }
  if (expr->address) {
    for (MirExprPtr& index : expr->address->indices) {
      changed |= markExactDivisionExpr(index, dividend, divisor);
    }
  }
  for (MirExprPtr& operand : expr->operands) {
    changed |= markExactDivisionExpr(operand, dividend, divisor);
  }
  return changed;
}

bool markExactDivisionsUnderFact(MirStmt& stmt, const std::string& dividend,
                                 std::int64_t divisor, bool& available) {
  if (!available) return false;
  bool changed = false;
  if (stmt.local.init && stmt.local.init->expr) {
    changed |= markExactDivisionExpr(stmt.local.init->expr, dividend, divisor);
  }
  changed |= markExactDivisionExpr(stmt.expr, dividend, divisor);
  changed |= markExactDivisionExpr(stmt.secondaryExpr, dividend, divisor);
  changed |= markExactDivisionExpr(stmt.condition, dividend, divisor);
  for (MirExprPtr& operand : stmt.operands) {
    changed |= markExactDivisionExpr(operand, dividend, divisor);
  }

  if (stmt.kind == MirStmtKind::Block) {
    for (MirStmtPtr& child : stmt.statements) {
      changed |= markExactDivisionsUnderFact(*child, dividend, divisor, available);
      if (!available) break;
    }
  } else {
    if (stmt.thenStmt) {
      bool branchAvailable = available;
      changed |= markExactDivisionsUnderFact(*stmt.thenStmt, dividend, divisor,
                                             branchAvailable);
    }
    if (stmt.elseStmt) {
      bool branchAvailable = available;
      changed |= markExactDivisionsUnderFact(*stmt.elseStmt, dividend, divisor,
                                             branchAvailable);
    }
    if (stmt.body) {
      bool bodyAvailable = available;
      changed |= markExactDivisionsUnderFact(*stmt.body, dividend, divisor,
                                             bodyAvailable);
    }
  }

  if ((stmt.kind == MirStmtKind::Store && stmt.address &&
       stmt.address->indices.empty() && stmt.address->name == dividend) ||
      (stmt.kind == MirStmtKind::Local && stmt.local.name == dividend)) {
    available = false;
  }
  return changed;
}

bool propagateExactDivisibility(MirStmt& stmt) {
  bool changed = false;
  if (stmt.kind == MirStmtKind::If && stmt.condition && stmt.thenStmt) {
    std::string dividend;
    std::int64_t divisor = 0;
    if (matchExactDivisibilityCondition(stmt.condition.get(), dividend, divisor)) {
      bool available = true;
      changed |= markExactDivisionsUnderFact(*stmt.thenStmt, dividend, divisor,
                                             available);
    }
  }
  if (stmt.thenStmt) changed |= propagateExactDivisibility(*stmt.thenStmt);
  if (stmt.elseStmt) changed |= propagateExactDivisibility(*stmt.elseStmt);
  if (stmt.body) changed |= propagateExactDivisibility(*stmt.body);
  for (MirStmtPtr& child : stmt.statements) {
    changed |= propagateExactDivisibility(*child);
  }
  return changed;
}

class ExactDivisibilityPass final : public MirPass {
 public:
  std::string name() const override { return "exact-divisibility"; }

  bool run(MirModule& module) override {
    bool changed = false;
    for (MirFunction& function : module.functions) {
      if (function.body) changed |= propagateExactDivisibility(*function.body);
    }
    return changed;
  }
};

bool matchScalarStore(const MirStmt* stmt, const std::string& name,
                      const std::string& op, const std::string& input,
                      std::int64_t constant) {
  return stmt && stmt->kind == MirStmtKind::Store && stmt->address &&
         stmt->address->indices.empty() && stmt->address->name == name &&
         matchLoadConstBinary(stmt->expr.get(), op, input, constant);
}

bool appendSemanticStatements(const MirStmt& stmt,
                              std::vector<const MirStmt*>& statements) {
  if (stmt.kind == MirStmtKind::Nop) return true;
  if (stmt.kind != MirStmtKind::Block) {
    statements.push_back(&stmt);
    return true;
  }
  for (const MirStmtPtr& child : stmt.statements) {
    if (!child || !appendSemanticStatements(*child, statements)) return false;
  }
  return true;
}

const MirStmt* singleSemanticStatement(const MirStmt* stmt) {
  if (!stmt) return nullptr;
  std::vector<const MirStmt*> statements;
  if (!appendSemanticStatements(*stmt, statements) || statements.size() != 1) {
    return nullptr;
  }
  return statements.front();
}

bool isSemanticallyEmpty(const MirStmt* stmt) {
  if (!stmt) return true;
  std::vector<const MirStmt*> statements;
  return appendSemanticStatements(*stmt, statements) && statements.empty();
}

bool matchResultAccumulation(const MirStmt* stmt, const std::string& result,
                             const std::string& power) {
  if (!stmt || stmt->kind != MirStmtKind::Store || !stmt->address ||
      stmt->address->name != result || !stmt->address->indices.empty() || !stmt->expr ||
      stmt->expr->kind != MirExprKind::Binary || stmt->expr->op != "+" ||
      stmt->expr->operands.size() != 2) {
    return false;
  }
  const std::string* lhs = scalarLoadName(stmt->expr->operands[0].get());
  const std::string* rhs = scalarLoadName(stmt->expr->operands[1].get());
  return lhs && rhs && ((*lhs == result && *rhs == power) ||
                        (*lhs == power && *rhs == result));
}

bool evaluateBitPredicate(const MirExpr* expr, const std::string& bitA,
                          const std::string& bitB, std::int64_t valueA,
                          std::int64_t valueB, std::int64_t& result) {
  if (!expr || expr->type.scalar != ScalarKind::Int || !expr->type.isScalar()) {
    return false;
  }
  if (isScalarConst(*expr)) {
    result = intValue(*expr);
    return true;
  }
  if (const std::string* loaded = scalarLoadName(expr)) {
    if (*loaded == bitA) {
      result = valueA;
      return true;
    }
    if (*loaded == bitB) {
      result = valueB;
      return true;
    }
    return false;
  }
  if (expr->kind == MirExprKind::Unary && expr->op == "!" &&
      expr->operands.size() == 1) {
    std::int64_t operand = 0;
    if (!evaluateBitPredicate(expr->operands[0].get(), bitA, bitB, valueA,
                              valueB, operand)) {
      return false;
    }
    result = operand == 0 ? 1 : 0;
    return true;
  }
  if (expr->kind != MirExprKind::Binary || expr->operands.size() != 2) {
    return false;
  }
  std::int64_t lhs = 0;
  std::int64_t rhs = 0;
  if (!evaluateBitPredicate(expr->operands[0].get(), bitA, bitB, valueA, valueB,
                            lhs) ||
      !evaluateBitPredicate(expr->operands[1].get(), bitA, bitB, valueA, valueB,
                            rhs)) {
    return false;
  }
  if (expr->op == "==") {
    result = lhs == rhs ? 1 : 0;
  } else if (expr->op == "!=") {
    result = lhs != rhs ? 1 : 0;
  } else if (expr->op == "&&") {
    result = lhs != 0 && rhs != 0 ? 1 : 0;
  } else if (expr->op == "||") {
    result = lhs != 0 || rhs != 0 ? 1 : 0;
  } else if (expr->op == "&") {
    result = lhs & rhs;
  } else if (expr->op == "|") {
    result = lhs | rhs;
  } else if (expr->op == "^") {
    result = lhs ^ rhs;
  } else {
    return false;
  }
  return true;
}

std::string classifyBitwiseCondition(const MirExpr* expr, const std::string& bitA,
                                     const std::string& bitB) {
  unsigned truthTable = 0;
  for (int valueA = 0; valueA <= 1; ++valueA) {
    for (int valueB = 0; valueB <= 1; ++valueB) {
      std::int64_t result = 0;
      if (!evaluateBitPredicate(expr, bitA, bitB, valueA, valueB, result)) {
        return {};
      }
      if (result != 0) {
        truthTable |= 1U << static_cast<unsigned>(valueA * 2 + valueB);
      }
    }
  }
  if (truthTable == 0b1000U) return "&";
  if (truthTable == 0b1110U) return "|";
  if (truthTable == 0b0110U) return "^";
  return {};
}

MirExprPtr makeScalarLoad(SourceLocation loc, const std::string& name, const Type& type);

MirExprPtr makeBinaryExpr(SourceLocation loc, const std::string& op, MirExprPtr lhs,
                          MirExprPtr rhs) {
  auto expr = std::make_unique<MirExpr>();
  expr->kind = MirExprKind::Binary;
  expr->loc = loc;
  const bool comparison =
      op == "==" || op == "!=" || op == "<" || op == ">" || op == "<=" ||
      op == ">=" || op == "&&" || op == "||";
  expr->type = comparison ? Type::intType()
                          : commonNumericType(lhs->type, rhs->type);
  expr->op = op;
  expr->operands.push_back(std::move(lhs));
  expr->operands.push_back(std::move(rhs));
  return expr;
}

struct BitwiseLoopProof {
  std::string inputA;
  std::string inputB;
  std::string bitA;
  std::string bitB;
  std::string result;
  std::string power;
  std::string counter;
  std::string nativeOp;
  std::int64_t bitCount = 0;
};

bool matchLoopCounterCondition(const MirExpr* condition,
                               std::string& counter) {
  if (const std::string* loaded = scalarLoadName(condition)) {
    counter = *loaded;
    return true;
  }
  if (!condition || condition->kind != MirExprKind::Binary ||
      condition->op != "!=" || condition->operands.size() != 2) {
    return false;
  }
  if (isIntegerConstant(condition->operands[0].get(), 0)) {
    if (const std::string* loaded = scalarLoadName(condition->operands[1].get())) {
      counter = *loaded;
      return true;
    }
  }
  if (isIntegerConstant(condition->operands[1].get(), 0)) {
    if (const std::string* loaded = scalarLoadName(condition->operands[0].get())) {
      counter = *loaded;
      return true;
    }
  }
  return false;
}

bool proveBitwiseLoopIdiom(const MirFunction& function,
                           BitwiseLoopProof& proof) {
  if (!function.body || function.body->kind != MirStmtKind::Block ||
      function.returnType.scalar != ScalarKind::Int || !function.returnType.isScalar() ||
      function.metadata.count("bitwise_idiom_proof") != 0) {
    return false;
  }

  std::set<std::string> integerParameters;
  for (const ParameterInfo& parameter : function.params) {
    if (parameter.type.scalar == ScalarKind::Int && parameter.type.isScalar()) {
      integerParameters.insert(parameter.name);
    }
  }
  if (integerParameters.size() < 2) return false;

  std::unordered_map<std::string, std::int64_t> initialConstants;
  std::unordered_map<std::string, std::size_t> localDeclarations;
  std::set<std::string> uninitialized;
  const MirStmt* loop = nullptr;
  const MirStmt* returnStmt = nullptr;
  std::size_t loopIndex = 0;
  std::size_t returnIndex = 0;
  for (std::size_t i = 0; i < function.body->statements.size(); ++i) {
    const MirStmtPtr& statement = function.body->statements[i];
    const MirStmt& stmt = *statement;
    if (stmt.kind == MirStmtKind::Nop) continue;
    if (stmt.kind == MirStmtKind::While) {
      if (loop) return false;
      loop = &stmt;
      loopIndex = i;
      continue;
    }
    if (stmt.kind == MirStmtKind::Return) {
      if (returnStmt) return false;
      returnStmt = &stmt;
      returnIndex = i;
      continue;
    }
    if (stmt.kind != MirStmtKind::Local || stmt.local.type.scalar != ScalarKind::Int ||
        !stmt.local.type.isScalar()) {
      return false;
    }
    if (integerParameters.count(stmt.local.name) != 0 ||
        localDeclarations.count(stmt.local.name) != 0) {
      return false;
    }
    if (!stmt.local.init) {
      uninitialized.insert(stmt.local.name);
    } else if (stmt.local.init->kind == MirInitKind::Expr && stmt.local.init->expr &&
               isScalarConst(*stmt.local.init->expr)) {
      initialConstants[stmt.local.name] = intValue(*stmt.local.init->expr);
    } else {
      return false;
    }
    localDeclarations[stmt.local.name] = i;
  }
  if (!loop || !returnStmt || !loop->body || loop->body->kind != MirStmtKind::Block) {
    return false;
  }
  std::string lengthName;
  const std::string* resultName = scalarLoadName(returnStmt->expr.get());
  if (!matchLoopCounterCondition(loop->condition.get(), lengthName) || !resultName ||
      returnStmt->kind != MirStmtKind::Return ||
      initialConstants.count(lengthName) == 0 ||
      initialConstants.count(*resultName) == 0 || initialConstants[*resultName] != 0) {
    return false;
  }
  if (loopIndex >= returnIndex || localDeclarations[lengthName] >= loopIndex ||
      localDeclarations[*resultName] >= loopIndex) {
    return false;
  }
  std::int64_t bitCount = initialConstants[lengthName];
  if (bitCount < 1 || bitCount > 32) return false;

  struct BitExtract {
    std::string bit;
    std::string input;
    std::size_t statement = 0;
  };
  std::vector<BitExtract> extracts;
  std::unordered_map<std::string, std::size_t> shifts;
  std::vector<std::pair<const MirStmt*, std::size_t>> conditions;
  std::string powerName;
  std::size_t powerStatement = 0;
  bool countDecrement = false;
  std::vector<const MirStmt*> loopStatements;
  if (!appendSemanticStatements(*loop->body, loopStatements)) return false;
  for (std::size_t i = 0; i < loopStatements.size(); ++i) {
    const MirStmt& stmt = *loopStatements[i];
    if (stmt.kind == MirStmtKind::If) {
      conditions.emplace_back(&stmt, i);
      continue;
    }
    if (stmt.kind != MirStmtKind::Store || !stmt.address ||
        !stmt.address->indices.empty() || !stmt.expr) {
      return false;
    }
    const std::string& target = stmt.address->name;
    if (stmt.expr->kind == MirExprKind::Binary && stmt.expr->op == "%" &&
        stmt.expr->operands.size() == 2 && isIntegerConstant(stmt.expr->operands[1].get(), 2)) {
      const std::string* source = scalarLoadName(stmt.expr->operands[0].get());
      if (!source || integerParameters.count(*source) == 0 ||
          uninitialized.count(target) == 0) {
        return false;
      }
      extracts.push_back({target, *source, i});
    } else if (matchScalarStore(&stmt, target, "/", target, 2) &&
               integerParameters.count(target) != 0) {
      if (!shifts.emplace(target, i).second) return false;
    } else if (matchScalarStore(&stmt, target, "*", target, 2) &&
               initialConstants.count(target) != 0 && initialConstants[target] == 1) {
      if (!powerName.empty()) return false;
      powerName = target;
      powerStatement = i;
    } else if (target == lengthName &&
               matchScalarStore(&stmt, target, "-", target, 1)) {
      if (countDecrement) return false;
      countDecrement = true;
    } else {
      return false;
    }
  }
  if (extracts.size() != 2 || extracts[0].bit == extracts[1].bit ||
      extracts[0].input == extracts[1].input || conditions.size() != 1 ||
      shifts.size() != 2 || powerName.empty() || !countDecrement) {
    return false;
  }
  for (const BitExtract& extract : extracts) {
    auto shifted = shifts.find(extract.input);
    if (shifted == shifts.end() || extract.statement >= shifted->second) return false;
  }
  const MirStmt& condition = *conditions.front().first;
  std::size_t conditionStatement = conditions.front().second;
  if (!isSemanticallyEmpty(condition.elseStmt.get()) ||
      extracts[0].statement >= conditionStatement ||
      extracts[1].statement >= conditionStatement || conditionStatement >= powerStatement ||
      !matchResultAccumulation(singleSemanticStatement(condition.thenStmt.get()), *resultName,
                               powerName)) {
    return false;
  }
  std::set<std::string> roles = {
      extracts[0].input, extracts[1].input, extracts[0].bit, extracts[1].bit,
      *resultName, powerName, lengthName};
  if (roles.size() != 7 || powerName == lengthName || powerName == *resultName ||
      localDeclarations[powerName] >= loopIndex ||
      localDeclarations[extracts[0].bit] >= loopIndex ||
      localDeclarations[extracts[1].bit] >= loopIndex) {
    return false;
  }
  std::string nativeOp =
      classifyBitwiseCondition(condition.condition.get(), extracts[0].bit, extracts[1].bit);
  if (nativeOp.empty()) return false;

  proof.inputA = extracts[0].input;
  proof.inputB = extracts[1].input;
  proof.bitA = extracts[0].bit;
  proof.bitB = extracts[1].bit;
  proof.result = *resultName;
  proof.power = powerName;
  proof.counter = lengthName;
  proof.nativeOp = nativeOp;
  proof.bitCount = bitCount;
  return true;
}

bool versionBitwiseLoopIdiom(MirFunction& function) {
  BitwiseLoopProof proof;
  if (!proveBitwiseLoopIdiom(function, proof)) return false;

  SourceLocation loc = function.loc;
  MirExprPtr native = makeBinaryExpr(
      loc, proof.nativeOp, makeScalarLoad(loc, proof.inputA, Type::intType()),
      makeScalarLoad(loc, proof.inputB, Type::intType()));
  if (proof.bitCount < 32) {
    std::int64_t mask = (static_cast<std::int64_t>(1) << proof.bitCount) - 1;
    native = makeBinaryExpr(loc, "&", std::move(native), makeIntConst(loc, mask));
  }
  auto fastReturn = std::make_unique<MirStmt>();
  fastReturn->kind = MirStmtKind::Return;
  fastReturn->loc = loc;
  fastReturn->expr = std::move(native);

  auto guard = std::make_unique<MirStmt>();
  guard->kind = MirStmtKind::If;
  guard->loc = loc;
  guard->condition = makeBinaryExpr(
      loc, "&&",
      makeBinaryExpr(loc, ">=", makeScalarLoad(loc, proof.inputA, Type::intType()),
                     makeIntConst(loc, 0)),
      makeBinaryExpr(loc, ">=", makeScalarLoad(loc, proof.inputB, Type::intType()),
                     makeIntConst(loc, 0)));
  guard->thenStmt = std::move(fastReturn);
  guard->metadata["loop_idiom"] = "nonnegative_bitwise_" + proof.nativeOp;
  guard->metadata["predicate_proof"] = "complete_two_bit_truth_table";
  function.body->statements.insert(function.body->statements.begin(), std::move(guard));
  function.metadata["loop_idiom"] = "bitwise_versioned";
  function.metadata["bitwise_idiom_proof"] =
      "exact_countdown_radix2_truth_table_" + proof.nativeOp + "_" +
      std::to_string(proof.bitCount) + "_bits_nonnegative_guard";
  return true;
}

class BitwiseLoopIdiomPass final : public MirPass {
 public:
  std::string name() const override { return "bitwise-loop-idiom"; }
  bool run(MirModule& module) override {
    bool changed = false;
    for (MirFunction& function : module.functions) changed |= versionBitwiseLoopIdiom(function);
    return changed;
  }
};


MC_DEFINE_MIR_PASS_FACTORY(ExactDivisibilityPass)
MC_DEFINE_MIR_PASS_FACTORY(BitwiseLoopIdiomPass)

}  // namespace mc::mir_detail
