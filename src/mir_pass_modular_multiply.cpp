#include "mir_pass_support.h"

namespace mc::mir_detail {

const MirExpr* returnedExpr(const MirStmt* stmt) {
  if (!stmt) return nullptr;
  if (stmt->kind == MirStmtKind::Block && stmt->statements.size() == 1) {
    return returnedExpr(stmt->statements.front().get());
  }
  return stmt->kind == MirStmtKind::Return ? stmt->expr.get() : nullptr;
}

bool matchLoadPairBinary(const MirExpr* expr, const std::string& op, const std::string& lhsName,
                         const std::string& rhsName) {
  if (!expr || expr->kind != MirExprKind::Binary || expr->op != op ||
      expr->operands.size() != 2) {
    return false;
  }
  const std::string* lhs = scalarLoadName(expr->operands[0].get());
  const std::string* rhs = scalarLoadName(expr->operands[1].get());
  return lhs && rhs && *lhs == lhsName && *rhs == rhsName;
}

bool matchCommutativeLoadPairBinary(const MirExpr* expr, const std::string& op,
                                    const std::string& firstName,
                                    const std::string& secondName) {
  return matchLoadPairBinary(expr, op, firstName, secondName) ||
         matchLoadPairBinary(expr, op, secondName, firstName);
}

bool classifyOddTest(const MirExpr* expr, const std::string& value,
                     bool& trueMeansOdd) {
  if (!expr || expr->kind != MirExprKind::Binary ||
      (expr->op != "==" && expr->op != "!=") || expr->operands.size() != 2) {
    return false;
  }
  const MirExpr* remainder = nullptr;
  const MirExpr* constant = nullptr;
  if (expr->operands[0]->kind == MirExprKind::Binary) {
    remainder = expr->operands[0].get();
    constant = expr->operands[1].get();
  } else if (expr->operands[1]->kind == MirExprKind::Binary) {
    remainder = expr->operands[1].get();
    constant = expr->operands[0].get();
  }
  if (!remainder || !constant || !matchLoadConstBinary(remainder, "%", value, 2) ||
      (!isIntegerConstant(constant, 0) && !isIntegerConstant(constant, 1))) {
    return false;
  }
  bool comparesWithOne = isIntegerConstant(constant, 1);
  trueMeansOdd = (expr->op == "==") == comparesWithOne;
  return true;
}

bool matchModularAddReturn(const MirStmt* stmt, const std::string& current,
                           const std::string& multiplicand,
                           const std::string& modulus) {
  const MirExpr* returned = returnedExpr(stmt);
  if (!returned || returned->kind != MirExprKind::Binary || returned->op != "%" ||
      returned->operands.size() != 2 ||
      !matchCommutativeLoadPairBinary(returned->operands[0].get(), "+", current,
                                      multiplicand)) {
    return false;
  }
  const std::string* returnedModulus = scalarLoadName(returned->operands[1].get());
  return returnedModulus && *returnedModulus == modulus;
}

bool versionModularMultiplyIdiom(MirFunction& function) {
  if (!function.body || function.body->kind != MirStmtKind::Block ||
      function.returnType.scalar != ScalarKind::Int || !function.returnType.isScalar() ||
      function.params.size() < 2 ||
      function.metadata.count("modular_multiply_proof") != 0 ||
      std::any_of(function.params.begin(), function.params.end(),
                  [](const ParameterInfo& parameter) {
                    return !parameter.type.isScalar();
                  })) {
    return false;
  }

  std::vector<std::pair<const MirStmt*, std::size_t>> statements;
  for (std::size_t i = 0; i < function.body->statements.size(); ++i) {
    if (function.body->statements[i]->kind != MirStmtKind::Nop) {
      statements.emplace_back(function.body->statements[i].get(), i);
    }
  }
  // These are the five semantic components of the recurrence, not positional source
  // fingerprints. Parameter order, base-case order, branch orientation and declaration
  // placement are intentionally unrestricted below.
  if (statements.size() != 5) return false;

  const MirStmt* zeroCase = nullptr;
  const MirStmt* oneCase = nullptr;
  const MirStmt* recursive = nullptr;
  const MirStmt* doubled = nullptr;
  const MirStmt* oddCase = nullptr;
  std::size_t zeroIndex = 0;
  std::size_t oneIndex = 0;
  std::size_t recursiveIndex = 0;
  std::size_t doubledIndex = 0;
  std::size_t oddIndex = 0;
  std::string multiplicand;
  std::string multiplier;
  std::string modulus;
  std::string current;

  for (const ParameterInfo& candidate : function.params) {
    if (candidate.type.scalar != ScalarKind::Int) continue;
    const MirStmt* candidateZero = nullptr;
    const MirStmt* candidateOne = nullptr;
    std::size_t candidateZeroIndex = 0;
    std::size_t candidateOneIndex = 0;
    for (const auto& item : statements) {
      const MirStmt& stmt = *item.first;
      if (stmt.kind != MirStmtKind::If || stmt.elseStmt) continue;
      if (matchCommutativeLoadConstBinary(stmt.condition.get(), "==", candidate.name, 0) &&
          isIntegerConstant(returnedExpr(stmt.thenStmt.get()), 0)) {
        candidateZero = &stmt;
        candidateZeroIndex = item.second;
      }
      if (matchCommutativeLoadConstBinary(stmt.condition.get(), "==", candidate.name, 1)) {
        const MirExpr* returned = returnedExpr(stmt.thenStmt.get());
        if (!returned || returned->kind != MirExprKind::Binary || returned->op != "%" ||
            returned->operands.size() != 2) {
          continue;
        }
        const std::string* value = scalarLoadName(returned->operands[0].get());
        const std::string* mod = scalarLoadName(returned->operands[1].get());
        if (!value || !mod || *value == candidate.name) continue;
        auto parameter = std::find_if(function.params.begin(), function.params.end(),
                                      [&](const ParameterInfo& info) {
                                        return info.name == *value &&
                                               info.type.scalar == ScalarKind::Int;
                                      });
        if (parameter == function.params.end()) continue;
        candidateOne = &stmt;
        candidateOneIndex = item.second;
        multiplicand = *value;
        modulus = *mod;
      }
    }
    if (candidateZero && candidateOne) {
      multiplier = candidate.name;
      zeroCase = candidateZero;
      oneCase = candidateOne;
      zeroIndex = candidateZeroIndex;
      oneIndex = candidateOneIndex;
      break;
    }
  }
  if (!zeroCase || !oneCase || multiplier.empty() || multiplicand.empty() ||
      modulus.empty() || modulus == multiplier) {
    return false;
  }

  std::size_t multiplierIndex = 0;
  for (; multiplierIndex < function.params.size(); ++multiplierIndex) {
    if (function.params[multiplierIndex].name == multiplier) break;
  }
  if (multiplierIndex == function.params.size()) return false;

  for (const auto& item : statements) {
    const MirStmt& stmt = *item.first;
    if (stmt.kind != MirStmtKind::Local || !stmt.local.type.isScalar() ||
        !stmt.local.init || !stmt.local.init->expr ||
        stmt.local.init->expr->kind != MirExprKind::Call ||
        stmt.local.init->expr->callee != function.name ||
        stmt.local.init->expr->operands.size() != function.params.size()) {
      continue;
    }
    bool argumentsMatch = true;
    for (std::size_t i = 0; i < function.params.size(); ++i) {
      if (i == multiplierIndex) {
        argumentsMatch &= matchLoadConstBinary(stmt.local.init->expr->operands[i].get(), "/",
                                               multiplier, 2);
      } else {
        const std::string* argument =
            scalarLoadName(stmt.local.init->expr->operands[i].get());
        argumentsMatch &= argument && *argument == function.params[i].name;
      }
    }
    if (argumentsMatch) {
      recursive = &stmt;
      recursiveIndex = item.second;
      current = stmt.local.name;
      break;
    }
  }
  if (!recursive || std::max(zeroIndex, oneIndex) >= recursiveIndex) return false;

  for (const auto& item : statements) {
    const MirStmt& stmt = *item.first;
    if (stmt.kind == MirStmtKind::Store && stmt.address &&
        stmt.address->indices.empty() && stmt.address->name == current && stmt.expr &&
        stmt.expr->kind == MirExprKind::Binary && stmt.expr->op == "%" &&
        stmt.expr->operands.size() == 2 &&
        matchLoadPairBinary(stmt.expr->operands[0].get(), "+", current, current)) {
      const std::string* mod = scalarLoadName(stmt.expr->operands[1].get());
      if (mod && *mod == modulus) {
        doubled = &stmt;
        doubledIndex = item.second;
      }
    }
  }
  if (!doubled || recursiveIndex >= doubledIndex) return false;

  for (const auto& item : statements) {
    const MirStmt& stmt = *item.first;
    if (stmt.kind != MirStmtKind::If || !stmt.thenStmt || !stmt.elseStmt) continue;
    bool trueMeansOdd = false;
    if (!classifyOddTest(stmt.condition.get(), multiplier, trueMeansOdd)) continue;
    const MirStmt* oddBranch = trueMeansOdd ? stmt.thenStmt.get() : stmt.elseStmt.get();
    const MirStmt* evenBranch = trueMeansOdd ? stmt.elseStmt.get() : stmt.thenStmt.get();
    const std::string* evenValue = scalarLoadName(returnedExpr(evenBranch));
    if (evenValue && *evenValue == current &&
        matchModularAddReturn(oddBranch, current, multiplicand, modulus)) {
      oddCase = &stmt;
      oddIndex = item.second;
      break;
    }
  }
  if (!oddCase || doubledIndex >= oddIndex) return false;

  std::set<const MirStmt*> recognized = {zeroCase, oneCase, recursive, doubled, oddCase};
  if (recognized.size() != statements.size()) return false;

  SourceLocation loc = function.loc;
  auto fast = std::make_unique<MirExpr>();
  fast->kind = MirExprKind::WideMulMod;
  fast->loc = loc;
  fast->type = Type::intType();
  fast->operands.push_back(makeScalarLoad(loc, multiplicand, Type::intType()));
  fast->operands.push_back(makeScalarLoad(loc, multiplier, Type::intType()));
  fast->operands.push_back(makeScalarLoad(loc, modulus, Type::intType()));
  auto fastReturn = std::make_unique<MirStmt>();
  fastReturn->kind = MirStmtKind::Return;
  fastReturn->loc = loc;
  fastReturn->expr = std::move(fast);

  MirExprPtr modulusMinusOne =
      makeBinaryExpr(loc, "-", makeScalarLoad(loc, modulus, Type::intType()),
                     makeIntConst(loc, 1));
  std::vector<MirExprPtr> checks;
  checks.push_back(makeBinaryExpr(
      loc, ">=", makeScalarLoad(loc, multiplicand, Type::intType()), makeIntConst(loc, 0)));
  checks.push_back(makeBinaryExpr(
      loc, ">=", makeScalarLoad(loc, multiplier, Type::intType()), makeIntConst(loc, 0)));
  checks.push_back(makeBinaryExpr(
      loc, ">", makeScalarLoad(loc, modulus, Type::intType()), makeIntConst(loc, 0)));
  checks.push_back(makeBinaryExpr(
      loc, "<=", makeScalarLoad(loc, modulus, Type::intType()),
      makeIntConst(loc, 1073741824)));
  checks.push_back(makeBinaryExpr(
      loc, "<=", makeScalarLoad(loc, multiplicand, Type::intType()),
      makeBinaryExpr(loc, "-", makeIntConst(loc, 2147483647),
                     std::move(modulusMinusOne))));

  MirStmtPtr guard = std::move(fastReturn);
  for (auto check = checks.rbegin(); check != checks.rend(); ++check) {
    auto nested = std::make_unique<MirStmt>();
    nested->kind = MirStmtKind::If;
    nested->loc = loc;
    nested->condition = std::move(*check);
    nested->thenStmt = std::move(guard);
    guard = std::move(nested);
  }
  guard->metadata["loop_idiom"] = "wide_modular_multiply";
  function.body->statements.insert(function.body->statements.begin(), std::move(guard));
  function.metadata["loop_idiom"] = "modular_multiply_versioned";
  function.metadata["modular_multiply_proof"] =
      "binary_recurrence_with_runtime_overflow_guard";
  function.metadata["modular_multiplicand_index"] =
      std::to_string(static_cast<std::size_t>(
          std::find_if(function.params.begin(), function.params.end(),
                       [&](const ParameterInfo& parameter) {
                         return parameter.name == multiplicand;
                       }) -
          function.params.begin()));
  function.metadata["modular_multiplier_index"] = std::to_string(multiplierIndex);
  function.metadata["modular_modulus"] = modulus;
  return true;
}

class ModularMultiplyIdiomPass final : public MirPass {
 public:
  std::string name() const override { return "modular-multiply-idiom"; }
  bool run(MirModule& module) override {
    bool changed = false;
    for (MirFunction& function : module.functions) changed |= versionModularMultiplyIdiom(function);
    return changed;
  }
};

struct ProvenModularMultiply {
  std::size_t multiplicand = 0;
  std::size_t multiplier = 0;
  std::string modulus;
};

bool inlineModularMultiplyExpr(
    MirExprPtr& expr,
    const std::unordered_map<std::string, ProvenModularMultiply>& proven) {
  if (!expr) return false;
  bool changed = false;
  if (expr->address) {
    for (MirExprPtr& index : expr->address->indices) {
      changed |= inlineModularMultiplyExpr(index, proven);
    }
  }
  for (MirExprPtr& operand : expr->operands) {
    changed |= inlineModularMultiplyExpr(operand, proven);
  }
  if (expr->kind != MirExprKind::Call ||
      expr->metadata["modular_fastpath_inlined"] == "true") {
    return changed;
  }
  auto match = proven.find(expr->callee);
  if (match == proven.end() ||
      match->second.multiplicand >= expr->operands.size() ||
      match->second.multiplier >= expr->operands.size() ||
      std::any_of(expr->operands.begin(), expr->operands.end(),
                  [](const MirExprPtr& operand) {
                    return exprHasSideEffects(*operand);
                  })) {
    return changed;
  }

  SourceLocation loc = expr->loc;
  MirExprPtr multiplicand =
      cloneMirExpr(*expr->operands[match->second.multiplicand]);
  MirExprPtr multiplier =
      cloneMirExpr(*expr->operands[match->second.multiplier]);
  MirExprPtr modulus =
      makeScalarLoad(loc, match->second.modulus, Type::intType());
  MirExprPtr modulusMinusOne =
      makeBinaryExpr(loc, "-", cloneMirExpr(*modulus), makeIntConst(loc, 1));
  std::vector<MirExprPtr> checks;
  checks.push_back(makeBinaryExpr(
      loc, ">=", cloneMirExpr(*multiplicand), makeIntConst(loc, 0)));
  checks.push_back(makeBinaryExpr(
      loc, ">=", cloneMirExpr(*multiplier), makeIntConst(loc, 0)));
  checks.push_back(makeBinaryExpr(
      loc, ">", cloneMirExpr(*modulus), makeIntConst(loc, 0)));
  checks.push_back(makeBinaryExpr(
      loc, "<=", cloneMirExpr(*modulus), makeIntConst(loc, 1073741824)));
  checks.push_back(makeBinaryExpr(
      loc, "<=", cloneMirExpr(*multiplicand),
      makeBinaryExpr(loc, "-", makeIntConst(loc, 2147483647),
                     std::move(modulusMinusOne))));
  MirExprPtr guard = std::move(checks.front());
  for (std::size_t index = 1; index < checks.size(); ++index) {
    guard = makeBinaryExpr(loc, "&&", std::move(guard), std::move(checks[index]));
  }

  auto fast = std::make_unique<MirExpr>();
  fast->kind = MirExprKind::WideMulMod;
  fast->loc = loc;
  fast->type = Type::intType();
  fast->operands.push_back(std::move(multiplicand));
  fast->operands.push_back(std::move(multiplier));
  fast->operands.push_back(std::move(modulus));
  MirExprPtr fallback = std::move(expr);
  fallback->metadata["modular_fastpath_inlined"] = "true";
  auto select = std::make_unique<MirExpr>();
  select->kind = MirExprKind::Select;
  select->loc = loc;
  select->type = Type::intType();
  select->metadata["modular_fastpath"] = "proven_versioned_inline";
  select->operands.push_back(std::move(guard));
  select->operands.push_back(std::move(fast));
  select->operands.push_back(std::move(fallback));
  expr = std::move(select);
  return true;
}

bool inlineModularMultiplyStmt(
    MirStmtPtr& stmt,
    const std::unordered_map<std::string, ProvenModularMultiply>& proven) {
  if (!stmt) return false;
  bool changed = false;
  if (stmt->local.init && stmt->local.init->expr) {
    changed |= inlineModularMultiplyExpr(stmt->local.init->expr, proven);
  }
  auto rewriteAddress = [&](std::unique_ptr<MirAddress>& address) {
    if (!address) return;
    for (MirExprPtr& index : address->indices) {
      changed |= inlineModularMultiplyExpr(index, proven);
    }
  };
  rewriteAddress(stmt->address);
  rewriteAddress(stmt->sourceAddress);
  rewriteAddress(stmt->coefficientAddress);
  changed |= inlineModularMultiplyExpr(stmt->expr, proven);
  changed |= inlineModularMultiplyExpr(stmt->secondaryExpr, proven);
  changed |= inlineModularMultiplyExpr(stmt->condition, proven);
  for (MirExprPtr& operand : stmt->operands) {
    changed |= inlineModularMultiplyExpr(operand, proven);
  }
  changed |= inlineModularMultiplyStmt(stmt->thenStmt, proven);
  changed |= inlineModularMultiplyStmt(stmt->elseStmt, proven);
  changed |= inlineModularMultiplyStmt(stmt->body, proven);
  for (MirStmtPtr& child : stmt->statements) {
    changed |= inlineModularMultiplyStmt(child, proven);
  }
  return changed;
}

class InlineModularMultiplyFastPathPass final : public MirPass {
 public:
  std::string name() const override { return "inline-modular-multiply-fastpath"; }

