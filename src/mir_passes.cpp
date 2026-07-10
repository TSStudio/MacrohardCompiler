#include "mir_passes.h"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdlib>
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
    ConstEnv globals;
    for (const MirDecl& global : module.globals) {
      if (global.isConst && global.type.isScalar() && global.init && global.init->expr &&
          exprIsPlainConst(global.init->expr)) {
        globals[global.name] = cloneMirExpr(*global.init->expr);
      }
    }

    bool changed = false;
    for (MirFunction& fn : module.functions) {
      if (fn.body) {
        ConstEnv env = cloneEnv(globals);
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

const MirExpr* singleReturnExpr(const MirFunction& fn) {
  if (!fn.body || fn.body->kind != MirStmtKind::Block || fn.body->statements.size() != 1) {
    return nullptr;
  }
  const MirStmt& stmt = *fn.body->statements.front();
  if (stmt.kind != MirStmtKind::Return || !stmt.expr) {
    return nullptr;
  }
  return stmt.expr.get();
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
    const MirExpr* ret = singleReturnExpr(fn);
    if (ret == nullptr || exprHasSideEffects(*ret) || exprMentionsCallTo(*ret, fn.name)) {
      continue;
    }
    SimpleFunction simple;
    simple.name = fn.name;
    simple.params = fn.params;
    simple.returnExpr = cloneMirExpr(*ret);
    result.emplace(fn.name, std::move(simple));
  }
  return result;
}

MirExprPtr substituteExpr(const MirExpr& expr, const std::unordered_map<std::string, MirExprPtr>& args);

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
    auto simple = collectSimpleFunctions(module);
    bool changed = false;
    for (MirFunction& fn : module.functions) {
      if (fn.body) {
        changed |= inlineStmt(*fn.body, simple);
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
  return false;
}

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
            candidate->kind != MirStmtKind::Nop) {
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
        changed |= markLoopCanonInBlock(*fn.body);
      }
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

bool markParallelStmt(MirStmt& stmt) {
  bool changed = false;
  if (stmt.kind == MirStmtKind::While) {
    auto canonicalAttr = stmt.metadata.find("canonical");
    bool canonical = canonicalAttr != stmt.metadata.end() && canonicalAttr->second == "true";
    bool ok = canonical && stmt.body && !stmtHasCall(*stmt.body) && !stmtHasBreakOrContinue(*stmt.body);
    stmt.metadata["parallel_candidate"] = ok ? "true" : "false";
    if (!ok) {
      stmt.metadata["parallel_reason"] = canonical ? "side_effect_or_control" : "not_canonical";
    }
    changed = true;
  }
  if (stmt.thenStmt) {
    changed |= markParallelStmt(*stmt.thenStmt);
  }
  if (stmt.elseStmt) {
    changed |= markParallelStmt(*stmt.elseStmt);
  }
  if (stmt.body) {
    changed |= markParallelStmt(*stmt.body);
  }
  for (auto& child : stmt.statements) {
    changed |= markParallelStmt(*child);
  }
  return changed;
}

class ParallelMarkPass final : public MirPass {
 public:
  std::string name() const override { return "parallel-mark"; }

  bool run(MirModule& module) override {
    bool changed = false;
    for (MirFunction& fn : module.functions) {
      if (fn.body) {
        changed |= markParallelStmt(*fn.body);
      }
    }
    return changed;
  }
};

std::vector<std::string> allPassOrder() {
  return {"inline-simple",       "const-fold", "algebraic-simplify",
          "const-prop",          "cf-simplify", "dce",
          "loop-canon",          "loop-unroll", "licm-lite",
          "parallel-mark"};
}

std::unique_ptr<MirPass> makePass(const std::string& name) {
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
  if (name == "inline-simple") {
    return std::make_unique<InlineSimplePass>();
  }
  if (name == "loop-canon") {
    return std::make_unique<LoopCanonPass>();
  }
  if (name == "loop-unroll") {
    return std::make_unique<LoopUnrollPass>();
  }
  if (name == "licm-lite") {
    return std::make_unique<LicmLitePass>();
  }
  if (name == "parallel-mark") {
    return std::make_unique<ParallelMarkPass>();
  }
  throw std::runtime_error("unknown MIR optimization pass: " + name);
}

std::set<std::string> presetPasses(int level) {
  if (level <= 0) {
    return {};
  }
  return {"inline-simple", "const-fold", "algebraic-simplify", "const-prop",
          "cf-simplify", "dce", "loop-canon", "loop-unroll", "licm-lite",
          "parallel-mark"};
}

}  // namespace

MirPassPipeline::MirPassPipeline(MirPassConfig config) : config_(std::move(config)) {
  std::set<std::string> selected = presetPasses(config_.optLevel);
  for (const std::string& pass : config_.enable) {
    selected.insert(pass);
  }
  for (const std::string& pass : config_.disable) {
    selected.erase(pass);
  }

  for (const std::string& pass : config_.enable) {
    (void)makePass(pass);
  }
  for (const std::string& pass : config_.disable) {
    (void)makePass(pass);
  }

  for (const std::string& pass : allPassOrder()) {
    if (selected.find(pass) != selected.end()) {
      passes_.push_back(makePass(pass));
    }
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
