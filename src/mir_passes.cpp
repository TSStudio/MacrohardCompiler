#include "mir_passes.h"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <functional>
#include <limits>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>

namespace mc {

namespace {

bool isScalarConst(const MirExpr& expr) {
  return expr.kind == MirExprKind::Const && expr.type.isNumeric();
}

bool isFloatType(const Type& type) {
  return type.scalar == ScalarKind::Float && type.dims.empty();
}

std::int64_t parseInt(const std::string& text) {
  errno = 0;
  char* end = nullptr;
  long long value = std::strtoll(text.c_str(), &end, 0);
  if (errno != 0 || end == text.c_str()) {
    return 0;
  }
  return static_cast<std::int64_t>(value);
}

double parseFloat(const std::string& text) {
  errno = 0;
  char* end = nullptr;
  double value = std::strtod(text.c_str(), &end);
  if (errno != 0 || end == text.c_str()) {
    return 0.0;
  }
  return value;
}

double numericValue(const MirExpr& expr) {
  return isFloatType(expr.type) ? parseFloat(expr.value) : static_cast<double>(parseInt(expr.value));
}

std::int64_t intValue(const MirExpr& expr) {
  return isFloatType(expr.type) ? static_cast<std::int64_t>(parseFloat(expr.value))
                                : parseInt(expr.value);
}

std::string formatFloat(double value) {
  std::ostringstream out;
  out.precision(17);
  out << value;
  return out.str();
}

MirExprPtr makeConst(SourceLocation loc, Type type, const std::string& value) {
  auto expr = std::make_unique<MirExpr>();
  expr->kind = MirExprKind::Const;
  expr->loc = loc;
  expr->type = std::move(type);
  expr->value = value;
  return expr;
}

MirExprPtr makeIntConst(SourceLocation loc, std::int64_t value) {
  return makeConst(loc, Type::intType(), std::to_string(value));
}

MirExprPtr makeTypedConst(SourceLocation loc, const Type& type, double value) {
  if (isFloatType(type)) {
    return makeConst(loc, type, formatFloat(value));
  }
  return makeConst(loc, type, std::to_string(static_cast<std::int64_t>(value)));
}

bool isZero(const MirExpr& expr) {
  return isScalarConst(expr) && numericValue(expr) == 0.0;
}

bool isOne(const MirExpr& expr) {
  return isScalarConst(expr) && numericValue(expr) == 1.0;
}

bool constBool(const MirExpr& expr, bool& out) {
  if (!isScalarConst(expr)) {
    return false;
  }
  out = numericValue(expr) != 0.0;
  return true;
}

bool exprHasSideEffects(const MirExpr& expr);

bool addressHasSideEffects(const MirAddress& address) {
  for (const auto& index : address.indices) {
    if (exprHasSideEffects(*index)) {
      return true;
    }
  }
  return false;
}

bool exprHasSideEffects(const MirExpr& expr) {
  if (expr.kind == MirExprKind::Call) {
    return true;
  }
  if (expr.address && addressHasSideEffects(*expr.address)) {
    return true;
  }
  for (const auto& operand : expr.operands) {
    if (exprHasSideEffects(*operand)) {
      return true;
    }
  }
  return false;
}

bool initHasSideEffects(const MirInit& init) {
  if (init.expr && exprHasSideEffects(*init.expr)) {
    return true;
  }
  for (const auto& child : init.children) {
    if (initHasSideEffects(*child)) {
      return true;
    }
  }
  return false;
}

bool stmtTerminates(const MirStmt& stmt) {
  if (stmt.kind == MirStmtKind::Return || stmt.kind == MirStmtKind::Break ||
      stmt.kind == MirStmtKind::Continue) {
    return true;
  }
  if (stmt.kind == MirStmtKind::Block) {
    return !stmt.statements.empty() && stmtTerminates(*stmt.statements.back());
  }
  if (stmt.kind == MirStmtKind::If) {
    return stmt.thenStmt && stmt.elseStmt && stmtTerminates(*stmt.thenStmt) &&
           stmtTerminates(*stmt.elseStmt);
  }
  return false;
}

void collectAddressReads(const MirAddress& address, std::set<std::string>& reads);
void collectExprReads(const MirExpr& expr, std::set<std::string>& reads);

void collectAddressReads(const MirAddress& address, std::set<std::string>& reads) {
  reads.insert(address.name);
  for (const auto& index : address.indices) {
    collectExprReads(*index, reads);
  }
}

void collectExprReads(const MirExpr& expr, std::set<std::string>& reads) {
  if (expr.address) {
    collectAddressReads(*expr.address, reads);
  }
  for (const auto& operand : expr.operands) {
    collectExprReads(*operand, reads);
  }
}

void collectInitReads(const MirInit& init, std::set<std::string>& reads) {
  if (init.expr) {
    collectExprReads(*init.expr, reads);
  }
  for (const auto& child : init.children) {
    collectInitReads(*child, reads);
  }
}

void collectStmtReadsWrites(const MirStmt& stmt, std::set<std::string>& reads,
                            std::set<std::string>& writes) {
  switch (stmt.kind) {
    case MirStmtKind::Local:
      writes.insert(stmt.local.name);
      if (stmt.local.init) {
        collectInitReads(*stmt.local.init, reads);
      }
      break;
    case MirStmtKind::Store:
      if (stmt.address) {
        writes.insert(stmt.address->name);
        for (const auto& index : stmt.address->indices) {
          collectExprReads(*index, reads);
        }
      }
      if (stmt.expr) {
        collectExprReads(*stmt.expr, reads);
      }
      break;
    case MirStmtKind::VectorMulAdd:
      if (stmt.address) {
        auto mode = stmt.metadata.find("mode");
        if (mode == stmt.metadata.end() ||
            mode->second != "conditional-dot-i32") {
          writes.insert(stmt.address->name);
        }
        collectAddressReads(*stmt.address, reads);
      }
      if (stmt.sourceAddress) collectAddressReads(*stmt.sourceAddress, reads);
      if (stmt.coefficientAddress) collectAddressReads(*stmt.coefficientAddress, reads);
      if (stmt.expr) collectExprReads(*stmt.expr, reads);
      if (stmt.condition) collectExprReads(*stmt.condition, reads);
      break;
    case MirStmtKind::VectorFill:
      if (stmt.address) {
        writes.insert(stmt.address->name);
        collectAddressReads(*stmt.address, reads);
      }
      if (stmt.sourceAddress) {
        writes.insert(stmt.sourceAddress->name);
        collectAddressReads(*stmt.sourceAddress, reads);
      }
      if (stmt.expr) collectExprReads(*stmt.expr, reads);
      break;
    case MirStmtKind::VectorAxpy:
    case MirStmtKind::VectorDivAdd:
      if (stmt.address) {
        writes.insert(stmt.address->name);
        collectAddressReads(*stmt.address, reads);
      }
      if (stmt.sourceAddress) collectAddressReads(*stmt.sourceAddress, reads);
      if (stmt.coefficientAddress) collectAddressReads(*stmt.coefficientAddress, reads);
      if (stmt.expr) collectExprReads(*stmt.expr, reads);
      if (stmt.condition) collectExprReads(*stmt.condition, reads);
      if (stmt.secondaryExpr) collectExprReads(*stmt.secondaryExpr, reads);
      break;
    case MirStmtKind::ParallelFor:
      if (stmt.address) writes.insert(stmt.address->name);
      if (stmt.expr) collectExprReads(*stmt.expr, reads);
      if (stmt.secondaryExpr) collectExprReads(*stmt.secondaryExpr, reads);
      if (stmt.condition) collectExprReads(*stmt.condition, reads);
      for (const MirExprPtr& operand : stmt.operands) collectExprReads(*operand, reads);
      break;
    case MirStmtKind::Eval:
    case MirStmtKind::Return:
      if (stmt.expr) {
        collectExprReads(*stmt.expr, reads);
      }
      break;
    case MirStmtKind::If:
      if (stmt.condition) {
        collectExprReads(*stmt.condition, reads);
      }
      if (stmt.thenStmt) {
        collectStmtReadsWrites(*stmt.thenStmt, reads, writes);
      }
      if (stmt.elseStmt) {
        collectStmtReadsWrites(*stmt.elseStmt, reads, writes);
      }
      break;
    case MirStmtKind::While:
      if (stmt.condition) {
        collectExprReads(*stmt.condition, reads);
      }
      if (stmt.body) {
        collectStmtReadsWrites(*stmt.body, reads, writes);
      }
      break;
    case MirStmtKind::Block:
      for (const auto& child : stmt.statements) {
        collectStmtReadsWrites(*child, reads, writes);
      }
      break;
    case MirStmtKind::Nop:
    case MirStmtKind::Break:
    case MirStmtKind::Continue:
      break;
  }
}

bool stmtHasCall(const MirStmt& stmt);

bool exprHasCall(const MirExpr& expr) {
  if (expr.kind == MirExprKind::Call) {
    return true;
  }
  if (expr.address) {
    for (const auto& index : expr.address->indices) {
      if (exprHasCall(*index)) {
        return true;
      }
    }
  }
  for (const auto& operand : expr.operands) {
    if (exprHasCall(*operand)) {
      return true;
    }
  }
  return false;
}

bool initHasCall(const MirInit& init) {
  if (init.expr && exprHasCall(*init.expr)) {
    return true;
  }
  for (const auto& child : init.children) {
    if (initHasCall(*child)) {
      return true;
    }
  }
  return false;
}

bool stmtHasCall(const MirStmt& stmt) {
  if (stmt.local.init && initHasCall(*stmt.local.init)) {
    return true;
  }
  if (stmt.expr && exprHasCall(*stmt.expr)) {
    return true;
  }
  if (stmt.condition && exprHasCall(*stmt.condition)) {
    return true;
  }
  if (stmt.address) {
    for (const auto& index : stmt.address->indices) {
      if (exprHasCall(*index)) {
        return true;
      }
    }
  }
  if (stmt.thenStmt && stmtHasCall(*stmt.thenStmt)) {
    return true;
  }
  if (stmt.elseStmt && stmtHasCall(*stmt.elseStmt)) {
    return true;
  }
  if (stmt.body && stmtHasCall(*stmt.body)) {
    return true;
  }
  for (const auto& child : stmt.statements) {
    if (stmtHasCall(*child)) {
      return true;
    }
  }
  return false;
}

bool stmtHasBreakOrContinue(const MirStmt& stmt) {
  if (stmt.kind == MirStmtKind::Break || stmt.kind == MirStmtKind::Continue) {
    return true;
  }
  if (stmt.thenStmt && stmtHasBreakOrContinue(*stmt.thenStmt)) {
    return true;
  }
  if (stmt.elseStmt && stmtHasBreakOrContinue(*stmt.elseStmt)) {
    return true;
  }
  if (stmt.body && stmtHasBreakOrContinue(*stmt.body)) {
    return true;
  }
  for (const auto& child : stmt.statements) {
    if (stmtHasBreakOrContinue(*child)) {
      return true;
    }
  }
  return false;
}

bool stmtHasEscapingLoopControl(const MirStmt& stmt, int nestedLoops = 0) {
  if (stmt.kind == MirStmtKind::Return) return true;
  if (stmt.kind == MirStmtKind::Break || stmt.kind == MirStmtKind::Continue) {
    return nestedLoops == 0;
  }
  if (stmt.thenStmt && stmtHasEscapingLoopControl(*stmt.thenStmt, nestedLoops)) return true;
  if (stmt.elseStmt && stmtHasEscapingLoopControl(*stmt.elseStmt, nestedLoops)) return true;
  if (stmt.body) {
    int bodyDepth = nestedLoops + (stmt.kind == MirStmtKind::While ? 1 : 0);
    if (stmtHasEscapingLoopControl(*stmt.body, bodyDepth)) return true;
  }
  for (const MirStmtPtr& child : stmt.statements) {
    if (stmtHasEscapingLoopControl(*child, nestedLoops)) return true;
  }
  return false;
}

bool stmtStoresScalarName(const MirStmt& stmt, const std::string& name) {
  if (stmt.kind == MirStmtKind::Store && stmt.address && stmt.address->indices.empty() &&
      stmt.address->name == name) {
    return true;
  }
  if (stmt.thenStmt && stmtStoresScalarName(*stmt.thenStmt, name)) return true;
  if (stmt.elseStmt && stmtStoresScalarName(*stmt.elseStmt, name)) return true;
  if (stmt.body && stmtStoresScalarName(*stmt.body, name)) return true;
  for (const auto& child : stmt.statements) {
    if (child && stmtStoresScalarName(*child, name)) return true;
  }
  return false;
}

std::string exprSummary(const MirExpr& expr) {
  if (expr.kind == MirExprKind::Const || expr.kind == MirExprKind::String) {
    return expr.value;
  }
  if ((expr.kind == MirExprKind::Load || expr.kind == MirExprKind::Address) && expr.address) {
    return expr.address->name;
  }
  if (expr.kind == MirExprKind::Unary && !expr.operands.empty()) {
    return expr.op + exprSummary(*expr.operands.front());
  }
  if (expr.kind == MirExprKind::Binary && expr.operands.size() == 2) {
    return "(" + exprSummary(*expr.operands[0]) + expr.op + exprSummary(*expr.operands[1]) + ")";
  }
  if (expr.kind == MirExprKind::Call) {
    return expr.callee + "(...)";
  }
  return "?";
}

bool foldExpr(MirExprPtr& expr);
bool foldInit(MirInit& init);
bool foldStmt(MirStmt& stmt);

bool foldUnary(MirExprPtr& expr) {
  if (expr->operands.empty() || !isScalarConst(*expr->operands.front())) {
    return false;
  }
  const MirExpr& value = *expr->operands.front();
  if (expr->op == "+") {
    expr = cloneMirExpr(value);
    return true;
  }
  if (expr->op == "-") {
    if (isFloatType(value.type)) {
      expr = makeTypedConst(expr->loc, value.type, -parseFloat(value.value));
    } else {
      expr = makeConst(expr->loc, value.type, std::to_string(-parseInt(value.value)));
    }
    return true;
  }
  if (expr->op == "!") {
    expr = makeIntConst(expr->loc, numericValue(value) == 0.0 ? 1 : 0);
    return true;
  }
  return false;
}

bool foldBinary(MirExprPtr& expr) {
  if (expr->operands.size() != 2 || !isScalarConst(*expr->operands[0]) ||
      !isScalarConst(*expr->operands[1])) {
    return false;
  }

  const MirExpr& lhs = *expr->operands[0];
  const MirExpr& rhs = *expr->operands[1];
  const std::string& op = expr->op;
  bool useFloat = isFloatType(lhs.type) || isFloatType(rhs.type);
  double lf = numericValue(lhs);
  double rf = numericValue(rhs);
  std::int64_t li = intValue(lhs);
  std::int64_t ri = intValue(rhs);

  if (op == "+") {
    expr = useFloat ? makeTypedConst(expr->loc, expr->type, lf + rf)
                    : makeConst(expr->loc, expr->type, std::to_string(li + ri));
  } else if (op == "-") {
    expr = useFloat ? makeTypedConst(expr->loc, expr->type, lf - rf)
                    : makeConst(expr->loc, expr->type, std::to_string(li - ri));
  } else if (op == "*") {
    expr = useFloat ? makeTypedConst(expr->loc, expr->type, lf * rf)
                    : makeConst(expr->loc, expr->type, std::to_string(li * ri));
  } else if (op == "/") {
    if ((useFloat && rf == 0.0) || (!useFloat && ri == 0)) {
      return false;
    }
    expr = useFloat ? makeTypedConst(expr->loc, expr->type, lf / rf)
                    : makeConst(expr->loc, expr->type, std::to_string(li / ri));
  } else if (op == "%") {
    if (ri == 0) {
      return false;
    }
    expr = makeConst(expr->loc, expr->type, std::to_string(li % ri));
  } else if (op == "<") {
    expr = makeIntConst(expr->loc, lf < rf ? 1 : 0);
  } else if (op == ">") {
    expr = makeIntConst(expr->loc, lf > rf ? 1 : 0);
  } else if (op == "<=") {
    expr = makeIntConst(expr->loc, lf <= rf ? 1 : 0);
  } else if (op == ">=") {
    expr = makeIntConst(expr->loc, lf >= rf ? 1 : 0);
  } else if (op == "==") {
    expr = makeIntConst(expr->loc, lf == rf ? 1 : 0);
  } else if (op == "!=") {
    expr = makeIntConst(expr->loc, lf != rf ? 1 : 0);
  } else if (op == "&&") {
    expr = makeIntConst(expr->loc, (lf != 0.0 && rf != 0.0) ? 1 : 0);
  } else if (op == "||") {
    expr = makeIntConst(expr->loc, (lf != 0.0 || rf != 0.0) ? 1 : 0);
  } else {
    return false;
  }
  return true;
}

bool foldAddress(MirAddress& address) {
  bool changed = false;
  for (auto& index : address.indices) {
    changed |= foldExpr(index);
  }
  return changed;
}

bool foldExpr(MirExprPtr& expr) {
  if (!expr) {
    return false;
  }
  bool changed = false;
  if (expr->address) {
    changed |= foldAddress(*expr->address);
  }
  for (auto& operand : expr->operands) {
    changed |= foldExpr(operand);
  }
  if (expr->kind == MirExprKind::Unary) {
    changed |= foldUnary(expr);
  } else if (expr->kind == MirExprKind::Binary) {
    changed |= foldBinary(expr);
  } else if (expr->kind == MirExprKind::Select && expr->operands.size() == 3) {
    bool condition = false;
    if (constBool(*expr->operands[0], condition)) {
      expr = std::move(expr->operands[condition ? 1 : 2]);
      changed = true;
    }
  }
  return changed;
}

bool foldInit(MirInit& init) {
  bool changed = false;
  if (init.expr) {
    changed |= foldExpr(init.expr);
  }
  for (auto& child : init.children) {
    changed |= foldInit(*child);
  }
  return changed;
}

bool foldStmt(MirStmt& stmt) {
  bool changed = false;
  if (stmt.local.init) {
    changed |= foldInit(*stmt.local.init);
  }
  if (stmt.address) {
    changed |= foldAddress(*stmt.address);
  }
  if (stmt.expr) {
    changed |= foldExpr(stmt.expr);
  }
  if (stmt.condition) {
    changed |= foldExpr(stmt.condition);
  }
  if (stmt.thenStmt) {
    changed |= foldStmt(*stmt.thenStmt);
  }
  if (stmt.elseStmt) {
    changed |= foldStmt(*stmt.elseStmt);
  }
  if (stmt.body) {
    changed |= foldStmt(*stmt.body);
  }
  for (auto& child : stmt.statements) {
    changed |= foldStmt(*child);
  }
  return changed;
}

class ConstFoldPass final : public MirPass {
 public:
  std::string name() const override { return "const-fold"; }

  bool run(MirModule& module) override {
    bool changed = false;
    for (MirDecl& global : module.globals) {
      if (global.init) {
        changed |= foldInit(*global.init);
      }
    }
    for (MirFunction& fn : module.functions) {
      if (fn.body) {
        changed |= foldStmt(*fn.body);
      }
    }
    return changed;
  }
};

bool simplifyExpr(MirExprPtr& expr);

bool replaceWithOperand(MirExprPtr& expr, std::size_t index) {
  expr = std::move(expr->operands.at(index));
  return true;
}

bool simplifyBinary(MirExprPtr& expr) {
  if (expr->kind != MirExprKind::Binary || expr->operands.size() != 2) {
    return false;
  }
  MirExpr& lhs = *expr->operands[0];
  MirExpr& rhs = *expr->operands[1];
  const std::string& op = expr->op;

  if ((op == "+" || op == "||") && isZero(rhs) && !exprHasSideEffects(rhs)) {
    return replaceWithOperand(expr, 0);
  }
  if ((op == "+" || op == "||") && isZero(lhs) && !exprHasSideEffects(lhs)) {
    return replaceWithOperand(expr, 1);
  }
  if (op == "-" && isZero(rhs) && !exprHasSideEffects(rhs)) {
    return replaceWithOperand(expr, 0);
  }
  if ((op == "*" || op == "&&") && isOne(rhs) && !exprHasSideEffects(rhs)) {
    return replaceWithOperand(expr, 0);
  }
  if ((op == "*" || op == "&&") && isOne(lhs) && !exprHasSideEffects(lhs)) {
    return replaceWithOperand(expr, 1);
  }
  if (op == "/" && isOne(rhs) && !exprHasSideEffects(rhs)) {
    return replaceWithOperand(expr, 0);
  }
  if (op == "*" && isZero(rhs) && !exprHasSideEffects(lhs) && !exprHasSideEffects(rhs)) {
    expr = makeConst(expr->loc, expr->type, "0");
    return true;
  }
  if (op == "*" && isZero(lhs) && !exprHasSideEffects(lhs) && !exprHasSideEffects(rhs)) {
    expr = makeConst(expr->loc, expr->type, "0");
    return true;
  }
  return false;
}

bool simplifyExpr(MirExprPtr& expr) {
  if (!expr) {
    return false;
  }
  bool changed = false;
  if (expr->address) {
    for (auto& index : expr->address->indices) {
      changed |= simplifyExpr(index);
    }
  }
  for (auto& operand : expr->operands) {
    changed |= simplifyExpr(operand);
  }
  if (expr->kind == MirExprKind::Unary && expr->op == "!" && expr->operands.size() == 1) {
    MirExpr& inner = *expr->operands.front();
    if (inner.kind == MirExprKind::Unary && inner.op == "!" && inner.operands.size() == 1) {
      expr = std::move(inner.operands.front());
      return true;
    }
  }
  if (expr->kind == MirExprKind::Binary) {
    changed |= simplifyBinary(expr);
  }
  return changed;
}

bool simplifyInit(MirInit& init) {
  bool changed = false;
  if (init.expr) {
    changed |= simplifyExpr(init.expr);
  }
  for (auto& child : init.children) {
    changed |= simplifyInit(*child);
  }
  return changed;
}

bool simplifyStmtExprs(MirStmt& stmt) {
  bool changed = false;
  if (stmt.local.init) {
    changed |= simplifyInit(*stmt.local.init);
  }
  if (stmt.address) {
    for (auto& index : stmt.address->indices) {
      changed |= simplifyExpr(index);
    }
  }
  if (stmt.expr) {
    changed |= simplifyExpr(stmt.expr);
  }
  if (stmt.condition) {
    changed |= simplifyExpr(stmt.condition);
  }
  if (stmt.thenStmt) {
    changed |= simplifyStmtExprs(*stmt.thenStmt);
  }
  if (stmt.elseStmt) {
    changed |= simplifyStmtExprs(*stmt.elseStmt);
  }
  if (stmt.body) {
    changed |= simplifyStmtExprs(*stmt.body);
  }
  for (auto& child : stmt.statements) {
    changed |= simplifyStmtExprs(*child);
  }
  return changed;
}

class AlgebraicSimplifyPass final : public MirPass {
 public:
  std::string name() const override { return "algebraic-simplify"; }

  bool run(MirModule& module) override {
    bool changed = false;
    for (MirDecl& global : module.globals) {
      if (global.init) {
        changed |= simplifyInit(*global.init);
      }
    }
    for (MirFunction& fn : module.functions) {
      if (fn.body) {
        changed |= simplifyStmtExprs(*fn.body);
      }
    }
    return changed;
  }
};

using ConstEnv = std::unordered_map<std::string, MirExprPtr>;

ConstEnv cloneEnv(const ConstEnv& env) {
  ConstEnv result;
  for (const auto& item : env) {
    result[item.first] = cloneMirExpr(*item.second);
  }
  return result;
}

bool exprIsPlainConst(const MirExprPtr& expr) {
  return expr && isScalarConst(*expr);
}

bool propagateExpr(MirExprPtr& expr, ConstEnv& env);

bool propagateAddress(MirAddress& address, ConstEnv& env) {
  bool changed = false;
  for (auto& index : address.indices) {
    changed |= propagateExpr(index, env);
  }
  return changed;
}

bool propagateExpr(MirExprPtr& expr, ConstEnv& env) {
  if (!expr) {
    return false;
  }
  bool changed = false;
  if (expr->kind == MirExprKind::Load && expr->address && expr->address->indices.empty()) {
    auto found = env.find(expr->address->name);
    if (found != env.end()) {
      expr = cloneMirExpr(*found->second);
      return true;
    }
  }
  if (expr->address) {
    changed |= propagateAddress(*expr->address, env);
  }
  for (auto& operand : expr->operands) {
    changed |= propagateExpr(operand, env);
  }
  return changed;
}

void killForCall(ConstEnv& env) {
  env.clear();
}

bool propagateInit(MirInit& init, ConstEnv& env) {
  bool changed = false;
  if (init.expr) {
    changed |= propagateExpr(init.expr, env);
    if (exprHasSideEffects(*init.expr)) {
      killForCall(env);
    }
  }
  for (auto& child : init.children) {
    changed |= propagateInit(*child, env);
  }
  return changed;
}

bool propagateBlock(MirStmt& block, ConstEnv& env);

bool propagateImmutableStmt(MirStmt& stmt, ConstEnv& constants) {
  bool changed = false;
  if (stmt.local.init) changed |= propagateInit(*stmt.local.init, constants);
  if (stmt.address) changed |= propagateAddress(*stmt.address, constants);
  if (stmt.expr) changed |= propagateExpr(stmt.expr, constants);
  if (stmt.condition) changed |= propagateExpr(stmt.condition, constants);
  if (stmt.thenStmt) changed |= propagateImmutableStmt(*stmt.thenStmt, constants);
  if (stmt.elseStmt) changed |= propagateImmutableStmt(*stmt.elseStmt, constants);
  if (stmt.body) changed |= propagateImmutableStmt(*stmt.body, constants);
  for (MirStmtPtr& child : stmt.statements) {
    changed |= propagateImmutableStmt(*child, constants);
  }
  return changed;
}

bool propagateStmt(MirStmt& stmt, ConstEnv& env) {
  bool changed = false;
  switch (stmt.kind) {
    case MirStmtKind::Local:
      if (stmt.local.init) {
        changed |= propagateInit(*stmt.local.init, env);
      }
      if (stmt.local.type.isScalar() && stmt.local.init && stmt.local.init->expr &&
          exprIsPlainConst(stmt.local.init->expr)) {
        env[stmt.local.name] = cloneMirExpr(*stmt.local.init->expr);
      } else {
        env.erase(stmt.local.name);
      }
      break;
    case MirStmtKind::Store:
      if (stmt.address) {
        changed |= propagateAddress(*stmt.address, env);
      }
      if (stmt.expr) {
        changed |= propagateExpr(stmt.expr, env);
      }
      if (stmt.address && stmt.address->indices.empty() && stmt.expr && exprIsPlainConst(stmt.expr)) {
        env[stmt.address->name] = cloneMirExpr(*stmt.expr);
      } else if (stmt.address) {
        env.erase(stmt.address->name);
      } else {
        killForCall(env);
      }
      break;
    case MirStmtKind::Eval:
    case MirStmtKind::Return:
      if (stmt.expr) {
        changed |= propagateExpr(stmt.expr, env);
        if (exprHasSideEffects(*stmt.expr)) {
          killForCall(env);
        }
      }
      break;
    case MirStmtKind::VectorMulAdd:
    case MirStmtKind::VectorFill:
    case MirStmtKind::VectorAxpy:
    case MirStmtKind::VectorDivAdd:
    case MirStmtKind::ParallelFor:
      killForCall(env);
      break;
    case MirStmtKind::If: {
      if (stmt.condition) {
        changed |= propagateExpr(stmt.condition, env);
      }
      ConstEnv thenEnv = cloneEnv(env);
      ConstEnv elseEnv = cloneEnv(env);
      if (stmt.thenStmt) {
        changed |= propagateStmt(*stmt.thenStmt, thenEnv);
      }
      if (stmt.elseStmt) {
        changed |= propagateStmt(*stmt.elseStmt, elseEnv);
      }
      killForCall(env);
      break;
    }
    case MirStmtKind::While: {
      std::set<std::string> loopReads;
      std::set<std::string> loopWrites;
      if (stmt.body) {
        collectStmtReadsWrites(*stmt.body, loopReads, loopWrites);
      }
      for (const std::string& written : loopWrites) {
        env.erase(written);
      }
      if (stmt.body && stmtHasCall(*stmt.body)) {
        killForCall(env);
      }
      if (stmt.condition) {
        changed |= propagateExpr(stmt.condition, env);
      }
      if (stmt.body) {
        ConstEnv bodyEnv = cloneEnv(env);
        changed |= propagateStmt(*stmt.body, bodyEnv);
      }
      break;
    }
    case MirStmtKind::Block:
      changed |= propagateBlock(stmt, env);
      break;
    case MirStmtKind::Nop:
    case MirStmtKind::Break:
    case MirStmtKind::Continue:
      break;
  }
  return changed;
}

bool propagateBlock(MirStmt& block, ConstEnv& env) {
  bool changed = false;
  ConstEnv shadowed;
  std::set<std::string> newlyDeclared;
  for (auto& stmt : block.statements) {
    if (stmt->kind == MirStmtKind::Local &&
        newlyDeclared.insert(stmt->local.name).second) {
      auto outer = env.find(stmt->local.name);
      if (outer != env.end()) shadowed[stmt->local.name] = cloneMirExpr(*outer->second);
    }
    changed |= propagateStmt(*stmt, env);
  }
  for (const std::string& name : newlyDeclared) {
    auto outer = shadowed.find(name);
    if (outer == shadowed.end())
      env.erase(name);
    else
      env[name] = std::move(outer->second);
  }
  return changed;
}

class ConstPropPass final : public MirPass {
 public:
  std::string name() const override { return "const-prop"; }

  bool run(MirModule& module) override {
    std::set<std::string> writtenNames;
    for (const MirFunction& function : module.functions) {
      if (!function.body) continue;
      std::set<std::string> reads;
      std::set<std::string> writes;
      collectStmtReadsWrites(*function.body, reads, writes);
      writtenNames.insert(writes.begin(), writes.end());
    }
    ConstEnv globals;
    for (MirDecl& global : module.globals) {
      bool inferredImmutable = !global.isConst &&
                               writtenNames.find(global.name) == writtenNames.end();
      if ((global.isConst || inferredImmutable) && global.type.isScalar() && global.init &&
          global.init->expr &&
          exprIsPlainConst(global.init->expr)) {
        globals[global.name] = cloneMirExpr(*global.init->expr);
        if (inferredImmutable) global.metadata["inferred_immutable"] = "true";
      }
    }

    bool changed = false;
    for (MirFunction& fn : module.functions) {
      if (fn.body) {
        changed |= propagateImmutableStmt(*fn.body, globals);
        ConstEnv env;
        changed |= propagateBlock(*fn.body, env);
      }
    }
    return changed;
  }
};

bool simplifyControlStmt(MirStmtPtr& stmt);

bool simplifyControlBlock(MirStmt& block) {
  bool changed = false;
  std::vector<MirStmtPtr> next;
  bool terminated = false;
  for (auto& stmt : block.statements) {
    if (terminated) {
      changed = true;
      continue;
    }
    changed |= simplifyControlStmt(stmt);
    if (stmt->kind == MirStmtKind::Block && stmt->statements.empty()) {
      changed = true;
      continue;
    }
    if (stmt->kind != MirStmtKind::Nop) {
      terminated = stmtTerminates(*stmt);
      next.push_back(std::move(stmt));
    } else {
      changed = true;
    }
  }
  block.statements = std::move(next);
  return changed;
}

bool simplifyControlStmt(MirStmtPtr& stmt) {
  bool changed = false;
  if (stmt->thenStmt) {
    changed |= simplifyControlStmt(stmt->thenStmt);
  }
  if (stmt->elseStmt) {
    changed |= simplifyControlStmt(stmt->elseStmt);
  }
  if (stmt->body) {
    changed |= simplifyControlStmt(stmt->body);
  }
  if (stmt->kind == MirStmtKind::Block) {
    changed |= simplifyControlBlock(*stmt);
  }
  if (stmt->kind == MirStmtKind::If && stmt->condition) {
    bool value = false;
    if (constBool(*stmt->condition, value)) {
      if (value) {
        stmt = stmt->thenStmt ? std::move(stmt->thenStmt) : std::make_unique<MirStmt>();
      } else {
        stmt = stmt->elseStmt ? std::move(stmt->elseStmt) : std::make_unique<MirStmt>();
      }
      if (!stmt) {
        stmt = std::make_unique<MirStmt>();
      }
      changed = true;
    }
  } else if (stmt->kind == MirStmtKind::While && stmt->condition) {
    bool value = false;
    if (constBool(*stmt->condition, value) && !value) {
      stmt = std::make_unique<MirStmt>();
      stmt->kind = MirStmtKind::Nop;
      changed = true;
    }
  }
  return changed;
}

class CfSimplifyPass final : public MirPass {
 public:
  std::string name() const override { return "cf-simplify"; }

  bool run(MirModule& module) override {
    bool changed = false;
    for (MirFunction& fn : module.functions) {
      if (fn.body) {
        changed |= simplifyControlBlock(*fn.body);
      }
    }
    return changed;
  }
};

bool dceBlock(MirStmt& block, const std::set<std::string>& reads, const std::set<std::string>& writes);

bool dceStmt(MirStmtPtr& stmt, const std::set<std::string>& reads,
             const std::set<std::string>& writes) {
  bool changed = false;
  if (stmt->thenStmt) {
    changed |= dceStmt(stmt->thenStmt, reads, writes);
  }
  if (stmt->elseStmt) {
    changed |= dceStmt(stmt->elseStmt, reads, writes);
  }
  if (stmt->body) {
    changed |= dceStmt(stmt->body, reads, writes);
  }
  if (stmt->kind == MirStmtKind::Block) {
    changed |= dceBlock(*stmt, reads, writes);
  }
  if (stmt->kind == MirStmtKind::Eval && (!stmt->expr || !exprHasSideEffects(*stmt->expr))) {
    stmt = std::make_unique<MirStmt>();
    stmt->kind = MirStmtKind::Nop;
    return true;
  }
  if (stmt->kind == MirStmtKind::Local && reads.find(stmt->local.name) == reads.end() &&
      writes.find(stmt->local.name) == writes.end() &&
      (!stmt->local.init || !initHasSideEffects(*stmt->local.init))) {
    stmt = std::make_unique<MirStmt>();
    stmt->kind = MirStmtKind::Nop;
    return true;
  }
  return changed;
}

bool dceBlock(MirStmt& block, const std::set<std::string>& reads,
              const std::set<std::string>& writes) {
  bool changed = false;
  std::vector<MirStmtPtr> next;
  bool terminated = false;
  for (auto& stmt : block.statements) {
    if (terminated) {
      changed = true;
      continue;
    }
    changed |= dceStmt(stmt, reads, writes);
    if (stmt->kind != MirStmtKind::Nop) {
      terminated = stmtTerminates(*stmt);
      next.push_back(std::move(stmt));
    } else {
      changed = true;
    }
  }
  block.statements = std::move(next);
  return changed;
}

class DcePass final : public MirPass {
 public:
  std::string name() const override { return "dce"; }

  bool run(MirModule& module) override {
    bool changed = false;
    for (MirFunction& fn : module.functions) {
      if (!fn.body) {
        continue;
      }
      std::set<std::string> reads;
      std::set<std::string> writes;
      collectStmtReadsWrites(*fn.body, reads, writes);
      changed |= dceBlock(*fn.body, reads, writes);
    }
    return changed;
  }
};

struct SimpleFunction {
  std::string name;
  std::vector<ParameterInfo> params;
  MirExprPtr returnExpr;
};

bool exprMentionsCallTo(const MirExpr& expr, const std::string& callee) {
  if (expr.kind == MirExprKind::Call && expr.callee == callee) {
    return true;
  }
  if (expr.address) {
    for (const auto& index : expr.address->indices) {
      if (exprMentionsCallTo(*index, callee)) {
        return true;
      }
    }
  }
  for (const auto& operand : expr.operands) {
    if (exprMentionsCallTo(*operand, callee)) {
      return true;
    }
  }
  return false;
}

MirExprPtr substituteExpr(const MirExpr& expr,
                          const std::unordered_map<std::string, MirExprPtr>& args);

bool exprContainsFloat(const MirExpr& expr) {
  if (expr.type.scalar == ScalarKind::Float) return true;
  if (expr.address) {
    for (const MirExprPtr& index : expr.address->indices) {
      if (exprContainsFloat(*index)) return true;
    }
  }
  for (const MirExprPtr& operand : expr.operands) {
    if (exprContainsFloat(*operand)) return true;
  }
  return false;
}

MirExprPtr conditionalReturnExpr(const MirStmt& stmt, const Type& returnType) {
  if (stmt.kind == MirStmtKind::Return && stmt.expr) return cloneMirExpr(*stmt.expr);
  if (stmt.kind == MirStmtKind::Block && stmt.statements.size() == 1) {
    return conditionalReturnExpr(*stmt.statements.front(), returnType);
  }
  if (returnType.scalar != ScalarKind::Int || stmt.kind != MirStmtKind::If || !stmt.condition ||
      !stmt.thenStmt || !stmt.elseStmt || exprContainsFloat(*stmt.condition) ||
      exprHasSideEffects(*stmt.condition)) {
    return nullptr;
  }
  MirExprPtr thenExpr = conditionalReturnExpr(*stmt.thenStmt, returnType);
  MirExprPtr elseExpr = conditionalReturnExpr(*stmt.elseStmt, returnType);
  if (!thenExpr || !elseExpr) return nullptr;
  auto result = std::make_unique<MirExpr>();
  result->kind = MirExprKind::Select;
  result->loc = stmt.loc;
  result->type = returnType;
  result->operands.push_back(cloneMirExpr(*stmt.condition));
  result->operands.push_back(std::move(thenExpr));
  result->operands.push_back(std::move(elseExpr));
  return result;
}

std::size_t expressionCost(const MirExpr& expr) {
  std::size_t result = 1;
  for (const MirExprPtr& operand : expr.operands) result += expressionCost(*operand);
  if (expr.address) {
    for (const MirExprPtr& index : expr.address->indices) result += expressionCost(*index);
  }
  return result;
}

MirExprPtr simpleFunctionExpr(const MirFunction& fn) {
  if (!fn.body || fn.body->kind != MirStmtKind::Block) return nullptr;
  if (fn.body->statements.size() == 1) {
    return conditionalReturnExpr(*fn.body->statements.front(), fn.returnType);
  }
  if (fn.returnType.scalar == ScalarKind::Int && !fn.body->statements.empty()) {
    MirExprPtr decision =
        conditionalReturnExpr(*fn.body->statements.back(), fn.returnType);
    if (decision) {
      bool chain = true;
      for (std::size_t i = fn.body->statements.size() - 1; i > 0; --i) {
        const MirStmt& stmt = *fn.body->statements[i - 1];
        if (stmt.kind != MirStmtKind::If || stmt.elseStmt || !stmt.condition ||
            !stmt.thenStmt || exprHasSideEffects(*stmt.condition)) {
          chain = false;
          break;
        }
        MirExprPtr selected = conditionalReturnExpr(*stmt.thenStmt, fn.returnType);
        if (!selected) {
          chain = false;
          break;
        }
        auto next = std::make_unique<MirExpr>();
        next->kind = MirExprKind::Select;
        next->loc = stmt.loc;
        next->type = fn.returnType;
        next->operands.push_back(cloneMirExpr(*stmt.condition));
        next->operands.push_back(std::move(selected));
        next->operands.push_back(std::move(decision));
        decision = std::move(next);
      }
      if (chain) return decision;
    }
  }
  std::unordered_map<std::string, MirExprPtr> locals;
  for (std::size_t i = 0; i < fn.body->statements.size(); ++i) {
    const MirStmt& stmt = *fn.body->statements[i];
    if (stmt.kind == MirStmtKind::Local && stmt.local.type.isScalar() && stmt.local.init &&
        stmt.local.init->kind == MirInitKind::Expr && stmt.local.init->expr &&
        !exprHasSideEffects(*stmt.local.init->expr)) {
      locals[stmt.local.name] = substituteExpr(*stmt.local.init->expr, locals);
      continue;
    }
    if (i + 1 == fn.body->statements.size() && stmt.kind == MirStmtKind::Return && stmt.expr &&
        !exprHasSideEffects(*stmt.expr)) {
      return substituteExpr(*stmt.expr, locals);
    }
    return nullptr;
  }
  return nullptr;
}

std::unordered_map<std::string, SimpleFunction> collectSimpleFunctions(const MirModule& module) {
  std::unordered_map<std::string, SimpleFunction> result;
  for (const MirFunction& fn : module.functions) {
    if (fn.returnType.isVoid()) {
      continue;
    }
    bool hasArrayParam = false;
    for (const ParameterInfo& param : fn.params) {
      hasArrayParam = hasArrayParam || param.type.isArray();
    }
    if (hasArrayParam) {
      continue;
    }
    MirExprPtr ret = simpleFunctionExpr(fn);
    if (!ret || expressionCost(*ret) > 1024 || exprHasSideEffects(*ret) ||
        exprMentionsCallTo(*ret, fn.name)) {
      continue;
    }
    SimpleFunction simple;
    simple.name = fn.name;
    simple.params = fn.params;
    simple.returnExpr = std::move(ret);
    result.emplace(fn.name, std::move(simple));
  }
  return result;
}

std::unique_ptr<MirAddress> substituteAddress(
    const MirAddress& address, const std::unordered_map<std::string, MirExprPtr>& args) {
  auto result = std::make_unique<MirAddress>();
  result->loc = address.loc;
  result->name = address.name;
  result->type = address.type;
  result->metadata = address.metadata;
  for (const auto& index : address.indices) {
    result->indices.push_back(substituteExpr(*index, args));
  }
  return result;
}

MirExprPtr substituteExpr(const MirExpr& expr, const std::unordered_map<std::string, MirExprPtr>& args) {
  if (expr.kind == MirExprKind::Load && expr.address && expr.address->indices.empty()) {
    auto found = args.find(expr.address->name);
    if (found != args.end()) {
      return cloneMirExpr(*found->second);
    }
  }
  MirExprPtr result = cloneMirExpr(expr);
  if (result->address) {
    result->address = substituteAddress(*expr.address, args);
  }
  result->operands.clear();
  for (const auto& operand : expr.operands) {
    result->operands.push_back(substituteExpr(*operand, args));
  }
  return result;
}

bool stmtMentionsCallTo(const MirStmt& stmt, const std::string& callee) {
  if (stmt.local.init && stmt.local.init->expr &&
      exprMentionsCallTo(*stmt.local.init->expr, callee)) {
    return true;
  }
  if (stmt.expr && exprMentionsCallTo(*stmt.expr, callee)) return true;
  if (stmt.condition && exprMentionsCallTo(*stmt.condition, callee)) return true;
  if (stmt.thenStmt && stmtMentionsCallTo(*stmt.thenStmt, callee)) return true;
  if (stmt.elseStmt && stmtMentionsCallTo(*stmt.elseStmt, callee)) return true;
  if (stmt.body && stmtMentionsCallTo(*stmt.body, callee)) return true;
  for (const MirStmtPtr& child : stmt.statements) {
    if (stmtMentionsCallTo(*child, callee)) return true;
  }
  return false;
}

const MirStmt* unwrapSingleStmt(const MirStmt* stmt) {
  while (stmt && stmt->kind == MirStmtKind::Block && stmt->statements.size() == 1) {
    stmt = stmt->statements.front().get();
  }
  return stmt;
}

struct RecursiveBaseCase {
  std::vector<ParameterInfo> params;
  MirExprPtr condition;
  MirExprPtr result;
};

MirExprPtr makeBinaryExpr(SourceLocation loc, const std::string& op, MirExprPtr lhs,
                          MirExprPtr rhs);

bool extractGuardedReturn(const MirStmt* stmt, MirExprPtr& condition,
                          MirExprPtr& result) {
  stmt = unwrapSingleStmt(stmt);
  while (stmt && stmt->kind == MirStmtKind::If && stmt->condition && stmt->thenStmt &&
         !stmt->elseStmt && !exprHasSideEffects(*stmt->condition)) {
    MirExprPtr next = cloneMirExpr(*stmt->condition);
    condition = condition
                    ? makeBinaryExpr(stmt->loc, "&&", std::move(condition), std::move(next))
                    : std::move(next);
    stmt = unwrapSingleStmt(stmt->thenStmt.get());
  }
  if (!stmt || stmt->kind != MirStmtKind::Return || !stmt->expr ||
      exprHasSideEffects(*stmt->expr)) {
    return false;
  }
  result = cloneMirExpr(*stmt->expr);
  return condition != nullptr;
}

std::unordered_map<std::string, RecursiveBaseCase> collectRecursiveBaseCases(
    const MirModule& module) {
  std::unordered_map<std::string, RecursiveBaseCase> result;
  for (const MirFunction& function : module.functions) {
    if (!function.body || function.body->kind != MirStmtKind::Block ||
        function.body->statements.empty() ||
        !stmtMentionsCallTo(*function.body, function.name)) {
      continue;
    }
    RecursiveBaseCase base;
    base.params = function.params;
    if (!extractGuardedReturn(function.body->statements.front().get(), base.condition,
                              base.result)) {
      continue;
    }
    result.emplace(function.name, std::move(base));
  }
  return result;
}

bool guardRecursiveExpr(
    MirExprPtr& expr,
    const std::unordered_map<std::string, RecursiveBaseCase>& baseCases) {
  if (!expr) return false;
  bool changed = false;
  if (expr->address) {
    for (MirExprPtr& index : expr->address->indices) {
      changed |= guardRecursiveExpr(index, baseCases);
    }
  }
  for (MirExprPtr& operand : expr->operands) {
    changed |= guardRecursiveExpr(operand, baseCases);
  }
  if (expr->kind != MirExprKind::Call || expr->metadata["base_guarded"] == "true") {
    return changed;
  }
  auto found = baseCases.find(expr->callee);
  if (found == baseCases.end() || found->second.params.size() != expr->operands.size()) {
    return changed;
  }
  std::unordered_map<std::string, MirExprPtr> args;
  for (std::size_t i = 0; i < expr->operands.size(); ++i) {
    if (exprHasSideEffects(*expr->operands[i])) return changed;
    args[found->second.params[i].name] = cloneMirExpr(*expr->operands[i]);
  }
  MirExprPtr call = std::move(expr);
  call->metadata["base_guarded"] = "true";
  auto select = std::make_unique<MirExpr>();
  select->kind = MirExprKind::Select;
  select->loc = call->loc;
  select->type = call->type;
  select->metadata["recursive_base_inline"] = "true";
  select->operands.push_back(substituteExpr(*found->second.condition, args));
  select->operands.push_back(substituteExpr(*found->second.result, args));
  select->operands.push_back(std::move(call));
  expr = std::move(select);
  return true;
}

bool guardRecursiveInit(
    MirInit& init,
    const std::unordered_map<std::string, RecursiveBaseCase>& baseCases) {
  bool changed = init.expr && guardRecursiveExpr(init.expr, baseCases);
  for (MirInitPtr& child : init.children) changed |= guardRecursiveInit(*child, baseCases);
  return changed;
}

bool guardRecursiveStmt(
    MirStmt& stmt,
    const std::unordered_map<std::string, RecursiveBaseCase>& baseCases) {
  bool changed = false;
  if (stmt.local.init) changed |= guardRecursiveInit(*stmt.local.init, baseCases);
  if (stmt.address) {
    for (MirExprPtr& index : stmt.address->indices) changed |= guardRecursiveExpr(index, baseCases);
  }
  // Leave return expressions untouched so the following tail-recursion pass can form backedges.
  if (stmt.expr && stmt.kind != MirStmtKind::Return) {
    changed |= guardRecursiveExpr(stmt.expr, baseCases);
  }
  if (stmt.condition) changed |= guardRecursiveExpr(stmt.condition, baseCases);
  if (stmt.thenStmt) changed |= guardRecursiveStmt(*stmt.thenStmt, baseCases);
  if (stmt.elseStmt) changed |= guardRecursiveStmt(*stmt.elseStmt, baseCases);
  if (stmt.body) changed |= guardRecursiveStmt(*stmt.body, baseCases);
  for (MirStmtPtr& child : stmt.statements) changed |= guardRecursiveStmt(*child, baseCases);
  return changed;
}

class RecursiveBaseInlinePass final : public MirPass {
 public:
  std::string name() const override { return "recursive-base-inline"; }
  bool run(MirModule& module) override {
    auto baseCases = collectRecursiveBaseCases(module);
    bool changed = false;
    for (MirFunction& function : module.functions) {
      if (function.body) changed |= guardRecursiveStmt(*function.body, baseCases);
    }
    return changed;
  }
};

bool inlineExprAtDepth(MirExprPtr& expr,
                       const std::unordered_map<std::string, SimpleFunction>& simple,
                       std::size_t depth) {
  if (!expr) {
    return false;
  }
  if (depth >= 96) return false;
  bool changed = false;
  if (expr->address) {
    for (auto& index : expr->address->indices) {
      changed |= inlineExprAtDepth(index, simple, depth + 1);
    }
  }
  for (auto& operand : expr->operands) {
    changed |= inlineExprAtDepth(operand, simple, depth + 1);
  }
  if (expr->kind != MirExprKind::Call) {
    return changed;
  }
  auto found = simple.find(expr->callee);
  if (found == simple.end() || found->second.params.size() != expr->operands.size()) {
    return changed;
  }
  for (std::size_t i = 0; i < expr->operands.size(); ++i) {
    const MirExpr& arg = *expr->operands[i];
    const Type& parameterType = found->second.params[i].type;
    if (exprHasSideEffects(arg) || arg.type.scalar != parameterType.scalar ||
        arg.type.dims != parameterType.dims) {
      return changed;
    }
  }
  std::unordered_map<std::string, MirExprPtr> args;
  for (std::size_t i = 0; i < found->second.params.size(); ++i) {
    args[found->second.params[i].name] = cloneMirExpr(*expr->operands[i]);
  }
  expr = substituteExpr(*found->second.returnExpr, args);
  return true;
}

bool inlineExpr(MirExprPtr& expr, const std::unordered_map<std::string, SimpleFunction>& simple) {
  return inlineExprAtDepth(expr, simple, 0);
}

bool inlineInit(MirInit& init, const std::unordered_map<std::string, SimpleFunction>& simple) {
  bool changed = false;
  if (init.expr) {
    changed |= inlineExpr(init.expr, simple);
  }
  for (auto& child : init.children) {
    changed |= inlineInit(*child, simple);
  }
  return changed;
}

bool inlineStmt(MirStmt& stmt, const std::unordered_map<std::string, SimpleFunction>& simple) {
  bool changed = false;
  if (stmt.local.init) {
    changed |= inlineInit(*stmt.local.init, simple);
  }
  if (stmt.address) {
    for (auto& index : stmt.address->indices) {
      changed |= inlineExpr(index, simple);
    }
  }
  if (stmt.expr) {
    changed |= inlineExpr(stmt.expr, simple);
  }
  if (stmt.condition) {
    changed |= inlineExpr(stmt.condition, simple);
  }
  if (stmt.thenStmt) {
    changed |= inlineStmt(*stmt.thenStmt, simple);
  }
  if (stmt.elseStmt) {
    changed |= inlineStmt(*stmt.elseStmt, simple);
  }
  if (stmt.body) {
    changed |= inlineStmt(*stmt.body, simple);
  }
  for (auto& child : stmt.statements) {
    changed |= inlineStmt(*child, simple);
  }
  return changed;
}

class InlineSimplePass final : public MirPass {
 public:
  std::string name() const override { return "inline-simple"; }

  bool run(MirModule& module) override {
    bool changed = false;
    for (int round = 0; round < 4; ++round) {
      auto simple = collectSimpleFunctions(module);
      bool roundChanged = false;
      for (MirFunction& fn : module.functions) {
        if (fn.body) {
          roundChanged |= inlineStmt(*fn.body, simple);
        }
      }
      changed |= roundChanged;
      if (!roundChanged) break;
    }
    return changed;
  }
};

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

const MirStmt* singleStatement(const MirStmt* stmt) {
  if (!stmt) return nullptr;
  if (stmt->kind != MirStmtKind::Block) return stmt;
  return stmt->statements.size() == 1 ? stmt->statements.front().get() : nullptr;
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

bool matchBitEqualsOne(const MirExpr* expr, const std::string& bit) {
  return matchLoadConstBinary(expr, "==", bit, 1);
}

std::string classifyBitwiseCondition(const MirExpr* expr, const std::string& bitA,
                                     const std::string& bitB) {
  if (!expr || expr->kind != MirExprKind::Binary || expr->operands.size() != 2) return {};
  const std::string* lhs = scalarLoadName(expr->operands[0].get());
  const std::string* rhs = scalarLoadName(expr->operands[1].get());
  if (expr->op == "!=" && lhs && rhs &&
      ((*lhs == bitA && *rhs == bitB) || (*lhs == bitB && *rhs == bitA))) {
    return "^";
  }
  if (expr->op != "&&" && expr->op != "||") return {};
  bool direct = matchBitEqualsOne(expr->operands[0].get(), bitA) &&
                matchBitEqualsOne(expr->operands[1].get(), bitB);
  bool reverse = matchBitEqualsOne(expr->operands[0].get(), bitB) &&
                 matchBitEqualsOne(expr->operands[1].get(), bitA);
  if (!direct && !reverse) return {};
  return expr->op == "&&" ? "&" : "|";
}

MirExprPtr makeScalarLoad(SourceLocation loc, const std::string& name, const Type& type);

MirExprPtr makeBinaryExpr(SourceLocation loc, const std::string& op, MirExprPtr lhs,
                          MirExprPtr rhs) {
  auto expr = std::make_unique<MirExpr>();
  expr->kind = MirExprKind::Binary;
  expr->loc = loc;
  expr->type = Type::intType();
  expr->op = op;
  expr->operands.push_back(std::move(lhs));
  expr->operands.push_back(std::move(rhs));
  return expr;
}

bool versionBitwiseLoopIdiom(MirFunction& function) {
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
  const std::string* lengthName = scalarLoadName(loop->condition.get());
  const std::string* resultName = scalarLoadName(returnStmt->expr.get());
  if (!lengthName || !resultName || returnStmt->kind != MirStmtKind::Return ||
      initialConstants.count(*lengthName) == 0 ||
      initialConstants.count(*resultName) == 0 || initialConstants[*resultName] != 0) {
    return false;
  }
  if (loopIndex >= returnIndex || localDeclarations[*lengthName] >= loopIndex ||
      localDeclarations[*resultName] >= loopIndex) {
    return false;
  }
  std::int64_t bitCount = initialConstants[*lengthName];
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
  for (std::size_t i = 0; i < loop->body->statements.size(); ++i) {
    const MirStmt& stmt = *loop->body->statements[i];
    if (stmt.kind == MirStmtKind::Nop) continue;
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
    } else if (target == *lengthName &&
               matchScalarStore(&stmt, target, "-", target, 1)) {
      if (countDecrement) return false;
      countDecrement = true;
    } else {
      return false;
    }
  }
  if (extracts.size() != 2 || extracts[0].bit == extracts[1].bit ||
      extracts[0].input == extracts[1].input || conditions.size() != 1 ||
      powerName.empty() || !countDecrement) {
    return false;
  }
  for (const BitExtract& extract : extracts) {
    auto shifted = shifts.find(extract.input);
    if (shifted == shifts.end() || extract.statement >= shifted->second) return false;
  }
  const MirStmt& condition = *conditions.front().first;
  std::size_t conditionStatement = conditions.front().second;
  if (condition.elseStmt || extracts[0].statement >= conditionStatement ||
      extracts[1].statement >= conditionStatement || conditionStatement >= powerStatement ||
      !matchResultAccumulation(singleStatement(condition.thenStmt.get()), *resultName,
                               powerName)) {
    return false;
  }
  if (powerName == *lengthName || powerName == *resultName ||
      localDeclarations[powerName] >= loopIndex ||
      localDeclarations[extracts[0].bit] >= loopIndex ||
      localDeclarations[extracts[1].bit] >= loopIndex) {
    return false;
  }
  std::string nativeOp =
      classifyBitwiseCondition(condition.condition.get(), extracts[0].bit, extracts[1].bit);
  if (nativeOp.empty()) return false;

  SourceLocation loc = function.loc;
  MirExprPtr native = makeBinaryExpr(
      loc, nativeOp, makeScalarLoad(loc, extracts[0].input, Type::intType()),
      makeScalarLoad(loc, extracts[1].input, Type::intType()));
  if (bitCount < 32) {
    std::int64_t mask = (static_cast<std::int64_t>(1) << bitCount) - 1;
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
      makeBinaryExpr(loc, ">=", makeScalarLoad(loc, extracts[0].input, Type::intType()),
                     makeIntConst(loc, 0)),
      makeBinaryExpr(loc, ">=", makeScalarLoad(loc, extracts[1].input, Type::intType()),
                     makeIntConst(loc, 0)));
  guard->thenStmt = std::move(fastReturn);
  guard->metadata["loop_idiom"] = "nonnegative_bitwise_" + nativeOp;
  function.body->statements.insert(function.body->statements.begin(), std::move(guard));
  function.metadata["loop_idiom"] = "bitwise_versioned";
  function.metadata["bitwise_idiom_proof"] =
      "radix2_reconstruction_" + std::to_string(bitCount) + "_bits";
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

constexpr std::int64_t kMemoMaxProbes = 16;
constexpr std::size_t kMemoCacheBudgetWords = 65536;
constexpr std::int64_t kMemoMaxTableSize = 8192;
constexpr std::int64_t kMemoMinTableSize = 256;

std::int64_t memoTableSizeForArity(std::size_t parameterCount) {
  // state, generation tag and value consume three words per entry in addition to keys.
  std::size_t wordsPerEntry = parameterCount + 3;
  std::int64_t size = kMemoMaxTableSize;
  while (size >= kMemoMinTableSize &&
         static_cast<std::size_t>(size) * wordsPerEntry > kMemoCacheBudgetWords) {
    size /= 2;
  }
  return size >= kMemoMinTableSize ? size : 0;
}

void collectDeclaredNames(const MirStmt& stmt, std::set<std::string>& names);

void collectMemoCallsExpr(const MirExpr& expr, const std::string& callee,
                          std::vector<const MirExpr*>& calls, bool& onlyCallee) {
  if (expr.kind == MirExprKind::Call) {
    if (expr.callee != callee) {
      onlyCallee = false;
    } else {
      calls.push_back(&expr);
    }
  }
  if (expr.address) {
    for (const MirExprPtr& index : expr.address->indices) {
      collectMemoCallsExpr(*index, callee, calls, onlyCallee);
    }
  }
  for (const MirExprPtr& operand : expr.operands) {
    collectMemoCallsExpr(*operand, callee, calls, onlyCallee);
  }
}

void collectMemoCallsInit(const MirInit& init, const std::string& callee,
                          std::vector<const MirExpr*>& calls, bool& onlyCallee) {
  if (init.expr) collectMemoCallsExpr(*init.expr, callee, calls, onlyCallee);
  for (const MirInitPtr& child : init.children) {
    collectMemoCallsInit(*child, callee, calls, onlyCallee);
  }
}

void collectMemoCallsStmt(const MirStmt& stmt, const std::string& callee,
                          std::vector<const MirExpr*>& calls, bool& onlyCallee) {
  if (stmt.local.init) collectMemoCallsInit(*stmt.local.init, callee, calls, onlyCallee);
  if (stmt.address) {
    for (const MirExprPtr& index : stmt.address->indices) {
      collectMemoCallsExpr(*index, callee, calls, onlyCallee);
    }
  }
  if (stmt.sourceAddress) {
    for (const MirExprPtr& index : stmt.sourceAddress->indices) {
      collectMemoCallsExpr(*index, callee, calls, onlyCallee);
    }
  }
  if (stmt.coefficientAddress) {
    for (const MirExprPtr& index : stmt.coefficientAddress->indices) {
      collectMemoCallsExpr(*index, callee, calls, onlyCallee);
    }
  }
  if (stmt.expr) collectMemoCallsExpr(*stmt.expr, callee, calls, onlyCallee);
  if (stmt.secondaryExpr) {
    collectMemoCallsExpr(*stmt.secondaryExpr, callee, calls, onlyCallee);
  }
  if (stmt.condition) collectMemoCallsExpr(*stmt.condition, callee, calls, onlyCallee);
  if (stmt.thenStmt) collectMemoCallsStmt(*stmt.thenStmt, callee, calls, onlyCallee);
  if (stmt.elseStmt) collectMemoCallsStmt(*stmt.elseStmt, callee, calls, onlyCallee);
  if (stmt.body) collectMemoCallsStmt(*stmt.body, callee, calls, onlyCallee);
  for (const MirStmtPtr& child : stmt.statements) {
    collectMemoCallsStmt(*child, callee, calls, onlyCallee);
  }
}

bool memoPureStmt(const MirStmt& stmt, const std::string& functionName,
                  const std::set<std::string>& writableNames) {
  if (stmt.kind == MirStmtKind::VectorMulAdd || stmt.kind == MirStmtKind::VectorFill ||
      stmt.kind == MirStmtKind::While || stmt.kind == MirStmtKind::Break ||
      stmt.kind == MirStmtKind::Continue) {
    return false;
  }
  if (stmt.kind == MirStmtKind::Local && !stmt.local.type.isScalar()) return false;
  if (stmt.kind == MirStmtKind::Store &&
      (!stmt.address || !stmt.address->indices.empty() ||
       writableNames.find(stmt.address->name) == writableNames.end())) {
    return false;
  }
  std::vector<const MirExpr*> calls;
  bool onlySelf = true;
  collectMemoCallsStmt(stmt, functionName, calls, onlySelf);
  if (!onlySelf) return false;
  if (stmt.thenStmt && !memoPureStmt(*stmt.thenStmt, functionName, writableNames)) return false;
  if (stmt.elseStmt && !memoPureStmt(*stmt.elseStmt, functionName, writableNames)) return false;
  if (stmt.body && !memoPureStmt(*stmt.body, functionName, writableNames)) return false;
  for (const MirStmtPtr& child : stmt.statements) {
    if (!memoPureStmt(*child, functionName, writableNames)) return false;
  }
  return true;
}

bool matchesParameterLoad(const MirExpr& expr, const std::string& parameter) {
  const std::string* loaded = scalarLoadName(&expr);
  return loaded && *loaded == parameter;
}

bool matchesStrictParameterDecrease(const MirExpr& expr, const std::string& parameter) {
  if (expr.kind != MirExprKind::Binary || expr.operands.size() != 2) return false;
  if (expr.op == "-" && matchesParameterLoad(*expr.operands[0], parameter) &&
      isScalarConst(*expr.operands[1]) && intValue(*expr.operands[1]) > 0) {
    return true;
  }
  if (expr.op != "+") return false;
  const MirExpr* constant = nullptr;
  if (matchesParameterLoad(*expr.operands[0], parameter)) constant = expr.operands[1].get();
  if (matchesParameterLoad(*expr.operands[1], parameter)) constant = expr.operands[0].get();
  return constant && isScalarConst(*constant) && intValue(*constant) < 0;
}

bool matchesNonincreasingParameter(const MirExpr& expr, const std::string& parameter) {
  if (matchesParameterLoad(expr, parameter) || matchesStrictParameterDecrease(expr, parameter)) {
    return true;
  }
  return expr.kind == MirExprKind::Binary && expr.op == "-" && expr.operands.size() == 2 &&
         matchesParameterLoad(*expr.operands[0], parameter) &&
         !exprHasSideEffects(*expr.operands[1]);
}

MirExprPtr makeArrayLoad(SourceLocation loc, const std::string& name, const Type& arrayType,
                         MirExprPtr index) {
  auto address = std::make_unique<MirAddress>();
  address->loc = loc;
  address->name = name;
  address->type = arrayType;
  address->indices.push_back(std::move(index));
  auto expr = std::make_unique<MirExpr>();
  expr->kind = MirExprKind::Load;
  expr->loc = loc;
  expr->type = Type::intType();
  expr->address = std::move(address);
  return expr;
}

MirStmtPtr makeArrayStore(SourceLocation loc, const std::string& name, const Type& arrayType,
                          MirExprPtr index, MirExprPtr value) {
  auto stmt = std::make_unique<MirStmt>();
  stmt->kind = MirStmtKind::Store;
  stmt->loc = loc;
  stmt->address = std::make_unique<MirAddress>();
  stmt->address->loc = loc;
  stmt->address->name = name;
  stmt->address->type = arrayType;
  stmt->address->indices.push_back(std::move(index));
  stmt->expr = std::move(value);
  return stmt;
}

MirStmtPtr makeMemoLocal(SourceLocation loc, const std::string& name, MirExprPtr value) {
  auto stmt = std::make_unique<MirStmt>();
  stmt->kind = MirStmtKind::Local;
  stmt->loc = loc;
  stmt->local.loc = loc;
  stmt->local.name = name;
  stmt->local.type = Type::intType();
  stmt->local.init = std::make_unique<MirInit>();
  stmt->local.init->kind = MirInitKind::Expr;
  stmt->local.init->loc = loc;
  stmt->local.init->expr = std::move(value);
  return stmt;
}

MirStmtPtr makeMemoBlock(SourceLocation loc) {
  auto stmt = std::make_unique<MirStmt>();
  stmt->kind = MirStmtKind::Block;
  stmt->loc = loc;
  return stmt;
}

MirStmtPtr makeMemoIf(SourceLocation loc, MirExprPtr condition, MirStmtPtr thenStmt) {
  auto stmt = std::make_unique<MirStmt>();
  stmt->kind = MirStmtKind::If;
  stmt->loc = loc;
  stmt->condition = std::move(condition);
  stmt->thenStmt = std::move(thenStmt);
  return stmt;
}

MirExprPtr memoAnd(SourceLocation loc, MirExprPtr lhs, MirExprPtr rhs) {
  return makeBinaryExpr(loc, "&&", std::move(lhs), std::move(rhs));
}

void rewriteMemoReturns(MirStmtPtr& stmt, const Type& tableType, const std::string& slotName,
                        const std::string& reservedName, const std::string& validTable,
                        const std::string& valueTable, const std::string& depthGlobal,
                        const std::string& resultPrefix, std::size_t& nextResult) {
  if (!stmt) return;
  if (stmt->kind == MirStmtKind::Return && stmt->expr) {
    SourceLocation loc = stmt->loc;
    std::string resultName = resultPrefix + "_result_" + std::to_string(nextResult++);
    auto replacement = makeMemoBlock(loc);
    replacement->statements.push_back(makeMemoLocal(loc, resultName, std::move(stmt->expr)));

    auto commit = makeMemoBlock(loc);
    commit->statements.push_back(makeArrayStore(
        loc, valueTable, tableType, makeScalarLoad(loc, slotName, Type::intType()),
        makeScalarLoad(loc, resultName, Type::intType())));
    commit->statements.push_back(makeArrayStore(
        loc, validTable, tableType, makeScalarLoad(loc, slotName, Type::intType()),
        makeIntConst(loc, 1)));
    replacement->statements.push_back(makeMemoIf(
        loc, makeBinaryExpr(loc, "!=", makeScalarLoad(loc, reservedName, Type::intType()),
                            makeIntConst(loc, 0)),
        std::move(commit)));
    replacement->statements.push_back(makeScalarStore(
        loc, depthGlobal, Type::intType(),
        makeBinaryExpr(loc, "-", makeScalarLoad(loc, depthGlobal, Type::intType()),
                       makeIntConst(loc, 1))));

    auto returned = std::make_unique<MirStmt>();
    returned->kind = MirStmtKind::Return;
    returned->loc = loc;
    returned->expr = makeScalarLoad(loc, resultName, Type::intType());
    replacement->statements.push_back(std::move(returned));
    replacement->metadata["memoize"] = "commit";
    stmt = std::move(replacement);
    return;
  }
  rewriteMemoReturns(stmt->thenStmt, tableType, slotName, reservedName, validTable,
                     valueTable, depthGlobal, resultPrefix, nextResult);
  rewriteMemoReturns(stmt->elseStmt, tableType, slotName, reservedName, validTable,
                     valueTable, depthGlobal, resultPrefix, nextResult);
  rewriteMemoReturns(stmt->body, tableType, slotName, reservedName, validTable, valueTable,
                     depthGlobal, resultPrefix, nextResult);
  for (MirStmtPtr& child : stmt->statements) {
    rewriteMemoReturns(child, tableType, slotName, reservedName, validTable, valueTable,
                       depthGlobal, resultPrefix, nextResult);
  }
}

std::string uniqueMemoPrefix(const MirModule& module, const MirFunction& target) {
  std::set<std::string> names;
  for (const MirDecl& global : module.globals) names.insert(global.name);
  for (const MirFunction& function : module.functions) names.insert(function.name);
  for (const ParameterInfo& parameter : target.params) names.insert(parameter.name);
  if (target.body) collectDeclaredNames(*target.body, names);
  std::string base = "__mc_memo_" + target.name;
  std::string candidate = base;
  for (std::size_t suffix = 0;; ++suffix) {
    bool clashes = std::any_of(names.begin(), names.end(), [&](const std::string& name) {
      return name == candidate || name.rfind(candidate + "_", 0) == 0;
    });
    if (!clashes) break;
    candidate = base + "_" + std::to_string(suffix + 1);
  }
  return candidate;
}

void addMemoGlobal(MirModule& module, SourceLocation loc, const std::string& name,
                   const Type& tableType) {
  MirDecl global;
  global.loc = loc;
  global.name = name;
  global.type = tableType;
  global.metadata["memoize"] = "cache";
  module.globals.push_back(std::move(global));
}

bool memoizeRecursiveFunction(MirModule& module, MirFunction& function,
                              const std::vector<const MirExpr*>& recursiveCalls,
                              std::int64_t tableSize) {
  SourceLocation loc = function.loc;
  Type tableType = Type::intType();
  tableType.dims.push_back(tableSize);
  std::string prefix = uniqueMemoPrefix(module, function);
  std::string validTable = prefix + "_valid";
  std::string tagTable = prefix + "_tag";
  std::string valueTable = prefix + "_value";
  std::string depthGlobal = prefix + "_depth";
  std::string generationGlobal = prefix + "_generation";
  std::vector<std::string> keyTables;
  for (std::size_t i = 0; i < function.params.size(); ++i) {
    keyTables.push_back(prefix + "_key" + std::to_string(i));
  }
  addMemoGlobal(module, loc, validTable, tableType);
  addMemoGlobal(module, loc, tagTable, tableType);
  addMemoGlobal(module, loc, valueTable, tableType);
  for (const std::string& key : keyTables) addMemoGlobal(module, loc, key, tableType);
  addMemoGlobal(module, loc, depthGlobal, Type::intType());
  addMemoGlobal(module, loc, generationGlobal, Type::intType());

  std::string hashName = prefix + "_hash";
  std::string slotName = prefix + "_slot";
  std::string probeName = prefix + "_probe";
  std::string reservedName = prefix + "_reserved";
  std::string rootName = prefix + "_root";
  std::string clearName = prefix + "_clear";

  std::size_t nextResult = 0;
  rewriteMemoReturns(function.body, tableType, slotName, reservedName, validTable,
                     valueTable, depthGlobal, prefix, nextResult);

  auto outer = makeMemoBlock(loc);
  outer->statements.push_back(makeMemoLocal(
      loc, rootName,
      makeBinaryExpr(loc, "==", makeScalarLoad(loc, depthGlobal, Type::intType()),
                     makeIntConst(loc, 0))));

  auto startGeneration = makeMemoBlock(loc);
  auto resetGeneration = makeMemoBlock(loc);
  resetGeneration->statements.push_back(
      makeMemoLocal(loc, clearName, makeIntConst(loc, 0)));
  auto clearLoop = std::make_unique<MirStmt>();
  clearLoop->kind = MirStmtKind::While;
  clearLoop->loc = loc;
  clearLoop->condition = makeBinaryExpr(
      loc, "<", makeScalarLoad(loc, clearName, Type::intType()),
      makeIntConst(loc, tableSize));
  auto clearBody = makeMemoBlock(loc);
  clearBody->statements.push_back(makeArrayStore(
      loc, tagTable, tableType, makeScalarLoad(loc, clearName, Type::intType()),
      makeIntConst(loc, 0)));
  clearBody->statements.push_back(makeScalarStore(
      loc, clearName, Type::intType(),
      makeBinaryExpr(loc, "+", makeScalarLoad(loc, clearName, Type::intType()),
                     makeIntConst(loc, 1))));
  clearLoop->body = std::move(clearBody);
  clearLoop->metadata["memoize"] = "generation_wrap_clear";
  resetGeneration->statements.push_back(std::move(clearLoop));
  resetGeneration->statements.push_back(makeScalarStore(
      loc, generationGlobal, Type::intType(), makeIntConst(loc, 1)));

  auto incrementGeneration = makeMemoBlock(loc);
  incrementGeneration->statements.push_back(makeScalarStore(
      loc, generationGlobal, Type::intType(),
      makeBinaryExpr(loc, "+", makeScalarLoad(loc, generationGlobal, Type::intType()),
                     makeIntConst(loc, 1))));
  auto generationLimit = std::make_unique<MirStmt>();
  generationLimit->kind = MirStmtKind::If;
  generationLimit->loc = loc;
  generationLimit->condition = makeBinaryExpr(
      loc, "==", makeScalarLoad(loc, generationGlobal, Type::intType()),
      makeIntConst(loc, std::numeric_limits<std::int32_t>::max()));
  generationLimit->thenStmt = std::move(resetGeneration);
  generationLimit->elseStmt = std::move(incrementGeneration);
  startGeneration->statements.push_back(std::move(generationLimit));
  outer->statements.push_back(makeMemoIf(
      loc, makeBinaryExpr(loc, "!=", makeScalarLoad(loc, rootName, Type::intType()),
                          makeIntConst(loc, 0)),
      std::move(startGeneration)));
  outer->statements.push_back(makeScalarStore(
      loc, depthGlobal, Type::intType(),
      makeBinaryExpr(loc, "+", makeScalarLoad(loc, depthGlobal, Type::intType()),
                     makeIntConst(loc, 1))));

  MirExprPtr hash = makeIntConst(loc, -2128831035);
  for (const ParameterInfo& parameter : function.params) {
    hash = makeBinaryExpr(
        loc, "*",
        makeBinaryExpr(loc, "^", std::move(hash),
                       makeScalarLoad(loc, parameter.name, parameter.type)),
        makeIntConst(loc, 16777619));
  }
  outer->statements.push_back(makeMemoLocal(loc, hashName, std::move(hash)));
  outer->statements.push_back(makeMemoLocal(
      loc, slotName,
      makeBinaryExpr(loc, "&", makeScalarLoad(loc, hashName, Type::intType()),
                     makeIntConst(loc, tableSize - 1))));
  outer->statements.push_back(makeMemoLocal(loc, probeName, makeIntConst(loc, 0)));
  outer->statements.push_back(makeMemoLocal(loc, reservedName, makeIntConst(loc, 0)));

  auto loop = std::make_unique<MirStmt>();
  loop->kind = MirStmtKind::While;
  loop->loc = loc;
  loop->condition = makeBinaryExpr(
      loc, "<", makeScalarLoad(loc, probeName, Type::intType()),
      makeIntConst(loc, kMemoMaxProbes));
  auto loopBody = makeMemoBlock(loc);

  auto reserve = makeMemoBlock(loc);
  reserve->statements.push_back(makeArrayStore(
      loc, tagTable, tableType, makeScalarLoad(loc, slotName, Type::intType()),
      makeScalarLoad(loc, generationGlobal, Type::intType())));
  for (std::size_t i = 0; i < function.params.size(); ++i) {
    reserve->statements.push_back(makeArrayStore(
        loc, keyTables[i], tableType, makeScalarLoad(loc, slotName, Type::intType()),
        makeScalarLoad(loc, function.params[i].name, function.params[i].type)));
  }
  reserve->statements.push_back(makeArrayStore(
      loc, validTable, tableType, makeScalarLoad(loc, slotName, Type::intType()),
      makeIntConst(loc, 2)));
  reserve->statements.push_back(
      makeScalarStore(loc, reservedName, Type::intType(), makeIntConst(loc, 1)));
  auto reserveBreak = std::make_unique<MirStmt>();
  reserveBreak->kind = MirStmtKind::Break;
  reserveBreak->loc = loc;
  reserve->statements.push_back(std::move(reserveBreak));
  MirExprPtr slotFromOlderGeneration = makeBinaryExpr(
      loc, "!=",
      makeArrayLoad(loc, tagTable, tableType,
                    makeScalarLoad(loc, slotName, Type::intType())),
      makeScalarLoad(loc, generationGlobal, Type::intType()));
  MirExprPtr slotUnused = makeBinaryExpr(
      loc, "==",
      makeArrayLoad(loc, validTable, tableType,
                    makeScalarLoad(loc, slotName, Type::intType())),
      makeIntConst(loc, 0));
  loopBody->statements.push_back(makeMemoIf(
      loc, makeBinaryExpr(loc, "||", std::move(slotFromOlderGeneration),
                          std::move(slotUnused)),
      std::move(reserve)));

  MirExprPtr cacheHit = memoAnd(
      loc,
      makeBinaryExpr(loc, "==",
                     makeArrayLoad(loc, tagTable, tableType,
                                   makeScalarLoad(loc, slotName, Type::intType())),
                     makeScalarLoad(loc, generationGlobal, Type::intType())),
      makeBinaryExpr(loc, "==",
                     makeArrayLoad(loc, validTable, tableType,
                                   makeScalarLoad(loc, slotName, Type::intType())),
                     makeIntConst(loc, 1)));
  for (std::size_t i = 0; i < function.params.size(); ++i) {
    cacheHit = memoAnd(
        loc, std::move(cacheHit),
        makeBinaryExpr(
            loc, "==",
            makeArrayLoad(loc, keyTables[i], tableType,
                          makeScalarLoad(loc, slotName, Type::intType())),
            makeScalarLoad(loc, function.params[i].name, function.params[i].type)));
  }
  auto cachedReturnBlock = makeMemoBlock(loc);
  std::string cachedName = prefix + "_cached";
  cachedReturnBlock->statements.push_back(makeMemoLocal(
      loc, cachedName,
      makeArrayLoad(loc, valueTable, tableType,
                    makeScalarLoad(loc, slotName, Type::intType()))));
  cachedReturnBlock->statements.push_back(makeScalarStore(
      loc, depthGlobal, Type::intType(),
      makeBinaryExpr(loc, "-", makeScalarLoad(loc, depthGlobal, Type::intType()),
                     makeIntConst(loc, 1))));
  auto cachedReturn = std::make_unique<MirStmt>();
  cachedReturn->kind = MirStmtKind::Return;
  cachedReturn->loc = loc;
  cachedReturn->expr = makeScalarLoad(loc, cachedName, Type::intType());
  cachedReturnBlock->statements.push_back(std::move(cachedReturn));
  loopBody->statements.push_back(
      makeMemoIf(loc, std::move(cacheHit), std::move(cachedReturnBlock)));
  loopBody->statements.push_back(makeScalarStore(
      loc, slotName, Type::intType(),
      makeBinaryExpr(
          loc, "&",
          makeBinaryExpr(loc, "+", makeScalarLoad(loc, slotName, Type::intType()),
                         makeIntConst(loc, 1)),
          makeIntConst(loc, tableSize - 1))));
  loopBody->statements.push_back(makeScalarStore(
      loc, probeName, Type::intType(),
      makeBinaryExpr(loc, "+", makeScalarLoad(loc, probeName, Type::intType()),
                     makeIntConst(loc, 1))));
  loop->body = std::move(loopBody);
  loop->metadata["memoize"] = "lookup";
  outer->statements.push_back(std::move(loop));
  outer->statements.push_back(std::move(function.body));
  outer->metadata["memoize"] = "bounded_open_addressing";
  function.body = std::move(outer);
  function.metadata["memoize"] = "pure_recursive";
  function.metadata["memo_cache_scope"] = "dynamic_outermost_invocation";
  function.metadata["memo_table_size"] = std::to_string(tableSize);
  function.metadata["memo_recursive_calls"] = std::to_string(recursiveCalls.size());
  return true;
}

class MemoizePureRecursionPass final : public MirPass {
 public:
  std::string name() const override { return "memoize-pure-recursion"; }

  bool run(MirModule& module) override {
    std::vector<std::pair<std::size_t, std::int64_t>> candidates;
    for (std::size_t functionIndex = 0; functionIndex < module.functions.size();
         ++functionIndex) {
      MirFunction& function = module.functions[functionIndex];
      if (!function.body || function.returnType.scalar != ScalarKind::Int ||
          !function.returnType.isScalar() || function.params.empty() ||
          function.metadata.count("memoize") != 0 ||
          std::any_of(function.params.begin(), function.params.end(),
                      [](const ParameterInfo& parameter) {
                        return parameter.type.scalar != ScalarKind::Int ||
                               !parameter.type.isScalar();
                      })) {
        continue;
      }

      std::set<std::string> writableNames;
      for (const ParameterInfo& parameter : function.params) writableNames.insert(parameter.name);
      collectDeclaredNames(*function.body, writableNames);
      if (!memoPureStmt(*function.body, function.name, writableNames)) continue;

      std::vector<const MirExpr*> recursiveCalls;
      bool onlySelf = true;
      collectMemoCallsStmt(*function.body, function.name, recursiveCalls, onlySelf);
      if (!onlySelf || recursiveCalls.size() < 2) continue;
      bool argumentsAreStates = std::all_of(
          recursiveCalls.begin(), recursiveCalls.end(), [&](const MirExpr* call) {
            if (call->operands.size() != function.params.size()) return false;
            for (std::size_t i = 0; i < function.params.size(); ++i) {
              if (!matchesNonincreasingParameter(*call->operands[i],
                                                 function.params[i].name)) {
                return false;
              }
            }
            return true;
          });
      if (!argumentsAreStates) continue;
      bool hasCommonStrictDecrease = false;
      for (std::size_t parameter = 0; parameter < function.params.size(); ++parameter) {
        bool allDecrease = std::all_of(
            recursiveCalls.begin(), recursiveCalls.end(), [&](const MirExpr* call) {
              return matchesStrictParameterDecrease(*call->operands[parameter],
                                                    function.params[parameter].name);
            });
        hasCommonStrictDecrease |= allDecrease;
      }
      if (!hasCommonStrictDecrease) continue;
      std::int64_t tableSize = memoTableSizeForArity(function.params.size());
      if (tableSize == 0) continue;
      candidates.emplace_back(functionIndex, tableSize);
    }

    bool changed = false;
    for (const auto& candidate : candidates) {
      std::size_t functionIndex = candidate.first;
      MirFunction& function = module.functions[functionIndex];
      std::vector<const MirExpr*> recursiveCalls;
      bool onlySelf = true;
      collectMemoCallsStmt(*function.body, function.name, recursiveCalls, onlySelf);
      changed |= memoizeRecursiveFunction(module, function, recursiveCalls,
                                           candidate.second);
    }
    return changed;
  }
};

bool rewriteTailReturns(MirStmtPtr& stmt, const MirFunction& function, int loopDepth,
                        std::size_t& nextTemporary) {
  if (!stmt) return false;
  if (stmt->kind == MirStmtKind::Return && loopDepth == 0 && stmt->expr &&
      stmt->expr->kind == MirExprKind::Call && stmt->expr->callee == function.name &&
      stmt->expr->operands.size() == function.params.size()) {
    SourceLocation loc = stmt->loc;
    auto replacement = std::make_unique<MirStmt>();
    replacement->kind = MirStmtKind::Block;
    replacement->loc = loc;
    std::vector<std::string> temporaries;
    temporaries.reserve(function.params.size());
    for (std::size_t i = 0; i < function.params.size(); ++i) {
      const ParameterInfo& parameter = function.params[i];
      std::string temporary = "__mc_tail_" + function.name + "_" +
                              std::to_string(nextTemporary) + "_" + std::to_string(i);
      temporaries.push_back(temporary);
      auto local = std::make_unique<MirStmt>();
      local->kind = MirStmtKind::Local;
      local->loc = loc;
      local->local.loc = loc;
      local->local.name = temporary;
      local->local.type = parameter.type;
      local->local.init = std::make_unique<MirInit>();
      local->local.init->kind = MirInitKind::Expr;
      local->local.init->loc = loc;
      local->local.init->expr = std::move(stmt->expr->operands[i]);
      replacement->statements.push_back(std::move(local));
    }
    for (std::size_t i = 0; i < function.params.size(); ++i) {
      replacement->statements.push_back(
          makeScalarStore(loc, function.params[i].name, function.params[i].type,
                          makeScalarLoad(loc, temporaries[i], function.params[i].type)));
    }
    auto nextIteration = std::make_unique<MirStmt>();
    nextIteration->kind = MirStmtKind::Continue;
    nextIteration->loc = loc;
    replacement->statements.push_back(std::move(nextIteration));
    replacement->metadata["tail_recursion"] = "backedge";
    stmt = std::move(replacement);
    ++nextTemporary;
    return true;
  }

  bool changed = false;
  int nestedDepth = loopDepth + (stmt->kind == MirStmtKind::While ? 1 : 0);
  changed |= rewriteTailReturns(stmt->thenStmt, function, nestedDepth, nextTemporary);
  changed |= rewriteTailReturns(stmt->elseStmt, function, nestedDepth, nextTemporary);
  changed |= rewriteTailReturns(stmt->body, function, nestedDepth, nextTemporary);
  for (MirStmtPtr& child : stmt->statements) {
    changed |= rewriteTailReturns(child, function, nestedDepth, nextTemporary);
  }
  return changed;
}

class TailRecursionPass final : public MirPass {
 public:
  std::string name() const override { return "tail-recursion"; }

  bool run(MirModule& module) override {
    bool changed = false;
    for (MirFunction& function : module.functions) {
      if (!function.body ||
          std::any_of(function.params.begin(), function.params.end(),
                      [](const ParameterInfo& parameter) { return parameter.type.isArray(); })) {
        continue;
      }
      std::size_t nextTemporary = 0;
      if (!rewriteTailReturns(function.body, function, 0, nextTemporary)) continue;

      auto loop = std::make_unique<MirStmt>();
      loop->kind = MirStmtKind::While;
      loop->loc = function.loc;
      loop->condition = makeIntConst(function.loc, 1);
      loop->body = std::move(function.body);
      loop->metadata["tail_recursion"] = "function_loop";

      function.body = std::make_unique<MirStmt>();
      function.body->kind = MirStmtKind::Block;
      function.body->loc = function.loc;
      function.body->statements.push_back(std::move(loop));
      function.metadata["tail_recursion"] = "eliminated";
      changed = true;
    }
    return changed;
  }
};

bool classifyOddTest(const MirExpr* expr, const std::string& value,
                     bool& trueMeansOdd);

bool isScalarLoadNamed(const MirExpr* expr, const std::string& name) {
  const std::string* loaded = scalarLoadName(expr);
  return loaded && *loaded == name;
}

const MirExpr* binaryOtherOperand(const MirExpr* expr, const std::string& op,
                                  const std::string& loadedName) {
  if (!expr || expr->kind != MirExprKind::Binary || expr->op != op ||
      expr->operands.size() != 2) {
    return nullptr;
  }
  const std::string* lhs = scalarLoadName(expr->operands[0].get());
  const std::string* rhs = scalarLoadName(expr->operands[1].get());
  if (lhs && *lhs == loadedName) return expr->operands[1].get();
  if (rhs && *rhs == loadedName) return expr->operands[0].get();
  return nullptr;
}

bool collapseEvenTailBackedge(MirStmt& stmt) {
  if (stmt.kind != MirStmtKind::If || !stmt.condition || !stmt.thenStmt ||
      stmt.thenStmt->kind != MirStmtKind::Block ||
      stmt.thenStmt->metadata["tail_recursion"] != "backedge" ||
      stmt.thenStmt->metadata["even_run_fallback"] == "true") {
    return false;
  }
  MirStmt& block = *stmt.thenStmt;
  if (block.statements.size() != 5 ||
      block.statements[0]->kind != MirStmtKind::Local ||
      block.statements[1]->kind != MirStmtKind::Local ||
      block.statements[2]->kind != MirStmtKind::Store ||
      block.statements[3]->kind != MirStmtKind::Store ||
      block.statements[4]->kind != MirStmtKind::Continue) {
    return false;
  }

  MirStmt& valueLocal = *block.statements[0];
  MirStmt& countLocal = *block.statements[1];
  MirStmt& valueStore = *block.statements[2];
  MirStmt& countStore = *block.statements[3];
  if (!valueLocal.local.init || !valueLocal.local.init->expr ||
      !countLocal.local.init || !countLocal.local.init->expr ||
      !valueStore.address || !valueStore.expr || !countStore.address ||
      !countStore.expr || !valueStore.address->indices.empty() ||
      !countStore.address->indices.empty() ||
      !isScalarLoadNamed(valueStore.expr.get(), valueLocal.local.name) ||
      !isScalarLoadNamed(countStore.expr.get(), countLocal.local.name)) {
    return false;
  }

  const MirExpr& division = *valueLocal.local.init->expr;
  if (division.kind != MirExprKind::Binary || division.op != "/" ||
      division.operands.size() != 2 || !isIntegerConstant(division.operands[1].get(), 2)) {
    return false;
  }
  const std::string* loadedValueName = scalarLoadName(division.operands[0].get());
  if (!loadedValueName || *loadedValueName != valueStore.address->name) return false;
  const std::string valueName = *loadedValueName;

  const MirExpr* increment = binaryOtherOperand(
      countLocal.local.init->expr.get(), "+", countStore.address->name);
  if (!increment || !isIntegerConstant(increment, 1)) return false;

  bool trueMeansOdd = false;
  if (!classifyOddTest(stmt.condition.get(), valueName, trueMeansOdd) || trueMeansOdd) {
    return false;
  }

  SourceLocation loc = valueLocal.loc;
  MirStmtPtr zeroFallback = cloneMirStmt(block);
  zeroFallback->metadata["even_run_fallback"] = "true";
  auto trailingZeros = std::make_unique<MirExpr>();
  trailingZeros->kind = MirExprKind::CountTrailingZeros;
  trailingZeros->loc = loc;
  trailingZeros->type = Type::intType();
  trailingZeros->operands.push_back(
      makeScalarLoad(loc, valueName, Type::intType()));

  valueLocal.local.init->expr = std::move(trailingZeros);

  countLocal.local.init->expr = makeBinaryExpr(
      loc, "+", makeScalarLoad(loc, countStore.address->name, Type::intType()),
      makeScalarLoad(loc, valueLocal.local.name, Type::intType()));
  valueStore.expr = makeBinaryExpr(
      loc, ">>", makeScalarLoad(loc, valueName, Type::intType()),
      makeScalarLoad(loc, valueLocal.local.name, Type::intType()));
  block.metadata["collapsed_even_run"] = "cttz";

  auto nonzeroGuard = std::make_unique<MirStmt>();
  nonzeroGuard->kind = MirStmtKind::If;
  nonzeroGuard->loc = loc;
  nonzeroGuard->condition = makeBinaryExpr(
      loc, "!=", makeScalarLoad(loc, valueName, Type::intType()), makeIntConst(loc, 0));
  nonzeroGuard->thenStmt = std::move(stmt.thenStmt);
  nonzeroGuard->elseStmt = std::move(zeroFallback);
  nonzeroGuard->metadata["collapsed_even_run_guard"] = "nonzero";
  stmt.thenStmt = std::move(nonzeroGuard);
  return true;
}

bool collapseEvenTailRuns(MirStmt& stmt) {
  bool changed = false;
  if (stmt.thenStmt) changed |= collapseEvenTailRuns(*stmt.thenStmt);
  if (stmt.elseStmt) changed |= collapseEvenTailRuns(*stmt.elseStmt);
  if (stmt.body) changed |= collapseEvenTailRuns(*stmt.body);
  for (MirStmtPtr& child : stmt.statements) changed |= collapseEvenTailRuns(*child);
  changed |= collapseEvenTailBackedge(stmt);
  return changed;
}

class CollapseEvenRunsPass final : public MirPass {
 public:
  std::string name() const override { return "collapse-even-runs"; }
  bool run(MirModule& module) override {
    bool changed = false;
    for (MirFunction& function : module.functions) {
      if (function.body) changed |= collapseEvenTailRuns(*function.body);
    }
    return changed;
  }
};

bool validateTailInlineExpr(const MirExpr& expr, const std::string& functionName,
                            bool directTailPosition, bool& hasSelfCall) {
  if (expr.kind == MirExprKind::Call) {
    if (expr.callee != functionName || !directTailPosition) return false;
    hasSelfCall = true;
    for (const MirExprPtr& argument : expr.operands) {
      if (exprHasSideEffects(*argument)) return false;
    }
    return true;
  }
  if (expr.address) {
    for (const MirExprPtr& index : expr.address->indices) {
      if (!validateTailInlineExpr(*index, functionName, false, hasSelfCall)) return false;
    }
  }
  for (const MirExprPtr& operand : expr.operands) {
    if (!validateTailInlineExpr(*operand, functionName, false, hasSelfCall)) return false;
  }
  return true;
}

bool validateTailInlineStmt(const MirStmt& stmt, const std::string& functionName,
                            bool& hasSelfCall, std::size_t& statementCount) {
  if (++statementCount > 40) return false;
  if (stmt.kind == MirStmtKind::Local || stmt.kind == MirStmtKind::Store ||
      stmt.kind == MirStmtKind::Eval || stmt.kind == MirStmtKind::While ||
      stmt.kind == MirStmtKind::Break || stmt.kind == MirStmtKind::Continue ||
      stmt.kind == MirStmtKind::VectorMulAdd || stmt.kind == MirStmtKind::VectorFill) {
    return false;
  }
  if (stmt.condition &&
      !validateTailInlineExpr(*stmt.condition, functionName, false, hasSelfCall)) {
    return false;
  }
  if (stmt.kind == MirStmtKind::Return) {
    return stmt.expr && validateTailInlineExpr(*stmt.expr, functionName, true, hasSelfCall);
  }
  if (stmt.thenStmt &&
      !validateTailInlineStmt(*stmt.thenStmt, functionName, hasSelfCall, statementCount)) {
    return false;
  }
  if (stmt.elseStmt &&
      !validateTailInlineStmt(*stmt.elseStmt, functionName, hasSelfCall, statementCount)) {
    return false;
  }
  for (const MirStmtPtr& child : stmt.statements) {
    if (!validateTailInlineStmt(*child, functionName, hasSelfCall, statementCount)) return false;
  }
  return true;
}

void renameTailInlineExpr(MirExpr& expr,
                          const std::unordered_map<std::string, std::string>& names) {
  if (expr.address) {
    auto found = names.find(expr.address->name);
    if (found != names.end()) expr.address->name = found->second;
    for (MirExprPtr& index : expr.address->indices) renameTailInlineExpr(*index, names);
  }
  for (MirExprPtr& operand : expr.operands) renameTailInlineExpr(*operand, names);
}

void renameTailInlineStmt(MirStmt& stmt,
                          const std::unordered_map<std::string, std::string>& names) {
  if (stmt.address) {
    auto found = names.find(stmt.address->name);
    if (found != names.end()) stmt.address->name = found->second;
    for (MirExprPtr& index : stmt.address->indices) renameTailInlineExpr(*index, names);
  }
  if (stmt.expr) renameTailInlineExpr(*stmt.expr, names);
  if (stmt.condition) renameTailInlineExpr(*stmt.condition, names);
  if (stmt.thenStmt) renameTailInlineStmt(*stmt.thenStmt, names);
  if (stmt.elseStmt) renameTailInlineStmt(*stmt.elseStmt, names);
  if (stmt.body) renameTailInlineStmt(*stmt.body, names);
  for (MirStmtPtr& child : stmt.statements) renameTailInlineStmt(*child, names);
}

MirStmtPtr makeInitializedScalarLocal(SourceLocation loc, const std::string& name,
                                      const Type& type, MirExprPtr value) {
  auto local = std::make_unique<MirStmt>();
  local->kind = MirStmtKind::Local;
  local->loc = loc;
  local->local.loc = loc;
  local->local.name = name;
  local->local.type = type;
  local->local.init = std::make_unique<MirInit>();
  local->local.init->kind = MirInitKind::Expr;
  local->local.init->loc = loc;
  local->local.init->expr = std::move(value);
  return local;
}

void rewriteTailInlineReturns(MirStmtPtr& stmt, const MirFunction& function,
                              const std::vector<std::string>& parameters,
                              const std::string& result, std::size_t& temporary) {
  if (!stmt) return;
  if (stmt->kind == MirStmtKind::Return && stmt->expr) {
    SourceLocation loc = stmt->loc;
    auto block = std::make_unique<MirStmt>();
    block->kind = MirStmtKind::Block;
    block->loc = loc;
    if (stmt->expr->kind == MirExprKind::Call && stmt->expr->callee == function.name) {
      std::vector<std::string> values;
      for (std::size_t i = 0; i < parameters.size(); ++i) {
        std::string name = result + "_next_" + std::to_string(temporary++) + "_" +
                           std::to_string(i);
        values.push_back(name);
        block->statements.push_back(makeInitializedScalarLocal(
            loc, name, function.params[i].type, std::move(stmt->expr->operands[i])));
      }
      for (std::size_t i = 0; i < parameters.size(); ++i) {
        block->statements.push_back(makeScalarStore(
            loc, parameters[i], function.params[i].type,
            makeScalarLoad(loc, values[i], function.params[i].type)));
      }
      auto nextIteration = std::make_unique<MirStmt>();
      nextIteration->kind = MirStmtKind::Continue;
      nextIteration->loc = loc;
      block->statements.push_back(std::move(nextIteration));
      block->metadata["tail_recursion"] = "backedge";
    } else {
      block->statements.push_back(
          makeScalarStore(loc, result, function.returnType, std::move(stmt->expr)));
      auto exit = std::make_unique<MirStmt>();
      exit->kind = MirStmtKind::Break;
      exit->loc = loc;
      block->statements.push_back(std::move(exit));
    }
    stmt = std::move(block);
    return;
  }
  if (stmt->thenStmt) rewriteTailInlineReturns(stmt->thenStmt, function, parameters, result, temporary);
  if (stmt->elseStmt) rewriteTailInlineReturns(stmt->elseStmt, function, parameters, result, temporary);
  for (MirStmtPtr& child : stmt->statements) {
    rewriteTailInlineReturns(child, function, parameters, result, temporary);
  }
}

struct TailInlineCandidate {
  const MirFunction* function = nullptr;
};

bool inlineTailCallExpr(
    MirExprPtr& expr,
    const std::unordered_map<std::string, TailInlineCandidate>& candidates,
    std::vector<MirStmtPtr>& prefix, std::size_t& unique, bool conditional = false) {
  if (!expr) return false;
  bool nextConditional = conditional || expr->kind == MirExprKind::Select ||
                         (expr->kind == MirExprKind::Binary &&
                          (expr->op == "&&" || expr->op == "||"));
  if (expr->kind != MirExprKind::Call) {
    if (expr->address) {
      for (MirExprPtr& index : expr->address->indices) {
        if (inlineTailCallExpr(index, candidates, prefix, unique, nextConditional)) return true;
      }
    }
    for (MirExprPtr& operand : expr->operands) {
      if (inlineTailCallExpr(operand, candidates, prefix, unique, nextConditional)) return true;
    }
    return false;
  }
  auto found = candidates.find(expr->callee);
  if (conditional || found == candidates.end() ||
      found->second.function->params.size() != expr->operands.size()) {
    return false;
  }
  for (const MirExprPtr& argument : expr->operands) {
    if (exprHasSideEffects(*argument)) return false;
  }

  const MirFunction& function = *found->second.function;
  SourceLocation loc = expr->loc;
  std::string stem = "__mc_tail_inline_" + function.name + "_" + std::to_string(unique++);
  std::string result = stem + "_result";
  prefix.push_back(makeInitializedScalarLocal(loc, result, function.returnType,
                                               makeIntConst(loc, 0)));
  std::unordered_map<std::string, std::string> renamed;
  std::vector<std::string> parameters;
  for (std::size_t i = 0; i < function.params.size(); ++i) {
    std::string name = stem + "_arg_" + std::to_string(i);
    renamed[function.params[i].name] = name;
    parameters.push_back(name);
    prefix.push_back(makeInitializedScalarLocal(
        loc, name, function.params[i].type, std::move(expr->operands[i])));
  }
  MirStmtPtr body = cloneMirStmt(*function.body);
  renameTailInlineStmt(*body, renamed);
  std::size_t temporary = 0;
  rewriteTailInlineReturns(body, function, parameters, result, temporary);
  auto loop = std::make_unique<MirStmt>();
  loop->kind = MirStmtKind::While;
  loop->loc = loc;
  loop->condition = makeIntConst(loc, 1);
  loop->body = std::move(body);
  loop->metadata["tail_call_inline"] = function.name;
  prefix.push_back(std::move(loop));
  expr = makeScalarLoad(loc, result, function.returnType);
  return true;
}

bool inlineTailCallsInBlock(
    MirStmt& block, const std::unordered_map<std::string, TailInlineCandidate>& candidates,
    std::size_t& unique) {
  if (block.kind != MirStmtKind::Block) return false;
  bool changed = false;
  std::vector<MirStmtPtr> next;
  for (MirStmtPtr& stmt : block.statements) {
    std::vector<MirStmtPtr> prefix;
    if (stmt->local.init && stmt->local.init->expr) {
      changed |= inlineTailCallExpr(stmt->local.init->expr, candidates, prefix, unique);
    }
    if (stmt->expr) changed |= inlineTailCallExpr(stmt->expr, candidates, prefix, unique);
    if (stmt->condition && stmt->kind != MirStmtKind::While) {
      changed |= inlineTailCallExpr(stmt->condition, candidates, prefix, unique);
    }
    for (MirStmtPtr& inserted : prefix) next.push_back(std::move(inserted));
    if (stmt->thenStmt) changed |= inlineTailCallsInBlock(*stmt->thenStmt, candidates, unique);
    if (stmt->elseStmt) changed |= inlineTailCallsInBlock(*stmt->elseStmt, candidates, unique);
    if (stmt->body) changed |= inlineTailCallsInBlock(*stmt->body, candidates, unique);
    next.push_back(std::move(stmt));
  }
  block.statements = std::move(next);
  return changed;
}

class InlineTailRecursivePass final : public MirPass {
 public:
  std::string name() const override { return "inline-tail-recursive"; }
  bool run(MirModule& module) override {
    std::unordered_map<std::string, TailInlineCandidate> candidates;
    for (const MirFunction& function : module.functions) {
      bool hasSelfCall = false;
      std::size_t statementCount = 0;
      bool hasArrayParameter =
          std::any_of(function.params.begin(), function.params.end(),
                      [](const ParameterInfo& parameter) { return parameter.type.isArray(); });
      if (function.returnType.scalar == ScalarKind::Int && function.returnType.dims.empty() &&
          !hasArrayParameter && function.body && stmtTerminates(*function.body) &&
          validateTailInlineStmt(*function.body, function.name, hasSelfCall, statementCount) &&
          hasSelfCall) {
        candidates[function.name] = {&function};
      }
    }
    bool changed = false;
    std::size_t unique = 0;
    for (MirFunction& function : module.functions) {
      auto self = candidates.find(function.name);
      if (self == candidates.end()) {
        if (function.body) changed |= inlineTailCallsInBlock(*function.body, candidates, unique);
        continue;
      }
      TailInlineCandidate saved = self->second;
      candidates.erase(self);
      if (function.body) changed |= inlineTailCallsInBlock(*function.body, candidates, unique);
      candidates.emplace(function.name, saved);
    }
    return changed;
  }
};

bool comparisonWithZeroForName(const MirExpr& expr, const std::string& op,
                               const std::unordered_set<std::string>& nonzero) {
  if (expr.kind != MirExprKind::Binary || expr.op != op || expr.operands.size() != 2) {
    return false;
  }
  const std::string* lhs = scalarLoadName(expr.operands[0].get());
  const std::string* rhs = scalarLoadName(expr.operands[1].get());
  return (lhs && nonzero.find(*lhs) != nonzero.end() &&
          isIntegerConstant(expr.operands[1].get(), 0)) ||
         (rhs && nonzero.find(*rhs) != nonzero.end() &&
          isIntegerConstant(expr.operands[0].get(), 0));
}

bool simplifyKnownNonzeroExpr(MirExprPtr& expr,
                              const std::unordered_set<std::string>& nonzero) {
  if (!expr) return false;
  bool changed = false;
  if (expr->address) {
    for (MirExprPtr& index : expr->address->indices) {
      changed |= simplifyKnownNonzeroExpr(index, nonzero);
    }
  }
  for (MirExprPtr& operand : expr->operands) {
    changed |= simplifyKnownNonzeroExpr(operand, nonzero);
  }
  if (comparisonWithZeroForName(*expr, "==", nonzero)) {
    expr = makeIntConst(expr->loc, 0);
    return true;
  }
  if (comparisonWithZeroForName(*expr, "!=", nonzero)) {
    expr = makeIntConst(expr->loc, 1);
    return true;
  }
  return changed;
}

void collectFalseNonzeroFacts(const MirExpr& expr,
                              const std::unordered_set<std::string>& parameters,
                              std::unordered_set<std::string>& nonzero) {
  if (expr.kind == MirExprKind::Binary && expr.op == "||" && expr.operands.size() == 2) {
    collectFalseNonzeroFacts(*expr.operands[0], parameters, nonzero);
    collectFalseNonzeroFacts(*expr.operands[1], parameters, nonzero);
    return;
  }
  if (expr.kind != MirExprKind::Binary || expr.op != "==" || expr.operands.size() != 2) {
    return;
  }
  const std::string* lhs = scalarLoadName(expr.operands[0].get());
  const std::string* rhs = scalarLoadName(expr.operands[1].get());
  if (lhs && parameters.find(*lhs) != parameters.end() &&
      isIntegerConstant(expr.operands[1].get(), 0)) {
    nonzero.insert(*lhs);
  }
  if (rhs && parameters.find(*rhs) != parameters.end() &&
      isIntegerConstant(expr.operands[0].get(), 0)) {
    nonzero.insert(*rhs);
  }
}

bool propagateNonzeroInStmt(MirStmt& stmt,
                            const std::unordered_set<std::string>& parameters,
                            std::unordered_set<std::string>& nonzero);

bool propagateNonzeroInBlock(MirStmt& block,
                             const std::unordered_set<std::string>& parameters,
                             std::unordered_set<std::string>& nonzero) {
  if (block.kind != MirStmtKind::Block) {
    return propagateNonzeroInStmt(block, parameters, nonzero);
  }
  bool changed = false;
  for (MirStmtPtr& child : block.statements) {
    changed |= propagateNonzeroInStmt(*child, parameters, nonzero);
    if (child->kind == MirStmtKind::If && child->condition && child->thenStmt &&
        !child->elseStmt && stmtTerminates(*child->thenStmt)) {
      collectFalseNonzeroFacts(*child->condition, parameters, nonzero);
    }
  }
  return changed;
}

bool propagateNonzeroInStmt(MirStmt& stmt,
                            const std::unordered_set<std::string>& parameters,
                            std::unordered_set<std::string>& nonzero) {
  bool changed = false;
  if (stmt.local.init && stmt.local.init->expr) {
    changed |= simplifyKnownNonzeroExpr(stmt.local.init->expr, nonzero);
  }
  if (stmt.address) {
    for (MirExprPtr& index : stmt.address->indices) {
      changed |= simplifyKnownNonzeroExpr(index, nonzero);
    }
  }
  changed |= simplifyKnownNonzeroExpr(stmt.expr, nonzero);
  changed |= simplifyKnownNonzeroExpr(stmt.condition, nonzero);

  if (stmt.thenStmt) {
    std::unordered_set<std::string> branchFacts = nonzero;
    changed |= propagateNonzeroInBlock(*stmt.thenStmt, parameters, branchFacts);
  }
  if (stmt.elseStmt) {
    std::unordered_set<std::string> branchFacts = nonzero;
    changed |= propagateNonzeroInBlock(*stmt.elseStmt, parameters, branchFacts);
  }
  if (stmt.body) {
    std::unordered_set<std::string> bodyFacts = nonzero;
    changed |= propagateNonzeroInBlock(*stmt.body, parameters, bodyFacts);
  }
  for (MirStmtPtr& child : stmt.statements) {
    changed |= propagateNonzeroInStmt(*child, parameters, nonzero);
  }

  if (stmt.kind == MirStmtKind::Store && stmt.address && stmt.address->indices.empty()) {
    nonzero.erase(stmt.address->name);
  } else if ((stmt.kind == MirStmtKind::If || stmt.kind == MirStmtKind::While) &&
             !(stmt.kind == MirStmtKind::If && stmt.thenStmt && !stmt.elseStmt &&
               stmtTerminates(*stmt.thenStmt))) {
    std::set<std::string> reads;
    std::set<std::string> writes;
    collectStmtReadsWrites(stmt, reads, writes);
    for (const std::string& name : writes) nonzero.erase(name);
  }
  return changed;
}

class NonzeroPropPass final : public MirPass {
 public:
  std::string name() const override { return "nonzero-prop"; }
  bool run(MirModule& module) override {
    bool changed = false;
    for (MirFunction& function : module.functions) {
      std::unordered_set<std::string> parameters;
      for (const ParameterInfo& parameter : function.params) {
        if (parameter.type.scalar == ScalarKind::Int && parameter.type.dims.empty()) {
          parameters.insert(parameter.name);
        }
      }
      std::unordered_set<std::string> nonzero;
      if (function.body) {
        changed |= propagateNonzeroInBlock(*function.body, parameters, nonzero);
      }
    }
    return changed;
  }
};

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

bool isScalarAddressOf(const MirAddress* address, const std::string& name) {
  return address != nullptr && address->name == name && address->indices.empty();
}

bool isLoadOf(const MirExpr* expr, const std::string& name) {
  return expr != nullptr && expr->kind == MirExprKind::Load && isScalarAddressOf(expr->address.get(), name);
}

bool matchStepExpr(const MirExpr* expr, const std::string& iv, std::string& step) {
  if (expr == nullptr || expr->kind != MirExprKind::Binary || expr->operands.size() != 2) {
    return false;
  }
  if (expr->op == "+" && isLoadOf(expr->operands[0].get(), iv) && isScalarConst(*expr->operands[1])) {
    step = expr->operands[1]->value;
    return true;
  }
  if (expr->op == "+" && isLoadOf(expr->operands[1].get(), iv) && isScalarConst(*expr->operands[0])) {
    step = expr->operands[0]->value;
    return true;
  }
  if (expr->op == "-" && isLoadOf(expr->operands[0].get(), iv) && isScalarConst(*expr->operands[1])) {
    step = "-" + expr->operands[1]->value;
    return true;
  }
  if (expr->op == "+" && isLoadOf(expr->operands[0].get(), iv) &&
      scalarLoadName(expr->operands[1].get()) &&
      *scalarLoadName(expr->operands[1].get()) != iv) {
    step = *scalarLoadName(expr->operands[1].get());
    return true;
  }
  if (expr->op == "+" && isLoadOf(expr->operands[1].get(), iv) &&
      scalarLoadName(expr->operands[0].get()) &&
      *scalarLoadName(expr->operands[0].get()) != iv) {
    step = *scalarLoadName(expr->operands[0].get());
    return true;
  }
  return false;
}

bool exprReadsName(const MirExpr* expr, const std::string& name) {
  if (!expr) return false;
  const std::string* loaded = scalarLoadName(expr);
  if (loaded && *loaded == name) return true;
  if (expr->address) {
    for (const MirExprPtr& index : expr->address->indices) {
      if (exprReadsName(index.get(), name)) return true;
    }
  }
  for (const MirExprPtr& operand : expr->operands) {
    if (exprReadsName(operand.get(), name)) return true;
  }
  return false;
}

void collectDeclaredNames(const MirStmt& stmt, std::set<std::string>& names) {
  if (stmt.kind == MirStmtKind::Local) names.insert(stmt.local.name);
  if (stmt.thenStmt) collectDeclaredNames(*stmt.thenStmt, names);
  if (stmt.elseStmt) collectDeclaredNames(*stmt.elseStmt, names);
  if (stmt.body) collectDeclaredNames(*stmt.body, names);
  for (const MirStmtPtr& child : stmt.statements) collectDeclaredNames(*child, names);
}

bool repeatedReductionBodyIsSafe(const MirStmt& stmt) {
  if (stmt.kind == MirStmtKind::Return || stmt.kind == MirStmtKind::Break ||
      stmt.kind == MirStmtKind::Continue) {
    return false;
  }
  if (stmt.kind == MirStmtKind::Store &&
      (!stmt.address || !stmt.address->indices.empty())) {
    return false;
  }
  if (stmtHasCall(stmt)) return false;
  if (stmt.thenStmt && !repeatedReductionBodyIsSafe(*stmt.thenStmt)) return false;
  if (stmt.elseStmt && !repeatedReductionBodyIsSafe(*stmt.elseStmt)) return false;
  if (stmt.body && !repeatedReductionBodyIsSafe(*stmt.body)) return false;
  for (const MirStmtPtr& child : stmt.statements) {
    if (!repeatedReductionBodyIsSafe(*child)) return false;
  }
  return true;
}

void collectAddReductionStores(const MirStmt& stmt,
                               std::unordered_map<std::string, std::size_t>& counts) {
  if (stmt.kind == MirStmtKind::Store && stmt.address && stmt.address->indices.empty() &&
      stmt.expr && stmt.expr->kind == MirExprKind::Binary && stmt.expr->op == "+" &&
      stmt.expr->operands.size() == 2) {
    const std::string& name = stmt.address->name;
    bool lhs = scalarLoadName(stmt.expr->operands[0].get()) &&
               *scalarLoadName(stmt.expr->operands[0].get()) == name &&
               !exprReadsName(stmt.expr->operands[1].get(), name);
    bool rhs = scalarLoadName(stmt.expr->operands[1].get()) &&
               *scalarLoadName(stmt.expr->operands[1].get()) == name &&
               !exprReadsName(stmt.expr->operands[0].get(), name);
    if (lhs || rhs) ++counts[name];
  }
  if (stmt.thenStmt) collectAddReductionStores(*stmt.thenStmt, counts);
  if (stmt.elseStmt) collectAddReductionStores(*stmt.elseStmt, counts);
  if (stmt.body) collectAddReductionStores(*stmt.body, counts);
  for (const MirStmtPtr& child : stmt.statements) collectAddReductionStores(*child, counts);
}

std::size_t scalarStoreCountIn(const MirStmt& stmt, const std::string& name) {
  std::size_t count = stmt.kind == MirStmtKind::Store && stmt.address &&
                              stmt.address->indices.empty() && stmt.address->name == name
                          ? 1
                          : 0;
  if (stmt.thenStmt) count += scalarStoreCountIn(*stmt.thenStmt, name);
  if (stmt.elseStmt) count += scalarStoreCountIn(*stmt.elseStmt, name);
  if (stmt.body) count += scalarStoreCountIn(*stmt.body, name);
  for (const MirStmtPtr& child : stmt.statements) count += scalarStoreCountIn(*child, name);
  return count;
}

void replaceReductionAccumulator(MirStmt& stmt, const std::string& from,
                                 const std::string& to) {
  auto replaceExpr = [&](auto&& self, MirExprPtr& expr) -> void {
    if (!expr) return;
    if (expr->address && expr->address->name == from && expr->address->indices.empty()) {
      expr->address->name = to;
    }
    if (expr->address) {
      for (MirExprPtr& index : expr->address->indices) self(self, index);
    }
    for (MirExprPtr& operand : expr->operands) self(self, operand);
  };
  if (stmt.address && stmt.address->name == from && stmt.address->indices.empty()) {
    stmt.address->name = to;
  }
  if (stmt.local.init && stmt.local.init->expr) replaceExpr(replaceExpr, stmt.local.init->expr);
  replaceExpr(replaceExpr, stmt.expr);
  replaceExpr(replaceExpr, stmt.condition);
  if (stmt.thenStmt) replaceReductionAccumulator(*stmt.thenStmt, from, to);
  if (stmt.elseStmt) replaceReductionAccumulator(*stmt.elseStmt, from, to);
  if (stmt.body) replaceReductionAccumulator(*stmt.body, from, to);
  for (MirStmtPtr& child : stmt.statements) replaceReductionAccumulator(*child, from, to);
}

bool tryFoldRepeatedReduction(MirStmtPtr& loop, const MirStmt* previous,
                              std::size_t& nextTemporary) {
  if (!loop || loop->kind != MirStmtKind::While || !loop->condition ||
      loop->condition->kind != MirExprKind::Binary || loop->condition->op != "<" ||
      loop->condition->operands.size() != 2 || !loop->body ||
      loop->body->kind != MirStmtKind::Block || loop->body->statements.empty()) {
    return false;
  }
  const std::string* iv = scalarLoadName(loop->condition->operands[0].get());
  MirExpr* upper = loop->condition->operands[1].get();
  if (!iv || exprHasSideEffects(*upper)) return false;
  bool zeroInitialized = false;
  if (previous && previous->kind == MirStmtKind::Local && previous->local.name == *iv &&
      previous->local.init && previous->local.init->expr) {
    zeroInitialized = isZero(*previous->local.init->expr);
  } else if (previous && previous->kind == MirStmtKind::Store && previous->address &&
             previous->address->name == *iv && previous->expr) {
    zeroInitialized = isZero(*previous->expr);
  }
  if (!zeroInitialized) return false;

  const MirStmt* tail = loop->body->statements.back().get();
  if (!matchScalarStore(tail, *iv, "+", *iv, 1)) return false;
  MirStmtPtr once = cloneMirStmt(*loop->body);
  once->statements.pop_back();
  if (!repeatedReductionBodyIsSafe(*once)) return false;

  std::set<std::string> reads;
  std::set<std::string> writes;
  collectStmtReadsWrites(*once, reads, writes);
  if (reads.find(*iv) != reads.end()) return false;
  std::set<std::string> upperReads;
  collectExprReads(*upper, upperReads);
  for (const std::string& name : upperReads) {
    if (writes.find(name) != writes.end()) return false;
  }

  std::set<std::string> declared;
  collectDeclaredNames(*once, declared);
  std::set<std::string> resetNames;
  for (const MirStmtPtr& child : once->statements) {
    if (child->kind != MirStmtKind::Store || !child->address ||
        !child->address->indices.empty() || !child->expr ||
        exprReadsName(child->expr.get(), child->address->name) ||
        exprReadsName(child->expr.get(), *iv) || exprHasSideEffects(*child->expr)) {
      break;
    }
    resetNames.insert(child->address->name);
  }

  std::unordered_map<std::string, std::size_t> reductions;
  collectAddReductionStores(*once, reductions);
  std::vector<std::string> candidates;
  for (const auto& item : reductions) {
    if (item.second == 1 && declared.find(item.first) == declared.end() &&
        resetNames.find(item.first) == resetNames.end() && item.first != *iv &&
        scalarStoreCountIn(*once, item.first) == 1) {
      candidates.push_back(item.first);
    }
  }
  if (candidates.size() != 1) return false;
  const std::string accumulator = candidates.front();
  for (const std::string& written : writes) {
    if (written != accumulator && written != *iv && declared.find(written) == declared.end() &&
        resetNames.find(written) == resetNames.end()) {
      return false;
    }
  }

  SourceLocation loc = loop->loc;
  std::string temporary = "__mc_repeat_reduction_" + std::to_string(nextTemporary++);
  replaceReductionAccumulator(*once, accumulator, temporary);

  auto local = std::make_unique<MirStmt>();
  local->kind = MirStmtKind::Local;
  local->loc = loc;
  local->local.loc = loc;
  local->local.name = temporary;
  local->local.type = Type::intType();
  local->local.init = std::make_unique<MirInit>();
  local->local.init->kind = MirInitKind::Expr;
  local->local.init->loc = loc;
  local->local.init->expr = makeIntConst(loc, 0);

  auto thenBlock = std::make_unique<MirStmt>();
  thenBlock->kind = MirStmtKind::Block;
  thenBlock->loc = loc;
  thenBlock->statements.push_back(std::move(local));
  thenBlock->statements.push_back(std::move(once));
  MirExprPtr product = makeBinaryExpr(
      loc, "*", makeScalarLoad(loc, temporary, Type::intType()), cloneMirExpr(*upper));
  thenBlock->statements.push_back(makeScalarStore(
      loc, accumulator, Type::intType(),
      makeBinaryExpr(loc, "+", makeScalarLoad(loc, accumulator, Type::intType()),
                     std::move(product))));
  thenBlock->statements.push_back(
      makeScalarStore(loc, *iv, Type::intType(), cloneMirExpr(*upper)));

  auto replacement = std::make_unique<MirStmt>();
  replacement->kind = MirStmtKind::If;
  replacement->loc = loc;
  replacement->condition = makeBinaryExpr(loc, ">", cloneMirExpr(*upper), makeIntConst(loc, 0));
  replacement->thenStmt = std::move(thenBlock);
  replacement->metadata["repeat_reduction"] = accumulator;
  loop = std::move(replacement);
  return true;
}

bool foldRepeatedReductionsInBlock(MirStmt& block, std::size_t& nextTemporary) {
  bool changed = false;
  for (std::size_t i = 0; i < block.statements.size(); ++i) {
    MirStmtPtr& stmt = block.statements[i];
    MirStmt* previous = i == 0 ? nullptr : block.statements[i - 1].get();
    if (tryFoldRepeatedReduction(stmt, previous, nextTemporary)) changed = true;
    if (stmt->kind == MirStmtKind::Block) {
      changed |= foldRepeatedReductionsInBlock(*stmt, nextTemporary);
    }
    if (stmt->thenStmt && stmt->thenStmt->kind == MirStmtKind::Block) {
      changed |= foldRepeatedReductionsInBlock(*stmt->thenStmt, nextTemporary);
    }
    if (stmt->elseStmt && stmt->elseStmt->kind == MirStmtKind::Block) {
      changed |= foldRepeatedReductionsInBlock(*stmt->elseStmt, nextTemporary);
    }
    if (stmt->body && stmt->body->kind == MirStmtKind::Block) {
      changed |= foldRepeatedReductionsInBlock(*stmt->body, nextTemporary);
    }
  }
  return changed;
}

class RepeatReductionPass final : public MirPass {
 public:
  std::string name() const override { return "repeat-reduction"; }
  bool run(MirModule& module) override {
    bool changed = false;
    std::size_t nextTemporary = 0;
    for (MirFunction& function : module.functions) {
      if (function.body && function.body->kind == MirStmtKind::Block) {
        changed |= foldRepeatedReductionsInBlock(*function.body, nextTemporary);
      }
    }
    return changed;
  }
};

bool matchPositiveModularStep(const MirStmt& stmt, std::string& accumulator,
                              std::int64_t& increment, std::int64_t& modulus) {
  if (stmt.kind != MirStmtKind::Store || !stmt.address ||
      !stmt.address->indices.empty() || !stmt.expr ||
      stmt.expr->kind != MirExprKind::Binary || stmt.expr->op != "%" ||
      stmt.expr->operands.size() != 2 ||
      !isScalarConst(*stmt.expr->operands[1])) {
    return false;
  }
  modulus = intValue(*stmt.expr->operands[1]);
  const MirExpr& sum = *stmt.expr->operands[0];
  if (sum.kind != MirExprKind::Binary || sum.op != "+" || sum.operands.size() != 2) {
    return false;
  }
  accumulator = stmt.address->name;
  const std::string* lhs = scalarLoadName(sum.operands[0].get());
  const std::string* rhs = scalarLoadName(sum.operands[1].get());
  if (lhs && *lhs == accumulator && isScalarConst(*sum.operands[1])) {
    increment = intValue(*sum.operands[1]);
  } else if (rhs && *rhs == accumulator && isScalarConst(*sum.operands[0])) {
    increment = intValue(*sum.operands[0]);
  } else {
    return false;
  }
  return increment > 0 && modulus > 0 && increment < modulus &&
         modulus <= std::numeric_limits<std::int32_t>::max() / 2;
}

bool matchSplitPositiveModularStep(const MirStmt& addition, const MirStmt& reduction,
                                   std::string& accumulator, std::int64_t& increment,
                                   std::int64_t& modulus) {
  if (addition.kind != MirStmtKind::Store || !addition.address ||
      !addition.address->indices.empty() || !addition.expr ||
      addition.expr->kind != MirExprKind::Binary || addition.expr->op != "+" ||
      addition.expr->operands.size() != 2 || reduction.kind != MirStmtKind::Store ||
      !reduction.address || !reduction.address->indices.empty() ||
      reduction.address->name != addition.address->name || !reduction.expr ||
      reduction.expr->kind != MirExprKind::Binary || reduction.expr->op != "%" ||
      reduction.expr->operands.size() != 2 ||
      !isLoadOf(reduction.expr->operands[0].get(), addition.address->name) ||
      !isScalarConst(*reduction.expr->operands[1])) {
    return false;
  }
  accumulator = addition.address->name;
  const std::string* lhs = scalarLoadName(addition.expr->operands[0].get());
  const std::string* rhs = scalarLoadName(addition.expr->operands[1].get());
  if (lhs && *lhs == accumulator && isScalarConst(*addition.expr->operands[1])) {
    increment = intValue(*addition.expr->operands[1]);
  } else if (rhs && *rhs == accumulator && isScalarConst(*addition.expr->operands[0])) {
    increment = intValue(*addition.expr->operands[0]);
  } else {
    return false;
  }
  modulus = intValue(*reduction.expr->operands[1]);
  return increment > 0 && modulus > 0 && increment < modulus &&
         modulus <= std::numeric_limits<std::int32_t>::max() / 2;
}

bool tryFoldRepeatedModularAdd(MirStmtPtr& loop, const MirStmt* previous) {
  if (!loop || loop->kind != MirStmtKind::While || !loop->condition ||
      loop->condition->kind != MirExprKind::Binary || loop->condition->op != "<" ||
      loop->condition->operands.size() != 2 || !loop->body ||
      loop->body->kind != MirStmtKind::Block ||
      (loop->body->statements.size() != 2 && loop->body->statements.size() != 3)) {
    return false;
  }
  const std::string* induction = scalarLoadName(loop->condition->operands[0].get());
  const MirExpr& count = *loop->condition->operands[1];
  if (!induction || exprHasSideEffects(count)) return false;
  bool zeroInitialized = false;
  if (previous && previous->kind == MirStmtKind::Local &&
      previous->local.name == *induction && previous->local.init &&
      previous->local.init->expr) {
    zeroInitialized = isZero(*previous->local.init->expr);
  } else if (previous && previous->kind == MirStmtKind::Store && previous->address &&
             previous->address->indices.empty() &&
             previous->address->name == *induction && previous->expr) {
    zeroInitialized = isZero(*previous->expr);
  }
  const std::size_t updateIndex = loop->body->statements.size() - 1;
  if (!zeroInitialized || !matchScalarStore(loop->body->statements[updateIndex].get(),
                                            *induction, "+", *induction, 1)) {
    return false;
  }

  std::string accumulator;
  std::int64_t increment = 0;
  std::int64_t modulus = 0;
  const bool matchedStep =
      updateIndex == 1
          ? matchPositiveModularStep(*loop->body->statements[0], accumulator, increment,
                                     modulus)
          : matchSplitPositiveModularStep(*loop->body->statements[0],
                                          *loop->body->statements[1], accumulator,
                                          increment, modulus);
  if (!matchedStep || exprReadsName(&count, accumulator) ||
      exprReadsName(&count, *induction)) {
    return false;
  }

  SourceLocation loc = loop->loc;
  MirStmtPtr original = cloneMirStmt(*loop);
  auto product = std::make_unique<MirExpr>();
  product->kind = MirExprKind::WideMulMod;
  product->loc = loc;
  product->type = Type::intType();
  product->operands.push_back(cloneMirExpr(count));
  product->operands.push_back(makeIntConst(loc, increment));
  product->operands.push_back(makeIntConst(loc, modulus));
  MirExprPtr currentMod = makeBinaryExpr(
      loc, "%", makeScalarLoad(loc, accumulator, Type::intType()),
      makeIntConst(loc, modulus));
  MirExprPtr combined = makeBinaryExpr(loc, "+", std::move(currentMod),
                                       std::move(product));
  MirExprPtr result = makeBinaryExpr(loc, "%", std::move(combined),
                                     makeIntConst(loc, modulus));

  auto fast = std::make_unique<MirStmt>();
  fast->kind = MirStmtKind::Block;
  fast->loc = loc;
  fast->statements.push_back(makeScalarStore(loc, accumulator, Type::intType(),
                                             std::move(result)));
  fast->statements.push_back(makeScalarStore(loc, *induction, Type::intType(),
                                             cloneMirExpr(count)));

  MirExprPtr positiveCount =
      makeBinaryExpr(loc, ">", cloneMirExpr(count), makeIntConst(loc, 0));
  MirExprPtr noFirstStepOverflow = makeBinaryExpr(
      loc, "<=", makeScalarLoad(loc, accumulator, Type::intType()),
      makeIntConst(loc, std::numeric_limits<std::int32_t>::max() - increment));
  auto version = std::make_unique<MirStmt>();
  version->kind = MirStmtKind::If;
  version->loc = loc;
  version->condition = makeBinaryExpr(loc, "&&", std::move(positiveCount),
                                      std::move(noFirstStepOverflow));
  version->thenStmt = std::move(fast);
  version->elseStmt = std::move(original);
  version->metadata["repeat_modular_add"] = "guarded_i64_summary";
  loop = std::move(version);
  return true;
}

bool foldRepeatedModularAddsInBlock(MirStmt& block) {
  bool changed = false;
  for (std::size_t index = 0; index < block.statements.size(); ++index) {
    MirStmtPtr& stmt = block.statements[index];
    MirStmt* previous = index == 0 ? nullptr : block.statements[index - 1].get();
    changed |= tryFoldRepeatedModularAdd(stmt, previous);
    if (stmt->kind == MirStmtKind::Block) changed |= foldRepeatedModularAddsInBlock(*stmt);
    if (stmt->thenStmt && stmt->thenStmt->kind == MirStmtKind::Block) {
      changed |= foldRepeatedModularAddsInBlock(*stmt->thenStmt);
    }
    if (stmt->elseStmt && stmt->elseStmt->kind == MirStmtKind::Block) {
      changed |= foldRepeatedModularAddsInBlock(*stmt->elseStmt);
    }
    if (stmt->body && stmt->body->kind == MirStmtKind::Block) {
      changed |= foldRepeatedModularAddsInBlock(*stmt->body);
    }
  }
  return changed;
}

class RepeatModularAddPass final : public MirPass {
 public:
  std::string name() const override { return "repeat-modular-add"; }
  bool run(MirModule& module) override {
    bool changed = false;
    for (MirFunction& function : module.functions) {
      if (function.body && function.body->kind == MirStmtKind::Block) {
        changed |= foldRepeatedModularAddsInBlock(*function.body);
      }
    }
    return changed;
  }
};

bool matchLoopCondition(const MirExpr* expr, const std::string& iv, std::string& op,
                        std::string& bound) {
  if (expr == nullptr || expr->kind != MirExprKind::Binary || expr->operands.size() != 2) {
    return false;
  }
  if (isLoadOf(expr->operands[0].get(), iv)) {
    op = expr->op;
    bound = exprSummary(*expr->operands[1]);
    return op == "<" || op == "<=" || op == ">" || op == ">=";
  }
  if (isLoadOf(expr->operands[1].get(), iv)) {
    bound = exprSummary(*expr->operands[0]);
    if (expr->op == "<") {
      op = ">";
    } else if (expr->op == "<=") {
      op = ">=";
    } else if (expr->op == ">") {
      op = "<";
    } else if (expr->op == ">=") {
      op = "<=";
    } else {
      return false;
    }
    return true;
  }
  return false;
}

MirStmt* lastStmtInBody(MirStmt* body) {
  if (body == nullptr) {
    return nullptr;
  }
  if (body->kind == MirStmtKind::Block && !body->statements.empty()) {
    return body->statements.back().get();
  }
  return body;
}

bool markLoopCanonInBlock(MirStmt& block);

bool clearLoopAnalysisMetadata(MirStmt& stmt) {
  bool changed = false;
  if (stmt.kind == MirStmtKind::While) {
    static const char* keys[] = {"canonical",          "induction",       "lower",
                                 "bound_op",           "upper",           "step",
                                 "parallel_candidate", "parallel_reason"};
    for (const char* key : keys) changed |= stmt.metadata.erase(key) != 0;
  }
  if (stmt.thenStmt) changed |= clearLoopAnalysisMetadata(*stmt.thenStmt);
  if (stmt.elseStmt) changed |= clearLoopAnalysisMetadata(*stmt.elseStmt);
  if (stmt.body) changed |= clearLoopAnalysisMetadata(*stmt.body);
  for (MirStmtPtr& child : stmt.statements) {
    changed |= clearLoopAnalysisMetadata(*child);
  }
  return changed;
}

bool tryMarkLoopCanon(MirStmt& stmt, MirStmt* previous) {
  std::string iv;
  const MirExpr* lower = nullptr;
  if (previous != nullptr && previous->kind == MirStmtKind::Store && previous->address &&
      previous->address->indices.empty()) {
    iv = previous->address->name;
    lower = previous->expr.get();
  } else if (previous != nullptr && previous->kind == MirStmtKind::Local &&
             previous->local.type.isScalar() && previous->local.init &&
             previous->local.init->kind == MirInitKind::Expr && previous->local.init->expr) {
    iv = previous->local.name;
    lower = previous->local.init->expr.get();
  }
  if (stmt.kind == MirStmtKind::While && !iv.empty() && lower != nullptr) {
    std::string op;
    std::string bound;
    std::string step;
    MirStmt* tail = lastStmtInBody(stmt.body.get());
    if (matchLoopCondition(stmt.condition.get(), iv, op, bound) && tail != nullptr &&
        tail->kind == MirStmtKind::Store && isScalarAddressOf(tail->address.get(), iv) &&
        matchStepExpr(tail->expr.get(), iv, step)) {
      stmt.metadata["canonical"] = "true";
      stmt.metadata["induction"] = iv;
      stmt.metadata["lower"] = exprSummary(*lower);
      stmt.metadata["bound_op"] = op;
      stmt.metadata["upper"] = bound;
      stmt.metadata["step"] = step;
      return true;
    }
  }
  return false;
}

bool markLoopCanonStmt(MirStmt& stmt) {
  bool changed = false;
  if (stmt.kind == MirStmtKind::Block) {
    changed |= markLoopCanonInBlock(stmt);
  }
  if (stmt.thenStmt) {
    changed |= markLoopCanonStmt(*stmt.thenStmt);
  }
  if (stmt.elseStmt) {
    changed |= markLoopCanonStmt(*stmt.elseStmt);
  }
  if (stmt.body) {
    changed |= markLoopCanonStmt(*stmt.body);
  }
  return changed;
}

bool markLoopCanonInBlock(MirStmt& block) {
  bool changed = false;
  for (std::size_t i = 0; i < block.statements.size(); ++i) {
    MirStmt& stmt = *block.statements[i];
    if (stmt.kind == MirStmtKind::While) {
      for (std::size_t j = i; j > 0; --j) {
        MirStmt* candidate = block.statements[j - 1].get();
        if (tryMarkLoopCanon(stmt, candidate)) {
          changed = true;
          break;
        }
        if (candidate->kind != MirStmtKind::Local && candidate->kind != MirStmtKind::Store &&
            candidate->kind != MirStmtKind::Eval && candidate->kind != MirStmtKind::Nop) {
          break;
        }
      }
    }
    changed |= markLoopCanonStmt(stmt);
  }
  return changed;
}

class LoopCanonPass final : public MirPass {
 public:
  std::string name() const override { return "loop-canon"; }

  bool run(MirModule& module) override {
    bool changed = false;
    for (MirFunction& fn : module.functions) {
      if (fn.body) {
        changed |= clearLoopAnalysisMetadata(*fn.body);
        changed |= markLoopCanonInBlock(*fn.body);
      }
    }
    return changed;
  }
};

bool matchMonotonicUpperGuard(const MirStmt& guard, const std::string& induction,
                              MirExprPtr& inclusiveUpper) {
  if (guard.kind != MirStmtKind::If || guard.elseStmt || !guard.condition ||
      guard.condition->kind != MirExprKind::Binary ||
      guard.condition->operands.size() != 2 || !guard.thenStmt) {
    return false;
  }
  const MirExpr& lhs = *guard.condition->operands[0];
  const MirExpr& rhs = *guard.condition->operands[1];
  const std::string* lhsName = scalarLoadName(&lhs);
  const std::string* rhsName = scalarLoadName(&rhs);
  const MirExpr* upper = nullptr;
  if (guard.condition->op == "<" && rhsName && *rhsName == induction) {
    upper = &lhs;
  } else if (guard.condition->op == ">" && lhsName && *lhsName == induction) {
    upper = &rhs;
  } else {
    return false;
  }

  const MirStmt* thenStmt = guard.thenStmt.get();
  if (thenStmt->kind != MirStmtKind::Block || thenStmt->statements.size() != 2 ||
      !matchScalarStore(thenStmt->statements[0].get(), induction, "+", induction, 1) ||
      thenStmt->statements[1]->kind != MirStmtKind::Continue || exprHasSideEffects(*upper)) {
    return false;
  }
  inclusiveUpper = cloneMirExpr(*upper);
  return true;
}

bool clampMonotonicGuardsInBlock(MirStmt& block, std::size_t& nextTemporary);

bool clampMonotonicGuardsInStmt(MirStmt& stmt, std::size_t& nextTemporary) {
  bool changed = false;
  if (stmt.kind == MirStmtKind::Block) {
    changed |= clampMonotonicGuardsInBlock(stmt, nextTemporary);
  }
  if (stmt.thenStmt) changed |= clampMonotonicGuardsInStmt(*stmt.thenStmt, nextTemporary);
  if (stmt.elseStmt) changed |= clampMonotonicGuardsInStmt(*stmt.elseStmt, nextTemporary);
  if (stmt.body) changed |= clampMonotonicGuardsInStmt(*stmt.body, nextTemporary);
  return changed;
}

bool clampMonotonicGuardsInBlock(MirStmt& block, std::size_t& nextTemporary) {
  bool changed = false;
  for (std::size_t i = 0; i < block.statements.size(); ++i) {
    MirStmt& loop = *block.statements[i];
    if (loop.kind == MirStmtKind::While && loop.metadata["canonical"] == "true" &&
        loop.metadata["lower"] == "0" && loop.metadata["step"] == "1" &&
        loop.metadata["bound_op"] == "<" && loop.condition &&
        loop.condition->kind == MirExprKind::Binary && loop.condition->operands.size() == 2 &&
        loop.body && loop.body->kind == MirStmtKind::Block &&
        loop.body->statements.size() >= 2) {
      const std::string induction = loop.metadata["induction"];
      MirExprPtr inclusiveUpper;
      MirStmt& guard = *loop.body->statements.front();
      MirStmt& update = *loop.body->statements.back();
      if (!induction.empty() &&
          matchMonotonicUpperGuard(guard, induction, inclusiveUpper) &&
          matchScalarStore(&update, induction, "+", induction, 1) &&
          !exprHasSideEffects(*loop.condition->operands[1])) {
        std::set<std::string> upperReads;
        std::set<std::string> boundReads;
        std::set<std::string> bodyReads;
        std::set<std::string> bodyWrites;
        collectExprReads(*inclusiveUpper, upperReads);
        collectExprReads(*loop.condition->operands[1], boundReads);
        collectStmtReadsWrites(*loop.body, bodyReads, bodyWrites);
        bool invariant = true;
        for (const std::string& read : upperReads) invariant &= bodyWrites.count(read) == 0;
        for (const std::string& read : boundReads) invariant &= bodyWrites.count(read) == 0;
        if (invariant) {
          SourceLocation loc = guard.loc;
          MirExprPtr originalBound = cloneMirExpr(*loop.condition->operands[1]);
          MirExprPtr boundCondition =
              makeBinaryExpr(loc, "<", cloneMirExpr(*inclusiveUpper),
                             cloneMirExpr(*originalBound));
          MirExprPtr incremented = makeBinaryExpr(
              loc, "+", cloneMirExpr(*inclusiveUpper), makeIntConst(loc, 1));
          auto selectedBound = std::make_unique<MirExpr>();
          selectedBound->kind = MirExprKind::Select;
          selectedBound->loc = loc;
          selectedBound->type = Type::intType();
          selectedBound->operands.push_back(std::move(boundCondition));
          selectedBound->operands.push_back(std::move(incremented));
          selectedBound->operands.push_back(std::move(originalBound));

          std::string boundName = "__loop_clamped_bound_" +
                                  std::to_string(nextTemporary++);
          MirStmtPtr local = makeInitializedScalarLocal(
              loc, boundName, Type::intType(), std::move(selectedBound));
          local->metadata["loop_guard_clamp"] = induction;
          block.statements.insert(block.statements.begin() + static_cast<std::ptrdiff_t>(i),
                                  std::move(local));
          ++i;
          loop.condition->operands[1] =
              makeScalarLoad(loc, boundName, Type::intType());
          loop.metadata["upper"] = boundName;
          loop.metadata["guard_clamped"] = "true";
          loop.body->statements.erase(loop.body->statements.begin());
          changed = true;
        }
      }
    }
    changed |= clampMonotonicGuardsInStmt(*block.statements[i], nextTemporary);
  }
  return changed;
}

class LoopGuardClampPass final : public MirPass {
 public:
  std::string name() const override { return "loop-guard-clamp"; }

  bool run(MirModule& module) override {
    bool changed = false;
    for (MirFunction& function : module.functions) {
      std::size_t nextTemporary = 0;
      if (function.body) {
        changed |= clampMonotonicGuardsInStmt(*function.body, nextTemporary);
      }
    }
    return changed;
  }
};

int positivePowerOfTwoShift(const MirExpr* expr) {
  if (!expr || !isScalarConst(*expr)) return -1;
  std::int64_t value = intValue(*expr);
  if (value <= 1 || (value & (value - 1)) != 0) return -1;
  int shift = 0;
  while (value > 1) {
    value >>= 1;
    ++shift;
  }
  return shift;
}

bool collapseRepeatedDivRemFunction(MirFunction& function) {
  if (!function.body || function.body->kind != MirStmtKind::Block) return false;
  auto& statements = function.body->statements;
  std::size_t loopIndex = statements.size();
  for (std::size_t i = 0; i < statements.size(); ++i) {
    if (statements[i]->kind == MirStmtKind::While) {
      loopIndex = i;
      break;
    }
    if (statements[i]->kind != MirStmtKind::Local ||
        (statements[i]->local.init && initHasSideEffects(*statements[i]->local.init))) {
      return false;
    }
  }
  if (loopIndex == statements.size() || loopIndex + 2 != statements.size()) return false;
  MirStmt& loop = *statements[loopIndex];
  MirStmt& returned = *statements[loopIndex + 1];
  if (loop.metadata["canonical"] != "true" || loop.metadata["lower"] != "0" ||
      loop.metadata["step"] != "1" || loop.metadata["bound_op"] != "<" ||
      !loop.condition || loop.condition->kind != MirExprKind::Binary ||
      loop.condition->operands.size() != 2 || !loop.body ||
      loop.body->kind != MirStmtKind::Block || loop.body->statements.size() != 2 ||
      returned.kind != MirStmtKind::Return || !returned.expr) {
    return false;
  }
  const std::string induction = loop.metadata["induction"];
  MirStmt& division = *loop.body->statements[0];
  MirStmt& update = *loop.body->statements[1];
  std::string step;
  if (division.kind != MirStmtKind::Store || !division.address ||
      !division.address->indices.empty() || !division.expr ||
      division.expr->kind != MirExprKind::Binary || division.expr->op != "/" ||
      division.expr->operands.size() != 2 ||
      !isLoadOf(division.expr->operands[0].get(), division.address->name) ||
      update.kind != MirStmtKind::Store ||
      !isScalarAddressOf(update.address.get(), induction) ||
      !matchStepExpr(update.expr.get(), induction, step) || step != "1" ||
      returned.expr->kind != MirExprKind::Binary || returned.expr->op != "%" ||
      returned.expr->operands.size() != 2 ||
      !isLoadOf(returned.expr->operands[0].get(), division.address->name)) {
    return false;
  }
  int shift = positivePowerOfTwoShift(division.expr->operands[1].get());
  if (shift < 1 || positivePowerOfTwoShift(returned.expr->operands[1].get()) != shift) {
    return false;
  }
  bool valueIsParameter = false;
  std::set<std::string> parameterNames;
  for (const ParameterInfo& parameter : function.params) {
    parameterNames.insert(parameter.name);
    valueIsParameter |= parameter.name == division.address->name;
  }
  if (!valueIsParameter) return false;
  std::set<std::string> countReads;
  collectExprReads(*loop.condition->operands[1], countReads);
  for (const std::string& read : countReads) {
    if (parameterNames.find(read) == parameterNames.end()) return false;
  }

  auto intrinsic = std::make_unique<MirExpr>();
  intrinsic->kind = MirExprKind::RepeatedDivRemPow2;
  intrinsic->loc = returned.loc;
  intrinsic->type = returned.expr->type;
  intrinsic->op = std::to_string(shift);
  intrinsic->metadata["collapsed_loop"] = "true";
  intrinsic->operands.push_back(cloneMirExpr(*division.expr->operands[0]));
  intrinsic->operands.push_back(cloneMirExpr(*loop.condition->operands[1]));
  auto replacement = std::make_unique<MirStmt>();
  replacement->kind = MirStmtKind::Return;
  replacement->loc = returned.loc;
  replacement->expr = std::move(intrinsic);
  statements.clear();
  statements.push_back(std::move(replacement));
  function.metadata["repeat_div_rem_pow2"] = "collapsed";
  return true;
}

class RepeatDivRemPow2Pass final : public MirPass {
 public:
  std::string name() const override { return "repeat-div-rem-pow2"; }
  bool run(MirModule& module) override {
    bool changed = false;
    for (MirFunction& function : module.functions) {
      changed |= collapseRepeatedDivRemFunction(function);
    }
    return changed;
  }
};

bool parseExactInt(const std::string& text, std::int64_t& value) {
  errno = 0;
  char* end = nullptr;
  long long parsed = std::strtoll(text.c_str(), &end, 0);
  if (errno != 0 || end == text.c_str() || *end != '\0') {
    return false;
  }
  value = static_cast<std::int64_t>(parsed);
  return true;
}

bool loopConditionHolds(std::int64_t value, std::int64_t upper, const std::string& op) {
  if (op == "<") return value < upper;
  if (op == "<=") return value <= upper;
  if (op == ">") return value > upper;
  if (op == ">=") return value >= upper;
  return false;
}

bool constantTripCount(const MirStmt& loop, std::size_t& count) {
  auto canonical = loop.metadata.find("canonical");
  auto lower = loop.metadata.find("lower");
  auto upper = loop.metadata.find("upper");
  auto step = loop.metadata.find("step");
  auto op = loop.metadata.find("bound_op");
  if (canonical == loop.metadata.end() || canonical->second != "true" ||
      lower == loop.metadata.end() || upper == loop.metadata.end() ||
      step == loop.metadata.end() || op == loop.metadata.end()) {
    return false;
  }

  std::int64_t current = 0;
  std::int64_t bound = 0;
  std::int64_t increment = 0;
  if (!parseExactInt(lower->second, current) || !parseExactInt(upper->second, bound) ||
      !parseExactInt(step->second, increment) || increment == 0) {
    return false;
  }
  if ((op->second == "<" || op->second == "<=") && increment < 0) return false;
  if ((op->second == ">" || op->second == ">=") && increment > 0) return false;

  count = 0;
  while (loopConditionHolds(current, bound, op->second)) {
    if (++count > 8) return false;
    if ((increment > 0 && current > std::numeric_limits<std::int64_t>::max() - increment) ||
        (increment < 0 && current < std::numeric_limits<std::int64_t>::min() - increment)) {
      return false;
    }
    current += increment;
  }
  return true;
}

std::size_t statementCost(const MirStmt& stmt) {
  std::size_t cost = 1;
  if (stmt.thenStmt) cost += statementCost(*stmt.thenStmt);
  if (stmt.elseStmt) cost += statementCost(*stmt.elseStmt);
  if (stmt.body) cost += statementCost(*stmt.body);
  for (const auto& child : stmt.statements) cost += statementCost(*child);
  return cost;
}

bool containsUnrolledIteration(const MirStmt& stmt) {
  if (stmt.metadata.find("unrolled_iteration") != stmt.metadata.end()) return true;
  if (stmt.thenStmt && containsUnrolledIteration(*stmt.thenStmt)) return true;
  if (stmt.elseStmt && containsUnrolledIteration(*stmt.elseStmt)) return true;
  if (stmt.body && containsUnrolledIteration(*stmt.body)) return true;
  for (const auto& child : stmt.statements) {
    if (containsUnrolledIteration(*child)) return true;
  }
  return false;
}

std::size_t scalarStoreCount(const MirStmt& stmt, const std::string& name) {
  std::size_t count = stmt.kind == MirStmtKind::Store && stmt.address &&
                              stmt.address->indices.empty() && stmt.address->name == name
                          ? 1
                          : 0;
  if (stmt.thenStmt) count += scalarStoreCount(*stmt.thenStmt, name);
  if (stmt.elseStmt) count += scalarStoreCount(*stmt.elseStmt, name);
  if (stmt.body) count += scalarStoreCount(*stmt.body, name);
  for (const auto& child : stmt.statements) {
    if (child) count += scalarStoreCount(*child, name);
  }
  return count;
}

bool unrollLoopsInBlock(MirStmt& block, std::size_t& budget);

bool unrollLoopsInStmt(MirStmt& stmt, std::size_t& budget) {
  bool changed = false;
  if (stmt.kind == MirStmtKind::Block) changed |= unrollLoopsInBlock(stmt, budget);
  if (stmt.thenStmt) changed |= unrollLoopsInStmt(*stmt.thenStmt, budget);
  if (stmt.elseStmt) changed |= unrollLoopsInStmt(*stmt.elseStmt, budget);
  if (stmt.body) changed |= unrollLoopsInStmt(*stmt.body, budget);
  return changed;
}

bool unrollLoopsInBlock(MirStmt& block, std::size_t& budget) {
  bool changed = false;
  std::vector<MirStmtPtr> next;
  for (auto& stmt : block.statements) {
    changed |= unrollLoopsInStmt(*stmt, budget);
    std::size_t tripCount = 0;
    std::size_t bodyCost = stmt->body ? statementCost(*stmt->body) : 0;
    std::size_t growth = 0;
    bool canUnroll = stmt->kind == MirStmtKind::While && stmt->body &&
                     constantTripCount(*stmt, tripCount);
    growth = canUnroll && tripCount > 1 ? bodyCost * (tripCount - 1) : 0;
    canUnroll = canUnroll && bodyCost <= 48 && growth <= budget &&
                !containsUnrolledIteration(*stmt->body) &&
                scalarStoreCount(*stmt->body, stmt->metadata["induction"]) == 1 &&
                !stmtHasBreakOrContinue(*stmt->body) && !stmtHasCall(*stmt->body);
    if (!canUnroll) {
      next.push_back(std::move(stmt));
      continue;
    }
    budget -= growth;
    for (std::size_t iteration = 0; iteration < tripCount; ++iteration) {
      MirStmtPtr body = cloneMirStmt(*stmt->body);
      body->metadata["unrolled_iteration"] = std::to_string(iteration);
      next.push_back(std::move(body));
    }
    changed = true;
  }
  block.statements = std::move(next);
  return changed;
}

class LoopUnrollPass final : public MirPass {
 public:
  std::string name() const override { return "loop-unroll"; }

  bool run(MirModule& module) override {
    bool changed = false;
    for (MirFunction& function : module.functions) {
      std::size_t budget = 512;
      if (function.body) changed |= unrollLoopsInBlock(*function.body, budget);
    }
    return changed;
  }
};

bool collectDeclNames(const MirStmt& block, std::set<std::string>& names) {
  if (block.kind != MirStmtKind::Block) {
    return false;
  }
  for (const auto& stmt : block.statements) {
    if (stmt->kind == MirStmtKind::Local) {
      names.insert(stmt->local.name);
    }
  }
  return true;
}

bool hoistLoopLocalsInBlock(MirStmt& block);

bool hoistLoopLocalsInStmt(MirStmt& stmt) {
  bool changed = false;
  if (stmt.kind == MirStmtKind::Block) {
    changed |= hoistLoopLocalsInBlock(stmt);
  }
  if (stmt.thenStmt) {
    changed |= hoistLoopLocalsInStmt(*stmt.thenStmt);
  }
  if (stmt.elseStmt) {
    changed |= hoistLoopLocalsInStmt(*stmt.elseStmt);
  }
  if (stmt.body) {
    changed |= hoistLoopLocalsInStmt(*stmt.body);
  }
  return changed;
}

bool hoistLoopLocalsInBlock(MirStmt& block) {
  bool changed = false;
  std::set<std::string> parentNames;
  collectDeclNames(block, parentNames);

  std::vector<MirStmtPtr> next;
  for (auto& stmt : block.statements) {
    if (stmt->kind == MirStmtKind::While && stmt->body && stmt->body->kind == MirStmtKind::Block) {
      std::set<std::string> reads;
      std::set<std::string> writes;
      collectStmtReadsWrites(*stmt->body, reads, writes);
      bool loopHasCall = stmtHasCall(*stmt->body);
      std::vector<MirStmtPtr> bodyNext;
      for (auto& bodyStmt : stmt->body->statements) {
        bool canHoist = bodyStmt->kind == MirStmtKind::Local && bodyStmt->local.type.isScalar() &&
                        bodyStmt->local.init && bodyStmt->local.init->expr &&
                        !loopHasCall &&
                        !exprHasSideEffects(*bodyStmt->local.init->expr) &&
                        parentNames.find(bodyStmt->local.name) == parentNames.end() &&
                        !stmtStoresScalarName(*stmt->body, bodyStmt->local.name);
        if (canHoist) {
          std::set<std::string> exprReads;
          collectExprReads(*bodyStmt->local.init->expr, exprReads);
          for (const std::string& read : exprReads) {
            if (writes.find(read) != writes.end()) {
              canHoist = false;
              break;
            }
          }
        }
        if (canHoist) {
          bodyStmt->metadata["licm"] = "hoisted";
          parentNames.insert(bodyStmt->local.name);
          next.push_back(std::move(bodyStmt));
          changed = true;
        } else {
          bodyNext.push_back(std::move(bodyStmt));
        }
      }
      stmt->body->statements = std::move(bodyNext);
    }
    changed |= hoistLoopLocalsInStmt(*stmt);
    next.push_back(std::move(stmt));
  }
  block.statements = std::move(next);
  return changed;
}

void collectFunctionLocalNames(const MirStmt& stmt, std::set<std::string>& names) {
  if (stmt.kind == MirStmtKind::Local) names.insert(stmt.local.name);
  if (stmt.thenStmt) collectFunctionLocalNames(*stmt.thenStmt, names);
  if (stmt.elseStmt) collectFunctionLocalNames(*stmt.elseStmt, names);
  if (stmt.body) collectFunctionLocalNames(*stmt.body, names);
  for (const MirStmtPtr& child : stmt.statements) {
    collectFunctionLocalNames(*child, names);
  }
}

bool pureFunctionExpr(const MirExpr& expr, const std::set<std::string>& scalarNames,
                      const std::set<std::string>& constGlobals,
                      const std::unordered_map<std::string, bool>& pureFunctions);

bool pureFunctionAddress(const MirAddress& address, const std::set<std::string>& scalarNames,
                         const std::set<std::string>& constGlobals,
                         const std::unordered_map<std::string, bool>& pureFunctions) {
  if (!address.indices.empty() ||
      (scalarNames.find(address.name) == scalarNames.end() &&
       constGlobals.find(address.name) == constGlobals.end())) {
    return false;
  }
  for (const MirExprPtr& index : address.indices) {
    if (!pureFunctionExpr(*index, scalarNames, constGlobals, pureFunctions)) return false;
  }
  return true;
}

bool pureFunctionExpr(const MirExpr& expr, const std::set<std::string>& scalarNames,
                      const std::set<std::string>& constGlobals,
                      const std::unordered_map<std::string, bool>& pureFunctions) {
  if (expr.address &&
      !pureFunctionAddress(*expr.address, scalarNames, constGlobals, pureFunctions)) {
    return false;
  }
  if (expr.kind == MirExprKind::Call) {
    auto callee = pureFunctions.find(expr.callee);
    if (callee == pureFunctions.end() || !callee->second) return false;
  }
  for (const MirExprPtr& operand : expr.operands) {
    if (!pureFunctionExpr(*operand, scalarNames, constGlobals, pureFunctions)) return false;
  }
  return true;
}

bool pureFunctionInit(const MirInit& init, const std::set<std::string>& scalarNames,
                      const std::set<std::string>& constGlobals,
                      const std::unordered_map<std::string, bool>& pureFunctions) {
  if (init.expr &&
      !pureFunctionExpr(*init.expr, scalarNames, constGlobals, pureFunctions)) {
    return false;
  }
  for (const MirInitPtr& child : init.children) {
    if (!pureFunctionInit(*child, scalarNames, constGlobals, pureFunctions)) return false;
  }
  return true;
}

bool pureFunctionStmt(const MirStmt& stmt, const std::set<std::string>& scalarNames,
                      const std::set<std::string>& constGlobals,
                      const std::unordered_map<std::string, bool>& pureFunctions) {
  switch (stmt.kind) {
    case MirStmtKind::Nop:
    case MirStmtKind::Break:
    case MirStmtKind::Continue:
      return true;
    case MirStmtKind::Local:
      return stmt.local.type.isScalar() &&
             (!stmt.local.init || pureFunctionInit(*stmt.local.init, scalarNames, constGlobals,
                                                   pureFunctions));
    case MirStmtKind::Store:
      return stmt.address && stmt.address->indices.empty() &&
             scalarNames.find(stmt.address->name) != scalarNames.end() && stmt.expr &&
             pureFunctionExpr(*stmt.expr, scalarNames, constGlobals, pureFunctions);
    case MirStmtKind::Eval:
    case MirStmtKind::Return:
      return !stmt.expr ||
             pureFunctionExpr(*stmt.expr, scalarNames, constGlobals, pureFunctions);
    case MirStmtKind::If:
      return stmt.condition &&
             pureFunctionExpr(*stmt.condition, scalarNames, constGlobals, pureFunctions) &&
             (!stmt.thenStmt || pureFunctionStmt(*stmt.thenStmt, scalarNames, constGlobals,
                                                 pureFunctions)) &&
             (!stmt.elseStmt || pureFunctionStmt(*stmt.elseStmt, scalarNames, constGlobals,
                                                 pureFunctions));
    case MirStmtKind::While:
      return stmt.condition && stmt.body &&
             pureFunctionExpr(*stmt.condition, scalarNames, constGlobals, pureFunctions) &&
             pureFunctionStmt(*stmt.body, scalarNames, constGlobals, pureFunctions);
    case MirStmtKind::Block:
      for (const MirStmtPtr& child : stmt.statements) {
        if (!pureFunctionStmt(*child, scalarNames, constGlobals, pureFunctions)) return false;
      }
      return true;
    case MirStmtKind::VectorMulAdd:
    case MirStmtKind::VectorFill:
    case MirStmtKind::VectorAxpy:
    case MirStmtKind::VectorDivAdd:
    case MirStmtKind::ParallelFor:
      return false;
  }
  return false;
}

std::unordered_map<std::string, bool> analyzePureScalarFunctions(const MirModule& module) {
  std::set<std::string> constGlobals;
  for (const MirDecl& global : module.globals) {
    if (global.isConst && global.type.isScalar()) constGlobals.insert(global.name);
  }

  std::unordered_map<std::string, bool> pureFunctions;
  for (const MirFunction& function : module.functions) {
    bool scalarParameters = true;
    for (const ParameterInfo& parameter : function.params) {
      scalarParameters &= parameter.type.isScalar();
    }
    pureFunctions[function.name] = scalarParameters && function.body != nullptr;
  }

  bool changed = true;
  while (changed) {
    changed = false;
    for (const MirFunction& function : module.functions) {
      if (!pureFunctions[function.name]) continue;
      std::set<std::string> scalarNames;
      for (const ParameterInfo& parameter : function.params) scalarNames.insert(parameter.name);
      collectFunctionLocalNames(*function.body, scalarNames);
      if (!pureFunctionStmt(*function.body, scalarNames, constGlobals, pureFunctions)) {
        pureFunctions[function.name] = false;
        changed = true;
      }
    }
  }
  return pureFunctions;
}

bool expressionCallsOnlyPureFunctions(
    const MirExpr& expr, const std::unordered_map<std::string, bool>& pureFunctions,
    bool& containsCall);
void collectCallExpressions(const MirStmt& stmt, std::vector<const MirExpr*>& calls);

std::string pureExpressionKey(const MirExpr& expr) {
  std::string key = std::to_string(static_cast<int>(expr.kind)) + ":" +
                    std::to_string(static_cast<int>(expr.type.scalar)) + ":" +
                    std::to_string(expr.type.dims.size()) + ":" + expr.value + ":" +
                    expr.op + ":" + expr.callee;
  if (expr.address) {
    key += "@[" + expr.address->name;
    for (const MirExprPtr& index : expr.address->indices) {
      key += "," + pureExpressionKey(*index);
    }
    key += "]";
  }
  key += "(";
  for (const MirExprPtr& operand : expr.operands) {
    key += pureExpressionKey(*operand) + ";";
  }
  return key + ")";
}

bool expressionHasOnlyScalarInputs(const MirExpr& expr) {
  if (expr.address &&
      (!expr.address->indices.empty() || expr.address->type.isArray())) {
    return false;
  }
  return std::all_of(expr.operands.begin(), expr.operands.end(),
                     [](const MirExprPtr& operand) {
                       return expressionHasOnlyScalarInputs(*operand);
                     });
}

bool pureCallCseCandidate(
    const MirExpr& expr,
    const std::unordered_map<std::string, bool>& pureFunctions) {
  if (!expr.type.isScalar() || !expressionHasOnlyScalarInputs(expr)) return false;
  bool containsCall = false;
  return expressionCallsOnlyPureFunctions(expr, pureFunctions, containsCall) &&
         containsCall;
}

void countPureCallExpressions(
    const MirExpr* expr,
    const std::unordered_map<std::string, bool>& pureFunctions,
    std::unordered_map<std::string, std::size_t>& counts) {
  if (!expr) return;
  if (pureCallCseCandidate(*expr, pureFunctions)) {
    ++counts[pureExpressionKey(*expr)];
  }
  if (expr->address) {
    for (const MirExprPtr& index : expr->address->indices) {
      countPureCallExpressions(index.get(), pureFunctions, counts);
    }
  }
  for (const MirExprPtr& operand : expr->operands) {
    countPureCallExpressions(operand.get(), pureFunctions, counts);
  }
}

template <typename Callback>
void forEachStatementExpression(MirStmt& stmt, Callback&& callback) {
  if (stmt.local.init && stmt.local.init->expr) callback(stmt.local.init->expr);
  callback(stmt.expr);
  callback(stmt.secondaryExpr);
  callback(stmt.condition);
  for (MirExprPtr& operand : stmt.operands) callback(operand);
  auto visitAddress = [&](std::unique_ptr<MirAddress>& address) {
    if (!address) return;
    for (MirExprPtr& index : address->indices) callback(index);
  };
  visitAddress(stmt.address);
  visitAddress(stmt.sourceAddress);
  visitAddress(stmt.coefficientAddress);
}

void replaceRepeatedPureCallExpression(
    MirExprPtr& expr, const std::unordered_map<std::string, bool>& pureFunctions,
    const std::unordered_map<std::string, std::size_t>& counts,
    std::unordered_map<std::string, std::string>& available,
    std::vector<MirStmtPtr>& prefix, std::set<std::string>& usedNames,
    std::size_t& nextId, bool& changed) {
  if (!expr) return;
  if (pureCallCseCandidate(*expr, pureFunctions)) {
    const std::string key = pureExpressionKey(*expr);
    auto count = counts.find(key);
    if (count != counts.end() && count->second > 1) {
      auto found = available.find(key);
      if (found == available.end()) {
        std::string name;
        do {
          name = "__macrohard_pure_cse_" + std::to_string(nextId++);
        } while (usedNames.find(name) != usedNames.end());
        usedNames.insert(name);
        SourceLocation loc = expr->loc;
        Type type = expr->type;
        prefix.push_back(makeInitializedScalarLocal(loc, name, type, std::move(expr)));
        prefix.back()->metadata["pure_call_cse"] = "closed_world_scalar_inputs";
        available.emplace(key, name);
        expr = makeScalarLoad(loc, name, type);
      } else {
        SourceLocation loc = expr->loc;
        Type type = expr->type;
        expr = makeScalarLoad(loc, found->second, type);
      }
      changed = true;
      return;
    }
  }
  if (expr->address) {
    for (MirExprPtr& index : expr->address->indices) {
      replaceRepeatedPureCallExpression(index, pureFunctions, counts, available, prefix,
                                        usedNames, nextId, changed);
    }
  }
  for (MirExprPtr& operand : expr->operands) {
    replaceRepeatedPureCallExpression(operand, pureFunctions, counts, available, prefix,
                                      usedNames, nextId, changed);
  }
}

bool pureCallCseBarrier(
    const MirStmt& stmt,
    const std::unordered_map<std::string, bool>& pureFunctions) {
  if (stmt.kind == MirStmtKind::If || stmt.kind == MirStmtKind::While ||
      stmt.kind == MirStmtKind::Block || stmt.kind == MirStmtKind::Return ||
      stmt.kind == MirStmtKind::Break || stmt.kind == MirStmtKind::Continue ||
      stmt.kind == MirStmtKind::ParallelFor || stmt.kind == MirStmtKind::VectorMulAdd ||
      stmt.kind == MirStmtKind::VectorFill || stmt.kind == MirStmtKind::VectorAxpy ||
      stmt.kind == MirStmtKind::VectorDivAdd) {
    return true;
  }
  if (stmt.kind == MirStmtKind::Store && stmt.address && stmt.address->indices.empty()) {
    return true;
  }
  std::vector<const MirExpr*> calls;
  collectCallExpressions(stmt, calls);
  return std::any_of(calls.begin(), calls.end(), [&](const MirExpr* call) {
    auto found = pureFunctions.find(call->callee);
    return found == pureFunctions.end() || !found->second;
  });
}

bool csePureCallsInStmt(MirStmt& stmt,
                        const std::unordered_map<std::string, bool>& pureFunctions,
                        std::set<std::string>& usedNames, std::size_t& nextId);

bool csePureCallsInBlock(MirStmt& block,
                         const std::unordered_map<std::string, bool>& pureFunctions,
                         std::set<std::string>& usedNames, std::size_t& nextId) {
  bool changed = false;
  std::vector<MirStmtPtr> result;
  std::vector<MirStmtPtr> segment;
  auto flush = [&]() {
    if (segment.empty()) return;
    std::unordered_map<std::string, std::size_t> counts;
    for (const MirStmtPtr& stmt : segment) {
      forEachStatementExpression(*stmt, [&](const MirExprPtr& expr) {
        countPureCallExpressions(expr.get(), pureFunctions, counts);
      });
    }
    std::unordered_map<std::string, std::string> available;
    for (MirStmtPtr& stmt : segment) {
      std::vector<MirStmtPtr> prefix;
      forEachStatementExpression(*stmt, [&](MirExprPtr& expr) {
        replaceRepeatedPureCallExpression(expr, pureFunctions, counts, available, prefix,
                                          usedNames, nextId, changed);
      });
      for (MirStmtPtr& local : prefix) result.push_back(std::move(local));
      result.push_back(std::move(stmt));
    }
    segment.clear();
  };

  for (MirStmtPtr& stmt : block.statements) {
    if (pureCallCseBarrier(*stmt, pureFunctions)) {
      flush();
      changed |= csePureCallsInStmt(*stmt, pureFunctions, usedNames, nextId);
      result.push_back(std::move(stmt));
    } else {
      segment.push_back(std::move(stmt));
    }
  }
  flush();
  block.statements = std::move(result);
  return changed;
}

bool csePureCallsInStmt(MirStmt& stmt,
                        const std::unordered_map<std::string, bool>& pureFunctions,
                        std::set<std::string>& usedNames, std::size_t& nextId) {
  bool changed = false;
  if (stmt.kind == MirStmtKind::Block) {
    changed |= csePureCallsInBlock(stmt, pureFunctions, usedNames, nextId);
  } else {
    if (stmt.thenStmt) {
      changed |= csePureCallsInStmt(*stmt.thenStmt, pureFunctions, usedNames, nextId);
    }
    if (stmt.elseStmt) {
      changed |= csePureCallsInStmt(*stmt.elseStmt, pureFunctions, usedNames, nextId);
    }
    if (stmt.body) {
      changed |= csePureCallsInStmt(*stmt.body, pureFunctions, usedNames, nextId);
    }
  }
  return changed;
}

class PureCallCsePass final : public MirPass {
 public:
  std::string name() const override { return "pure-call-cse"; }

  bool run(MirModule& module) override {
    const auto pureFunctions = analyzePureScalarFunctions(module);
    bool changed = false;
    for (MirFunction& function : module.functions) {
      if (!function.body) continue;
      std::set<std::string> usedNames;
      collectFunctionLocalNames(*function.body, usedNames);
      for (const ParameterInfo& parameter : function.params) {
        usedNames.insert(parameter.name);
      }
      std::size_t nextId = 0;
      changed |= csePureCallsInStmt(*function.body, pureFunctions, usedNames, nextId);
    }
    return changed;
  }
};

bool expressionCallsOnlyPureFunctions(
    const MirExpr& expr, const std::unordered_map<std::string, bool>& pureFunctions,
    bool& containsCall) {
  if (expr.kind == MirExprKind::Call) {
    auto callee = pureFunctions.find(expr.callee);
    if (callee == pureFunctions.end() || !callee->second) return false;
    containsCall = true;
  }
  if (expr.address) {
    for (const MirExprPtr& index : expr.address->indices) {
      if (!expressionCallsOnlyPureFunctions(*index, pureFunctions, containsCall)) return false;
    }
  }
  for (const MirExprPtr& operand : expr.operands) {
    if (!expressionCallsOnlyPureFunctions(*operand, pureFunctions, containsCall)) return false;
  }
  return true;
}

bool invariantPureCallExpression(
    const MirExpr& expr, const std::set<std::string>& loopWrites,
    const std::unordered_map<std::string, bool>& pureFunctions) {
  if (!expr.type.isScalar()) return false;
  bool containsCall = false;
  if (!expressionCallsOnlyPureFunctions(expr, pureFunctions, containsCall) || !containsCall) {
    return false;
  }
  std::set<std::string> reads;
  collectExprReads(expr, reads);
  for (const std::string& read : reads) {
    if (loopWrites.find(read) != loopWrites.end()) return false;
  }
  return true;
}

bool extractInvariantPureCall(
    MirExprPtr& expr, const std::set<std::string>& loopWrites,
    const std::unordered_map<std::string, bool>& pureFunctions, const std::string& tempName,
    MirExprPtr& extracted) {
  if (invariantPureCallExpression(*expr, loopWrites, pureFunctions)) {
    SourceLocation loc = expr->loc;
    Type type = expr->type;
    extracted = std::move(expr);
    expr = makeScalarLoad(loc, tempName, type);
    return true;
  }

  // A Select branch is conditional. It may only move as part of the complete Select.
  if (expr->kind == MirExprKind::Select) return false;
  bool earlierOperandHasCall = false;
  for (MirExprPtr& operand : expr->operands) {
    if (!earlierOperandHasCall &&
        extractInvariantPureCall(operand, loopWrites, pureFunctions, tempName, extracted)) {
      return true;
    }
    earlierOperandHasCall |= exprHasCall(*operand);
  }
  return false;
}

MirExprPtr* firstGuaranteedExpression(MirStmt& body) {
  if (body.kind != MirStmtKind::Block || body.statements.empty()) return nullptr;
  MirStmt& first = *body.statements.front();
  if (first.kind == MirStmtKind::Local && first.local.init && first.local.init->expr) {
    return &first.local.init->expr;
  }
  if (first.kind == MirStmtKind::Store && first.expr && first.address) {
    for (const MirExprPtr& index : first.address->indices) {
      if (exprHasCall(*index)) return nullptr;
    }
    return &first.expr;
  }
  if (first.kind == MirStmtKind::Eval && first.expr) return &first.expr;
  return nullptr;
}

bool guardPureCallsInBlock(MirStmt& block,
                           const std::unordered_map<std::string, bool>& pureFunctions,
                           std::set<std::string>& usedNames, std::size_t& nextId);

bool guardPureCallsInStmt(MirStmt& stmt,
                          const std::unordered_map<std::string, bool>& pureFunctions,
                          std::set<std::string>& usedNames, std::size_t& nextId) {
  bool changed = false;
  if (stmt.kind == MirStmtKind::Block) {
    changed |= guardPureCallsInBlock(stmt, pureFunctions, usedNames, nextId);
  }
  if (stmt.thenStmt) {
    changed |= guardPureCallsInStmt(*stmt.thenStmt, pureFunctions, usedNames, nextId);
  }
  if (stmt.elseStmt) {
    changed |= guardPureCallsInStmt(*stmt.elseStmt, pureFunctions, usedNames, nextId);
  }
  if (stmt.body) changed |= guardPureCallsInStmt(*stmt.body, pureFunctions, usedNames, nextId);
  return changed;
}

bool guardPureCallsInBlock(MirStmt& block,
                           const std::unordered_map<std::string, bool>& pureFunctions,
                           std::set<std::string>& usedNames, std::size_t& nextId) {
  bool changed = false;
  for (MirStmtPtr& stmt : block.statements) {
    if (stmt->kind != MirStmtKind::While || !stmt->condition || !stmt->body ||
        exprHasCall(*stmt->condition)) {
      changed |= guardPureCallsInStmt(*stmt, pureFunctions, usedNames, nextId);
      continue;
    }

    MirExprPtr* expression = firstGuaranteedExpression(*stmt->body);
    if (!expression) {
      changed |= guardPureCallsInStmt(*stmt, pureFunctions, usedNames, nextId);
      continue;
    }
    std::set<std::string> reads;
    std::set<std::string> writes;
    collectStmtReadsWrites(*stmt->body, reads, writes);
    std::string tempName;
    do {
      tempName = "__mc_pure_call_licm_" + std::to_string(nextId++);
    } while (usedNames.find(tempName) != usedNames.end());

    MirExprPtr extracted;
    if (!extractInvariantPureCall(*expression, writes, pureFunctions, tempName, extracted)) {
      changed |= guardPureCallsInStmt(*stmt, pureFunctions, usedNames, nextId);
      continue;
    }
    usedNames.insert(tempName);

    auto local = std::make_unique<MirStmt>();
    local->kind = MirStmtKind::Local;
    local->loc = extracted->loc;
    local->local.loc = extracted->loc;
    local->local.name = tempName;
    local->local.type = extracted->type;
    local->local.init = std::make_unique<MirInit>();
    local->local.init->kind = MirInitKind::Expr;
    local->local.init->loc = extracted->loc;
    local->local.init->expr = std::move(extracted);
    local->metadata["pure_call_licm"] = "guarded";

    auto guardedBody = std::make_unique<MirStmt>();
    guardedBody->kind = MirStmtKind::Block;
    guardedBody->loc = stmt->loc;
    guardedBody->statements.push_back(std::move(local));
    guardedBody->statements.push_back(std::move(stmt));

    auto guard = std::make_unique<MirStmt>();
    guard->kind = MirStmtKind::If;
    guard->loc = guardedBody->loc;
    guard->condition = cloneMirExpr(*guardedBody->statements.back()->condition);
    guard->thenStmt = std::move(guardedBody);
    guard->metadata["pure_call_licm"] = "zero_trip_guard";
    stmt = std::move(guard);
    changed = true;
  }
  return changed;
}

class PureCallLicmPass final : public MirPass {
 public:
  std::string name() const override { return "pure-call-licm"; }

  bool run(MirModule& module) override {
    const std::unordered_map<std::string, bool> pureFunctions =
        analyzePureScalarFunctions(module);
    bool changed = false;
    for (MirFunction& function : module.functions) {
      if (!function.body) continue;
      std::set<std::string> usedNames;
      for (const ParameterInfo& parameter : function.params) usedNames.insert(parameter.name);
      collectFunctionLocalNames(*function.body, usedNames);
      std::size_t nextId = 0;
      changed |= guardPureCallsInBlock(*function.body, pureFunctions, usedNames, nextId);
    }
    return changed;
  }
};

class LicmLitePass final : public MirPass {
 public:
  std::string name() const override { return "licm-lite"; }

  bool run(MirModule& module) override {
    bool changed = false;
    for (MirFunction& fn : module.functions) {
      if (fn.body) {
        changed |= hoistLoopLocalsInBlock(*fn.body);
      }
    }
    return changed;
  }
};

bool sameVectorExpr(const MirExpr& lhs, const MirExpr& rhs);

bool sameVectorAddress(const MirAddress& lhs, const MirAddress& rhs) {
  if (lhs.name != rhs.name || lhs.indices.size() != rhs.indices.size()) return false;
  for (std::size_t i = 0; i < lhs.indices.size(); ++i) {
    if (!sameVectorExpr(*lhs.indices[i], *rhs.indices[i])) return false;
  }
  return true;
}

bool sameVectorExpr(const MirExpr& lhs, const MirExpr& rhs) {
  if (lhs.kind != rhs.kind || lhs.value != rhs.value || lhs.op != rhs.op ||
      lhs.callee != rhs.callee || lhs.operands.size() != rhs.operands.size()) {
    return false;
  }
  if (static_cast<bool>(lhs.address) != static_cast<bool>(rhs.address)) return false;
  if (lhs.address && !sameVectorAddress(*lhs.address, *rhs.address)) return false;
  for (std::size_t i = 0; i < lhs.operands.size(); ++i) {
    if (!sameVectorExpr(*lhs.operands[i], *rhs.operands[i])) return false;
  }
  return true;
}

bool isScalarLoadOfName(const MirExpr* expr, const std::string& name) {
  return expr && expr->kind == MirExprKind::Load && expr->address &&
         expr->address->indices.empty() && expr->address->name == name;
}

bool eliminateCopyStoreBackInBlock(MirStmt& block) {
  if (block.kind != MirStmtKind::Block) return false;
  bool changed = false;
  for (MirStmtPtr& child : block.statements) {
    if (child->thenStmt) changed |= eliminateCopyStoreBackInBlock(*child->thenStmt);
    if (child->elseStmt) changed |= eliminateCopyStoreBackInBlock(*child->elseStmt);
    if (child->body) changed |= eliminateCopyStoreBackInBlock(*child->body);
    changed |= eliminateCopyStoreBackInBlock(*child);
  }

  auto& statements = block.statements;
  for (std::size_t i = 0; i + 2 < statements.size();) {
    MirStmt& saved = *statements[i];
    MirStmt& copied = *statements[i + 1];
    MirStmt& restored = *statements[i + 2];
    const MirExpr* savedValue =
        saved.kind == MirStmtKind::Local && saved.local.init &&
                saved.local.init->kind == MirInitKind::Expr
            ? saved.local.init->expr.get()
            : nullptr;
    const MirAddress* source =
        savedValue && savedValue->kind == MirExprKind::Load ? savedValue->address.get() : nullptr;
    const MirAddress* copiedValue =
        copied.expr && copied.expr->kind == MirExprKind::Load ? copied.expr->address.get() : nullptr;
    if (!source || !copiedValue || copied.kind != MirStmtKind::Store || !copied.address ||
        restored.kind != MirStmtKind::Store || !restored.address ||
        !isScalarLoadOfName(restored.expr.get(), saved.local.name) ||
        addressHasSideEffects(*source) || addressHasSideEffects(*copied.address) ||
        addressHasSideEffects(*restored.address) ||
        !sameVectorAddress(*source, *copiedValue) ||
        !sameVectorAddress(*source, *restored.address)) {
      ++i;
      continue;
    }

    copied.expr = makeScalarLoad(copied.expr->loc, saved.local.name, saved.local.type);
    statements.erase(statements.begin() + static_cast<std::ptrdiff_t>(i + 2));
    changed = true;
    i += 2;
  }
  return changed;
}

class CopyStoreBackPass final : public MirPass {
 public:
  std::string name() const override { return "copy-store-back"; }
  bool run(MirModule& module) override {
    bool changed = false;
    for (MirFunction& function : module.functions) {
      if (function.body) changed |= eliminateCopyStoreBackInBlock(*function.body);
    }
    return changed;
  }
};

struct ScalarAffineExpr {
  std::string base;
  std::int64_t offset = 0;
  bool valid = false;
};

ScalarAffineExpr scalarAffineExpr(const MirExpr& expr) {
  const std::string* loaded = scalarLoadName(&expr);
  if (loaded) return {*loaded, 0, true};
  if (expr.kind != MirExprKind::Binary || expr.operands.size() != 2 ||
      (expr.op != "+" && expr.op != "-")) {
    return {};
  }
  ScalarAffineExpr lhs = scalarAffineExpr(*expr.operands[0]);
  if (lhs.valid && isScalarConst(*expr.operands[1])) {
    std::int64_t offset = intValue(*expr.operands[1]);
    lhs.offset += expr.op == "+" ? offset : -offset;
    return lhs;
  }
  if (expr.op == "+" && isScalarConst(*expr.operands[0])) {
    ScalarAffineExpr rhs = scalarAffineExpr(*expr.operands[1]);
    if (rhs.valid) rhs.offset += intValue(*expr.operands[0]);
    return rhs;
  }
  return {};
}

struct ScalarRangeFacts {
  std::set<std::pair<std::string, std::string>> unequal;
  std::map<std::pair<std::string, std::string>, std::int64_t> lowerDifference;
};

std::pair<std::string, std::string> orderedNames(std::string lhs, std::string rhs) {
  if (rhs < lhs) std::swap(lhs, rhs);
  return {std::move(lhs), std::move(rhs)};
}

void addLoopRangeFacts(const MirStmt& loop, ScalarRangeFacts& facts) {
  if (loop.condition && loop.condition->kind == MirExprKind::Binary &&
      loop.condition->operands.size() == 2) {
    ScalarAffineExpr lhs = scalarAffineExpr(*loop.condition->operands[0]);
    ScalarAffineExpr rhs = scalarAffineExpr(*loop.condition->operands[1]);
    if (lhs.valid && rhs.valid && lhs.offset == rhs.offset && lhs.base != rhs.base &&
        (loop.condition->op == "<" || loop.condition->op == ">")) {
      facts.unequal.insert(orderedNames(lhs.base, rhs.base));
    }
  }
  auto induction = loop.metadata.find("induction");
  auto lower = loop.metadata.find("lower");
  if (induction == loop.metadata.end() || lower == loop.metadata.end()) return;
  const std::string& text = lower->second;
  if (text.size() < 5 || text.front() != '(' || text.back() != ')') return;
  std::size_t plus = text.rfind('+');
  if (plus == std::string::npos) return;
  std::string base = text.substr(1, plus - 1);
  try {
    std::int64_t offset = std::stoll(text.substr(plus + 1, text.size() - plus - 2));
    if (offset > 0) facts.lowerDifference[{induction->second, base}] = offset;
  } catch (const std::exception&) {
  }
}

bool definitelyDifferent(const MirExpr& lhsExpr, const MirExpr& rhsExpr,
                         const ScalarRangeFacts& facts) {
  ScalarAffineExpr lhs = scalarAffineExpr(lhsExpr);
  ScalarAffineExpr rhs = scalarAffineExpr(rhsExpr);
  if (!lhs.valid || !rhs.valid) return false;
  if (lhs.base == rhs.base) return lhs.offset != rhs.offset;
  if (lhs.offset == rhs.offset &&
      facts.unequal.find(orderedNames(lhs.base, rhs.base)) != facts.unequal.end()) {
    return true;
  }
  auto forward = facts.lowerDifference.find({lhs.base, rhs.base});
  if (forward != facts.lowerDifference.end() &&
      forward->second + lhs.offset > rhs.offset) {
    return true;
  }
  auto reverse = facts.lowerDifference.find({rhs.base, lhs.base});
  return reverse != facts.lowerDifference.end() &&
         reverse->second + rhs.offset > lhs.offset;
}

bool memoryAddressesCannotAlias(const MirAddress& lhs, const MirAddress& rhs,
                                const ScalarRangeFacts& facts) {
  if (lhs.name != rhs.name) return true;
  if (lhs.indices.size() != rhs.indices.size()) return false;
  for (std::size_t index = 0; index < lhs.indices.size(); ++index) {
    if (definitelyDifferent(*lhs.indices[index], *rhs.indices[index], facts)) return true;
  }
  return false;
}

struct CellCandidate {
  std::unique_ptr<MirAddress> address;
  std::size_t loads = 0;
  std::size_t stores = 0;
};

CellCandidate* cellCandidateFor(std::vector<CellCandidate>& candidates,
                                const MirAddress& address) {
  for (CellCandidate& candidate : candidates) {
    if (sameVectorAddress(*candidate.address, address)) return &candidate;
  }
  CellCandidate candidate;
  candidate.address = cloneMirAddress(address);
  candidates.push_back(std::move(candidate));
  return &candidates.back();
}

void collectCellCandidatesExpr(const MirExpr& expr, std::vector<CellCandidate>& candidates) {
  if (expr.kind == MirExprKind::Load && expr.address && !expr.address->indices.empty()) {
    ++cellCandidateFor(candidates, *expr.address)->loads;
  }
  if (expr.address) {
    for (const MirExprPtr& index : expr.address->indices) {
      collectCellCandidatesExpr(*index, candidates);
    }
  }
  for (const MirExprPtr& operand : expr.operands) {
    collectCellCandidatesExpr(*operand, candidates);
  }
}

void collectCellCandidatesStmt(const MirStmt& stmt, std::vector<CellCandidate>& candidates) {
  if (stmt.kind == MirStmtKind::Store && stmt.address && !stmt.address->indices.empty()) {
    ++cellCandidateFor(candidates, *stmt.address)->stores;
  }
  if (stmt.local.init && stmt.local.init->expr) {
    collectCellCandidatesExpr(*stmt.local.init->expr, candidates);
  }
  if (stmt.expr) collectCellCandidatesExpr(*stmt.expr, candidates);
  if (stmt.secondaryExpr) collectCellCandidatesExpr(*stmt.secondaryExpr, candidates);
  if (stmt.condition) collectCellCandidatesExpr(*stmt.condition, candidates);
  if (stmt.thenStmt) collectCellCandidatesStmt(*stmt.thenStmt, candidates);
  if (stmt.elseStmt) collectCellCandidatesStmt(*stmt.elseStmt, candidates);
  if (stmt.body) collectCellCandidatesStmt(*stmt.body, candidates);
  for (const MirStmtPtr& child : stmt.statements) collectCellCandidatesStmt(*child, candidates);
}

bool validateCellPromotionExpr(const MirExpr& expr, const MirAddress& candidate,
                               const ScalarRangeFacts& facts) {
  if (expr.kind == MirExprKind::Call || expr.kind == MirExprKind::Address) return false;
  if (expr.kind == MirExprKind::Load && expr.address &&
      !sameVectorAddress(*expr.address, candidate) &&
      !memoryAddressesCannotAlias(*expr.address, candidate, facts)) {
    return false;
  }
  if (expr.address) {
    for (const MirExprPtr& index : expr.address->indices) {
      if (!validateCellPromotionExpr(*index, candidate, facts)) return false;
    }
  }
  for (const MirExprPtr& operand : expr.operands) {
    if (!validateCellPromotionExpr(*operand, candidate, facts)) return false;
  }
  return true;
}

bool validateCellPromotionStmt(const MirStmt& stmt, const MirAddress& candidate,
                               ScalarRangeFacts facts) {
  if (stmt.kind == MirStmtKind::Return || stmt.kind == MirStmtKind::Break ||
      stmt.kind == MirStmtKind::Continue || stmt.kind == MirStmtKind::VectorMulAdd ||
      stmt.kind == MirStmtKind::VectorFill) {
    return false;
  }
  if (stmt.kind == MirStmtKind::Store && stmt.address && !stmt.address->indices.empty() &&
      !sameVectorAddress(*stmt.address, candidate)) {
    return false;
  }
  if (stmt.local.init && stmt.local.init->expr &&
      !validateCellPromotionExpr(*stmt.local.init->expr, candidate, facts)) {
    return false;
  }
  if (stmt.expr && !validateCellPromotionExpr(*stmt.expr, candidate, facts)) return false;
  if (stmt.secondaryExpr &&
      !validateCellPromotionExpr(*stmt.secondaryExpr, candidate, facts)) {
    return false;
  }
  if (stmt.condition && !validateCellPromotionExpr(*stmt.condition, candidate, facts)) {
    return false;
  }
  if (stmt.thenStmt && !validateCellPromotionStmt(*stmt.thenStmt, candidate, facts)) return false;
  if (stmt.elseStmt && !validateCellPromotionStmt(*stmt.elseStmt, candidate, facts)) return false;
  if (stmt.body) {
    if (stmt.kind == MirStmtKind::While) addLoopRangeFacts(stmt, facts);
    if (!validateCellPromotionStmt(*stmt.body, candidate, facts)) return false;
  }
  for (const MirStmtPtr& child : stmt.statements) {
    if (!validateCellPromotionStmt(*child, candidate, facts)) return false;
  }
  return true;
}

void rewritePromotedCellExpr(MirExprPtr& expr, const MirAddress& candidate,
                             const std::string& temporary, const Type& type) {
  if (!expr) return;
  if (expr->kind == MirExprKind::Load && expr->address &&
      sameVectorAddress(*expr->address, candidate)) {
    expr = makeScalarLoad(expr->loc, temporary, type);
    return;
  }
  if (expr->address) {
    for (MirExprPtr& index : expr->address->indices) {
      rewritePromotedCellExpr(index, candidate, temporary, type);
    }
  }
  for (MirExprPtr& operand : expr->operands) {
    rewritePromotedCellExpr(operand, candidate, temporary, type);
  }
}

void rewritePromotedCellStmt(MirStmt& stmt, const MirAddress& candidate,
                             const std::string& temporary, const Type& type) {
  if (stmt.local.init && stmt.local.init->expr) {
    rewritePromotedCellExpr(stmt.local.init->expr, candidate, temporary, type);
  }
  rewritePromotedCellExpr(stmt.expr, candidate, temporary, type);
  rewritePromotedCellExpr(stmt.secondaryExpr, candidate, temporary, type);
  rewritePromotedCellExpr(stmt.condition, candidate, temporary, type);
  if (stmt.kind == MirStmtKind::Store && stmt.address &&
      sameVectorAddress(*stmt.address, candidate)) {
    stmt.address = std::make_unique<MirAddress>();
    stmt.address->loc = stmt.loc;
    stmt.address->name = temporary;
    stmt.address->type = type;
  }
  if (stmt.thenStmt) rewritePromotedCellStmt(*stmt.thenStmt, candidate, temporary, type);
  if (stmt.elseStmt) rewritePromotedCellStmt(*stmt.elseStmt, candidate, temporary, type);
  if (stmt.body) rewritePromotedCellStmt(*stmt.body, candidate, temporary, type);
  for (MirStmtPtr& child : stmt.statements) {
    rewritePromotedCellStmt(*child, candidate, temporary, type);
  }
}

bool stmtAccessesCell(const MirStmt& stmt, const MirAddress& candidate) {
  std::vector<CellCandidate> candidates;
  collectCellCandidatesStmt(stmt, candidates);
  for (const CellCandidate& found : candidates) {
    if (sameVectorAddress(*found.address, candidate) && (found.loads || found.stores)) return true;
  }
  return false;
}

bool tryPromoteLoopCell(MirStmt& loop, std::size_t& nextTemporary) {
  if (loop.kind != MirStmtKind::While || !loop.body ||
      loop.body->kind != MirStmtKind::Block || stmtHasCall(*loop.body)) {
    return false;
  }
  std::vector<CellCandidate> candidates;
  collectCellCandidatesStmt(*loop.body, candidates);
  CellCandidate* selected = nullptr;
  for (CellCandidate& candidate : candidates) {
    if (candidate.stores >= 2 && candidate.loads >= 3 &&
        (!selected || candidate.stores + candidate.loads > selected->stores + selected->loads)) {
      selected = &candidate;
    }
  }
  if (!selected) return false;

  ScalarRangeFacts facts;
  addLoopRangeFacts(loop, facts);
  if (!validateCellPromotionStmt(*loop.body, *selected->address, facts)) return false;

  std::set<std::string> indexNames;
  for (const MirExprPtr& index : selected->address->indices) collectExprReads(*index, indexNames);
  std::size_t boundary = loop.body->statements.size();
  for (std::size_t i = 0; i < loop.body->statements.size(); ++i) {
    for (const std::string& name : indexNames) {
      if (stmtStoresScalarName(*loop.body->statements[i], name)) {
        boundary = i;
        break;
      }
    }
    if (boundary != loop.body->statements.size()) break;
  }
  for (std::size_t i = boundary; i < loop.body->statements.size(); ++i) {
    if (stmtAccessesCell(*loop.body->statements[i], *selected->address)) return false;
  }

  Type cellType = selected->address->type;
  cellType.dims.clear();
  std::string temporary = "__mc_promoted_cell_" + std::to_string(nextTemporary++);
  SourceLocation loc = selected->address->loc;

  MirExprPtr initialValue = std::make_unique<MirExpr>();
  initialValue->kind = MirExprKind::Load;
  initialValue->loc = loc;
  initialValue->type = cellType;
  initialValue->address = cloneMirAddress(*selected->address);
  auto local = std::make_unique<MirStmt>();
  local->kind = MirStmtKind::Local;
  local->loc = loc;
  local->local.loc = loc;
  local->local.name = temporary;
  local->local.type = cellType;
  local->local.init = std::make_unique<MirInit>();
  local->local.init->kind = MirInitKind::Expr;
  local->local.init->loc = loc;
  local->local.init->expr = std::move(initialValue);
  local->local.metadata["promoted_memory_cell"] = selected->address->name;

  for (std::size_t i = 0; i < boundary; ++i) {
    rewritePromotedCellStmt(*loop.body->statements[i], *selected->address, temporary, cellType);
  }
  auto flush = std::make_unique<MirStmt>();
  flush->kind = MirStmtKind::Store;
  flush->loc = loc;
  flush->address = cloneMirAddress(*selected->address);
  flush->expr = makeScalarLoad(loc, temporary, cellType);
  flush->metadata["promoted_memory_cell"] = "flush";

  loop.body->statements.insert(loop.body->statements.begin(), std::move(local));
  loop.body->statements.insert(loop.body->statements.begin() +
                                   static_cast<std::ptrdiff_t>(boundary + 1),
                               std::move(flush));
  loop.metadata["memoryssa_promoted_cell"] = selected->address->name;
  return true;
}

bool promoteLoopCells(MirStmt& stmt, std::size_t& nextTemporary) {
  bool changed = false;
  if (stmt.thenStmt) changed |= promoteLoopCells(*stmt.thenStmt, nextTemporary);
  if (stmt.elseStmt) changed |= promoteLoopCells(*stmt.elseStmt, nextTemporary);
  if (stmt.body) changed |= promoteLoopCells(*stmt.body, nextTemporary);
  for (MirStmtPtr& child : stmt.statements) {
    changed |= promoteLoopCells(*child, nextTemporary);
  }
  if (stmt.kind == MirStmtKind::While) changed |= tryPromoteLoopCell(stmt, nextTemporary);
  return changed;
}

class MemoryCellPromotionPass final : public MirPass {
 public:
  std::string name() const override { return "memory-cell-promote"; }
  bool run(MirModule& module) override {
    bool changed = false;
    std::size_t nextTemporary = 0;
    for (MirFunction& function : module.functions) {
      if (function.body) changed |= promoteLoopCells(*function.body, nextTemporary);
    }
    return changed;
  }
};

const MirAddress* loadedVectorAddress(const MirExpr* expr) {
  return expr && expr->kind == MirExprKind::Load && expr->address ? expr->address.get() : nullptr;
}

bool continuousVectorAddress(const MirAddress& address, const std::string& induction) {
  if (address.indices.empty() ||
      !isLoadOf(address.indices.back().get(), induction)) {
    return false;
  }
  for (std::size_t i = 0; i + 1 < address.indices.size(); ++i) {
    if (exprReadsName(address.indices[i].get(), induction)) return false;
  }
  return true;
}

std::unique_ptr<MirAddress> vectorBaseAddress(const MirAddress& address) {
  std::unique_ptr<MirAddress> result = cloneMirAddress(address);
  result->indices.back() = makeIntConst(address.loc, 0);
  return result;
}

bool tryVectorizeMulAdd(MirStmtPtr& loop) {
  if (!loop || loop->kind != MirStmtKind::While || !loop->condition || !loop->body ||
      loop->body->kind != MirStmtKind::Block || loop->body->statements.size() != 2 ||
      loop->metadata["canonical"] != "true" || loop->metadata["lower"] != "0" ||
      loop->metadata["step"] != "1" || loop->metadata["bound_op"] != "<") {
    return false;
  }
  const std::string induction = loop->metadata["induction"];
  if (induction.empty() || loop->condition->kind != MirExprKind::Binary ||
      loop->condition->op != "<" || loop->condition->operands.size() != 2 ||
      !isLoadOf(loop->condition->operands[0].get(), induction) ||
      exprHasSideEffects(*loop->condition->operands[1])) {
    return false;
  }

  MirStmt& store = *loop->body->statements[0];
  MirStmt& update = *loop->body->statements[1];
  std::string step;
  if (store.kind != MirStmtKind::Store || !store.address || !store.expr ||
      update.kind != MirStmtKind::Store ||
      !isScalarAddressOf(update.address.get(), induction) ||
      !matchStepExpr(update.expr.get(), induction, step) || step != "1" ||
      !continuousVectorAddress(*store.address, induction)) {
    return false;
  }

  const MirExpr* sum = store.expr.get();
  if (sum->kind != MirExprKind::Binary || sum->op != "+" || sum->operands.size() != 2) {
    return false;
  }
  const MirExpr* multiply = nullptr;
  const MirExpr* sourceLoad = nullptr;
  for (int side = 0; side < 2; ++side) {
    const MirExpr* candidate = sum->operands[side].get();
    if (candidate->kind == MirExprKind::Binary && candidate->op == "*" &&
        candidate->operands.size() == 2) {
      multiply = candidate;
      sourceLoad = sum->operands[1 - side].get();
      break;
    }
  }
  const MirAddress* source = loadedVectorAddress(sourceLoad);
  if (!multiply || !source || !continuousVectorAddress(*source, induction)) return false;

  const MirAddress* coefficient = nullptr;
  bool foundDestinationLoad = false;
  for (int side = 0; side < 2; ++side) {
    const MirAddress* loaded = loadedVectorAddress(multiply->operands[side].get());
    if (!loaded) continue;
    if (sameVectorAddress(*loaded, *store.address)) {
      foundDestinationLoad = true;
      coefficient = loadedVectorAddress(multiply->operands[1 - side].get());
      break;
    }
  }
  if (!foundDestinationLoad || !coefficient || coefficient->indices.empty()) return false;
  for (const MirExprPtr& index : coefficient->indices) {
    if (exprReadsName(index.get(), induction)) return false;
  }

  MirStmtPtr vector = std::make_unique<MirStmt>();
  vector->kind = MirStmtKind::VectorMulAdd;
  vector->loc = loop->loc;
  vector->address = vectorBaseAddress(*store.address);
  vector->sourceAddress = vectorBaseAddress(*source);
  vector->coefficientAddress = cloneMirAddress(*coefficient);
  vector->expr = cloneMirExpr(*loop->condition->operands[1]);
  vector->metadata["induction"] = induction;
  vector->metadata["vector_width"] = "4";
  vector->metadata["alias_guard"] = "runtime";
  loop = std::move(vector);
  return true;
}

bool vectorizeMulAddStmt(MirStmtPtr& stmt) {
  if (!stmt) return false;
  bool changed = false;
  if (stmt->thenStmt) changed |= vectorizeMulAddStmt(stmt->thenStmt);
  if (stmt->elseStmt) changed |= vectorizeMulAddStmt(stmt->elseStmt);
  if (stmt->body) changed |= vectorizeMulAddStmt(stmt->body);
  for (MirStmtPtr& child : stmt->statements) changed |= vectorizeMulAddStmt(child);
  changed |= tryVectorizeMulAdd(stmt);
  return changed;
}

class VectorizeMulAddPass final : public MirPass {
 public:
  std::string name() const override { return "vectorize-muladd"; }
  bool run(MirModule& module) override {
    bool changed = false;
    for (MirFunction& function : module.functions) {
      changed |= vectorizeMulAddStmt(function.body);
    }
    return changed;
  }
};

bool matchCanonicalVectorLoop(MirStmtPtr& loop, std::string& induction, MirStmt*& store,
                              MirExpr*& upper) {
  if (!loop || loop->kind != MirStmtKind::While || !loop->condition || !loop->body ||
      loop->body->kind != MirStmtKind::Block || loop->body->statements.size() != 2 ||
      loop->metadata["canonical"] != "true" || loop->metadata["lower"] != "0" ||
      loop->metadata["step"] != "1" || loop->metadata["bound_op"] != "<" ||
      loop->condition->kind != MirExprKind::Binary || loop->condition->op != "<" ||
      loop->condition->operands.size() != 2) {
    return false;
  }
  induction = loop->metadata["induction"];
  MirStmt& update = *loop->body->statements[1];
  std::string step;
  if (induction.empty() || !isLoadOf(loop->condition->operands[0].get(), induction) ||
      exprHasSideEffects(*loop->condition->operands[1]) ||
      update.kind != MirStmtKind::Store ||
      !isScalarAddressOf(update.address.get(), induction) ||
      !matchStepExpr(update.expr.get(), induction, step) || step != "1") {
    return false;
  }
  store = loop->body->statements[0].get();
  upper = loop->condition->operands[1].get();
  return store && store->kind == MirStmtKind::Store && store->address && store->expr &&
         continuousVectorAddress(*store->address, induction);
}

bool tryVectorizeAxpy(MirStmtPtr& loop) {
  std::string induction;
  MirStmt* store = nullptr;
  MirExpr* upper = nullptr;
  if (!matchCanonicalVectorLoop(loop, induction, store, upper)) return false;
  MirExpr* expression = store->expr.get();
  if (expression->kind != MirExprKind::Binary || expression->operands.size() != 2 ||
      (expression->op != "+" && expression->op != "-")) {
    return false;
  }
  const MirExpr* destinationLoad = nullptr;
  const MirExpr* product = nullptr;
  std::string operation = expression->op;
  if (operation == "-") {
    destinationLoad = expression->operands[0].get();
    product = expression->operands[1].get();
  } else {
    for (int side = 0; side < 2; ++side) {
      const MirAddress* loaded = loadedVectorAddress(expression->operands[side].get());
      if (loaded && sameVectorAddress(*loaded, *store->address)) {
        destinationLoad = expression->operands[side].get();
        product = expression->operands[1 - side].get();
        break;
      }
    }
  }
  const MirAddress* destination = loadedVectorAddress(destinationLoad);
  if (!destination || !sameVectorAddress(*destination, *store->address) || !product ||
      product->kind != MirExprKind::Binary || product->op != "*" ||
      product->operands.size() != 2) {
    return false;
  }
  const MirAddress* source = nullptr;
  const MirExpr* coefficient = nullptr;
  for (int side = 0; side < 2; ++side) {
    const MirAddress* candidate = loadedVectorAddress(product->operands[side].get());
    if (candidate && continuousVectorAddress(*candidate, induction)) {
      source = candidate;
      coefficient = product->operands[1 - side].get();
      break;
    }
  }
  if (!source || !coefficient || exprReadsName(coefficient, induction) ||
      exprHasSideEffects(*coefficient) || store->expr->type.dims.size() != 0 ||
      (store->expr->type.scalar != ScalarKind::Int &&
       store->expr->type.scalar != ScalarKind::Float)) {
    return false;
  }
  MirStmtPtr vector = std::make_unique<MirStmt>();
  vector->kind = MirStmtKind::VectorAxpy;
  vector->loc = loop->loc;
  vector->address = vectorBaseAddress(*store->address);
  vector->sourceAddress = vectorBaseAddress(*source);
  vector->condition = cloneMirExpr(*coefficient);
  vector->expr = cloneMirExpr(*upper);
  vector->metadata["induction"] = induction;
  vector->metadata["operation"] = operation;
  vector->metadata["element_type"] = store->expr->type.scalar == ScalarKind::Float ? "f32"
                                                                                   : "i32";
  vector->metadata["alias_guard"] = "runtime";
  loop = std::move(vector);
  return true;
}

bool matchInvariantVectorProduct(const MirExpr* expression, const std::string& induction,
                                 const MirAddress*& source, const MirExpr*& coefficient) {
  if (!expression || expression->kind != MirExprKind::Binary || expression->op != "*" ||
      expression->operands.size() != 2) {
    return false;
  }
  for (int side = 0; side < 2; ++side) {
    const MirAddress* candidate = loadedVectorAddress(expression->operands[side].get());
    const MirExpr* invariant = expression->operands[1 - side].get();
    if (candidate && continuousVectorAddress(*candidate, induction) &&
        !exprReadsName(invariant, induction) && !exprHasSideEffects(*invariant)) {
      source = candidate;
      coefficient = invariant;
      return true;
    }
  }
  return false;
}

bool tryVectorizeAffine(MirStmtPtr& loop) {
  std::string induction;
  MirStmt* store = nullptr;
  MirExpr* upper = nullptr;
  if (!matchCanonicalVectorLoop(loop, induction, store, upper) ||
      store->expr->type.scalar != ScalarKind::Int || !store->expr->type.dims.empty()) {
    return false;
  }
  const MirExpr* sum = store->expr.get();
  if (sum->kind != MirExprKind::Binary || sum->op != "+" || sum->operands.size() != 2) {
    return false;
  }
  const MirAddress* source0 = nullptr;
  const MirAddress* source1 = nullptr;
  const MirExpr* coefficient0 = nullptr;
  const MirExpr* coefficient1 = nullptr;
  if (!matchInvariantVectorProduct(sum->operands[0].get(), induction, source0,
                                   coefficient0) ||
      !matchInvariantVectorProduct(sum->operands[1].get(), induction, source1,
                                   coefficient1)) {
    return false;
  }

  MirStmtPtr vector = std::make_unique<MirStmt>();
  vector->kind = MirStmtKind::VectorAxpy;
  vector->loc = loop->loc;
  vector->address = vectorBaseAddress(*store->address);
  vector->sourceAddress = vectorBaseAddress(*source0);
  vector->coefficientAddress = vectorBaseAddress(*source1);
  vector->condition = cloneMirExpr(*coefficient0);
  vector->secondaryExpr = cloneMirExpr(*coefficient1);
  vector->expr = cloneMirExpr(*upper);
  vector->metadata["induction"] = induction;
  vector->metadata["element_type"] = "i32";
  vector->metadata["mode"] = "affine-two-source";
  vector->metadata["alias_guard"] = "runtime";
  loop = std::move(vector);
  return true;
}

bool vectorizeAffineStmt(MirStmtPtr& stmt) {
  if (!stmt) return false;
  bool changed = false;
  if (stmt->thenStmt) changed |= vectorizeAffineStmt(stmt->thenStmt);
  if (stmt->elseStmt) changed |= vectorizeAffineStmt(stmt->elseStmt);
  if (stmt->body) changed |= vectorizeAffineStmt(stmt->body);
  for (MirStmtPtr& child : stmt->statements) changed |= vectorizeAffineStmt(child);
  return tryVectorizeAffine(stmt) || changed;
}

class VectorizeAffinePass final : public MirPass {
 public:
  std::string name() const override { return "vectorize-affine"; }
  bool run(MirModule& module) override {
    bool changed = false;
    for (MirFunction& function : module.functions) {
      changed |= vectorizeAffineStmt(function.body);
    }
    return changed;
  }
};

bool vectorizeAxpyStmt(MirStmtPtr& stmt) {
  if (!stmt) return false;
  bool changed = false;
  if (stmt->thenStmt) changed |= vectorizeAxpyStmt(stmt->thenStmt);
  if (stmt->elseStmt) changed |= vectorizeAxpyStmt(stmt->elseStmt);
  if (stmt->body) changed |= vectorizeAxpyStmt(stmt->body);
  for (MirStmtPtr& child : stmt->statements) changed |= vectorizeAxpyStmt(child);
  return tryVectorizeAxpy(stmt) || changed;
}

class VectorizeAxpyPass final : public MirPass {
 public:
  std::string name() const override { return "vectorize-axpy"; }
  bool run(MirModule& module) override {
    bool changed = false;
    for (MirFunction& function : module.functions) changed |= vectorizeAxpyStmt(function.body);
    return changed;
  }
};

bool addressHasTwoScalarIndices(const MirAddress& address, const std::string& first,
                                const std::string& second) {
  return address.indices.size() == 2 &&
         isLoadOf(address.indices[0].get(), first) &&
         isLoadOf(address.indices[1].get(), second);
}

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

bool tryVectorizeFill(MirStmtPtr& loop) {
  if (!loop || loop->kind != MirStmtKind::While || !loop->condition || !loop->body ||
      loop->body->kind != MirStmtKind::Block || loop->body->statements.size() != 3 ||
      loop->metadata["canonical"] != "true" || loop->metadata["lower"] != "0" ||
      loop->metadata["step"] != "1" || loop->metadata["bound_op"] != "<") {
    return false;
  }
  const std::string induction = loop->metadata["induction"];
  if (induction.empty() || loop->condition->kind != MirExprKind::Binary ||
      loop->condition->op != "<" || loop->condition->operands.size() != 2 ||
      !isLoadOf(loop->condition->operands[0].get(), induction) ||
      exprHasSideEffects(*loop->condition->operands[1])) {
    return false;
  }
  MirStmt& first = *loop->body->statements[0];
  MirStmt& second = *loop->body->statements[1];
  MirStmt& update = *loop->body->statements[2];
  std::string step;
  if (first.kind != MirStmtKind::Store || second.kind != MirStmtKind::Store ||
      !first.address || !second.address || !first.expr || !second.expr ||
      first.expr->type.scalar != ScalarKind::Int || !first.expr->type.dims.empty() ||
      second.expr->type.scalar != ScalarKind::Int || !second.expr->type.dims.empty() ||
      !isIntegerConstant(first.expr.get(), intValue(*first.expr)) ||
      !isIntegerConstant(second.expr.get(), intValue(*second.expr)) ||
      !continuousVectorAddress(*first.address, induction) ||
      !continuousVectorAddress(*second.address, induction) ||
      update.kind != MirStmtKind::Store ||
      !isScalarAddressOf(update.address.get(), induction) ||
      !matchStepExpr(update.expr.get(), induction, step) || step != "1") {
    return false;
  }

  MirStmtPtr vector = std::make_unique<MirStmt>();
  vector->kind = MirStmtKind::VectorFill;
  vector->loc = loop->loc;
  vector->address = vectorBaseAddress(*first.address);
  vector->sourceAddress = vectorBaseAddress(*second.address);
  vector->condition = cloneMirExpr(*first.expr);
  vector->secondaryExpr = cloneMirExpr(*second.expr);
  vector->expr = cloneMirExpr(*loop->condition->operands[1]);
  vector->metadata["induction"] = induction;
  vector->metadata["vector_width"] = "4";
  vector->metadata["alias_guard"] = "runtime";
  loop = std::move(vector);
  return true;
}

const MirStmt* unwrapSingleStatement(const MirStmt* stmt) {
  if (!stmt) return nullptr;
  if (stmt->kind != MirStmtKind::Block) return stmt;
  return stmt->statements.size() == 1 ? stmt->statements.front().get() : nullptr;
}

bool matchPeriodicIotaCondition(const MirExpr* condition, const std::string& induction,
                                std::int64_t& period) {
  if (!condition || condition->kind != MirExprKind::Binary || condition->op != "==" ||
      condition->operands.size() != 2 || !isIntegerConstant(condition->operands[1].get(), 0)) {
    return false;
  }
  const MirExpr* remainder = condition->operands[0].get();
  if (!remainder || remainder->kind != MirExprKind::Binary || remainder->op != "%" ||
      remainder->operands.size() != 2 || !isLoadOf(remainder->operands[0].get(), induction) ||
      !isScalarConst(*remainder->operands[1])) {
    return false;
  }
  period = intValue(*remainder->operands[1]);
  return period >= 2 && period <= 256 && (period & (period - 1)) == 0;
}

bool tryVectorizePeriodicIotaFill(MirStmtPtr& loop) {
  if (!loop || loop->kind != MirStmtKind::While || !loop->condition || !loop->body ||
      loop->body->kind != MirStmtKind::Block || loop->body->statements.size() != 3 ||
      loop->metadata["canonical"] != "true" || loop->metadata["lower"] != "0" ||
      loop->metadata["step"] != "1" || loop->metadata["bound_op"] != "<") {
    return false;
  }
  const std::string induction = loop->metadata["induction"];
  if (induction.empty() || loop->condition->kind != MirExprKind::Binary ||
      loop->condition->operands.size() != 2 ||
      !isLoadOf(loop->condition->operands[0].get(), induction) ||
      exprHasSideEffects(*loop->condition->operands[1])) {
    return false;
  }
  const MirStmt& initial = *loop->body->statements[0];
  const MirStmt& overrideIf = *loop->body->statements[1];
  const MirStmt& update = *loop->body->statements[2];
  const MirStmt* overrideStore =
      overrideIf.kind == MirStmtKind::If && !overrideIf.elseStmt
          ? unwrapSingleStatement(overrideIf.thenStmt.get())
          : nullptr;
  std::int64_t period = 0;
  std::string step;
  if (initial.kind != MirStmtKind::Store || !initial.address ||
      !isLoadOf(initial.expr.get(), induction) ||
      !continuousVectorAddress(*initial.address, induction) || !overrideStore ||
      overrideStore->kind != MirStmtKind::Store || !overrideStore->address ||
      !sameVectorAddress(*initial.address, *overrideStore->address) ||
      !overrideStore->expr || !isScalarConst(*overrideStore->expr) ||
      !matchPeriodicIotaCondition(overrideIf.condition.get(), induction, period) ||
      update.kind != MirStmtKind::Store ||
      !isScalarAddressOf(update.address.get(), induction) ||
      !matchStepExpr(update.expr.get(), induction, step) || step != "1") {
    return false;
  }

  MirStmtPtr vector = std::make_unique<MirStmt>();
  vector->kind = MirStmtKind::VectorFill;
  vector->loc = loop->loc;
  vector->address = vectorBaseAddress(*initial.address);
  vector->condition = cloneMirExpr(*overrideStore->expr);
  vector->secondaryExpr = makeIntConst(loop->loc, period);
  vector->expr = cloneMirExpr(*loop->condition->operands[1]);
  vector->metadata["induction"] = induction;
  vector->metadata["mode"] = "periodic-iota";
  vector->metadata["vector_width"] = "8";
  loop = std::move(vector);
  return true;
}

bool vectorizeFillStmt(MirStmtPtr& stmt) {
  if (!stmt) return false;
  bool changed = false;
  if (stmt->thenStmt) changed |= vectorizeFillStmt(stmt->thenStmt);
  if (stmt->elseStmt) changed |= vectorizeFillStmt(stmt->elseStmt);
  if (stmt->body) changed |= vectorizeFillStmt(stmt->body);
  for (MirStmtPtr& child : stmt->statements) changed |= vectorizeFillStmt(child);
  changed |= tryVectorizePeriodicIotaFill(stmt);
  changed |= tryVectorizeFill(stmt);
  return changed;
}

class VectorizeFillPass final : public MirPass {
 public:
  std::string name() const override { return "vectorize-fill"; }
  bool run(MirModule& module) override {
    bool changed = false;
    for (MirFunction& function : module.functions) changed |= vectorizeFillStmt(function.body);
    return changed;
  }
};

bool partiallyUnrollStmt(MirStmt& stmt);

bool partiallyUnrollChildren(MirStmt& stmt) {
  bool changed = false;
  if (stmt.thenStmt) changed |= partiallyUnrollStmt(*stmt.thenStmt);
  if (stmt.elseStmt) changed |= partiallyUnrollStmt(*stmt.elseStmt);
  if (stmt.body) changed |= partiallyUnrollStmt(*stmt.body);
  for (MirStmtPtr& child : stmt.statements) {
    changed |= partiallyUnrollStmt(*child);
  }
  return changed;
}

bool exprContainsIntegerDivision(const MirExpr* expr) {
  if (!expr) return false;
  if (expr->kind == MirExprKind::Binary && expr->op == "/" &&
      expr->type.scalar == ScalarKind::Int) {
    return true;
  }
  if (expr->address) {
    for (const MirExprPtr& index : expr->address->indices) {
      if (exprContainsIntegerDivision(index.get())) return true;
    }
  }
  for (const MirExprPtr& operand : expr->operands) {
    if (exprContainsIntegerDivision(operand.get())) return true;
  }
  return false;
}

bool stmtContainsIntegerDivision(const MirStmt& stmt) {
  if (exprContainsIntegerDivision(stmt.expr.get()) ||
      exprContainsIntegerDivision(stmt.secondaryExpr.get()) ||
      exprContainsIntegerDivision(stmt.condition.get())) {
    return true;
  }
  if (stmt.local.init && stmt.local.init->expr &&
      exprContainsIntegerDivision(stmt.local.init->expr.get())) {
    return true;
  }
  if (stmt.thenStmt && stmtContainsIntegerDivision(*stmt.thenStmt)) return true;
  if (stmt.elseStmt && stmtContainsIntegerDivision(*stmt.elseStmt)) return true;
  if (stmt.body && stmtContainsIntegerDivision(*stmt.body)) return true;
  for (const MirStmtPtr& child : stmt.statements) {
    if (stmtContainsIntegerDivision(*child)) return true;
  }
  return false;
}

bool exprContainsRuntimeIntegerDivision(const MirExpr* expr) {
  if (!expr) return false;
  if (expr->kind == MirExprKind::Binary && expr->op == "/" &&
      expr->type.scalar == ScalarKind::Int && expr->operands.size() == 2 &&
      !isScalarConst(*expr->operands[1])) {
    return true;
  }
  if (expr->address) {
    for (const MirExprPtr& index : expr->address->indices) {
      if (exprContainsRuntimeIntegerDivision(index.get())) return true;
    }
  }
  for (const MirExprPtr& operand : expr->operands) {
    if (exprContainsRuntimeIntegerDivision(operand.get())) return true;
  }
  return false;
}

bool stmtContainsRuntimeIntegerDivision(const MirStmt& stmt) {
  if (exprContainsRuntimeIntegerDivision(stmt.expr.get()) ||
      exprContainsRuntimeIntegerDivision(stmt.secondaryExpr.get()) ||
      exprContainsRuntimeIntegerDivision(stmt.condition.get())) {
    return true;
  }
  if (stmt.local.init && stmt.local.init->expr &&
      exprContainsRuntimeIntegerDivision(stmt.local.init->expr.get())) {
    return true;
  }
  if (stmt.thenStmt && stmtContainsRuntimeIntegerDivision(*stmt.thenStmt)) return true;
  if (stmt.elseStmt && stmtContainsRuntimeIntegerDivision(*stmt.elseStmt)) return true;
  if (stmt.body && stmtContainsRuntimeIntegerDivision(*stmt.body)) return true;
  for (const MirStmtPtr& child : stmt.statements) {
    if (stmtContainsRuntimeIntegerDivision(*child)) return true;
  }
  return false;
}

bool stmtContainsLoop(const MirStmt& stmt) {
  if (stmt.kind == MirStmtKind::While) return true;
  if (stmt.thenStmt && stmtContainsLoop(*stmt.thenStmt)) return true;
  if (stmt.elseStmt && stmtContainsLoop(*stmt.elseStmt)) return true;
  if (stmt.body && stmtContainsLoop(*stmt.body)) return true;
  for (const MirStmtPtr& child : stmt.statements) {
    if (stmtContainsLoop(*child)) return true;
  }
  return false;
}

bool tryMainTailUnrollDivisionLoop(MirStmt& stmt) {
  if (stmtContainsLoop(*stmt.body) || !stmtContainsIntegerDivision(*stmt.body) ||
      stmt.metadata["bound_op"] != "<" || stmt.metadata["step"] != "1" ||
      !stmt.condition || stmt.condition->kind != MirExprKind::Binary ||
      stmt.condition->op != "<" || stmt.condition->operands.size() != 2) {
    return false;
  }
  const std::string induction = stmt.metadata["induction"];
  if (!isLoadOf(stmt.condition->operands[0].get(), induction)) return false;
  std::int64_t lower = 0;
  if (!parseExactInt(stmt.metadata["lower"], lower) || lower < 0) return false;

  auto mainLoop = std::make_unique<MirStmt>(std::move(stmt));
  MirStmtPtr tailLoop = cloneMirStmt(*mainLoop);
  MirStmtPtr first = std::move(mainLoop->body);
  MirStmtPtr second = cloneMirStmt(*first);
  MirStmtPtr third = cloneMirStmt(*first);
  MirStmtPtr fourth = cloneMirStmt(*first);
  first->metadata["partial_unroll_iteration"] = "0";
  second->metadata["partial_unroll_iteration"] = "1";
  third->metadata["partial_unroll_iteration"] = "2";
  fourth->metadata["partial_unroll_iteration"] = "3";
  mainLoop->body = std::make_unique<MirStmt>();
  mainLoop->body->kind = MirStmtKind::Block;
  mainLoop->body->loc = mainLoop->loc;
  mainLoop->body->statements.push_back(std::move(first));
  mainLoop->body->statements.push_back(std::move(second));
  mainLoop->body->statements.push_back(std::move(third));
  mainLoop->body->statements.push_back(std::move(fourth));

  MirExprPtr originalCondition = cloneMirExpr(*mainLoop->condition);
  MirExprPtr remaining = makeBinaryExpr(
      mainLoop->loc, "-", cloneMirExpr(*mainLoop->condition->operands[1]),
      makeScalarLoad(mainLoop->loc, induction, Type::intType()));
  MirExprPtr fourAvailable = makeBinaryExpr(
      mainLoop->loc, ">=", std::move(remaining), makeIntConst(mainLoop->loc, 4));
  mainLoop->condition = makeBinaryExpr(mainLoop->loc, "&&", std::move(originalCondition),
                                       std::move(fourAvailable));
  mainLoop->metadata["partial_unroll"] = "4-division-main";
  tailLoop->metadata["partial_unroll"] = "4-division-tail";

  MirStmt replacement;
  replacement.kind = MirStmtKind::Block;
  replacement.loc = mainLoop->loc;
  replacement.metadata["partial_unroll"] = "4-division-main-tail";
  replacement.statements.push_back(std::move(mainLoop));
  replacement.statements.push_back(std::move(tailLoop));
  stmt = std::move(replacement);
  return true;
}

MirStmtPtr makePartialUnrollGuard(const MirStmt& loop) {
  auto inverted = std::make_unique<MirExpr>();
  inverted->kind = MirExprKind::Unary;
  inverted->loc = loop.condition->loc;
  inverted->type = Type::intType();
  inverted->op = "!";
  inverted->operands.push_back(cloneMirExpr(*loop.condition));

  auto stop = std::make_unique<MirStmt>();
  stop->kind = MirStmtKind::Break;
  stop->loc = loop.loc;
  auto guard = std::make_unique<MirStmt>();
  guard->kind = MirStmtKind::If;
  guard->loc = loop.loc;
  guard->condition = std::move(inverted);
  guard->thenStmt = std::move(stop);
  guard->metadata["partial_unroll_guard"] = "true";
  return guard;
}

void countInductionIndexedLoads(const MirExpr* expr, const std::string& induction,
                                std::size_t& count) {
  if (!expr) return;
  if (expr->kind == MirExprKind::Load && expr->address &&
      !expr->address->indices.empty()) {
    for (const MirExprPtr& index : expr->address->indices) {
      if (exprReadsName(index.get(), induction)) {
        ++count;
        break;
      }
    }
  }
  if (expr->address) {
    for (const MirExprPtr& index : expr->address->indices) {
      countInductionIndexedLoads(index.get(), induction, count);
    }
  }
  for (const MirExprPtr& operand : expr->operands) {
    countInductionIndexedLoads(operand.get(), induction, count);
  }
}

bool analyzeOrderedRecurrenceBody(const MirStmt& stmt, const std::string& induction,
                                  std::size_t& indexedLoads) {
  if ((stmt.kind == MirStmtKind::Store && stmt.address &&
       !stmt.address->indices.empty()) ||
      stmt.kind == MirStmtKind::VectorMulAdd || stmt.kind == MirStmtKind::VectorFill ||
      stmt.kind == MirStmtKind::VectorAxpy || stmt.kind == MirStmtKind::VectorDivAdd ||
      stmt.kind == MirStmtKind::ParallelFor) {
    return false;
  }
  if (stmt.local.init && stmt.local.init->expr) {
    countInductionIndexedLoads(stmt.local.init->expr.get(), induction, indexedLoads);
  }
  countInductionIndexedLoads(stmt.expr.get(), induction, indexedLoads);
  countInductionIndexedLoads(stmt.secondaryExpr.get(), induction, indexedLoads);
  countInductionIndexedLoads(stmt.condition.get(), induction, indexedLoads);
  for (const MirExprPtr& operand : stmt.operands) {
    countInductionIndexedLoads(operand.get(), induction, indexedLoads);
  }
  if (stmt.thenStmt &&
      !analyzeOrderedRecurrenceBody(*stmt.thenStmt, induction, indexedLoads)) {
    return false;
  }
  if (stmt.elseStmt &&
      !analyzeOrderedRecurrenceBody(*stmt.elseStmt, induction, indexedLoads)) {
    return false;
  }
  if (stmt.body && !analyzeOrderedRecurrenceBody(*stmt.body, induction, indexedLoads)) {
    return false;
  }
  for (const MirStmtPtr& child : stmt.statements) {
    if (!analyzeOrderedRecurrenceBody(*child, induction, indexedLoads)) return false;
  }
  return true;
}

bool hasConditionalReplacementStore(const MirStmt& stmt, const std::string& accumulator,
                                    bool conditionReadsAccumulator) {
  if (stmt.kind == MirStmtKind::Store &&
      isScalarAddressOf(stmt.address.get(), accumulator)) {
    return conditionReadsAccumulator && stmt.expr &&
           !exprReadsName(stmt.expr.get(), accumulator);
  }
  bool found = false;
  if (stmt.kind == MirStmtKind::If && stmt.condition) {
    conditionReadsAccumulator |= exprReadsName(stmt.condition.get(), accumulator);
  }
  if (stmt.thenStmt) {
    found |= hasConditionalReplacementStore(*stmt.thenStmt, accumulator,
                                            conditionReadsAccumulator);
  }
  if (stmt.elseStmt) {
    found |= hasConditionalReplacementStore(*stmt.elseStmt, accumulator,
                                            conditionReadsAccumulator);
  }
  if (stmt.body) {
    found |= hasConditionalReplacementStore(*stmt.body, accumulator,
                                            conditionReadsAccumulator);
  }
  for (const MirStmtPtr& child : stmt.statements) {
    found |= hasConditionalReplacementStore(*child, accumulator,
                                            conditionReadsAccumulator);
  }
  return found;
}

bool tryMainTailUnrollOrderedRecurrenceLoop(
    MirStmt& stmt, const std::set<std::string>& promotedMemoryCells) {
  if (stmt.metadata["bound_op"] != "<" || stmt.metadata["step"] != "1" ||
      !stmt.condition || stmt.condition->kind != MirExprKind::Binary ||
      stmt.condition->op != "<" || stmt.condition->operands.size() != 2) {
    return false;
  }
  const std::string induction = stmt.metadata["induction"];
  if (!isLoadOf(stmt.condition->operands[0].get(), induction)) return false;

  std::set<std::string> reads;
  std::set<std::string> writes;
  collectStmtReadsWrites(*stmt.body, reads, writes);
  writes.erase(induction);
  if (writes.size() != 1 || reads.find(*writes.begin()) == reads.end() ||
      promotedMemoryCells.find(*writes.begin()) == promotedMemoryCells.end() ||
      scalarStoreCount(*stmt.body, *writes.begin()) != 1 ||
      !hasConditionalReplacementStore(*stmt.body, *writes.begin(), false)) {
    return false;
  }

  std::size_t indexedLoads = 0;
  if (!analyzeOrderedRecurrenceBody(*stmt.body, induction, indexedLoads) ||
      indexedLoads < 2) {
    return false;
  }

  auto mainLoop = std::make_unique<MirStmt>(std::move(stmt));
  MirStmtPtr tailLoop = cloneMirStmt(*mainLoop);
  MirStmtPtr first = std::move(mainLoop->body);
  MirStmtPtr second = cloneMirStmt(*first);
  first->metadata["partial_unroll_iteration"] = "0";
  second->metadata["partial_unroll_iteration"] = "1";
  mainLoop->body = std::make_unique<MirStmt>();
  mainLoop->body->kind = MirStmtKind::Block;
  mainLoop->body->loc = mainLoop->loc;
  mainLoop->body->statements.push_back(std::move(first));
  mainLoop->body->statements.push_back(std::move(second));

  MirExprPtr originalCondition = cloneMirExpr(*mainLoop->condition);
  MirExprPtr nextInduction = makeBinaryExpr(
      mainLoop->loc, "+", makeScalarLoad(mainLoop->loc, induction, Type::intType()),
      makeIntConst(mainLoop->loc, 1));
  MirExprPtr nextAvailable =
      makeBinaryExpr(mainLoop->loc, "<", std::move(nextInduction),
                     cloneMirExpr(*mainLoop->condition->operands[1]));
  mainLoop->condition = makeBinaryExpr(mainLoop->loc, "&&", std::move(originalCondition),
                                       std::move(nextAvailable));
  mainLoop->metadata["partial_unroll"] = "2-ordered-recurrence-main";
  tailLoop->metadata["partial_unroll"] = "2-ordered-recurrence-tail";

  MirStmt replacement;
  replacement.kind = MirStmtKind::Block;
  replacement.loc = mainLoop->loc;
  replacement.metadata["partial_unroll"] = "2-ordered-recurrence-main-tail";
  replacement.statements.push_back(std::move(mainLoop));
  replacement.statements.push_back(std::move(tailLoop));
  stmt = std::move(replacement);
  return true;
}

bool tryGuardedPartialUnrollDivisionLoop(MirStmt& stmt) {
  if (stmtContainsLoop(*stmt.body) || !stmtContainsIntegerDivision(*stmt.body) ||
      (stmt.metadata["canonical"] == "true" && stmt.metadata["step"] != "1")) {
    return false;
  }
  MirStmtPtr first = std::move(stmt.body);
  MirStmtPtr second = cloneMirStmt(*first);
  MirStmtPtr third = cloneMirStmt(*first);
  MirStmtPtr fourth = cloneMirStmt(*first);
  first->metadata["partial_unroll_iteration"] = "0";
  second->metadata["partial_unroll_iteration"] = "1";
  third->metadata["partial_unroll_iteration"] = "2";
  fourth->metadata["partial_unroll_iteration"] = "3";
  stmt.body = std::make_unique<MirStmt>();
  stmt.body->kind = MirStmtKind::Block;
  stmt.body->loc = stmt.loc;
  stmt.body->statements.push_back(std::move(first));
  stmt.body->statements.push_back(makePartialUnrollGuard(stmt));
  stmt.body->statements.push_back(std::move(second));
  stmt.body->statements.push_back(makePartialUnrollGuard(stmt));
  stmt.body->statements.push_back(std::move(third));
  stmt.body->statements.push_back(makePartialUnrollGuard(stmt));
  stmt.body->statements.push_back(std::move(fourth));
  stmt.metadata["partial_unroll"] = "4-division";
  return true;
}

void collectPromotedMemoryCellLocals(const MirStmt& stmt,
                                     std::set<std::string>& promotedMemoryCells) {
  if (stmt.kind == MirStmtKind::Local &&
      stmt.local.metadata.find("promoted_memory_cell") != stmt.local.metadata.end()) {
    promotedMemoryCells.insert(stmt.local.name);
  }
  if (stmt.thenStmt) collectPromotedMemoryCellLocals(*stmt.thenStmt, promotedMemoryCells);
  if (stmt.elseStmt) collectPromotedMemoryCellLocals(*stmt.elseStmt, promotedMemoryCells);
  if (stmt.body) collectPromotedMemoryCellLocals(*stmt.body, promotedMemoryCells);
  for (const MirStmtPtr& child : stmt.statements) {
    collectPromotedMemoryCellLocals(*child, promotedMemoryCells);
  }
}

bool unrollOrderedRecurrenceStmt(MirStmt& stmt,
                                 const std::set<std::string>& promotedMemoryCells) {
  bool changed = false;
  if (stmt.thenStmt) {
    changed |= unrollOrderedRecurrenceStmt(*stmt.thenStmt, promotedMemoryCells);
  }
  if (stmt.elseStmt) {
    changed |= unrollOrderedRecurrenceStmt(*stmt.elseStmt, promotedMemoryCells);
  }
  if (stmt.body) changed |= unrollOrderedRecurrenceStmt(*stmt.body, promotedMemoryCells);
  for (MirStmtPtr& child : stmt.statements) {
    changed |= unrollOrderedRecurrenceStmt(*child, promotedMemoryCells);
  }
  if (stmt.kind != MirStmtKind::While || !stmt.body ||
      stmt.body->kind != MirStmtKind::Block || stmt.metadata["canonical"] != "true" ||
      !stmt.metadata["partial_unroll"].empty() || stmtHasBreakOrContinue(*stmt.body) ||
      stmtHasCall(*stmt.body) || stmtContainsLoop(*stmt.body) ||
      statementCost(*stmt.body) > 32) {
    return changed;
  }
  const std::string induction = stmt.metadata["induction"];
  if (induction.empty() || scalarStoreCount(*stmt.body, induction) != 1 ||
      !stmt.condition || exprHasSideEffects(*stmt.condition) ||
      stmtContainsIntegerDivision(*stmt.body)) {
    return changed;
  }
  return tryMainTailUnrollOrderedRecurrenceLoop(stmt, promotedMemoryCells) || changed;
}

class OrderedRecurrenceUnrollPass final : public MirPass {
 public:
  std::string name() const override { return "ordered-recurrence-unroll"; }
  bool run(MirModule& module) override {
    bool changed = false;
    for (MirFunction& function : module.functions) {
      if (!function.body) continue;
      std::set<std::string> promotedMemoryCells;
      collectPromotedMemoryCellLocals(*function.body, promotedMemoryCells);
      changed |= unrollOrderedRecurrenceStmt(*function.body, promotedMemoryCells);
    }
    return changed;
  }
};

bool partiallyUnrollStmt(MirStmt& stmt) {
  bool changed = partiallyUnrollChildren(stmt);
  if (stmt.kind != MirStmtKind::While || !stmt.body ||
      stmt.body->kind != MirStmtKind::Block || stmt.metadata["canonical"] != "true" ||
      !stmt.metadata["partial_unroll"].empty() || stmtHasBreakOrContinue(*stmt.body) ||
      stmtHasCall(*stmt.body) || statementCost(*stmt.body) > 96) {
    return changed;
  }
  const std::string induction = stmt.metadata["induction"];
  if (induction.empty() || scalarStoreCount(*stmt.body, induction) != 1 || !stmt.condition ||
      exprHasSideEffects(*stmt.condition)) {
    return changed;
  }
  if (stmtContainsRuntimeIntegerDivision(*stmt.body)) {
    return tryMainTailUnrollDivisionLoop(stmt) || changed;
  }
  if (stmtContainsIntegerDivision(*stmt.body)) {
    return tryGuardedPartialUnrollDivisionLoop(stmt) || changed;
  }
  return changed;
}

class PartialUnrollPass final : public MirPass {
 public:
  std::string name() const override { return "partial-unroll"; }
  bool run(MirModule& module) override {
    bool changed = false;
    for (MirFunction& function : module.functions) {
      if (function.body) changed |= partiallyUnrollStmt(*function.body);
    }
    return changed;
  }
};

void substituteScalarExpressions(
    MirStmt& stmt, const std::unordered_map<std::string, MirExprPtr>& replacements) {
  if (stmt.local.init && stmt.local.init->expr) {
    stmt.local.init->expr = substituteExpr(*stmt.local.init->expr, replacements);
  }
  if (stmt.address) {
    for (MirExprPtr& index : stmt.address->indices) {
      index = substituteExpr(*index, replacements);
    }
  }
  if (stmt.expr) stmt.expr = substituteExpr(*stmt.expr, replacements);
  if (stmt.secondaryExpr) {
    stmt.secondaryExpr = substituteExpr(*stmt.secondaryExpr, replacements);
  }
  if (stmt.condition) stmt.condition = substituteExpr(*stmt.condition, replacements);
  if (stmt.thenStmt) substituteScalarExpressions(*stmt.thenStmt, replacements);
  if (stmt.elseStmt) substituteScalarExpressions(*stmt.elseStmt, replacements);
  if (stmt.body) substituteScalarExpressions(*stmt.body, replacements);
  for (MirStmtPtr& child : stmt.statements) {
    substituteScalarExpressions(*child, replacements);
  }
}

void collectLoadAddresses(const MirExpr* expr, std::vector<const MirAddress*>& addresses) {
  if (!expr) return;
  if (expr->kind == MirExprKind::Load && expr->address && !expr->address->indices.empty()) {
    addresses.push_back(expr->address.get());
  }
  if (expr->address) {
    for (const MirExprPtr& index : expr->address->indices) {
      collectLoadAddresses(index.get(), addresses);
    }
  }
  for (const MirExprPtr& operand : expr->operands) {
    collectLoadAddresses(operand.get(), addresses);
  }
}

bool jamAccessDisjoint(const MirAddress& load, const MirAddress& output,
                       const std::string& outer, const std::string& inner,
                       const std::string& innerUpper) {
  if (load.name != output.name) return true;
  if (load.indices.size() != output.indices.size()) return false;
  for (std::size_t dimension = 0; dimension < load.indices.size(); ++dimension) {
    const std::string* loadName = scalarLoadName(load.indices[dimension].get());
    const std::string* outputName = scalarLoadName(output.indices[dimension].get());
    if (!loadName || *loadName != inner) continue;
    if ((outputName && *outputName == outer) ||
        exprSummary(*output.indices[dimension]) == innerUpper) {
      return true;
    }
  }
  return false;
}

bool tryUnrollAndJamReduction(MirStmt& outer, std::set<std::string>& usedNames,
                              std::size_t& nextId) {
  if (outer.kind != MirStmtKind::While || outer.metadata["canonical"] != "true" ||
      outer.metadata["step"] != "1" || outer.metadata["bound_op"] != "<" ||
      !outer.condition || outer.condition->kind != MirExprKind::Binary ||
      outer.condition->op != "<" || outer.condition->operands.size() != 2 ||
      !outer.body || outer.body->kind != MirStmtKind::Block ||
      outer.body->statements.size() != 5 || stmtHasCall(*outer.body) ||
      stmtHasBreakOrContinue(*outer.body)) {
    return false;
  }
  const std::string outerName = outer.metadata["induction"];
  MirStmt& accumulatorInit = *outer.body->statements[0];
  MirStmt& innerInit = *outer.body->statements[1];
  MirStmt& inner = *outer.body->statements[2];
  MirStmt& output = *outer.body->statements[3];
  MirStmt& outerUpdate = *outer.body->statements[4];
  if (accumulatorInit.kind != MirStmtKind::Store || !accumulatorInit.address ||
      !accumulatorInit.address->indices.empty() || !accumulatorInit.expr ||
      accumulatorInit.address->type.scalar != ScalarKind::Int ||
      innerInit.kind != MirStmtKind::Store || !innerInit.address ||
      !innerInit.address->indices.empty() || !innerInit.expr ||
      inner.kind != MirStmtKind::While || inner.metadata["canonical"] != "true" ||
      inner.metadata["step"] != "1" || inner.metadata["bound_op"] != "<" ||
      !inner.body || inner.body->kind != MirStmtKind::Block ||
      inner.body->statements.size() != 2 || output.kind != MirStmtKind::Store ||
      !output.address || output.address->indices.empty() || !output.expr ||
      outerUpdate.kind != MirStmtKind::Store ||
      !isScalarAddressOf(outerUpdate.address.get(), outerName)) {
    return false;
  }
  const std::string accumulator = accumulatorInit.address->name;
  const std::string innerName = inner.metadata["induction"];
  const std::string innerUpper = inner.metadata["upper"];
  if (innerName.empty() || innerInit.address->name != innerName ||
      outer.metadata["lower"] != innerUpper || exprReadsName(inner.condition.get(), outerName) ||
      !isLoadOf(output.expr.get(), accumulator)) {
    return false;
  }
  MirStmt& accumulatorUpdate = *inner.body->statements[0];
  MirStmt& innerUpdate = *inner.body->statements[1];
  if (accumulatorUpdate.kind != MirStmtKind::Store ||
      !isScalarAddressOf(accumulatorUpdate.address.get(), accumulator) ||
      !accumulatorUpdate.expr || scalarStoreCount(*inner.body, accumulator) != 1 ||
      !isScalarAddressOf(innerUpdate.address.get(), innerName) ||
      !exprReadsName(accumulatorUpdate.expr.get(), accumulator)) {
    return false;
  }
  std::vector<const MirAddress*> loads;
  std::vector<const MirAddress*> initialLoads;
  collectLoadAddresses(accumulatorInit.expr.get(), initialLoads);
  if (initialLoads.size() != 1 ||
      !sameVectorAddress(*initialLoads.front(), *output.address)) {
    return false;
  }
  collectLoadAddresses(accumulatorUpdate.expr.get(), loads);
  for (const MirAddress* load : loads) {
    if (!jamAccessDisjoint(*load, *output.address, outerName, innerName, innerUpper)) {
      return false;
    }
  }
  bool outputUsesOuter = false;
  for (const MirExprPtr& index : output.address->indices) {
    const std::string* indexName = scalarLoadName(index.get());
    outputUsesOuter |= indexName && *indexName == outerName;
  }
  if (!outputUsesOuter) return false;

  std::string secondAccumulator;
  do {
    secondAccumulator = "__mc_jam_acc_" + std::to_string(nextId++);
  } while (usedNames.find(secondAccumulator) != usedNames.end());
  usedNames.insert(secondAccumulator);
  SourceLocation loc = outer.loc;
  MirExprPtr nextOuter = makeBinaryExpr(
      loc, "+", makeScalarLoad(loc, outerName, Type::intType()), makeIntConst(loc, 1));
  std::unordered_map<std::string, MirExprPtr> outerReplacement;
  outerReplacement[outerName] = cloneMirExpr(*nextOuter);
  std::unordered_map<std::string, MirExprPtr> secondReplacement;
  secondReplacement[outerName] = cloneMirExpr(*nextOuter);
  secondReplacement[accumulator] =
      makeScalarLoad(loc, secondAccumulator, Type::intType());

  MirStmtPtr tail = cloneMirStmt(outer);
  auto mainLoop = std::make_unique<MirStmt>(std::move(outer));
  std::vector<MirStmtPtr>& statements = mainLoop->body->statements;
  MirStmtPtr firstInit = std::move(statements[0]);
  MirStmtPtr sharedInnerInit = std::move(statements[1]);
  MirStmtPtr jammedInner = std::move(statements[2]);
  MirStmtPtr firstOutput = std::move(statements[3]);

  auto secondInit = std::make_unique<MirStmt>();
  secondInit->kind = MirStmtKind::Local;
  secondInit->loc = loc;
  secondInit->local.loc = loc;
  secondInit->local.name = secondAccumulator;
  secondInit->local.type = Type::intType();
  secondInit->local.init = std::make_unique<MirInit>();
  secondInit->local.init->kind = MirInitKind::Expr;
  secondInit->local.init->loc = accumulatorInit.loc;
  secondInit->local.init->expr = substituteExpr(*accumulatorInit.expr, outerReplacement);

  MirStmtPtr secondUpdate = cloneMirStmt(*jammedInner->body->statements[0]);
  secondUpdate->address->name = secondAccumulator;
  substituteScalarExpressions(*secondUpdate, secondReplacement);
  jammedInner->body->statements.insert(jammedInner->body->statements.begin() + 1,
                                       std::move(secondUpdate));

  MirStmtPtr secondOutput = cloneMirStmt(*firstOutput);
  substituteScalarExpressions(*secondOutput, secondReplacement);
  auto updateByTwo = makeScalarStore(
      loc, outerName, Type::intType(),
      makeBinaryExpr(loc, "+", makeScalarLoad(loc, outerName, Type::intType()),
                     makeIntConst(loc, 2)));

  statements.clear();
  statements.push_back(std::move(firstInit));
  statements.push_back(std::move(secondInit));
  statements.push_back(std::move(sharedInnerInit));
  statements.push_back(std::move(jammedInner));
  statements.push_back(std::move(firstOutput));
  statements.push_back(std::move(secondOutput));
  statements.push_back(std::move(updateByTwo));
  mainLoop->condition = makeBinaryExpr(
      loc, "<", std::move(nextOuter), cloneMirExpr(*mainLoop->condition->operands[1]));
  mainLoop->metadata["unroll_jam"] = "2-main";
  tail->metadata["unroll_jam"] = "2-tail";

  MirStmt replacement;
  replacement.kind = MirStmtKind::Block;
  replacement.loc = loc;
  replacement.metadata["unroll_jam"] = "2-main-tail";
  replacement.statements.push_back(std::move(mainLoop));
  replacement.statements.push_back(std::move(tail));
  outer = std::move(replacement);
  return true;
}

bool unrollAndJamStmt(MirStmt& stmt, std::set<std::string>& usedNames,
                      std::size_t& nextId) {
  bool changed = false;
  if (stmt.thenStmt) changed |= unrollAndJamStmt(*stmt.thenStmt, usedNames, nextId);
  if (stmt.elseStmt) changed |= unrollAndJamStmt(*stmt.elseStmt, usedNames, nextId);
  if (stmt.body) changed |= unrollAndJamStmt(*stmt.body, usedNames, nextId);
  for (MirStmtPtr& child : stmt.statements) {
    changed |= unrollAndJamStmt(*child, usedNames, nextId);
  }
  changed |= tryUnrollAndJamReduction(stmt, usedNames, nextId);
  return changed;
}

class UnrollAndJamPass final : public MirPass {
 public:
  std::string name() const override { return "unroll-and-jam"; }
  bool run(MirModule& module) override {
    bool changed = false;
    for (MirFunction& function : module.functions) {
      if (!function.body) continue;
      std::set<std::string> usedNames;
      collectFunctionLocalNames(*function.body, usedNames);
      for (const ParameterInfo& parameter : function.params) usedNames.insert(parameter.name);
      std::size_t nextId = 0;
      changed |= unrollAndJamStmt(*function.body, usedNames, nextId);
    }
    return changed;
  }
};

struct ParallelAccess {
  const MirAddress* address = nullptr;
  bool write = false;
};

struct ParallelScalarUse {
  std::set<std::string> reads;
  std::set<std::string> writes;
  std::unordered_map<std::string, std::string> reductions;
  std::unordered_map<std::string, std::int64_t> reductionModuli;
  std::unordered_map<std::string, bool> nonnegativeModularContribution;
  std::unordered_map<std::string, std::size_t> storeCounts;
  std::unordered_map<std::string, std::size_t> reductionCounts;
  bool invalidReduction = false;
};

void collectParallelScalarReads(const MirExpr* expr, std::set<std::string>& reads) {
  if (!expr) return;
  if (expr->kind == MirExprKind::Load && expr->address && expr->address->indices.empty()) {
    reads.insert(expr->address->name);
  }
  if (expr->address) {
    for (const MirExprPtr& index : expr->address->indices) {
      collectParallelScalarReads(index.get(), reads);
    }
  }
  for (const MirExprPtr& operand : expr->operands) {
    collectParallelScalarReads(operand.get(), reads);
  }
}

bool matchWrappingReduction(const MirStmt& stmt, std::string& name, std::string& op) {
  if (stmt.kind != MirStmtKind::Store || !stmt.address || !stmt.address->indices.empty() ||
      !stmt.expr || stmt.expr->type.scalar != ScalarKind::Int ||
      stmt.expr->kind != MirExprKind::Binary || stmt.expr->operands.size() != 2) {
    return false;
  }
  if (stmt.expr->op != "+" && stmt.expr->op != "^" && stmt.expr->op != "|" &&
      stmt.expr->op != "&") {
    return false;
  }
  name = stmt.address->name;
  const MirExpr* contribution = nullptr;
  if (isLoadOf(stmt.expr->operands[0].get(), name)) {
    contribution = stmt.expr->operands[1].get();
  } else if (isLoadOf(stmt.expr->operands[1].get(), name)) {
    contribution = stmt.expr->operands[0].get();
  } else {
    return false;
  }
  if (!contribution || exprReadsName(contribution, name) || exprHasSideEffects(*contribution)) {
    return false;
  }
  op = stmt.expr->op;
  return true;
}

bool matchNonnegativeModularReduction(const MirStmt& stmt, std::string& name,
                                      std::int64_t& modulus) {
  if (stmt.kind != MirStmtKind::Store || !stmt.address || !stmt.address->indices.empty() ||
      !stmt.expr || stmt.expr->type.scalar != ScalarKind::Int ||
      stmt.expr->kind != MirExprKind::Binary || stmt.expr->op != "%" ||
      stmt.expr->operands.size() != 2 || !isScalarConst(*stmt.expr->operands[1])) {
    return false;
  }
  modulus = intValue(*stmt.expr->operands[1]);
  if (modulus <= 0 || modulus > std::numeric_limits<std::int32_t>::max() / 2) return false;
  name = stmt.address->name;
  const MirExpr& addition = *stmt.expr->operands[0];
  std::function<MirExprPtr(const MirExpr&, std::size_t&, bool&)> removeAccumulator =
      [&](const MirExpr& expr, std::size_t& occurrences, bool& valid) -> MirExprPtr {
    if (isLoadOf(&expr, name)) {
      ++occurrences;
      return nullptr;
    }
    if (expr.kind == MirExprKind::Binary && expr.op == "+" &&
        expr.operands.size() == 2) {
      MirExprPtr lhs = removeAccumulator(*expr.operands[0], occurrences, valid);
      MirExprPtr rhs = removeAccumulator(*expr.operands[1], occurrences, valid);
      if (!valid) return nullptr;
      if (!lhs) return rhs;
      if (!rhs) return lhs;
      return makeBinaryExpr(expr.loc, "+", std::move(lhs), std::move(rhs));
    }
    if (exprReadsName(&expr, name)) {
      valid = false;
      return nullptr;
    }
    return cloneMirExpr(expr);
  };
  std::size_t occurrences = 0;
  bool valid = true;
  MirExprPtr contribution = removeAccumulator(addition, occurrences, valid);
  return valid && occurrences == 1 && contribution &&
         !exprHasSideEffects(*contribution);
}

MirExprPtr modularReductionContribution(const MirStmt& stmt, const std::string& name,
                                        std::int64_t modulus) {
  std::string matchedName;
  std::int64_t matchedModulus = 0;
  if (!matchNonnegativeModularReduction(stmt, matchedName, matchedModulus) ||
      matchedName != name || matchedModulus != modulus) {
    return nullptr;
  }
  const MirExpr& addition = *stmt.expr->operands[0];
  std::function<MirExprPtr(const MirExpr&)> removeAccumulator =
      [&](const MirExpr& expr) -> MirExprPtr {
    if (isLoadOf(&expr, name)) return nullptr;
    if (expr.kind == MirExprKind::Binary && expr.op == "+" &&
        expr.operands.size() == 2) {
      MirExprPtr lhs = removeAccumulator(*expr.operands[0]);
      MirExprPtr rhs = removeAccumulator(*expr.operands[1]);
      if (!lhs) return rhs;
      if (!rhs) return lhs;
      return makeBinaryExpr(expr.loc, "+", std::move(lhs), std::move(rhs));
    }
    return cloneMirExpr(expr);
  };
  return removeAccumulator(addition);
}

bool integerExpressionRange(const MirExpr& expr, std::int64_t& lower,
                            std::int64_t& upper) {
  if (isScalarConst(expr)) {
    lower = upper = intValue(expr);
    return true;
  }
  if (expr.kind == MirExprKind::Select && expr.operands.size() == 3) {
    std::int64_t thenLower = 0;
    std::int64_t thenUpper = 0;
    std::int64_t elseLower = 0;
    std::int64_t elseUpper = 0;
    if (!integerExpressionRange(*expr.operands[1], thenLower, thenUpper) ||
        !integerExpressionRange(*expr.operands[2], elseLower, elseUpper)) {
      return false;
    }
    lower = std::min(thenLower, elseLower);
    upper = std::max(thenUpper, elseUpper);
    return true;
  }
  if (expr.kind != MirExprKind::Binary || expr.operands.size() != 2) return false;
  if (expr.op == "%" && isScalarConst(*expr.operands[1])) {
    std::int64_t modulus = std::abs(intValue(*expr.operands[1]));
    if (modulus == 0) return false;
    lower = -modulus + 1;
    upper = modulus - 1;
    return true;
  }
  if (expr.op != "+" && expr.op != "-") return false;
  std::int64_t lhsLower = 0;
  std::int64_t lhsUpper = 0;
  std::int64_t rhsLower = 0;
  std::int64_t rhsUpper = 0;
  if (!integerExpressionRange(*expr.operands[0], lhsLower, lhsUpper) ||
      !integerExpressionRange(*expr.operands[1], rhsLower, rhsUpper)) {
    return false;
  }
  lower = expr.op == "+" ? lhsLower + rhsLower : lhsLower - rhsUpper;
  upper = expr.op == "+" ? lhsUpper + rhsUpper : lhsUpper - rhsLower;
  return lower >= std::numeric_limits<std::int32_t>::min() &&
         upper <= std::numeric_limits<std::int32_t>::max();
}

void guardModularReductionStores(MirStmtPtr& stmt, const std::string& reduction,
                                 std::int64_t modulus, std::set<std::string>& usedNames,
                                 std::size_t& nextTemporary,
                                 bool useConditionalSubtract) {
  if (!stmt) return;
  MirExprPtr contribution = modularReductionContribution(*stmt, reduction, modulus);
  if (contribution) {
    SourceLocation loc = stmt->loc;
    std::string temporary;
    do {
      temporary = "__macrohard_modular_contribution_" +
                  std::to_string(nextTemporary++);
    } while (usedNames.find(temporary) != usedNames.end());
    usedNames.insert(temporary);

    MirStmtPtr original = std::move(stmt);
    MirExprPtr value = std::move(contribution);
    MirExprPtr sum = makeBinaryExpr(
        loc, "+", makeScalarLoad(loc, reduction, Type::intType()),
        makeScalarLoad(loc, temporary, Type::intType()));
    if (useConditionalSubtract) {
      auto reduced = std::make_unique<MirExpr>();
      reduced->kind = MirExprKind::Select;
      reduced->loc = loc;
      reduced->type = Type::intType();
      reduced->metadata["modular_add"] = "conditional_subtract";
      reduced->operands.push_back(makeBinaryExpr(
          loc, ">=", cloneMirExpr(*sum), makeIntConst(loc, modulus)));
      reduced->operands.push_back(makeBinaryExpr(
          loc, "-", cloneMirExpr(*sum), makeIntConst(loc, modulus)));
      reduced->operands.push_back(std::move(sum));
      original->expr = std::move(reduced);
    } else {
      original->expr->operands[0] = std::move(sum);
    }
    MirExprPtr invalid = makeBinaryExpr(
        loc, "||",
        makeBinaryExpr(loc, "<", makeScalarLoad(loc, reduction, Type::intType()),
                       makeIntConst(loc, 0)),
        makeBinaryExpr(
            loc, "||", makeBinaryExpr(loc, "<",
                                       makeScalarLoad(loc, temporary, Type::intType()),
                                       makeIntConst(loc, 0)),
            makeBinaryExpr(loc, ">=", makeScalarLoad(loc, temporary, Type::intType()),
                           makeIntConst(loc, modulus))));
    auto guarded = std::make_unique<MirStmt>();
    guarded->kind = MirStmtKind::If;
    guarded->loc = loc;
    guarded->condition = std::move(invalid);
    guarded->thenStmt = makeScalarStore(loc, reduction, Type::intType(),
                                        makeIntConst(loc, -1));
    guarded->elseStmt = std::move(original);
    guarded->metadata["modular_reduction_guard"] = "runtime_range";
    auto block = std::make_unique<MirStmt>();
    block->kind = MirStmtKind::Block;
    block->loc = loc;
    block->statements.push_back(makeInitializedScalarLocal(
        loc, temporary, Type::intType(), std::move(value)));
    block->statements.push_back(std::move(guarded));
    stmt = std::move(block);
    return;
  }
  guardModularReductionStores(stmt->thenStmt, reduction, modulus, usedNames, nextTemporary,
                              useConditionalSubtract);
  guardModularReductionStores(stmt->elseStmt, reduction, modulus, usedNames, nextTemporary,
                              useConditionalSubtract);
  guardModularReductionStores(stmt->body, reduction, modulus, usedNames, nextTemporary,
                              useConditionalSubtract);
  for (MirStmtPtr& child : stmt->statements) {
    guardModularReductionStores(child, reduction, modulus, usedNames, nextTemporary,
                                useConditionalSubtract);
  }
}

void collectParallelScalars(const MirStmt& stmt, ParallelScalarUse& scalars) {
  if (stmt.local.init && stmt.local.init->expr) {
    collectParallelScalarReads(stmt.local.init->expr.get(), scalars.reads);
  }
  collectParallelScalarReads(stmt.expr.get(), scalars.reads);
  collectParallelScalarReads(stmt.secondaryExpr.get(), scalars.reads);
  collectParallelScalarReads(stmt.condition.get(), scalars.reads);
  if (stmt.kind == MirStmtKind::Store && stmt.address && stmt.address->indices.empty()) {
    const std::string& name = stmt.address->name;
    scalars.writes.insert(name);
    ++scalars.storeCounts[name];
    std::string reductionName;
    std::string reductionOp;
    std::int64_t reductionModulus = 0;
    bool reduction = matchWrappingReduction(stmt, reductionName, reductionOp);
    if (!reduction && matchNonnegativeModularReduction(stmt, reductionName,
                                                       reductionModulus)) {
      reduction = true;
      reductionOp = "mod+";
    }
    if (reduction) {
      auto found = scalars.reductions.find(reductionName);
      if (found != scalars.reductions.end() && found->second != reductionOp) {
        scalars.invalidReduction = true;
      } else {
        scalars.reductions[reductionName] = reductionOp;
        if (reductionOp == "mod+") {
          scalars.reductionModuli[reductionName] = reductionModulus;
          MirExprPtr contribution =
              modularReductionContribution(stmt, reductionName, reductionModulus);
          std::int64_t lower = 0;
          std::int64_t upper = 0;
          bool safe = contribution && integerExpressionRange(*contribution, lower, upper) &&
                      lower >= 0 && upper < reductionModulus;
          auto prior = scalars.nonnegativeModularContribution.find(reductionName);
          scalars.nonnegativeModularContribution[reductionName] =
              safe && (prior == scalars.nonnegativeModularContribution.end() || prior->second);
        }
        ++scalars.reductionCounts[reductionName];
      }
    }
  }
  if (stmt.thenStmt) collectParallelScalars(*stmt.thenStmt, scalars);
  if (stmt.elseStmt) collectParallelScalars(*stmt.elseStmt, scalars);
  if (stmt.body) collectParallelScalars(*stmt.body, scalars);
  for (const MirStmtPtr& child : stmt.statements) collectParallelScalars(*child, scalars);
}

void collectExposedReads(const MirExpr* expr, const std::set<std::string>& assigned,
                         std::set<std::string>& exposed) {
  std::set<std::string> reads;
  collectParallelScalarReads(expr, reads);
  for (const std::string& read : reads) {
    if (assigned.find(read) == assigned.end()) exposed.insert(read);
  }
}

void analyzePrivateAssignments(const MirStmt& stmt, std::set<std::string>& assigned,
                               std::set<std::string>& exposed) {
  if (stmt.local.init && stmt.local.init->expr) {
    collectExposedReads(stmt.local.init->expr.get(), assigned, exposed);
  }
  collectExposedReads(stmt.expr.get(), assigned, exposed);
  collectExposedReads(stmt.secondaryExpr.get(), assigned, exposed);
  collectExposedReads(stmt.condition.get(), assigned, exposed);
  if (stmt.kind == MirStmtKind::Local) {
    if (stmt.local.init) assigned.insert(stmt.local.name);
    return;
  }
  if (stmt.kind == MirStmtKind::Store && stmt.address && stmt.address->indices.empty()) {
    assigned.insert(stmt.address->name);
    return;
  }
  if (stmt.kind == MirStmtKind::Block) {
    for (const MirStmtPtr& child : stmt.statements) {
      analyzePrivateAssignments(*child, assigned, exposed);
    }
    return;
  }
  if (stmt.kind == MirStmtKind::If) {
    std::set<std::string> thenAssigned = assigned;
    std::set<std::string> elseAssigned = assigned;
    if (stmt.thenStmt) analyzePrivateAssignments(*stmt.thenStmt, thenAssigned, exposed);
    if (stmt.elseStmt) {
      analyzePrivateAssignments(*stmt.elseStmt, elseAssigned, exposed);
    }
    std::set<std::string> intersection;
    std::set_intersection(thenAssigned.begin(), thenAssigned.end(), elseAssigned.begin(),
                          elseAssigned.end(), std::inserter(intersection, intersection.end()));
    assigned = std::move(intersection);
    return;
  }
  if (stmt.kind == MirStmtKind::While) {
    std::set<std::string> loopAssigned = assigned;
    if (stmt.body) analyzePrivateAssignments(*stmt.body, loopAssigned, exposed);
    return;
  }
  if (stmt.thenStmt) analyzePrivateAssignments(*stmt.thenStmt, assigned, exposed);
  if (stmt.elseStmt) analyzePrivateAssignments(*stmt.elseStmt, assigned, exposed);
  if (stmt.body) analyzePrivateAssignments(*stmt.body, assigned, exposed);
  for (const MirStmtPtr& child : stmt.statements) {
    analyzePrivateAssignments(*child, assigned, exposed);
  }
}

void collectParallelExprAccesses(const MirExpr& expr, std::vector<ParallelAccess>& accesses) {
  if ((expr.kind == MirExprKind::Load || expr.kind == MirExprKind::Address) && expr.address) {
    accesses.push_back({expr.address.get(), false});
  }
  if (expr.address) {
    for (const MirExprPtr& index : expr.address->indices) {
      collectParallelExprAccesses(*index, accesses);
    }
  }
  for (const MirExprPtr& operand : expr.operands) {
    collectParallelExprAccesses(*operand, accesses);
  }
}

bool collectParallelStmtAccesses(const MirStmt& stmt,
                                 std::vector<ParallelAccess>& accesses) {
  if (stmt.kind == MirStmtKind::VectorMulAdd) {
    if (!stmt.address || !stmt.sourceAddress || !stmt.coefficientAddress) return false;
    auto mode = stmt.metadata.find("mode");
    if (mode == stmt.metadata.end() ||
        mode->second != "conditional-dot-i32") {
      accesses.push_back({stmt.address.get(), true});
    }
    accesses.push_back({stmt.address.get(), false});
    accesses.push_back({stmt.sourceAddress.get(), false});
    accesses.push_back({stmt.coefficientAddress.get(), false});
    if (stmt.expr) collectParallelExprAccesses(*stmt.expr, accesses);
    if (stmt.condition) collectParallelExprAccesses(*stmt.condition, accesses);
    return true;
  }
  if (stmt.kind == MirStmtKind::VectorFill || stmt.kind == MirStmtKind::VectorAxpy ||
      stmt.kind == MirStmtKind::VectorDivAdd) {
    return false;
  }
  if (stmt.kind == MirStmtKind::Store) {
    if (!stmt.address) return false;
    if (!stmt.address->indices.empty()) {
      accesses.push_back({stmt.address.get(), true});
    }
  }
  if (stmt.local.init && stmt.local.init->expr) {
    collectParallelExprAccesses(*stmt.local.init->expr, accesses);
  }
  if (stmt.expr) collectParallelExprAccesses(*stmt.expr, accesses);
  if (stmt.condition) collectParallelExprAccesses(*stmt.condition, accesses);
  if (stmt.thenStmt && !collectParallelStmtAccesses(*stmt.thenStmt, accesses)) {
    return false;
  }
  if (stmt.elseStmt && !collectParallelStmtAccesses(*stmt.elseStmt, accesses)) {
    return false;
  }
  if (stmt.body && !collectParallelStmtAccesses(*stmt.body, accesses)) {
    return false;
  }
  for (const MirStmtPtr& child : stmt.statements) {
    if (!collectParallelStmtAccesses(*child, accesses)) return false;
  }
  return true;
}

bool affineInductionIndex(const MirExpr& expr, const std::string& induction,
                          std::int64_t& coefficient, std::int64_t& offset) {
  const std::string* loaded = scalarLoadName(&expr);
  if (loaded && *loaded == induction) {
    coefficient = 1;
    offset = 0;
    return true;
  }
  if (isScalarConst(expr)) {
    coefficient = 0;
    offset = intValue(expr);
    return true;
  }
  if (expr.kind != MirExprKind::Binary || expr.operands.size() != 2 ||
      (expr.op != "+" && expr.op != "-")) {
    return false;
  }
  std::int64_t lhsCoefficient = 0;
  std::int64_t lhsOffset = 0;
  std::int64_t rhsCoefficient = 0;
  std::int64_t rhsOffset = 0;
  if (!affineInductionIndex(*expr.operands[0], induction, lhsCoefficient, lhsOffset) ||
      !affineInductionIndex(*expr.operands[1], induction, rhsCoefficient, rhsOffset)) {
    return false;
  }
  coefficient = expr.op == "+" ? lhsCoefficient + rhsCoefficient
                                : lhsCoefficient - rhsCoefficient;
  offset = expr.op == "+" ? lhsOffset + rhsOffset : lhsOffset - rhsOffset;
  return coefficient >= -1 && coefficient <= 1;
}

std::string parallelAliasPair(std::string lhs, std::string rhs) {
  if (rhs < lhs) std::swap(lhs, rhs);
  return lhs + "\n" + rhs;
}

bool matchRowMajorIndex(const MirExpr& expr, const std::string& outer,
                        const std::string& inner, const std::string& stride) {
  if (expr.kind != MirExprKind::Binary || expr.op != "+" ||
      expr.operands.size() != 2) {
    return false;
  }
  auto matchesProduct = [&](const MirExpr& product) {
    if (product.kind != MirExprKind::Binary || product.op != "*" ||
        product.operands.size() != 2) {
      return false;
    }
    const std::string* lhs = scalarLoadName(product.operands[0].get());
    const std::string* rhs = scalarLoadName(product.operands[1].get());
    return (lhs && *lhs == outer && exprSummary(*product.operands[1]) == stride) ||
           (rhs && *rhs == outer && exprSummary(*product.operands[0]) == stride);
  };
  const std::string* lhs = scalarLoadName(expr.operands[0].get());
  const std::string* rhs = scalarLoadName(expr.operands[1].get());
  return (matchesProduct(*expr.operands[0]) && rhs && *rhs == inner) ||
         (matchesProduct(*expr.operands[1]) && lhs && *lhs == inner);
}

bool exprContainsAddress(const MirExpr* expr, const MirAddress* target);

bool addressContainsAddress(const MirAddress* address, const MirAddress* target) {
  if (!address) return false;
  if (address == target) return true;
  return std::any_of(address->indices.begin(), address->indices.end(),
                     [&](const MirExprPtr& index) {
                       return exprContainsAddress(index.get(), target);
                     });
}

bool exprContainsAddress(const MirExpr* expr, const MirAddress* target) {
  if (!expr) return false;
  if (addressContainsAddress(expr->address.get(), target)) return true;
  return std::any_of(expr->operands.begin(), expr->operands.end(),
                     [&](const MirExprPtr& operand) {
                       return exprContainsAddress(operand.get(), target);
                     });
}

bool initContainsAddress(const MirInit* init, const MirAddress* target) {
  if (!init) return false;
  if (exprContainsAddress(init->expr.get(), target)) return true;
  return std::any_of(init->children.begin(), init->children.end(),
                     [&](const MirInitPtr& child) {
                       return initContainsAddress(child.get(), target);
                     });
}

bool stmtContainsAddress(const MirStmt& stmt, const MirAddress* target) {
  if (addressContainsAddress(stmt.address.get(), target) ||
      addressContainsAddress(stmt.sourceAddress.get(), target) ||
      addressContainsAddress(stmt.coefficientAddress.get(), target) ||
      initContainsAddress(stmt.local.init.get(), target) ||
      exprContainsAddress(stmt.expr.get(), target) ||
      exprContainsAddress(stmt.secondaryExpr.get(), target) ||
      exprContainsAddress(stmt.condition.get(), target)) {
    return true;
  }
  for (const MirExprPtr& operand : stmt.operands) {
    if (exprContainsAddress(operand.get(), target)) return true;
  }
  if (stmt.thenStmt && stmtContainsAddress(*stmt.thenStmt, target)) return true;
  if (stmt.elseStmt && stmtContainsAddress(*stmt.elseStmt, target)) return true;
  if (stmt.body && stmtContainsAddress(*stmt.body, target)) return true;
  return std::any_of(stmt.statements.begin(), stmt.statements.end(),
                     [&](const MirStmtPtr& child) {
                       return stmtContainsAddress(*child, target);
                     });
}

bool addressUsesRowMajorPartition(const MirAddress& address, const std::string& outer,
                                  const MirStmt& stmt) {
  if (stmt.kind == MirStmtKind::While && stmt.metadata.find("canonical") != stmt.metadata.end() &&
      stmt.metadata.at("canonical") == "true" && stmt.metadata.at("lower") == "0" &&
      stmt.metadata.at("step") == "1" && stmt.metadata.at("bound_op") == "<" &&
      address.indices.size() == 1 && stmt.condition &&
      stmt.condition->kind == MirExprKind::Binary &&
      stmt.condition->operands.size() == 2) {
    const std::string inner = stmt.metadata.at("induction");
    const std::string stride = exprSummary(*stmt.condition->operands[1]);
    if (!inner.empty() && stmt.body && stmtContainsAddress(*stmt.body, &address) &&
        matchRowMajorIndex(*address.indices[0], outer, inner, stride)) {
      return true;
    }
  }
  if (stmt.thenStmt && addressUsesRowMajorPartition(address, outer, *stmt.thenStmt)) return true;
  if (stmt.elseStmt && addressUsesRowMajorPartition(address, outer, *stmt.elseStmt)) return true;
  if (stmt.body && addressUsesRowMajorPartition(address, outer, *stmt.body)) return true;
  for (const MirStmtPtr& child : stmt.statements) {
    if (addressUsesRowMajorPartition(address, outer, *child)) return true;
  }
  return false;
}

bool parallelMemoryIsPartitioned(const std::vector<ParallelAccess>& accesses,
                                 const std::string& induction,
                                 const std::set<std::string>& parameterArrays,
                                 const std::set<std::string>& distinctParameterPairs,
                                 const MirStmt* loopBody) {
  std::set<std::string> writtenBases;
  for (const ParallelAccess& access : accesses) {
    if (access.write && access.address) writtenBases.insert(access.address->name);
  }
  for (const std::string& written : writtenBases) {
    if (parameterArrays.find(written) == parameterArrays.end()) continue;
    for (const ParallelAccess& access : accesses) {
      if (access.address && access.address->name != written &&
          parameterArrays.find(access.address->name) != parameterArrays.end() &&
          distinctParameterPairs.find(parallelAliasPair(written, access.address->name)) ==
              distinctParameterPairs.end()) {
        return false;
      }
    }
  }
  for (const ParallelAccess& write : accesses) {
    if (!write.write || !write.address) continue;
    bool foundPartition = false;
    for (std::size_t dimension = 0; dimension < write.address->indices.size(); ++dimension) {
      std::int64_t expectedCoefficient = 0;
      std::int64_t expectedOffset = 0;
      if (!affineInductionIndex(*write.address->indices[dimension], induction,
                                expectedCoefficient, expectedOffset) ||
          expectedCoefficient == 0) {
        continue;
      }
      bool commonSlice = true;
      for (const ParallelAccess& other : accesses) {
        if (!other.address || other.address->name != write.address->name) continue;
        if (other.address->indices.size() != write.address->indices.size()) {
          commonSlice = false;
          break;
        }
        std::int64_t coefficient = 0;
        std::int64_t offset = 0;
        if (!affineInductionIndex(*other.address->indices[dimension], induction,
                                  coefficient, offset) ||
            coefficient != expectedCoefficient || offset != expectedOffset) {
          commonSlice = false;
          break;
        }
      }
      if (commonSlice) {
        foundPartition = true;
        break;
      }
    }
    if (!foundPartition && loopBody &&
        addressUsesRowMajorPartition(*write.address, induction, *loopBody)) {
      foundPartition = std::all_of(
          accesses.begin(), accesses.end(), [&](const ParallelAccess& other) {
            return !other.address || other.address->name != write.address->name ||
                   addressUsesRowMajorPartition(*other.address, induction, *loopBody);
          });
    }
    if (!foundPartition) return false;
  }
  return true;
}

std::string joinParallelNames(const std::set<std::string>& names) {
  std::string result;
  for (const std::string& name : names) {
    if (!result.empty()) result += ',';
    result += name;
  }
  return result;
}

void collectCallExpressions(const MirStmt& stmt, std::vector<const MirExpr*>& calls);

bool stmtCallsOnlyPureScalarFunctions(
    const MirStmt& stmt,
    const std::unordered_map<std::string, bool>& pureFunctions) {
  std::vector<const MirExpr*> calls;
  collectCallExpressions(stmt, calls);
  return std::all_of(calls.begin(), calls.end(), [&](const MirExpr* call) {
    auto found = pureFunctions.find(call->callee);
    return found != pureFunctions.end() && found->second;
  });
}

bool markParallelStmt(MirStmt& stmt, const std::set<std::string>& parameterArrays,
                      const std::set<std::string>& distinctParameterPairs,
                      const std::unordered_map<std::string, bool>& pureFunctions) {
  bool changed = false;
  if (stmt.kind == MirStmtKind::While) {
    auto canonicalAttr = stmt.metadata.find("canonical");
    bool canonical = canonicalAttr != stmt.metadata.end() && canonicalAttr->second == "true";
    std::string induction = stmt.metadata["induction"];
    std::set<std::string> locals;
    if (stmt.body) collectDeclaredNames(*stmt.body, locals);
    ParallelScalarUse scalars;
    if (stmt.body) collectParallelScalars(*stmt.body, scalars);
    std::set<std::string> assigned;
    std::set<std::string> exposed;
    if (stmt.body) analyzePrivateAssignments(*stmt.body, assigned, exposed);
    std::set<std::string> privateScalars = locals;
    std::set<std::string> reductions;
    bool scalarSafe = canonical && stmt.body && !induction.empty() &&
                      !scalars.invalidReduction;
    for (const std::string& written : scalars.writes) {
      if (written == induction || locals.find(written) != locals.end()) continue;
      auto reduction = scalars.reductions.find(written);
      if (exposed.find(written) == exposed.end()) {
        privateScalars.insert(written);
      } else if (reduction != scalars.reductions.end() &&
                 scalars.storeCounts[written] == scalars.reductionCounts[written]) {
        reductions.insert(written);
      } else {
        scalarSafe = false;
      }
    }
    std::vector<ParallelAccess> accesses;
    scalarSafe = scalarSafe && collectParallelStmtAccesses(*stmt.body, accesses);
    const bool callsAreSafe = stmtCallsOnlyPureScalarFunctions(*stmt.body, pureFunctions);
    bool ok = scalarSafe && callsAreSafe &&
              !stmtHasEscapingLoopControl(*stmt.body) &&
              parallelMemoryIsPartitioned(accesses, induction, parameterArrays,
                                          distinctParameterPairs, stmt.body.get());
    stmt.metadata["parallel_candidate"] = ok ? "true" : "false";
    stmt.metadata["parallel_private"] = joinParallelNames(privateScalars);
    stmt.metadata["parallel_reductions"] = joinParallelNames(reductions);
    if (!reductions.empty()) {
      const std::string& reduction = *reductions.begin();
      stmt.metadata["parallel_reduction_op"] = scalars.reductions[reduction];
      auto modulus = scalars.reductionModuli.find(reduction);
      if (modulus != scalars.reductionModuli.end()) {
        stmt.metadata["parallel_reduction_modulus"] = std::to_string(modulus->second);
        if (scalars.nonnegativeModularContribution[reduction]) {
          stmt.metadata["parallel_modular_contribution_nonnegative"] = "true";
        }
      }
    }
    bool unsupportedStridedModularReduction =
        ok && stmt.metadata["parallel_reduction_op"] == "mod+" &&
        stmt.metadata["step"] != "1" &&
        stmt.metadata["parallel_modular_contribution_nonnegative"] != "true";
    if (unsupportedStridedModularReduction) {
      ok = false;
      stmt.metadata["parallel_candidate"] = "false";
    }
    if (!canonical)
      stmt.metadata["parallel_reason"] = "not_canonical";
    else if (!scalarSafe)
      stmt.metadata["parallel_reason"] = "loop_carried_scalar";
    else if (!callsAreSafe || stmtHasEscapingLoopControl(*stmt.body))
      stmt.metadata["parallel_reason"] = "side_effect_or_control";
    else if (unsupportedStridedModularReduction)
      stmt.metadata["parallel_reason"] = "signed_modular_stride_not_composable";
    else if (!parallelMemoryIsPartitioned(accesses, induction, parameterArrays,
                                          distinctParameterPairs, stmt.body.get()))
      stmt.metadata["parallel_reason"] = "memory_dependence";
    else if (!reductions.empty())
      stmt.metadata["parallel_reason"] =
          stmt.metadata["parallel_reduction_op"] == "mod+"
              ? "versioned_nonnegative_modular_reduction"
              : "associative_integer_reduction";
    else
      stmt.metadata["parallel_reason"] = "doall_partitioned";
    changed = true;
  }
  if (stmt.thenStmt) {
    changed |= markParallelStmt(*stmt.thenStmt, parameterArrays, distinctParameterPairs,
                                pureFunctions);
  }
  if (stmt.elseStmt) {
    changed |= markParallelStmt(*stmt.elseStmt, parameterArrays, distinctParameterPairs,
                                pureFunctions);
  }
  if (stmt.body) {
    changed |= markParallelStmt(*stmt.body, parameterArrays, distinctParameterPairs,
                                pureFunctions);
  }
  for (auto& child : stmt.statements) {
    changed |= markParallelStmt(*child, parameterArrays, distinctParameterPairs,
                                pureFunctions);
  }
  return changed;
}

void collectLocalArrayObjects(const MirStmt& stmt, std::set<std::string>& objects) {
  if (stmt.kind == MirStmtKind::Local && stmt.local.type.isArray()) {
    objects.insert(stmt.local.name);
  }
  if (stmt.thenStmt) collectLocalArrayObjects(*stmt.thenStmt, objects);
  if (stmt.elseStmt) collectLocalArrayObjects(*stmt.elseStmt, objects);
  if (stmt.body) collectLocalArrayObjects(*stmt.body, objects);
  for (const MirStmtPtr& child : stmt.statements) {
    collectLocalArrayObjects(*child, objects);
  }
}

void collectCallExpressions(const MirExpr* expr, std::vector<const MirExpr*>& calls) {
  if (!expr) return;
  if (expr->kind == MirExprKind::Call) calls.push_back(expr);
  if (expr->address) {
    for (const MirExprPtr& index : expr->address->indices) {
      collectCallExpressions(index.get(), calls);
    }
  }
  for (const MirExprPtr& operand : expr->operands) {
    collectCallExpressions(operand.get(), calls);
  }
}

void collectCallExpressions(const MirInit& init, std::vector<const MirExpr*>& calls) {
  collectCallExpressions(init.expr.get(), calls);
  for (const MirInitPtr& child : init.children) {
    collectCallExpressions(*child, calls);
  }
}

void collectCallExpressions(const MirStmt& stmt, std::vector<const MirExpr*>& calls) {
  if (stmt.local.init) collectCallExpressions(*stmt.local.init, calls);
  collectCallExpressions(stmt.expr.get(), calls);
  collectCallExpressions(stmt.secondaryExpr.get(), calls);
  collectCallExpressions(stmt.condition.get(), calls);
  for (const MirExprPtr& operand : stmt.operands) {
    collectCallExpressions(operand.get(), calls);
  }
  if (stmt.thenStmt) collectCallExpressions(*stmt.thenStmt, calls);
  if (stmt.elseStmt) collectCallExpressions(*stmt.elseStmt, calls);
  if (stmt.body) collectCallExpressions(*stmt.body, calls);
  for (const MirStmtPtr& child : stmt.statements) {
    collectCallExpressions(*child, calls);
  }
}

std::unordered_map<std::string, std::set<std::string>>
computeDistinctArrayParameterPairs(const MirModule& module) {
  struct CallerInfo {
    std::set<std::string> concreteArrays;
    std::vector<const MirExpr*> calls;
  };
  std::set<std::string> globalArrays;
  for (const MirDecl& global : module.globals) {
    if (global.type.isArray()) globalArrays.insert(global.name);
  }
  std::vector<CallerInfo> callers(module.functions.size());
  for (std::size_t index = 0; index < module.functions.size(); ++index) {
    callers[index].concreteArrays = globalArrays;
    if (module.functions[index].body) {
      collectLocalArrayObjects(*module.functions[index].body,
                               callers[index].concreteArrays);
      collectCallExpressions(*module.functions[index].body, callers[index].calls);
    }
  }

  std::unordered_map<std::string, std::set<std::string>> result;
  for (const MirFunction& target : module.functions) {
    std::vector<std::size_t> arrayParameters;
    for (std::size_t index = 0; index < target.params.size(); ++index) {
      if (target.params[index].type.isArray()) arrayParameters.push_back(index);
    }
    if (arrayParameters.size() < 2) continue;
    std::set<std::string> candidates;
    for (std::size_t lhs = 0; lhs < arrayParameters.size(); ++lhs) {
      for (std::size_t rhs = lhs + 1; rhs < arrayParameters.size(); ++rhs) {
        candidates.insert(parallelAliasPair(target.params[arrayParameters[lhs]].name,
                                            target.params[arrayParameters[rhs]].name));
      }
    }
    bool sawCall = false;
    for (const CallerInfo& caller : callers) {
      for (const MirExpr* call : caller.calls) {
        if (call->callee != target.name || call->operands.size() != target.params.size()) {
          continue;
        }
        sawCall = true;
        for (std::size_t lhs = 0; lhs < arrayParameters.size(); ++lhs) {
          for (std::size_t rhs = lhs + 1; rhs < arrayParameters.size(); ++rhs) {
            const std::size_t lhsIndex = arrayParameters[lhs];
            const std::size_t rhsIndex = arrayParameters[rhs];
            const MirExpr& lhsExpr = *call->operands[lhsIndex];
            const MirExpr& rhsExpr = *call->operands[rhsIndex];
            const bool directObjects =
                lhsExpr.kind == MirExprKind::Address && lhsExpr.address &&
                lhsExpr.address->indices.empty() && rhsExpr.kind == MirExprKind::Address &&
                rhsExpr.address && rhsExpr.address->indices.empty() &&
                lhsExpr.address->name != rhsExpr.address->name &&
                caller.concreteArrays.find(lhsExpr.address->name) !=
                    caller.concreteArrays.end() &&
                caller.concreteArrays.find(rhsExpr.address->name) !=
                    caller.concreteArrays.end();
            if (!directObjects) {
              candidates.erase(parallelAliasPair(target.params[lhsIndex].name,
                                                 target.params[rhsIndex].name));
            }
          }
        }
      }
    }
    if (sawCall) result[target.name] = std::move(candidates);
  }
  return result;
}

bool canonicalZeroBasedUnitLoop(const MirStmt& loop, std::string& induction) {
  const auto canonical = loop.metadata.find("canonical");
  const auto bound = loop.metadata.find("bound_op");
  const auto step = loop.metadata.find("step");
  const auto lower = loop.metadata.find("lower");
  const auto inductionName = loop.metadata.find("induction");
  if (loop.kind != MirStmtKind::While || !loop.body ||
      loop.body->kind != MirStmtKind::Block ||
      canonical == loop.metadata.end() || bound == loop.metadata.end() ||
      step == loop.metadata.end() || lower == loop.metadata.end() ||
      inductionName == loop.metadata.end() || canonical->second != "true" ||
      bound->second != "<" || step->second != "1" || lower->second != "0") {
    return false;
  }
  induction = inductionName->second;
  return !induction.empty();
}

bool scalarZeroStore(const MirStmt& stmt, const std::string& name) {
  return stmt.kind == MirStmtKind::Store && isScalarAddressOf(stmt.address.get(), name) &&
         stmt.expr && isScalarConst(*stmt.expr) && intValue(*stmt.expr) == 0;
}

bool scalarZeroDefinition(const MirStmt& stmt, const std::string& name) {
  if (scalarZeroStore(stmt, name)) return true;
  return stmt.kind == MirStmtKind::Local && stmt.local.name == name &&
         stmt.local.init && stmt.local.init->kind == MirInitKind::Expr &&
         stmt.local.init->expr && isScalarConst(*stmt.local.init->expr) &&
         intValue(*stmt.local.init->expr) == 0;
}

bool sameScalarUpdate(const MirStmt& lhs, const MirStmt& rhs,
                      const std::string& induction) {
  return lhs.kind == MirStmtKind::Store && rhs.kind == MirStmtKind::Store &&
         isScalarAddressOf(lhs.address.get(), induction) &&
         isScalarAddressOf(rhs.address.get(), induction) && lhs.expr && rhs.expr &&
         sameVectorExpr(*lhs.expr, *rhs.expr);
}

bool pairProvenDistinct(const std::set<std::string>& pairs, const std::string& lhs,
                        const std::string& rhs) {
  return lhs == rhs ||
         pairs.find(parallelAliasPair(lhs, rhs)) != pairs.end();
}

bool vectorRowRecurrenceShape(const MirStmt& vector, const std::string& row,
                              const std::string& reduction,
                              const std::set<std::string>& distinctPairs) {
  if (vector.kind != MirStmtKind::VectorMulAdd || !vector.address ||
      !vector.sourceAddress || !vector.coefficientAddress ||
      vector.address->indices.size() < 2 || vector.sourceAddress->indices.size() < 2 ||
      vector.coefficientAddress->indices.size() < 2 ||
      !isLoadOf(vector.address->indices[0].get(), row) ||
      !isLoadOf(vector.sourceAddress->indices[0].get(), reduction) ||
      !isLoadOf(vector.coefficientAddress->indices[0].get(), row) ||
      !isLoadOf(vector.coefficientAddress->indices[1].get(), reduction)) {
    return false;
  }
  const std::string& destination = vector.address->name;
  const std::string& source = vector.sourceAddress->name;
  const std::string& coefficient = vector.coefficientAddress->name;
  return destination != source && destination != coefficient && source != coefficient &&
         pairProvenDistinct(distinctPairs, destination, source) &&
         pairProvenDistinct(distinctPairs, destination, coefficient) &&
         pairProvenDistinct(distinctPairs, source, coefficient);
}

bool tryInterchangeRowRecurrence(MirStmt& outer,
                                 const std::set<std::string>& distinctPairs) {
  std::string reduction;
  if (!canonicalZeroBasedUnitLoop(outer, reduction) ||
      outer.body->statements.size() != 3) {
    return false;
  }
  MirStmt& rowInit = *outer.body->statements[0];
  MirStmt& inner = *outer.body->statements[1];
  MirStmt& reductionUpdate = *outer.body->statements[2];
  std::string row;
  if (!canonicalZeroBasedUnitLoop(inner, row) || !scalarZeroStore(rowInit, row) ||
      scalarStoreCount(reductionUpdate, reduction) != 1 ||
      inner.body->statements.size() != 4 || !outer.condition || !inner.condition ||
      outer.condition->operands.size() != 2 || inner.condition->operands.size() != 2 ||
      !sameVectorExpr(*outer.condition->operands[1], *inner.condition->operands[1])) {
    return false;
  }

  MirStmt& skip = *inner.body->statements[0];
  MirStmt& columnInit = *inner.body->statements[1];
  MirStmt& vector = *inner.body->statements[2];
  MirStmt& rowUpdate = *inner.body->statements[3];
  if (skip.kind != MirStmtKind::If || !skip.condition || !skip.thenStmt ||
      skip.elseStmt || skip.thenStmt->kind != MirStmtKind::Block ||
      skip.thenStmt->statements.size() != 2 ||
      skip.thenStmt->statements[1]->kind != MirStmtKind::Continue ||
      !sameScalarUpdate(*skip.thenStmt->statements[0], rowUpdate, row) ||
      !scalarZeroDefinition(columnInit, vector.metadata["induction"]) ||
      !vectorRowRecurrenceShape(vector, row, reduction, distinctPairs) ||
      exprHasSideEffects(*skip.condition)) {
    return false;
  }
  std::string rowStep;
  std::string reductionStep;
  if (!matchStepExpr(rowUpdate.expr.get(), row, rowStep) || rowStep != "1" ||
      !matchStepExpr(reductionUpdate.expr.get(), reduction, reductionStep) ||
      reductionStep != "1") {
    return false;
  }

  auto guardedBody = std::make_unique<MirStmt>();
  guardedBody->kind = MirStmtKind::Block;
  guardedBody->loc = vector.loc;
  guardedBody->statements.push_back(cloneMirStmt(columnInit));
  guardedBody->statements.push_back(cloneMirStmt(vector));

  auto execute = std::make_unique<MirStmt>();
  execute->kind = MirStmtKind::If;
  execute->loc = skip.loc;
  execute->condition = std::make_unique<MirExpr>();
  execute->condition->kind = MirExprKind::Unary;
  execute->condition->loc = skip.condition->loc;
  execute->condition->type = Type::intType();
  execute->condition->op = "!";
  execute->condition->operands.push_back(cloneMirExpr(*skip.condition));
  execute->thenStmt = std::move(guardedBody);

  MirStmtPtr newReductionLoop = cloneMirStmt(outer);
  newReductionLoop->body = std::make_unique<MirStmt>();
  newReductionLoop->body->kind = MirStmtKind::Block;
  newReductionLoop->body->loc = outer.body->loc;
  newReductionLoop->body->statements.push_back(std::move(execute));
  newReductionLoop->body->statements.push_back(cloneMirStmt(reductionUpdate));
  newReductionLoop->metadata["row_recurrence_interchange"] = "reduction_inner";

  MirStmtPtr newRowLoop = cloneMirStmt(inner);
  newRowLoop->body = std::make_unique<MirStmt>();
  newRowLoop->body->kind = MirStmtKind::Block;
  newRowLoop->body->loc = inner.body->loc;
  newRowLoop->body->statements.push_back(
      makeScalarStore(outer.loc, reduction, Type::intType(),
                      makeIntConst(outer.loc, 0)));
  newRowLoop->body->statements.push_back(std::move(newReductionLoop));
  newRowLoop->body->statements.push_back(cloneMirStmt(rowUpdate));
  newRowLoop->metadata["row_recurrence_interchange"] = "row_outer";

  MirStmt replacement;
  replacement.kind = MirStmtKind::Block;
  replacement.loc = outer.loc;
  replacement.metadata["row_recurrence_interchange"] =
      "closed_world_distinct_arrays";
  replacement.statements.push_back(cloneMirStmt(rowInit));
  replacement.statements.push_back(std::move(newRowLoop));
  outer = std::move(replacement);
  return true;
}

bool interchangeRowRecurrences(MirStmt& stmt,
                               const std::set<std::string>& distinctPairs) {
  bool changed = false;
  if (stmt.thenStmt) changed |= interchangeRowRecurrences(*stmt.thenStmt, distinctPairs);
  if (stmt.elseStmt) changed |= interchangeRowRecurrences(*stmt.elseStmt, distinctPairs);
  if (stmt.body) changed |= interchangeRowRecurrences(*stmt.body, distinctPairs);
  for (MirStmtPtr& child : stmt.statements) {
    changed |= interchangeRowRecurrences(*child, distinctPairs);
  }
  if (stmt.kind == MirStmtKind::While) {
    changed |= tryInterchangeRowRecurrence(stmt, distinctPairs);
  }
  return changed;
}

class RowRecurrenceInterchangePass final : public MirPass {
 public:
  std::string name() const override { return "row-recurrence-interchange"; }

  bool run(MirModule& module) override {
    const auto distinctPairs = computeDistinctArrayParameterPairs(module);
    bool changed = false;
    for (MirFunction& function : module.functions) {
      if (!function.body) continue;
      auto found = distinctPairs.find(function.name);
      if (found == distinctPairs.end()) continue;
      changed |= interchangeRowRecurrences(*function.body, found->second);
    }
    return changed;
  }
};

MirExprPtr makeAddressLoad(std::unique_ptr<MirAddress> address) {
  auto load = std::make_unique<MirExpr>();
  load->kind = MirExprKind::Load;
  load->loc = address->loc;
  load->type = address->type;
  load->address = std::move(address);
  return load;
}

bool skipsMultiplicativeIdentity(const MirExpr* condition,
                                 const MirAddress& coefficient) {
  if (!condition || condition->kind != MirExprKind::Unary ||
      condition->op != "!" || condition->operands.size() != 1) {
    return false;
  }
  const MirExpr* equality = condition->operands[0].get();
  if (!equality || equality->kind != MirExprKind::Binary ||
      equality->op != "==" || equality->operands.size() != 2) {
    return false;
  }
  for (int side = 0; side < 2; ++side) {
    const MirExpr* loaded = equality->operands[side].get();
    const MirExpr* identity = equality->operands[1 - side].get();
    if (loaded && loaded->kind == MirExprKind::Load && loaded->address &&
        sameVectorAddress(*loaded->address, coefficient) &&
        identity && isScalarConst(*identity) && intValue(*identity) == 1) {
      return true;
    }
  }
  return false;
}

bool addAnnihilatorRecurrenceSkip(MirStmtPtr& stmt) {
  if (!stmt) return false;
  bool changed = false;
  changed |= addAnnihilatorRecurrenceSkip(stmt->thenStmt);
  changed |= addAnnihilatorRecurrenceSkip(stmt->elseStmt);
  changed |= addAnnihilatorRecurrenceSkip(stmt->body);
  for (MirStmtPtr& child : stmt->statements) {
    changed |= addAnnihilatorRecurrenceSkip(child);
  }
  if (stmt->kind != MirStmtKind::While ||
      stmt->metadata["row_recurrence_interchange"] != "row_outer" ||
      stmt->metadata["annihilator_recurrence_skip"] == "true" ||
      !stmt->body || stmt->body->kind != MirStmtKind::Block ||
      stmt->body->statements.size() < 3) {
    return changed;
  }

  MirStmt& reductionInit = *stmt->body->statements[0];
  MirStmt& reductionLoop = *stmt->body->statements[1];
  if (reductionInit.kind != MirStmtKind::Store || !reductionInit.address ||
      !reductionInit.address->indices.empty() ||
      reductionLoop.kind != MirStmtKind::While || !reductionLoop.condition ||
      reductionLoop.condition->kind != MirExprKind::Binary ||
      reductionLoop.condition->op != "<" ||
      reductionLoop.condition->operands.size() != 2 ||
      reductionLoop.metadata["row_recurrence_interchange"] != "reduction_inner" ||
      !reductionLoop.body || reductionLoop.body->kind != MirStmtKind::Block ||
      reductionLoop.body->statements.size() != 2) {
    return changed;
  }
  const std::string reduction = reductionInit.address->name;
  if (!isLoadOf(reductionLoop.condition->operands[0].get(), reduction)) {
    return changed;
  }
  MirStmt& execute = *reductionLoop.body->statements[0];
  if (execute.kind != MirStmtKind::If || !execute.thenStmt ||
      execute.thenStmt->kind != MirStmtKind::Block ||
      execute.thenStmt->statements.size() != 2) {
    return changed;
  }
  MirStmt& vector = *execute.thenStmt->statements[1];
  if (vector.kind != MirStmtKind::VectorMulAdd || !vector.coefficientAddress ||
      vector.metadata.count("mode") != 0 ||
      !skipsMultiplicativeIdentity(execute.condition.get(),
                                   *vector.coefficientAddress)) {
    return changed;
  }

  SourceLocation loc = reductionLoop.loc;
  MirExprPtr upper = cloneMirExpr(*reductionLoop.condition->operands[1]);
  reductionInit.expr = makeBinaryExpr(
      loc, "-", cloneMirExpr(*upper), makeIntConst(loc, 1));

  auto scan = std::make_unique<MirStmt>();
  scan->kind = MirStmtKind::While;
  scan->loc = loc;
  scan->condition = makeBinaryExpr(
      loc, ">=", makeScalarLoad(loc, reduction, Type::intType()),
      makeIntConst(loc, 0));
  scan->body = std::make_unique<MirStmt>();
  scan->body->kind = MirStmtKind::Block;
  scan->body->loc = loc;

  auto found = std::make_unique<MirStmt>();
  found->kind = MirStmtKind::If;
  found->loc = loc;
  found->condition = makeBinaryExpr(
      loc, "==", makeAddressLoad(cloneMirAddress(*vector.coefficientAddress)),
      makeIntConst(loc, 0));
  found->thenStmt = std::make_unique<MirStmt>();
  found->thenStmt->kind = MirStmtKind::Break;
  found->thenStmt->loc = loc;
  scan->body->statements.push_back(std::move(found));
  scan->body->statements.push_back(makeScalarStore(
      loc, reduction, Type::intType(),
      makeBinaryExpr(loc, "-", makeScalarLoad(loc, reduction, Type::intType()),
                     makeIntConst(loc, 1))));
  scan->metadata["annihilator"] = "i32_zero";

  auto normalize = std::make_unique<MirStmt>();
  normalize->kind = MirStmtKind::If;
  normalize->loc = loc;
  normalize->condition = makeBinaryExpr(
      loc, "<", makeScalarLoad(loc, reduction, Type::intType()),
      makeIntConst(loc, 0));
  normalize->thenStmt =
      makeScalarStore(loc, reduction, Type::intType(), makeIntConst(loc, 0));
  normalize->metadata["annihilator_fallback"] = "no_zero";

  stmt->body->statements.insert(stmt->body->statements.begin() + 1,
                                std::move(scan));
  stmt->body->statements.insert(stmt->body->statements.begin() + 2,
                                std::move(normalize));
  stmt->metadata["annihilator_recurrence_skip"] = "true";
  return true;
}

class AnnihilatorRecurrenceSkipPass final : public MirPass {
 public:
  std::string name() const override { return "annihilator-recurrence-skip"; }

  bool run(MirModule& module) override {
    bool changed = false;
    for (MirFunction& function : module.functions) {
      changed |= addAnnihilatorRecurrenceSkip(function.body);
    }
    return changed;
  }
};

bool propagateProvenVectorNoAlias(MirStmtPtr& stmt, bool proven) {
  if (!stmt) return false;
  proven |= stmt->metadata["row_recurrence_interchange"] ==
            "closed_world_distinct_arrays";
  bool changed = false;
  if (proven && stmt->kind == MirStmtKind::VectorMulAdd &&
      stmt->metadata["alias_guard"] != "proven-noalias") {
    stmt->metadata["alias_guard"] = "proven-noalias";
    changed = true;
  }
  changed |= propagateProvenVectorNoAlias(stmt->thenStmt, proven);
  changed |= propagateProvenVectorNoAlias(stmt->elseStmt, proven);
  changed |= propagateProvenVectorNoAlias(stmt->body, proven);
  for (MirStmtPtr& child : stmt->statements) {
    changed |= propagateProvenVectorNoAlias(child, proven);
  }
  return changed;
}

class VectorNoAliasPropagationPass final : public MirPass {
 public:
  std::string name() const override { return "vector-noalias-propagation"; }

  bool run(MirModule& module) override {
    bool changed = false;
    for (MirFunction& function : module.functions) {
      changed |= propagateProvenVectorNoAlias(function.body, false);
    }
    return changed;
  }
};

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

class ParallelMarkPass final : public MirPass {
 public:
  std::string name() const override { return "parallel-mark"; }

  bool run(MirModule& module) override {
    bool changed = false;
    const auto distinctPairs = computeDistinctArrayParameterPairs(module);
    const auto pureFunctions = analyzePureScalarFunctions(module);
    for (MirFunction& fn : module.functions) {
      if (fn.body) {
        std::set<std::string> parameterArrays;
        for (const ParameterInfo& parameter : fn.params) {
          if (parameter.type.isArray()) parameterArrays.insert(parameter.name);
        }
        auto pairs = distinctPairs.find(fn.name);
        static const std::set<std::string> none;
        changed |= markParallelStmt(*fn.body, parameterArrays,
                                    pairs == distinctPairs.end() ? none : pairs->second,
                                    pureFunctions);
      }
    }
    return changed;
  }
};

bool markConditionalModularAdds(MirStmtPtr& stmt) {
  if (!stmt) return false;
  bool changed = false;
  if (stmt->kind == MirStmtKind::While &&
      stmt->metadata["parallel_candidate"] == "true" &&
      stmt->metadata["parallel_reduction_op"] == "mod+") {
    changed |= stmt->metadata["parallel_modular_conditional_subtract"] != "true";
    stmt->metadata["parallel_modular_conditional_subtract"] = "true";
  }
  changed |= markConditionalModularAdds(stmt->thenStmt);
  changed |= markConditionalModularAdds(stmt->elseStmt);
  changed |= markConditionalModularAdds(stmt->body);
  for (MirStmtPtr& child : stmt->statements) {
    changed |= markConditionalModularAdds(child);
  }
  return changed;
}

class ModularAddStrengthReducePass final : public MirPass {
 public:
  std::string name() const override { return "modular-add-strength-reduce"; }

  bool run(MirModule& module) override {
    bool changed = false;
    for (MirFunction& function : module.functions) {
      changed |= markConditionalModularAdds(function.body);
    }
    return changed;
  }
};

bool containsIrregularNestedLoop(const MirStmt& stmt) {
  if (stmt.kind == MirStmtKind::While) {
    auto canonical = stmt.metadata.find("canonical");
    auto tailInline = stmt.metadata.find("tail_call_inline");
    const bool stateMachineLoop =
        (tailInline != stmt.metadata.end() && !tailInline->second.empty()) ||
        isIntegerConstant(stmt.condition.get(), 1);
    if ((canonical == stmt.metadata.end() || canonical->second != "true") &&
        stateMachineLoop) {
      return true;
    }
  }
  if (stmt.thenStmt && containsIrregularNestedLoop(*stmt.thenStmt)) return true;
  if (stmt.elseStmt && containsIrregularNestedLoop(*stmt.elseStmt)) return true;
  if (stmt.body && containsIrregularNestedLoop(*stmt.body)) return true;
  return std::any_of(stmt.statements.begin(), stmt.statements.end(),
                     [](const MirStmtPtr& child) {
                       return containsIrregularNestedLoop(*child);
                     });
}

bool markCyclicParallelSchedules(MirStmtPtr& stmt) {
  if (!stmt) return false;
  bool changed = false;
  changed |= markCyclicParallelSchedules(stmt->thenStmt);
  changed |= markCyclicParallelSchedules(stmt->elseStmt);
  changed |= markCyclicParallelSchedules(stmt->body);
  for (MirStmtPtr& child : stmt->statements) {
    changed |= markCyclicParallelSchedules(child);
  }
  if (stmt->kind == MirStmtKind::While &&
      stmt->metadata["parallel_candidate"] == "true" &&
      stmt->metadata["step"] == "1" && stmt->body &&
      containsIrregularNestedLoop(*stmt->body) &&
      stmt->metadata["parallel_schedule"] != "cyclic") {
    stmt->metadata["parallel_schedule"] = "cyclic";
    changed = true;
  }
  return changed;
}

class ParallelCyclicSchedulePass final : public MirPass {
 public:
  std::string name() const override { return "parallel-cyclic-schedule"; }

  bool run(MirModule& module) override {
    bool changed = false;
    for (MirFunction& function : module.functions) {
      changed |= markCyclicParallelSchedules(function.body);
    }
    return changed;
  }
};

bool enableVersionedSignedModularLoops(MirStmtPtr& stmt) {
  if (!stmt) return false;
  bool changed = false;
  if (stmt->kind == MirStmtKind::While &&
      stmt->metadata["parallel_reason"] == "signed_modular_stride_not_composable" &&
      stmt->metadata["parallel_reduction_op"] == "mod+") {
    stmt->metadata["parallel_candidate"] = "true";
    stmt->metadata["parallel_reason"] = "versioned_signed_modular_reduction";
    stmt->metadata["parallel_modular_runtime_version"] = "true";
    changed = true;
  }
  changed |= enableVersionedSignedModularLoops(stmt->thenStmt);
  changed |= enableVersionedSignedModularLoops(stmt->elseStmt);
  changed |= enableVersionedSignedModularLoops(stmt->body);
  for (MirStmtPtr& child : stmt->statements) {
    changed |= enableVersionedSignedModularLoops(child);
  }
  return changed;
}

class ParallelModularVersioningPass final : public MirPass {
 public:
  std::string name() const override { return "parallel-modular-versioning"; }

  bool run(MirModule& module) override {
    bool changed = false;
    for (MirFunction& function : module.functions) {
      changed |= enableVersionedSignedModularLoops(function.body);
    }
    return changed;
  }
};

MirExprPtr makeCapturedValue(SourceLocation loc, const ParameterInfo& capture) {
  if (!capture.type.isArray()) return makeScalarLoad(loc, capture.name, capture.type);
  auto address = std::make_unique<MirAddress>();
  address->loc = loc;
  address->name = capture.name;
  address->type = capture.type;
  auto expr = std::make_unique<MirExpr>();
  expr->kind = MirExprKind::Address;
  expr->loc = loc;
  expr->type = capture.type;
  expr->address = std::move(address);
  return expr;
}

void collectParallelNamesExpr(const MirExpr* expr, std::set<std::string>& names) {
  if (!expr) return;
  if ((expr->kind == MirExprKind::Load || expr->kind == MirExprKind::Address) &&
      expr->address) {
    names.insert(expr->address->name);
  }
  if (expr->address) {
    for (const MirExprPtr& index : expr->address->indices) {
      collectParallelNamesExpr(index.get(), names);
    }
  }
  for (const MirExprPtr& operand : expr->operands) {
    collectParallelNamesExpr(operand.get(), names);
  }
}

void collectParallelNamesStmt(const MirStmt& stmt, std::set<std::string>& names) {
  if (stmt.address) {
    names.insert(stmt.address->name);
    for (const MirExprPtr& index : stmt.address->indices) {
      collectParallelNamesExpr(index.get(), names);
    }
  }
  if (stmt.sourceAddress) names.insert(stmt.sourceAddress->name);
  if (stmt.coefficientAddress) names.insert(stmt.coefficientAddress->name);
  if (stmt.local.init && stmt.local.init->expr) {
    collectParallelNamesExpr(stmt.local.init->expr.get(), names);
  }
  collectParallelNamesExpr(stmt.expr.get(), names);
  collectParallelNamesExpr(stmt.secondaryExpr.get(), names);
  collectParallelNamesExpr(stmt.condition.get(), names);
  if (stmt.thenStmt) collectParallelNamesStmt(*stmt.thenStmt, names);
  if (stmt.elseStmt) collectParallelNamesStmt(*stmt.elseStmt, names);
  if (stmt.body) collectParallelNamesStmt(*stmt.body, names);
  for (const MirStmtPtr& child : stmt.statements) collectParallelNamesStmt(*child, names);
}

std::set<std::string> splitParallelNames(const std::string& text) {
  std::set<std::string> result;
  std::size_t start = 0;
  while (start < text.size()) {
    std::size_t comma = text.find(',', start);
    std::string name = text.substr(start, comma == std::string::npos ? std::string::npos
                                                                    : comma - start);
    if (!name.empty()) result.insert(name);
    if (comma == std::string::npos) break;
    start = comma + 1;
  }
  return result;
}

void collectFunctionTypes(const MirStmt& stmt, std::unordered_map<std::string, Type>& types) {
  if (stmt.kind == MirStmtKind::Local) types[stmt.local.name] = stmt.local.type;
  if (stmt.address) types.emplace(stmt.address->name, stmt.address->type);
  if (stmt.thenStmt) collectFunctionTypes(*stmt.thenStmt, types);
  if (stmt.elseStmt) collectFunctionTypes(*stmt.elseStmt, types);
  if (stmt.body) collectFunctionTypes(*stmt.body, types);
  for (const MirStmtPtr& child : stmt.statements) collectFunctionTypes(*child, types);
}

MirStmtPtr makeUninitializedLocal(SourceLocation loc, const std::string& name,
                                  const Type& type) {
  auto local = std::make_unique<MirStmt>();
  local->kind = MirStmtKind::Local;
  local->loc = loc;
  local->local.loc = loc;
  local->local.name = name;
  local->local.type = type;
  return local;
}

std::int64_t parallelTripThreshold(const MirStmt& loop) {
  if (loop.body && stmtContainsLoop(*loop.body)) return 2;
  std::function<std::size_t(const MirStmt&)> bulkWork =
      [&](const MirStmt& stmt) -> std::size_t {
    std::size_t work = 0;
    if (stmt.kind == MirStmtKind::VectorMulAdd ||
        stmt.kind == MirStmtKind::VectorFill ||
        stmt.kind == MirStmtKind::VectorAxpy ||
        stmt.kind == MirStmtKind::VectorDivAdd) {
      std::int64_t count =
          stmt.expr && isScalarConst(*stmt.expr) ? intValue(*stmt.expr) : 64;
      count = std::max<std::int64_t>(count, 1);
      std::int64_t lanes = 1;
      auto mode = stmt.metadata.find("mode");
      if (mode != stmt.metadata.end() &&
          mode->second == "conditional-dot-row-i32" &&
          !stmt.operands.empty() && isScalarConst(*stmt.operands.front())) {
        lanes = std::max<std::int64_t>(intValue(*stmt.operands.front()), 1);
      }
      count = std::min<std::int64_t>(count, 1000);
      lanes = std::min<std::int64_t>(lanes, 1000);
      work = static_cast<std::size_t>(
          std::min<std::int64_t>(count * lanes, 1000));
    }
    if (stmt.thenStmt) work += bulkWork(*stmt.thenStmt);
    if (stmt.elseStmt) work += bulkWork(*stmt.elseStmt);
    if (stmt.body) work += bulkWork(*stmt.body);
    for (const MirStmtPtr& child : stmt.statements) work += bulkWork(*child);
    return std::min<std::size_t>(work, 1000);
  };
  if (loop.body && bulkWork(*loop.body) >= 200) return 2;
  std::size_t cost = loop.body ? statementCost(*loop.body) : 0;
  if (cost >= 1000) return 2;
  if (cost >= 200) return 8;
  if (cost >= 40) return 64;
  return 4096;
}

bool outlineParallelLoop(MirStmtPtr& loop, MirFunction& function,
                         const std::unordered_map<std::string, Type>& types,
                         const std::set<std::string>& globals,
                         const std::set<std::string>& liveAfter,
                         std::vector<MirFunction>& workers, std::size_t& nextWorker) {
  if (!loop || loop->kind != MirStmtKind::While ||
      loop->metadata["parallel_candidate"] != "true" || !loop->condition ||
      loop->condition->kind != MirExprKind::Binary ||
      (loop->condition->op != "<" && loop->condition->op != "<=") ||
      loop->condition->operands.size() != 2 || !loop->body) {
    return false;
  }
  const std::string induction = loop->metadata["induction"];
  if (induction.empty() || !isLoadOf(loop->condition->operands[0].get(), induction)) {
    return false;
  }
  const bool cyclicSchedule = loop->metadata["parallel_schedule"] == "cyclic";
  std::string strideName;
  const bool strided = loop->metadata["step"] != "1";
  if (strided) {
    MirStmt* update = lastStmtInBody(loop->body.get());
    std::string matchedStep;
    if (loop->condition->op != "<" || !update || update->kind != MirStmtKind::Store ||
        !isScalarAddressOf(update->address.get(), induction) ||
        !matchStepExpr(update->expr.get(), induction, matchedStep) ||
        matchedStep != loop->metadata["step"] ||
        !scalarLoadName(update->expr->operands[0].get()) ||
        !scalarLoadName(update->expr->operands[1].get())) {
      return false;
    }
    const std::string* lhs = scalarLoadName(update->expr->operands[0].get());
    const std::string* rhs = scalarLoadName(update->expr->operands[1].get());
    strideName = lhs && *lhs != induction ? *lhs : (rhs && *rhs != induction ? *rhs : "");
    if (strideName.empty() || liveAfter.find(induction) != liveAfter.end()) return false;
  }
  const std::int64_t minTrip = parallelTripThreshold(*loop);
  if (isScalarConst(*loop->condition->operands[1])) {
    std::int64_t lower = parseInt(loop->metadata["lower"]);
    std::int64_t upper = intValue(*loop->condition->operands[1]);
    if (upper <= lower || upper - lower < minTrip) return false;
  }
  std::set<std::string> privateNames = splitParallelNames(loop->metadata["parallel_private"]);
  for (const std::string& name : privateNames) {
    if (liveAfter.find(name) != liveAfter.end()) return false;
  }
  std::set<std::string> reductions = splitParallelNames(loop->metadata["parallel_reductions"]);
  if (reductions.size() > 1) return false;
  const bool modularReduction = loop->metadata["parallel_reduction_op"] == "mod+";
  if (strided && modularReduction &&
      loop->metadata["parallel_modular_contribution_nonnegative"] != "true" &&
      loop->metadata["parallel_modular_runtime_version"] != "true") {
    return false;
  }
  const bool inclusiveBound = loop->condition->op == "<=";
  if (inclusiveBound && !modularReduction) return false;
  std::int64_t reductionModulus = 0;
  if (modularReduction) {
    auto modulus = loop->metadata.find("parallel_reduction_modulus");
    if (modulus == loop->metadata.end()) return false;
    reductionModulus = parseInt(modulus->second);
    if (reductionModulus <= 0 ||
        reductionModulus > std::numeric_limits<std::int32_t>::max() / 2) {
      return false;
    }
  }

  MirStmtPtr originalLoop = modularReduction ? cloneMirStmt(*loop) : nullptr;
  MirExprPtr originalLower = modularReduction
                                 ? cloneMirExpr(*loop->condition->operands[0])
                                 : nullptr;
  MirExprPtr originalUpper = modularReduction
                                 ? cloneMirExpr(*loop->condition->operands[1])
                                 : nullptr;

  std::set<std::string> declared;
  collectDeclaredNames(*loop->body, declared);
  std::set<std::string> usedNames;
  collectParallelNamesStmt(*loop->body, usedNames);
  collectParallelNamesExpr(loop->condition->operands[1].get(), usedNames);
  std::vector<ParameterInfo> captures;
  for (const std::string& name : usedNames) {
    if (name == induction || globals.find(name) != globals.end() ||
        privateNames.find(name) != privateNames.end() ||
        reductions.find(name) != reductions.end() || declared.find(name) != declared.end()) {
      continue;
    }
    auto found = types.find(name);
    if (found == types.end()) return false;
    captures.push_back({name, found->second});
  }
  std::sort(captures.begin(), captures.end(),
            [](const ParameterInfo& lhs, const ParameterInfo& rhs) {
              return lhs.name < rhs.name;
            });
  int cyclicStrideCapture = -1;
  std::string cyclicStrideName;
  if (cyclicSchedule) {
    cyclicStrideName = "__macrohard_parallel_cyclic_stride";
    while (types.find(cyclicStrideName) != types.end() ||
           usedNames.find(cyclicStrideName) != usedNames.end()) {
      cyclicStrideName += '_';
    }
    cyclicStrideCapture = static_cast<int>(captures.size());
    captures.push_back({cyclicStrideName, Type::intType()});
  }
  int strideCapture = -1;
  if (strided) {
    for (std::size_t index = 0; index < captures.size(); ++index) {
      if (captures[index].name == strideName) {
        strideCapture = static_cast<int>(index);
        break;
      }
    }
    if (strideCapture < 0) return false;
  }
  std::size_t gprCaptures = 2;
  std::size_t fprCaptures = 0;
  for (const ParameterInfo& capture : captures) {
    if (capture.type.scalar == ScalarKind::Float && capture.type.dims.empty())
      ++fprCaptures;
    else
      ++gprCaptures;
  }
  if (gprCaptures > 8 || fprCaptures > 8) return false;

  std::string workerName = "__macrohard_parallel_worker_" + std::to_string(nextWorker++);
  std::string endName = "__macrohard_parallel_end";
  while (types.find(endName) != types.end() || usedNames.find(endName) != usedNames.end()) {
    endName += '_';
  }
  MirFunction worker;
  worker.loc = loop->loc;
  worker.name = workerName;
  worker.returnType = Type::intType();
  worker.params.push_back({induction, Type::intType()});
  worker.params.push_back({endName, Type::intType()});
  worker.params.insert(worker.params.end(), captures.begin(), captures.end());
  worker.metadata["parallel_worker"] = "true";

  auto body = std::make_unique<MirStmt>();
  body->kind = MirStmtKind::Block;
  body->loc = loop->loc;
  for (const std::string& name : privateNames) {
    if (declared.find(name) != declared.end()) continue;
    auto found = types.find(name);
    if (found == types.end() || found->second.isArray()) return false;
    body->statements.push_back(makeUninitializedLocal(loop->loc, name, found->second));
  }
  std::string reductionName;
  if (!reductions.empty()) {
    reductionName = *reductions.begin();
    auto found = types.find(reductionName);
    if (found == types.end() || found->second.scalar != ScalarKind::Int ||
        !found->second.dims.empty()) {
      return false;
    }
    std::int64_t identity = loop->metadata["parallel_reduction_op"] == "&" ? -1 : 0;
    auto local = makeUninitializedLocal(loop->loc, reductionName, found->second);
    local->local.init = std::make_unique<MirInit>();
    local->local.init->kind = MirInitKind::Expr;
    local->local.init->loc = loop->loc;
    local->local.init->expr = makeIntConst(loop->loc, identity);
    body->statements.push_back(std::move(local));
  }
  MirStmtPtr workerLoop = cloneMirStmt(*loop);
  workerLoop->condition->operands[1] = makeScalarLoad(loop->loc, endName, Type::intType());
  workerLoop->condition->op = "<";
  workerLoop->metadata["bound_op"] = "<";
  workerLoop->metadata["parallel_worker_loop"] = "true";
  if (cyclicSchedule) {
    MirStmt* update = lastStmtInBody(workerLoop->body.get());
    std::string matchedStep;
    if (!update || update->kind != MirStmtKind::Store ||
        !isScalarAddressOf(update->address.get(), induction) ||
        !matchStepExpr(update->expr.get(), induction, matchedStep) ||
        matchedStep != "1") {
      return false;
    }
    update->expr = makeBinaryExpr(
        update->loc, "+", makeScalarLoad(update->loc, induction, Type::intType()),
        makeScalarLoad(update->loc, cyclicStrideName, Type::intType()));
    workerLoop->metadata["step"] = cyclicStrideName;
    workerLoop->metadata["parallel_schedule"] = "cyclic";
  }
  if (modularReduction) {
    usedNames.insert(endName);
    usedNames.insert(induction);
    usedNames.insert(reductionName);
    for (const ParameterInfo& capture : captures) usedNames.insert(capture.name);
    std::size_t nextTemporary = 0;
    guardModularReductionStores(workerLoop->body, reductionName, reductionModulus,
                                usedNames, nextTemporary,
                                loop->metadata["parallel_modular_conditional_subtract"] ==
                                    "true");
  }
  body->statements.push_back(std::move(workerLoop));
  auto returned = std::make_unique<MirStmt>();
  returned->kind = MirStmtKind::Return;
  returned->loc = loop->loc;
  returned->expr = reductionName.empty() ? makeIntConst(loop->loc, 0)
                                         : makeScalarLoad(loop->loc, reductionName,
                                                          Type::intType());
  body->statements.push_back(std::move(returned));
  worker.body = std::move(body);

  auto parallel = std::make_unique<MirStmt>();
  parallel->kind = MirStmtKind::ParallelFor;
  parallel->loc = loop->loc;
  parallel->expr = cloneMirExpr(*loop->condition->operands[0]);
  parallel->secondaryExpr = inclusiveBound
                                ? makeBinaryExpr(loop->loc, "+",
                                                 cloneMirExpr(*loop->condition->operands[1]),
                                                 makeIntConst(loop->loc, 1))
                                : cloneMirExpr(*loop->condition->operands[1]);
  parallel->captures = captures;
  for (std::size_t index = 0; index < captures.size(); ++index) {
    parallel->operands.push_back(
        static_cast<int>(index) == cyclicStrideCapture
            ? makeIntConst(loop->loc, 4)
            : makeCapturedValue(loop->loc, captures[index]));
  }
  if (!reductionName.empty()) {
    parallel->condition = makeScalarLoad(loop->loc, reductionName, Type::intType());
    parallel->address = std::make_unique<MirAddress>();
    parallel->address->loc = loop->loc;
    parallel->address->name = reductionName;
    parallel->address->type = Type::intType();
  }
  parallel->metadata = loop->metadata;
  parallel->metadata["worker"] = workerName;
  parallel->metadata["parallel_end_param"] = endName;
  parallel->metadata["parallel_min_trip"] = std::to_string(minTrip);
  parallel->metadata["parallel_outlined"] = "true";
  if (strideCapture >= 0) {
    parallel->metadata["parallel_stride_capture"] = std::to_string(strideCapture);
  }
  if (cyclicStrideCapture >= 0) {
    parallel->metadata["parallel_cyclic_stride_capture"] =
        std::to_string(cyclicStrideCapture);
  }
  workers.push_back(std::move(worker));
  if (!modularReduction) {
    loop = std::move(parallel);
  } else {
    auto freshSnapshotName = [&](const std::string& stem) {
      std::string name = stem;
      while (usedNames.find(name) != usedNames.end() || types.find(name) != types.end()) {
        name += '_';
      }
      usedNames.insert(name);
      return name;
    };
    const std::string savedReduction =
        freshSnapshotName("__macrohard_modular_initial_reduction");
    const std::string savedInduction =
        freshSnapshotName("__macrohard_modular_initial_induction");
    MirExprPtr initialReduction =
        makeScalarLoad(loop->loc, savedReduction, Type::intType());
    MirExprPtr initialInduction =
        makeScalarLoad(loop->loc, savedInduction, Type::intType());
    parallel->expr = cloneMirExpr(*initialInduction);
    parallel->condition = cloneMirExpr(*initialReduction);
    auto makeFallback = [&]() {
      auto fallback = std::make_unique<MirStmt>();
      fallback->kind = MirStmtKind::Block;
      fallback->loc = loop->loc;
      fallback->statements.push_back(makeScalarStore(
          loop->loc, reductionName, Type::intType(), cloneMirExpr(*initialReduction)));
      fallback->statements.push_back(makeScalarStore(
          loop->loc, induction, Type::intType(), cloneMirExpr(*initialInduction)));
      MirStmtPtr sequential = cloneMirStmt(*originalLoop);
      sequential->metadata["parallel_candidate"] = "false";
      sequential->metadata["parallel_reason"] = "versioned_fallback";
      fallback->statements.push_back(std::move(sequential));
      return fallback;
    };

    auto parallelPath = std::make_unique<MirStmt>();
    parallelPath->kind = MirStmtKind::Block;
    parallelPath->loc = loop->loc;
    parallelPath->statements.push_back(std::move(parallel));
    auto failed = std::make_unique<MirStmt>();
    failed->kind = MirStmtKind::If;
    failed->loc = loop->loc;
    failed->condition = makeBinaryExpr(
        loop->loc, "<", makeScalarLoad(loop->loc, reductionName, Type::intType()),
        makeIntConst(loop->loc, 0));
    failed->thenStmt = makeFallback();
    failed->metadata["parallel_fallback"] = "modular_worker_range";
    parallelPath->statements.push_back(std::move(failed));

    MirExprPtr safeInitial = makeBinaryExpr(
        loop->loc, "&&",
        makeBinaryExpr(loop->loc, ">=", cloneMirExpr(*initialReduction),
                       makeIntConst(loop->loc, 0)),
        makeBinaryExpr(loop->loc, "<", cloneMirExpr(*initialReduction),
                       makeIntConst(loop->loc, reductionModulus)));
    if (inclusiveBound) {
      safeInitial = makeBinaryExpr(
          loop->loc, "&&", std::move(safeInitial),
          makeBinaryExpr(loop->loc, "<", cloneMirExpr(*originalUpper),
                         makeIntConst(loop->loc,
                                      std::numeric_limits<std::int32_t>::max())));
    }
    auto version = std::make_unique<MirStmt>();
    version->kind = MirStmtKind::If;
    version->loc = loop->loc;
    version->condition = std::move(safeInitial);
    version->thenStmt = std::move(parallelPath);
    version->elseStmt = makeFallback();
    version->metadata["parallel_version"] = "nonnegative_modular_reduction";
    auto versioned = std::make_unique<MirStmt>();
    versioned->kind = MirStmtKind::Block;
    versioned->loc = loop->loc;
    versioned->statements.push_back(makeInitializedScalarLocal(
        loop->loc, savedReduction, Type::intType(),
        makeScalarLoad(loop->loc, reductionName, Type::intType())));
    versioned->statements.push_back(makeInitializedScalarLocal(
        loop->loc, savedInduction, Type::intType(), std::move(originalLower)));
    versioned->statements.push_back(std::move(version));
    loop = std::move(versioned);
  }
  function.metadata["contains_parallel"] = "true";
  return true;
}

bool outlineParallelChildren(MirStmtPtr& stmt, MirFunction& function,
                             const std::unordered_map<std::string, Type>& types,
                             const std::set<std::string>& globals,
                             const std::set<std::string>& inheritedLiveAfter,
                             std::vector<MirFunction>& workers, std::size_t& nextWorker) {
  if (!stmt) return false;
  bool changed = false;
  if (stmt->kind == MirStmtKind::Block) {
    for (std::size_t index = 0; index < stmt->statements.size(); ++index) {
      std::set<std::string> assigned;
      std::set<std::string> liveAfter = inheritedLiveAfter;
      for (std::size_t suffix = index + 1; suffix < stmt->statements.size(); ++suffix) {
        analyzePrivateAssignments(*stmt->statements[suffix], assigned, liveAfter);
      }
      bool outlined = outlineParallelLoop(stmt->statements[index], function, types, globals,
                                          liveAfter, workers, nextWorker);
      changed |= outlined;
      if (!outlined) {
        changed |= outlineParallelChildren(stmt->statements[index], function, types, globals,
                                           liveAfter, workers, nextWorker);
      }
    }
    return changed;
  }
  if (stmt->thenStmt) {
    changed |= outlineParallelChildren(stmt->thenStmt, function, types, globals,
                                       inheritedLiveAfter, workers, nextWorker);
  }
  if (stmt->elseStmt) {
    changed |= outlineParallelChildren(stmt->elseStmt, function, types, globals,
                                       inheritedLiveAfter, workers, nextWorker);
  }
  if (stmt->body) {
    changed |= outlineParallelChildren(stmt->body, function, types, globals,
                                       inheritedLiveAfter, workers, nextWorker);
  }
  return changed;
}

class ParallelOutlinePass final : public MirPass {
 public:
  std::string name() const override { return "parallel-outline"; }

  bool run(MirModule& module) override {
    std::set<std::string> globals;
    std::unordered_map<std::string, Type> globalTypes;
    for (const MirDecl& global : module.globals) {
      globals.insert(global.name);
      globalTypes[global.name] = global.type;
    }
    std::vector<MirFunction> workers;
    std::size_t nextWorker = 0;
    bool changed = false;
    const std::size_t sourceFunctions = module.functions.size();
    for (std::size_t index = 0; index < sourceFunctions; ++index) {
      MirFunction& function = module.functions[index];
      std::unordered_map<std::string, Type> types = globalTypes;
      std::set<std::string> visibleGlobals = globals;
      for (const ParameterInfo& parameter : function.params) {
        types[parameter.name] = parameter.type;
        visibleGlobals.erase(parameter.name);
      }
      std::set<std::string> localNames;
      if (function.body) collectDeclaredNames(*function.body, localNames);
      for (const std::string& local : localNames) visibleGlobals.erase(local);
      if (function.body) collectFunctionTypes(*function.body, types);
      if (function.metadata["parallel_worker"] != "true") {
        std::set<std::string> noLiveAfter;
        changed |= outlineParallelChildren(function.body, function, types, visibleGlobals,
                                           noLiveAfter, workers, nextWorker);
      }
    }
    for (MirFunction& worker : workers) module.functions.push_back(std::move(worker));
    return changed;
  }
};

bool unrollParallelWorker(MirFunction& function) {
  if (function.metadata["parallel_worker"] != "true" || !function.body ||
      function.body->kind != MirStmtKind::Block ||
      function.body->statements.size() != 2) {
    return false;
  }
  MirStmt& loop = *function.body->statements.front();
  if (loop.kind != MirStmtKind::While || !loop.body ||
      loop.body->kind != MirStmtKind::Block ||
      loop.metadata["parallel_worker_loop"] != "true" ||
      loop.metadata["canonical"] != "true" || loop.metadata["step"] != "1" ||
      !loop.metadata["partial_unroll"].empty() || !loop.condition ||
      loop.condition->kind != MirExprKind::Binary ||
      loop.condition->op != "<" || loop.condition->operands.size() != 2 ||
      stmtHasCall(*loop.body) || !stmtContainsLoop(*loop.body) ||
      statementCost(*loop.body) > 192) {
    return false;
  }

  MirStmtPtr first = std::move(loop.body);
  MirStmtPtr second = cloneMirStmt(*first);
  MirStmtPtr third = cloneMirStmt(*first);
  MirStmtPtr fourth = cloneMirStmt(*first);
  first->metadata["parallel_worker_unroll_iteration"] = "0";
  second->metadata["parallel_worker_unroll_iteration"] = "1";
  third->metadata["parallel_worker_unroll_iteration"] = "2";
  fourth->metadata["parallel_worker_unroll_iteration"] = "3";

  loop.body = std::make_unique<MirStmt>();
  loop.body->kind = MirStmtKind::Block;
  loop.body->loc = loop.loc;
  loop.body->statements.push_back(std::move(first));
  loop.body->statements.push_back(makePartialUnrollGuard(loop));
  loop.body->statements.push_back(std::move(second));
  loop.body->statements.push_back(makePartialUnrollGuard(loop));
  loop.body->statements.push_back(std::move(third));
  loop.body->statements.push_back(makePartialUnrollGuard(loop));
  loop.body->statements.push_back(std::move(fourth));
  loop.metadata["partial_unroll"] = "4-parallel-worker";
  function.metadata["parallel_worker_unroll"] = "4-guarded-sequential";
  return true;
}

class ParallelWorkerUnrollPass final : public MirPass {
 public:
  std::string name() const override { return "parallel-worker-unroll"; }

  bool run(MirModule& module) override {
    bool changed = false;
    for (MirFunction& function : module.functions) {
      changed |= unrollParallelWorker(function);
    }
    return changed;
  }
};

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

bool interchangeParallelRowWorker(MirFunction& function,
                                  const std::unordered_map<std::string, Type>& globalTypes) {
  if (function.metadata["parallel_worker"] != "true" || !function.body ||
      function.body->kind != MirStmtKind::Block || function.body->statements.size() != 2) {
    return false;
  }
  MirStmt& columnLoop = *function.body->statements[0];
  if (columnLoop.kind != MirStmtKind::While ||
      columnLoop.metadata["parallel_worker_loop"] != "true" ||
      columnLoop.metadata["step"] != "1" || !columnLoop.condition || !columnLoop.body ||
      columnLoop.condition->kind != MirExprKind::Binary ||
      columnLoop.condition->op != "<" || columnLoop.condition->operands.size() != 2 ||
      columnLoop.body->kind != MirStmtKind::Block ||
      columnLoop.body->statements.size() != 5) {
    return false;
  }
  const std::string column = columnLoop.metadata["induction"];
  MirStmt& kLocal = *columnLoop.body->statements[0];
  MirStmt& sumLocal = *columnLoop.body->statements[1];
  MirStmt& reductionLoop = *columnLoop.body->statements[2];
  MirStmt& outputStore = *columnLoop.body->statements[3];
  MirStmt& columnUpdate = *columnLoop.body->statements[4];
  std::string columnStep;
  if (column.empty() || kLocal.kind != MirStmtKind::Local || !kLocal.local.init ||
      kLocal.local.init->kind != MirInitKind::Expr || !kLocal.local.init->expr ||
      !isZero(*kLocal.local.init->expr) || sumLocal.kind != MirStmtKind::Local ||
      !sumLocal.local.init || sumLocal.local.init->kind != MirInitKind::Expr ||
      !sumLocal.local.init->expr || !isZero(*sumLocal.local.init->expr) ||
      reductionLoop.kind != MirStmtKind::While ||
      reductionLoop.metadata["canonical"] != "true" ||
      reductionLoop.metadata["step"] != "1" || !reductionLoop.condition ||
      reductionLoop.condition->kind != MirExprKind::Binary ||
      reductionLoop.condition->op != "<" ||
      reductionLoop.condition->operands.size() != 2 ||
      !reductionLoop.body || reductionLoop.body->kind != MirStmtKind::Block ||
      reductionLoop.body->statements.size() != 2 || outputStore.kind != MirStmtKind::Store ||
      !outputStore.address || !outputStore.expr ||
      !isLoadOf(outputStore.expr.get(), sumLocal.local.name) ||
      !continuousVectorAddress(*outputStore.address, column) ||
      columnUpdate.kind != MirStmtKind::Store ||
      !isScalarAddressOf(columnUpdate.address.get(), column) ||
      !matchStepExpr(columnUpdate.expr.get(), column, columnStep) || columnStep != "1") {
    return false;
  }
  const std::string reduction = reductionLoop.metadata["induction"];
  MirStmt& accumulation = *reductionLoop.body->statements[0];
  MirStmt& reductionUpdate = *reductionLoop.body->statements[1];
  std::string step;
  if (reduction.empty() || reduction != kLocal.local.name ||
      exprReadsName(reductionLoop.condition->operands[1].get(), column) ||
      accumulation.kind != MirStmtKind::Store || !accumulation.address ||
      !accumulation.address->indices.empty() ||
      accumulation.address->name != sumLocal.local.name || !accumulation.expr ||
      accumulation.expr->kind != MirExprKind::Binary || accumulation.expr->op != "+" ||
      accumulation.expr->operands.size() != 2 ||
      reductionUpdate.kind != MirStmtKind::Store ||
      !isScalarAddressOf(reductionUpdate.address.get(), reduction) ||
      !matchStepExpr(reductionUpdate.expr.get(), reduction, step) || step != "1") {
    return false;
  }
  const MirExpr* product = nullptr;
  if (isLoadOf(accumulation.expr->operands[0].get(), sumLocal.local.name)) {
    product = accumulation.expr->operands[1].get();
  } else if (isLoadOf(accumulation.expr->operands[1].get(), sumLocal.local.name)) {
    product = accumulation.expr->operands[0].get();
  }
  if (!product || product->kind != MirExprKind::Binary || product->op != "*" ||
      product->operands.size() != 2 || exprHasSideEffects(*product)) {
    return false;
  }

  const MirAddress* source = nullptr;
  const MirExpr* coefficient = nullptr;
  for (int side = 0; side < 2; ++side) {
    const MirAddress* candidate = loadedVectorAddress(product->operands[side].get());
    const MirExpr* other = product->operands[1 - side].get();
    if (candidate && continuousVectorAddress(*candidate, column) &&
        addressReadsName(*candidate, reduction) && !exprReadsName(other, column) &&
        !exprHasSideEffects(*other)) {
      source = candidate;
      coefficient = other;
      break;
    }
  }
  if (!source || !coefficient || !exprReadsName(coefficient, reduction) ||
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
    replacement.push_back(std::move(function.body->statements.back()));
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
  replacement.push_back(std::move(function.body->statements.back()));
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

std::vector<std::string> passRegistry() {
  return {"memoize-pure-recursion", "repeat-reduction",    "repeat-modular-add",
          "bitwise-loop-idiom",
          "modular-multiply-idiom", "inline-modular-multiply-fastpath",
          "inline-tail-recursive",  "recursive-base-inline",
          "pure-call-cse",          "nonzero-prop",         "exact-divisibility",
          "tail-recursion",
          "collapse-even-runs",
          "inline-simple",
          "wrap-affine",
          "const-fold",             "algebraic-simplify",   "const-prop",
          "cf-simplify",            "dce",                  "copy-store-back",
          "loop-canon",             "loop-guard-clamp",     "pure-call-licm",
          "licm-lite",
          "repeat-div-rem-pow2",    "loop-unroll",          "memory-cell-promote",
          "row-update-interchange",
          "vectorize-muladd",       "vectorize-axpy",       "vectorize-affine",
          "vectorize-divadd",
          "vectorize-fill",         "row-recurrence-interchange",
          "annihilator-recurrence-skip",
          "vector-noalias-propagation",
          "axis-swap-conditional-row",
          "axis-swap-conditional-dot",
          "unroll-and-jam",         "ordered-recurrence-unroll",
          "partial-unroll",
          "parallel-mark",          "parallel-modular-versioning",
          "modular-add-strength-reduce",
          "parallel-cyclic-schedule",
          "parallel-outline",       "parallel-worker-unroll",
          "parallel-row-interchange"};
}

void appendScalarCleanup(std::vector<std::string>& schedule) {
  schedule.insert(schedule.end(), {"const-fold", "algebraic-simplify", "const-prop",
                                   "const-fold", "algebraic-simplify", "cf-simplify",
                                   "dce"});
}

std::vector<std::string> optimizedPassSchedule() {
  std::vector<std::string> schedule = {
      "memoize-pure-recursion", "repeat-reduction",     "repeat-modular-add",
      "bitwise-loop-idiom",
      "modular-multiply-idiom", "inline-modular-multiply-fastpath",
      "inline-tail-recursive",  "recursive-base-inline",
      "pure-call-cse",          "nonzero-prop",         "exact-divisibility",
      "tail-recursion",
      "collapse-even-runs",
      "inline-simple",
      "wrap-affine"};

  // Scalar propagation and simplification expose work for each other. Three bounded rounds
  // approach a fixed point without making compile time depend on arbitrary source convergence.
  for (int round = 0; round < 3; ++round) appendScalarCleanup(schedule);

  schedule.insert(schedule.end(), {"copy-store-back", "const-fold", "algebraic-simplify",
                                   "dce", "loop-canon", "loop-guard-clamp"});

  // Hoist invariants before any transform that duplicates loop bodies. Multiple LICM rounds
  // handle chains where one invariant local depends on another newly hoisted local.
  schedule.insert(schedule.end(), {"pure-call-licm", "pure-call-licm", "licm-lite",
                                   "licm-lite", "licm-lite", "const-prop", "const-fold",
                                   "algebraic-simplify", "cf-simplify", "dce", "loop-canon"});

  schedule.insert(schedule.end(), {"repeat-div-rem-pow2", "loop-unroll", "const-prop",
                                   "const-fold", "algebraic-simplify", "cf-simplify", "dce",
                                   "loop-canon", "memory-cell-promote", "vectorize-muladd",
                                   "row-update-interchange",
                                   "vectorize-axpy", "vectorize-divadd", "vectorize-fill",
                                   "row-recurrence-interchange",
                                   "annihilator-recurrence-skip",
                                   "vector-noalias-propagation",
                                   "axis-swap-conditional-row",
                                   "axis-swap-conditional-dot", "unroll-and-jam",
                                   "ordered-recurrence-unroll",
                                   "partial-unroll", "const-fold",
                                   "algebraic-simplify", "cf-simplify", "dce", "loop-canon",
                                   "parallel-mark", "parallel-modular-versioning",
                                   "modular-add-strength-reduce",
                                   "parallel-cyclic-schedule",
                                   "parallel-outline",
                                   "vectorize-affine",
                                   "parallel-worker-unroll",
                                   "parallel-row-interchange"});
  return schedule;
}

std::unique_ptr<MirPass> makePass(const std::string& name) {
  if (name == "memoize-pure-recursion") {
    return std::make_unique<MemoizePureRecursionPass>();
  }
  if (name == "repeat-reduction") {
    return std::make_unique<RepeatReductionPass>();
  }
  if (name == "repeat-modular-add") {
    return std::make_unique<RepeatModularAddPass>();
  }
  if (name == "modular-multiply-idiom") {
    return std::make_unique<ModularMultiplyIdiomPass>();
  }
  if (name == "inline-modular-multiply-fastpath") {
    return std::make_unique<InlineModularMultiplyFastPathPass>();
  }
  if (name == "bitwise-loop-idiom") {
    return std::make_unique<BitwiseLoopIdiomPass>();
  }
  if (name == "tail-recursion") {
    return std::make_unique<TailRecursionPass>();
  }
  if (name == "collapse-even-runs") {
    return std::make_unique<CollapseEvenRunsPass>();
  }
  if (name == "inline-tail-recursive") {
    return std::make_unique<InlineTailRecursivePass>();
  }
  if (name == "recursive-base-inline") {
    return std::make_unique<RecursiveBaseInlinePass>();
  }
  if (name == "pure-call-cse") {
    return std::make_unique<PureCallCsePass>();
  }
  if (name == "nonzero-prop") {
    return std::make_unique<NonzeroPropPass>();
  }
  if (name == "exact-divisibility") {
    return std::make_unique<ExactDivisibilityPass>();
  }
  if (name == "wrap-affine") {
    return std::make_unique<WrappingAffinePass>();
  }
  if (name == "const-fold") {
    return std::make_unique<ConstFoldPass>();
  }
  if (name == "algebraic-simplify") {
    return std::make_unique<AlgebraicSimplifyPass>();
  }
  if (name == "const-prop") {
    return std::make_unique<ConstPropPass>();
  }
  if (name == "cf-simplify") {
    return std::make_unique<CfSimplifyPass>();
  }
  if (name == "dce") {
    return std::make_unique<DcePass>();
  }
  if (name == "copy-store-back") {
    return std::make_unique<CopyStoreBackPass>();
  }
  if (name == "inline-simple") {
    return std::make_unique<InlineSimplePass>();
  }
  if (name == "loop-canon") {
    return std::make_unique<LoopCanonPass>();
  }
  if (name == "loop-guard-clamp") {
    return std::make_unique<LoopGuardClampPass>();
  }
  if (name == "repeat-div-rem-pow2") {
    return std::make_unique<RepeatDivRemPow2Pass>();
  }
  if (name == "loop-unroll") {
    return std::make_unique<LoopUnrollPass>();
  }
  if (name == "licm-lite") {
    return std::make_unique<LicmLitePass>();
  }
  if (name == "pure-call-licm") {
    return std::make_unique<PureCallLicmPass>();
  }
  if (name == "memory-cell-promote") {
    return std::make_unique<MemoryCellPromotionPass>();
  }
  if (name == "vectorize-muladd") {
    return std::make_unique<VectorizeMulAddPass>();
  }
  if (name == "row-update-interchange") {
    return std::make_unique<RowUpdateInterchangePass>();
  }
  if (name == "vectorize-fill") {
    return std::make_unique<VectorizeFillPass>();
  }
  if (name == "vectorize-axpy") {
    return std::make_unique<VectorizeAxpyPass>();
  }
  if (name == "vectorize-affine") {
    return std::make_unique<VectorizeAffinePass>();
  }
  if (name == "vectorize-divadd") {
    return std::make_unique<VectorizeDivAddPass>();
  }
  if (name == "row-recurrence-interchange") {
    return std::make_unique<RowRecurrenceInterchangePass>();
  }
  if (name == "annihilator-recurrence-skip") {
    return std::make_unique<AnnihilatorRecurrenceSkipPass>();
  }
  if (name == "vector-noalias-propagation") {
    return std::make_unique<VectorNoAliasPropagationPass>();
  }
  if (name == "axis-swap-conditional-dot") {
    return std::make_unique<AxisSwapConditionalDotPass>();
  }
  if (name == "axis-swap-conditional-row") {
    return std::make_unique<AxisSwapConditionalRowPass>();
  }
  if (name == "ordered-recurrence-unroll") {
    return std::make_unique<OrderedRecurrenceUnrollPass>();
  }
  if (name == "partial-unroll") {
    return std::make_unique<PartialUnrollPass>();
  }
  if (name == "unroll-and-jam") {
    return std::make_unique<UnrollAndJamPass>();
  }
  if (name == "parallel-mark") {
    return std::make_unique<ParallelMarkPass>();
  }
  if (name == "parallel-modular-versioning") {
    return std::make_unique<ParallelModularVersioningPass>();
  }
  if (name == "modular-add-strength-reduce") {
    return std::make_unique<ModularAddStrengthReducePass>();
  }
  if (name == "parallel-cyclic-schedule") {
    return std::make_unique<ParallelCyclicSchedulePass>();
  }
  if (name == "parallel-outline") {
    return std::make_unique<ParallelOutlinePass>();
  }
  if (name == "parallel-worker-unroll") {
    return std::make_unique<ParallelWorkerUnrollPass>();
  }
  if (name == "parallel-row-interchange") {
    return std::make_unique<ParallelRowInterchangePass>();
  }
  throw std::runtime_error("unknown MIR optimization pass: " + name);
}

std::set<std::string> presetPasses(int level) {
  if (level <= 0) {
    return {};
  }
  std::set<std::string> result;
  for (const std::string& pass : optimizedPassSchedule()) result.insert(pass);
  result.erase("parallel-worker-unroll");
  result.erase("vectorize-affine");
  result.erase("parallel-modular-versioning");
  result.erase("inline-modular-multiply-fastpath");
  result.erase("axis-swap-conditional-row");
  return result;
}

}  // namespace

std::vector<std::string> availableMirPasses() { return passRegistry(); }

std::vector<std::string> defaultMirPassPipeline(int optLevel) {
  std::set<std::string> selected = presetPasses(optLevel);
  std::vector<std::string> result;
  for (const std::string& pass : optimizedPassSchedule()) {
    if (selected.find(pass) != selected.end()) result.push_back(pass);
  }
  return result;
}

bool mirPassEnabledAtLevel(const std::string& name, int optLevel) {
  std::set<std::string> enabled = presetPasses(optLevel);
  return enabled.find(name) != enabled.end();
}

MirPassPipeline::MirPassPipeline(MirPassConfig config) : config_(std::move(config)) {
  for (const std::string& pass : config_.enable) {
    (void)makePass(pass);
  }
  for (const std::string& pass : config_.disable) {
    (void)makePass(pass);
  }
  for (const std::string& pass : config_.pipeline) {
    (void)makePass(pass);
  }

  std::set<std::string> disabled(config_.disable.begin(), config_.disable.end());
  std::vector<std::string> schedule;
  if (!config_.pipeline.empty()) {
    schedule = config_.pipeline;
  } else {
    std::set<std::string> selected = presetPasses(config_.optLevel);
    selected.insert(config_.enable.begin(), config_.enable.end());
    std::vector<std::string> templateSchedule =
        config_.optLevel > 0 ? optimizedPassSchedule() : passRegistry();
    for (const std::string& pass : templateSchedule) {
      if (selected.find(pass) != selected.end()) schedule.push_back(pass);
    }
  }

  for (const std::string& pass : schedule) {
    if (disabled.find(pass) == disabled.end()) passes_.push_back(makePass(pass));
  }
}

void MirPassPipeline::run(MirModule& module) {
  for (auto& pass : passes_) {
    if (pass->run(module)) {
      module.metadata["optimized"] = "true";
    }
  }
  if (!passes_.empty()) {
    std::ostringstream names;
    for (std::size_t i = 0; i < passes_.size(); ++i) {
      if (i != 0) {
        names << ',';
      }
      names << passes_[i]->name();
    }
    module.metadata["passes"] = names.str();
  }
}

}  // namespace mc
