#include "semantic.h"

#include <cerrno>
#include <cmath>
#include <cstdlib>

#include "diagnostic.h"

namespace mc {

namespace {

std::int64_t parseIntLiteral(const std::string& text) {
  errno = 0;
  char* end = nullptr;
  long long value = std::strtoll(text.c_str(), &end, 0);
  return errno != 0 || end == text.c_str() ? 0 : static_cast<std::int64_t>(value);
}

double parseFloatLiteral(const std::string& text) {
  errno = 0;
  char* end = nullptr;
  double value = std::strtod(text.c_str(), &end);
  return errno != 0 || end == text.c_str() ? 0.0 : value;
}

}  // namespace

ConstValue SemanticAnalyzer::evalConstExpr(const AstNode& node) {
  if (node.kind == "ConstExp" || node.kind == "Cond" || node.kind == "ParenExpr") {
    return evalConstExpr(*node.children.front());
  }
  if (node.kind == "IntLiteral") {
    return ConstValue::integer(parseIntLiteral(attr(node, "value")));
  }
  if (node.kind == "FloatLiteral") {
    return ConstValue::floating(parseFloatLiteral(attr(node, "value")));
  }
  if (node.kind == "LVal") {
    if (!node.children.empty()) {
      return ConstValue::unknown();
    }
    const Symbol* symbol = lookupSymbol(attr(node, "name"));
    if (symbol == nullptr || !symbol->isConst || symbol->type.isArray()) {
      return ConstValue::unknown();
    }
    return symbol->constValue;
  }
  if (node.kind == "UnaryExpr") {
    ConstValue value = evalConstExpr(*node.children.front());
    if (!value.isNumeric()) {
      return ConstValue::unknown();
    }
    std::string op = attr(node, "op");
    if (op == "+") {
      return value;
    }
    if (op == "-") {
      if (value.scalar == ScalarKind::Float) {
        return ConstValue::floating(-value.asFloat());
      }
      return ConstValue::integer(-value.asInt());
    }
    if (op == "!") {
      return ConstValue::integer(value.asFloat() == 0.0 ? 1 : 0);
    }
  }
  if (node.kind == "BinaryExpr") {
    ConstValue lhs = evalConstExpr(*node.children.at(0));
    ConstValue rhs = evalConstExpr(*node.children.at(1));
    if (!lhs.isNumeric() || !rhs.isNumeric()) {
      return ConstValue::unknown();
    }
    std::string op = attr(node, "op");
    bool useFloat = lhs.scalar == ScalarKind::Float || rhs.scalar == ScalarKind::Float;
    double lf = lhs.asFloat();
    double rf = rhs.asFloat();
    std::int64_t li = lhs.asInt();
    std::int64_t ri = rhs.asInt();

    if (op == "+") {
      return useFloat ? ConstValue::floating(lf + rf) : ConstValue::integer(li + ri);
    }
    if (op == "-") {
      return useFloat ? ConstValue::floating(lf - rf) : ConstValue::integer(li - ri);
    }
    if (op == "*") {
      return useFloat ? ConstValue::floating(lf * rf) : ConstValue::integer(li * ri);
    }
    if (op == "/") {
      if ((useFloat && rf == 0.0) || (!useFloat && ri == 0)) {
        return ConstValue::unknown();
      }
      return useFloat ? ConstValue::floating(lf / rf) : ConstValue::integer(li / ri);
    }
    if (op == "%") {
      if (ri == 0) {
        return ConstValue::unknown();
      }
      return ConstValue::integer(li % ri);
    }
    if (op == "<") {
      return ConstValue::integer(lf < rf ? 1 : 0);
    }
    if (op == ">") {
      return ConstValue::integer(lf > rf ? 1 : 0);
    }
    if (op == "<=") {
      return ConstValue::integer(lf <= rf ? 1 : 0);
    }
    if (op == ">=") {
      return ConstValue::integer(lf >= rf ? 1 : 0);
    }
    if (op == "==") {
      return ConstValue::integer(lf == rf ? 1 : 0);
    }
    if (op == "!=") {
      return ConstValue::integer(lf != rf ? 1 : 0);
    }
    if (op == "&&") {
      return ConstValue::integer((lf != 0.0 && rf != 0.0) ? 1 : 0);
    }
    if (op == "||") {
      return ConstValue::integer((lf != 0.0 || rf != 0.0) ? 1 : 0);
    }
  }
  return ConstValue::unknown();
}

std::int64_t SemanticAnalyzer::evalConstInt(const AstNode& node) {
  ConstValue value = evalConstExpr(node);
  if (!value.isNumeric()) {
    error(node.range.begin, "expected an integer constant expression");
  }
  if (value.scalar == ScalarKind::Float && std::floor(value.floatValue) != value.floatValue) {
    error(node.range.begin, "array dimension must be an integer constant expression");
  }
  return value.asInt();
}


}  // namespace mc
