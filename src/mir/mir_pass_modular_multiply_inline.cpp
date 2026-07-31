#include "mir_pass_support.h"

namespace mc::mir_detail {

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
    guard = makeBinaryExpr(loc, "&&", std::move(guard),
                           std::move(checks[index]));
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
  fallback->metadata["base_guarded"] = "true";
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
  std::string name() const override {
    return "inline-modular-multiply-fastpath";
  }

  bool run(MirModule& module) override {
    std::set<std::string> constGlobals;
    for (const MirDecl& global : module.globals) {
      if (global.isConst && global.type.isScalar()) {
        constGlobals.insert(global.name);
      }
    }
    std::unordered_map<std::string, ProvenModularMultiply> proven;
    for (const MirFunction& function : module.functions) {
      auto multiplicand =
          function.metadata.find("modular_multiplicand_index");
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
          static_cast<std::size_t>(parseInt(multiplier->second)),
          modulus->second};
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

MC_DEFINE_MIR_PASS_FACTORY(InlineModularMultiplyFastPathPass)

}  // namespace mc::mir_detail
