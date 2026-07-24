#include "semantic.h"

#include "diagnostic.h"

namespace mc {
Type SemanticAnalyzer::checkExpr(const AstNode& node) {
  if (node.kind == "ConstExp" || node.kind == "Cond" || node.kind == "ParenExpr") {
    Type type = checkExpr(*node.children.front());
    setType(node, type);
    return type;
  }
  if (node.kind == "IntLiteral") {
    setType(node, Type::intType());
    return Type::intType();
  }
  if (node.kind == "FloatLiteral") {
    setType(node, Type::floatType());
    return Type::floatType();
  }
  if (node.kind == "StringLiteral") {
    setType(node, Type::stringType());
    return Type::stringType();
  }
  if (node.kind == "LVal") {
    return checkLValue(node, false);
  }
  if (node.kind == "CallExpr") {
    return checkCall(node);
  }
  if (node.kind == "UnaryExpr") {
    return checkUnary(node);
  }
  if (node.kind == "BinaryExpr") {
    return checkBinary(node);
  }
  error(node.range.begin, "unknown expression kind `" + node.kind + "`");
}

Type SemanticAnalyzer::checkLValue(const AstNode& node, bool forWrite) {
  std::string name = attr(node, "name");
  const Symbol* symbol = lookupSymbol(name);
  if (symbol == nullptr) {
    error(node.range.begin, "use of undeclared identifier `" + name + "`");
  }
  if (forWrite && symbol->isConst) {
    error(node.range.begin, "cannot assign to const `" + name + "`");
  }
  for (const auto& index : node.children) {
    if (index->kind != "Index") {
      continue;
    }
    Type indexType = checkExpr(*index->children.front());
    if (!indexType.isNumeric()) {
      error(index->range.begin, "array index must be numeric");
    }
  }
  Type type = symbol->type.elementAfter(node.children.size());
  if (!type.isValid()) {
    error(node.range.begin, "too many indices for `" + name + "`");
  }
  if (forWrite && type.isArray()) {
    error(node.range.begin, "assignment target must be a scalar element");
  }
  setType(node, type);
  return type;
}

Type SemanticAnalyzer::checkCall(const AstNode& node) {
  std::string callee = attr(node, "callee");
  auto found = result_.functions.find(callee);
  if (found == result_.functions.end()) {
    error(node.range.begin, "call to undeclared function `" + callee + "`");
  }
  const FunctionInfo& fn = found->second;
  const AstNode* args = firstChildKind(node, "Args");
  std::size_t argCount = args == nullptr ? 0 : args->children.size();
  if ((!fn.variadic && argCount != fn.params.size()) ||
      (fn.variadic && argCount < fn.params.size())) {
    error(node.range.begin, "wrong number of arguments in call to `" + callee + "`");
  }
  if (args != nullptr) {
    for (std::size_t i = 0; i < args->children.size(); ++i) {
      Type actual = checkExpr(*args->children[i]);
      if (i < fn.params.size()) {
        Type expected = fn.params[i].type;
        if (!canAssign(expected, actual)) {
          error(args->children[i]->range.begin, "argument type " + actual.str() +
                                                   " does not match parameter type " +
                                                   expected.str());
        }
      } else if (!actual.isNumeric()) {
        error(args->children[i]->range.begin, "variadic argument must be numeric");
      }
    }
  }
  setType(node, fn.returnType);
  return fn.returnType;
}

Type SemanticAnalyzer::checkUnary(const AstNode& node) {
  std::string op = attr(node, "op");
  Type operand = checkExpr(*node.children.front());
  if (!operand.isNumeric()) {
    error(node.range.begin, "unary operator `" + op + "` requires a numeric operand");
  }
  Type result = op == "!" ? Type::intType() : operand;
  setType(node, result);
  return result;
}

Type SemanticAnalyzer::checkBinary(const AstNode& node) {
  std::vector<const AstNode*> leftSpine;
  const AstNode* cursor = &node;
  while (cursor->kind == "BinaryExpr") {
    leftSpine.push_back(cursor);
    cursor = cursor->children.at(0).get();
  }

  Type accumulated = checkExpr(*cursor);
  for (auto it = leftSpine.rbegin(); it != leftSpine.rend(); ++it) {
    const AstNode& binary = **it;
    std::string op = attr(binary, "op");
    Type rhs = checkExpr(*binary.children.at(1));
    Type result = Type::invalid();
    if (op == "&&" || op == "||") {
      if (!accumulated.isNumeric() || !rhs.isNumeric()) {
        error(binary.range.begin, "logical operator `" + op + "` requires numeric operands");
      }
      result = Type::intType();
    } else if (op == "==" || op == "!=" || op == "<" || op == ">" || op == "<=" ||
               op == ">=") {
      if (!accumulated.isNumeric() || !rhs.isNumeric()) {
        error(binary.range.begin,
              "comparison operator `" + op + "` requires numeric operands");
      }
      result = Type::intType();
    } else if (op == "%") {
      if (accumulated.scalar != ScalarKind::Int || rhs.scalar != ScalarKind::Int ||
          accumulated.isArray() || rhs.isArray()) {
        error(binary.range.begin, "operator `%` requires integer operands");
      }
      result = Type::intType();
    } else {
      result = commonNumericType(accumulated, rhs);
      if (!result.isValid()) {
        error(binary.range.begin,
              "arithmetic operator `" + op + "` requires numeric operands");
      }
    }
    setType(binary, result);
    accumulated = result;
  }
  return accumulated;
}


}  // namespace mc
