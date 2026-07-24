#include "mir_pass_support.h"

namespace mc::mir_detail {

MirExprPtr makeScalarLoad(SourceLocation loc, const std::string& name, const Type& type) {
  auto address = std::make_unique<MirAddress>();
  address->loc = loc;
  address->name = name;
  address->type = type;
  auto expr = std::make_unique<MirExpr>();
  expr->kind = MirExprKind::Load;
  expr->loc = loc;
  expr->type = type;
  expr->address = std::move(address);
  return expr;
}

MirStmtPtr makeScalarStore(SourceLocation loc, const std::string& name, const Type& type,
                           MirExprPtr value) {
  auto stmt = std::make_unique<MirStmt>();
  stmt->kind = MirStmtKind::Store;
  stmt->loc = loc;
  stmt->address = std::make_unique<MirAddress>();
  stmt->address->loc = loc;
  stmt->address->name = name;
  stmt->address->type = type;
  stmt->expr = std::move(value);
  return stmt;
}

std::string affineExprKey(const MirExpr& expr) {
  std::ostringstream out;
  out << static_cast<int>(expr.kind) << ':' << expr.type.str() << ':' << expr.op << ':'
      << expr.value << ':' << expr.callee;
  if (expr.address) {
    out << "@" << expr.address->name << '[';
    for (const MirExprPtr& index : expr.address->indices) out << affineExprKey(*index) << ';';
    out << ']';
  }
  out << '(';
  for (const MirExprPtr& operand : expr.operands) out << affineExprKey(*operand) << ';';
  out << ')';
  return out.str();
}

struct WrappingAffineTerm {
  std::uint32_t coefficient = 0;
  MirExprPtr expression;
};

struct WrappingAffineForm {
  std::uint32_t constant = 0;
  std::map<std::string, WrappingAffineTerm> terms;
  std::size_t additiveNodes = 0;
};

void addWrappingAtom(WrappingAffineForm& form, const MirExpr& expr,
                     std::uint32_t coefficient) {
  std::string key = affineExprKey(expr);
  WrappingAffineTerm& term = form.terms[key];
  term.coefficient += coefficient;
  if (!term.expression) term.expression = cloneMirExpr(expr);
}

bool collectWrappingAffine(const MirExpr& expr, std::uint32_t coefficient,
                           WrappingAffineForm& form) {
  if (expr.type.scalar != ScalarKind::Int || !expr.type.dims.empty() ||
      exprHasSideEffects(expr)) {
    return false;
  }
  if (isScalarConst(expr)) {
    form.constant += coefficient * static_cast<std::uint32_t>(intValue(expr));
    return true;
  }
  if (expr.kind == MirExprKind::Unary && expr.op == "-" && expr.operands.size() == 1) {
    ++form.additiveNodes;
    return collectWrappingAffine(*expr.operands[0], 0U - coefficient, form);
  }
  if (expr.kind == MirExprKind::Binary && expr.operands.size() == 2 &&
      (expr.op == "+" || expr.op == "-")) {
    ++form.additiveNodes;
    if (!collectWrappingAffine(*expr.operands[0], coefficient, form)) return false;
    std::uint32_t rhsCoefficient = expr.op == "+" ? coefficient : 0U - coefficient;
    return collectWrappingAffine(*expr.operands[1], rhsCoefficient, form);
  }
  if (expr.kind == MirExprKind::Binary && expr.op == "*" && expr.operands.size() == 2) {
    for (int side = 0; side < 2; ++side) {
      if (!isScalarConst(*expr.operands[side])) continue;
      std::uint32_t multiplier = static_cast<std::uint32_t>(intValue(*expr.operands[side]));
      return collectWrappingAffine(*expr.operands[1 - side], coefficient * multiplier, form);
    }
  }
  addWrappingAtom(form, expr, coefficient);
  return true;
}

std::int64_t signedWrappingCoefficient(std::uint32_t coefficient) {
  if (coefficient <= static_cast<std::uint32_t>(std::numeric_limits<std::int32_t>::max())) {
    return coefficient;
  }
  return static_cast<std::int64_t>(coefficient) - (std::int64_t{1} << 32);
}

MirExprPtr makeWrappingBinary(SourceLocation loc, const std::string& op, MirExprPtr lhs,
                              MirExprPtr rhs) {
  auto result = std::make_unique<MirExpr>();
  result->kind = MirExprKind::Binary;
  result->loc = loc;
  result->type = Type::intType();
  result->op = op;
  result->operands.push_back(std::move(lhs));
  result->operands.push_back(std::move(rhs));
  return result;
}

bool canonicalizeWrappingAffineExpr(MirExprPtr& expr) {
  if (!expr) return false;
  bool changed = false;
  if (expr->address) {
    for (MirExprPtr& index : expr->address->indices) {
      changed |= canonicalizeWrappingAffineExpr(index);
    }
  }
  for (MirExprPtr& operand : expr->operands) changed |= canonicalizeWrappingAffineExpr(operand);
  if (expr->type.scalar != ScalarKind::Int || !expr->type.dims.empty()) return changed;
  WrappingAffineForm form;
  if (!collectWrappingAffine(*expr, 1, form) || form.additiveNodes < 3) return changed;
  MirExprPtr rebuilt;
  for (auto& item : form.terms) {
    WrappingAffineTerm& term = item.second;
    if (term.coefficient == 0) continue;
    MirExprPtr value = std::move(term.expression);
    if (term.coefficient != 1) {
      value = makeWrappingBinary(expr->loc, "*", std::move(value),
                                 makeIntConst(expr->loc,
                                              signedWrappingCoefficient(term.coefficient)));
    }
    rebuilt = rebuilt ? makeWrappingBinary(expr->loc, "+", std::move(rebuilt),
                                           std::move(value))
                      : std::move(value);
  }
  if (form.constant != 0 || !rebuilt) {
    MirExprPtr constant =
        makeIntConst(expr->loc, signedWrappingCoefficient(form.constant));
    rebuilt = rebuilt ? makeWrappingBinary(expr->loc, "+", std::move(rebuilt),
                                           std::move(constant))
                      : std::move(constant);
  }
  if (!rebuilt || expressionCost(*rebuilt) >= expressionCost(*expr)) return changed;
  rebuilt->metadata["wrap_affine"] = "mod2^32";
  expr = std::move(rebuilt);
  return true;
}

bool canonicalizeWrappingAffineStmt(MirStmt& stmt) {
  bool changed = false;
  if (stmt.local.init && stmt.local.init->expr) {
    changed |= canonicalizeWrappingAffineExpr(stmt.local.init->expr);
  }
  if (stmt.address) {
    for (MirExprPtr& index : stmt.address->indices) {
      changed |= canonicalizeWrappingAffineExpr(index);
    }
  }
  changed |= canonicalizeWrappingAffineExpr(stmt.expr);
  changed |= canonicalizeWrappingAffineExpr(stmt.secondaryExpr);
  changed |= canonicalizeWrappingAffineExpr(stmt.condition);
  for (MirExprPtr& operand : stmt.operands) changed |= canonicalizeWrappingAffineExpr(operand);
  if (stmt.thenStmt) changed |= canonicalizeWrappingAffineStmt(*stmt.thenStmt);
  if (stmt.elseStmt) changed |= canonicalizeWrappingAffineStmt(*stmt.elseStmt);
  if (stmt.body) changed |= canonicalizeWrappingAffineStmt(*stmt.body);
  for (MirStmtPtr& child : stmt.statements) changed |= canonicalizeWrappingAffineStmt(*child);
  return changed;
}

class WrappingAffinePass final : public MirPass {
 public:
  std::string name() const override { return "wrap-affine"; }
  bool run(MirModule& module) override {
    bool changed = false;
    for (MirFunction& function : module.functions) {
      if (function.body) changed |= canonicalizeWrappingAffineStmt(*function.body);
    }
    return changed;
  }
};

MC_DEFINE_MIR_PASS_FACTORY(WrappingAffinePass)

}  // namespace mc::mir_detail