  bool run(MirModule& module) override {
    std::set<std::string> constGlobals;
    for (const MirDecl& global : module.globals) {
      if (global.isConst && global.type.isScalar()) constGlobals.insert(global.name);
    }
    std::unordered_map<std::string, ProvenModularMultiply> proven;
    for (const MirFunction& function : module.functions) {
      auto multiplicand = function.metadata.find("modular_multiplicand_index");
      auto multiplier = function.metadata.find("modular_multiplier_index");
      auto modulus = function.metadata.find("modular_modulus");
      if (function.metadata.count("modular_multiply_proof") == 0 ||
          multiplicand == function.metadata.end() ||
          multiplier == function.metadata.end() ||
          modulus == function.metadata.end() ||
          constGlobals.find(modulus->second) == constGlobals.end()) {
        continue;
      }
      proven[function.name] = {
          static_cast<std::size_t>(parseInt(multiplicand->second)),
          static_cast<std::size_t>(parseInt(multiplier->second)), modulus->second};
    }
    bool changed = false;
    for (MirFunction& function : module.functions) {
      auto own = proven.find(function.name);
      if (own != proven.end()) {
        ProvenModularMultiply saved = own->second;
        proven.erase(own);
        changed |= inlineModularMultiplyStmt(function.body, proven);
        proven[function.name] = std::move(saved);
      } else {
        changed |= inlineModularMultiplyStmt(function.body, proven);
      }
    }
    return changed;
  }
};


MC_DEFINE_MIR_PASS_FACTORY(ModularMultiplyIdiomPass)
MC_DEFINE_MIR_PASS_FACTORY(InlineModularMultiplyFastPathPass)

}  // namespace mc::mir_detail
