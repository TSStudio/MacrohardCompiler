#include "semantic.h"

#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <sstream>

#include "diagnostic.h"

namespace mc {

namespace {

ScalarKind scalarFromSourceName(const std::string& name) {
  if (name == "int" || name == "i32") {
    return ScalarKind::Int;
  }
  if (name == "float" || name == "f32") {
    return ScalarKind::Float;
  }
  if (name == "void") {
    return ScalarKind::Void;
  }
  if (name == "string") {
    return ScalarKind::String;
  }
  return ScalarKind::Invalid;
}

std::int64_t parseIntLiteral(const std::string& text) {
  errno = 0;
  char* end = nullptr;
  long long value = std::strtoll(text.c_str(), &end, 0);
  if (errno != 0 || end == text.c_str()) {
    return 0;
  }
  return static_cast<std::int64_t>(value);
}

double parseFloatLiteral(const std::string& text) {
  errno = 0;
  char* end = nullptr;
  double value = std::strtod(text.c_str(), &end);
  if (errno != 0 || end == text.c_str()) {
    return 0.0;
  }
  return value;
}

std::size_t leafCapacity(const Type& type) {
  if (!type.isArray()) {
    return 1;
  }
  std::size_t product = 1;
  for (std::int64_t dim : type.dims) {
    if (dim < 0) {
      return product;
    }
    product *= static_cast<std::size_t>(dim);
  }
  return product;
}

}  // namespace

Type SemanticResult::typeOf(const AstNode& node) const {
  auto it = nodeTypes.find(&node);
  if (it == nodeTypes.end()) {
    return Type::invalid();
  }
  return it->second;
}

SemanticAnalyzer::SemanticAnalyzer(const SourceFile& source) : source_(source) {}

SemanticResult SemanticAnalyzer::analyze(const AstNode& root) {
  result_ = {};
  scopes_.clear();
  topLevelNames_.clear();
  currentFunction_ = nullptr;
  loopDepth_ = 0;

  addBuiltins();
  enterScope();
  declareFunctions(root);
  analyzeGlobals(root);
  analyzeFunctions(root);
  leaveScope();
  return result_;
}

void SemanticAnalyzer::addBuiltins() {
  auto add = [&](std::string name, Type ret, std::vector<Type> params, bool variadic = false) {
    FunctionInfo fn;
    fn.name = std::move(name);
    fn.returnType = std::move(ret);
    fn.variadic = variadic;
    fn.builtin = true;
    for (std::size_t i = 0; i < params.size(); ++i) {
      fn.params.push_back({"arg" + std::to_string(i), params[i]});
    }
    result_.functions.emplace(fn.name, std::move(fn));
  };

  Type intArray = Type::intType();
  intArray.dims.push_back(-1);
  Type floatArray = Type::floatType();
  floatArray.dims.push_back(-1);

  add("getint", Type::intType(), {});
  add("getch", Type::intType(), {});
  add("getfloat", Type::floatType(), {});
  add("getarray", Type::intType(), {intArray});
  add("getfarray", Type::intType(), {floatArray});
  add("putint", Type::voidType(), {Type::intType()});
  add("putch", Type::voidType(), {Type::intType()});
  add("putfloat", Type::voidType(), {Type::floatType()});
  add("putarray", Type::voidType(), {Type::intType(), intArray});
  add("putfarray", Type::voidType(), {Type::intType(), floatArray});
  add("putf", Type::voidType(), {Type::stringType()}, true);
  add("starttime", Type::voidType(), {});
  add("stoptime", Type::voidType(), {});
}

void SemanticAnalyzer::declareFunctions(const AstNode& root) {
  std::size_t mainCount = 0;
  for (const auto& child : root.children) {
    if (child->kind != "FuncDef") {
      continue;
    }
    FunctionInfo fn = functionSignature(*child);
    if (result_.functions.find(fn.name) != result_.functions.end() ||
        topLevelNames_.find(fn.name) != topLevelNames_.end()) {
      error(child->range.begin, "duplicate top-level function `" + fn.name + "`");
    }
    topLevelNames_[fn.name] = true;
    result_.functions.emplace(fn.name, fn);
    ++result_.sourceFunctionCount;

    if (fn.name == "main") {
      ++mainCount;
      if (fn.returnType.scalar != ScalarKind::Int || !fn.returnType.dims.empty() ||
          !fn.params.empty()) {
        error(child->range.begin, "`main` must have signature int main()");
      }
    }
  }

  if (mainCount != 1) {
    error(root.range.begin, "program must define exactly one int main()");
  }
}

void SemanticAnalyzer::analyzeGlobals(const AstNode& root) {
  for (const auto& child : root.children) {
    if (child->kind == "ConstDecl") {
      analyzeConstDecl(*child, true);
    } else if (child->kind == "VarDecl") {
      analyzeVarDecl(*child, true);
    }
  }
}

void SemanticAnalyzer::analyzeFunctions(const AstNode& root) {
  for (const auto& child : root.children) {
    if (child->kind == "FuncDef") {
      analyzeFunction(*child);
    }
  }
}

FunctionInfo SemanticAnalyzer::functionSignature(const AstNode& node, bool builtin) const {
  FunctionInfo fn;
  fn.name = attr(node, "name");
  fn.returnType = parseTypeName(attr(node, "return"));
  fn.builtin = builtin;

  const AstNode* params = firstChildKind(node, "Params");
  if (params != nullptr) {
    for (const auto& param : params->children) {
      ParameterInfo info;
      info.name = attr(*param, "name");
      info.type = parseTypeName(attr(*param, "type"));
      for (const auto& dim : param->children) {
        if (dim->kind == "ArrayDim") {
          info.type.dims.push_back(attr(*dim, "omitted") == "true" ? -1 : -2);
        }
      }
      fn.params.push_back(std::move(info));
    }
  }
  return fn;
}

Type SemanticAnalyzer::parseTypeName(const std::string& name) const {
  Type type;
  type.scalar = scalarFromSourceName(name);
  return type;
}

Type SemanticAnalyzer::typeFromDecl(const AstNode& def, ScalarKind base, bool param) {
  Type type;
  type.scalar = base;
  bool first = true;
  for (const auto& child : def.children) {
    if (child->kind != "ArrayDim") {
      continue;
    }
    if (attr(*child, "omitted") == "true") {
      if (!param || !first) {
        error(child->range.begin, "only the first function parameter array dimension may be omitted");
      }
      type.dims.push_back(-1);
    } else {
      if (child->children.empty()) {
        error(child->range.begin, "array dimension is missing");
      }
      std::int64_t value = evalConstInt(*child->children.front());
      if (value < 0) {
        error(child->range.begin, "array dimension must be non-negative");
      }
      type.dims.push_back(value);
    }
    first = false;
  }
  return type;
}

void SemanticAnalyzer::analyzeConstDecl(const AstNode& node, bool global) {
  ScalarKind base = scalarFromSourceName(attr(node, "type"));
  for (const auto& child : node.children) {
    if (child->kind != "ConstDef") {
      continue;
    }
    std::string name = attr(*child, "name");
    if (global && topLevelNames_.find(name) != topLevelNames_.end()) {
      error(child->range.begin, "duplicate top-level symbol `" + name + "`");
    }
    if (global) {
      topLevelNames_[name] = true;
    }
    Type type = typeFromDecl(*child, base, false);
    setType(*child, type);

    const AstNode* init = nullptr;
    for (const auto& part : child->children) {
      if (part->kind == "ConstInitExpr" || part->kind == "ConstInitList") {
        init = part.get();
        break;
      }
    }
    if (init == nullptr) {
      error(child->range.begin, "const definition requires an initializer");
    }
    analyzeInitializer(*init, type, true);

    ConstValue value = ConstValue::unknown();
    if (!type.isArray() && init->kind == "ConstInitExpr" && !init->children.empty()) {
      value = evalConstExpr(*init->children.front());
      if (value.known && type.scalar == ScalarKind::Int) {
        value = ConstValue::integer(value.asInt());
      } else if (value.known && type.scalar == ScalarKind::Float) {
        value = ConstValue::floating(value.asFloat());
      }
    }

    declareSymbol({name, type, true, global, value}, child->range.begin);
  }
}

void SemanticAnalyzer::analyzeVarDecl(const AstNode& node, bool global) {
  ScalarKind base = scalarFromSourceName(attr(node, "type"));
  for (const auto& child : node.children) {
    if (child->kind != "VarDef") {
      continue;
    }
    std::string name = attr(*child, "name");
    if (global && topLevelNames_.find(name) != topLevelNames_.end()) {
      error(child->range.begin, "duplicate top-level symbol `" + name + "`");
    }
    if (global) {
      topLevelNames_[name] = true;
    }
    Type type = typeFromDecl(*child, base, false);
    setType(*child, type);

    const AstNode* init = nullptr;
    for (const auto& part : child->children) {
      if (part->kind == "InitExpr" || part->kind == "InitList") {
        init = part.get();
        break;
      }
    }
    if (init != nullptr) {
      analyzeInitializer(*init, type, global);
    }
    declareSymbol({name, type, false, global, ConstValue::unknown()}, child->range.begin);
  }
}

void SemanticAnalyzer::analyzeFunction(const AstNode& node) {
  std::string name = attr(node, "name");
  auto found = result_.functions.find(name);
  if (found == result_.functions.end()) {
    error(node.range.begin, "internal error: function was not declared");
  }

  FunctionInfo full = functionSignature(node);
  const AstNode* params = firstChildKind(node, "Params");
  if (params != nullptr) {
    for (std::size_t i = 0; i < params->children.size(); ++i) {
      Type paramType = typeFromDecl(*params->children[i], full.params[i].type.scalar, true);
      full.params[i].type = paramType;
      setType(*params->children[i], paramType);
    }
  }
  found->second = full;
  currentFunction_ = &found->second;

  enterScope();
  for (const ParameterInfo& param : currentFunction_->params) {
    declareSymbol({param.name, param.type, false, false, ConstValue::unknown()}, node.range.begin);
  }

  const AstNode* block = firstChildKind(node, "Block");
  if (block == nullptr) {
    error(node.range.begin, "function body is missing");
  }
  analyzeBlock(*block, false);

  leaveScope();
  currentFunction_ = nullptr;
}

void SemanticAnalyzer::analyzeBlock(const AstNode& node, bool createScope) {
  if (createScope) {
    enterScope();
  }
  for (const auto& child : node.children) {
    if (child->kind == "ConstDecl") {
      analyzeConstDecl(*child, false);
    } else if (child->kind == "VarDecl") {
      analyzeVarDecl(*child, false);
    } else {
      analyzeStmt(*child);
    }
  }
  if (createScope) {
    leaveScope();
  }
}

void SemanticAnalyzer::analyzeStmt(const AstNode& node) {
  if (node.kind == "Block") {
    analyzeBlock(node, true);
    return;
  }
  if (node.kind == "EmptyStmt") {
    return;
  }
  if (node.kind == "ExprStmt") {
    if (!node.children.empty()) {
      checkExpr(*node.children.front());
    }
    return;
  }
  if (node.kind == "AssignStmt") {
    Type target = checkLValue(*node.children.at(0), true);
    Type value = checkExpr(*node.children.at(1));
    if (!canAssign(target, value)) {
      error(node.range.begin, "cannot assign " + value.str() + " to " + target.str());
    }
    return;
  }
  if (node.kind == "IfStmt") {
    Type cond = checkExpr(*node.children.at(0));
    if (!cond.isNumeric()) {
      error(node.children.at(0)->range.begin, "if condition must be numeric");
    }
    analyzeStmt(*node.children.at(1));
    if (node.children.size() > 2 && node.children.at(2)->kind == "Else") {
      analyzeStmt(*node.children.at(2)->children.front());
    }
    return;
  }
  if (node.kind == "WhileStmt") {
    Type cond = checkExpr(*node.children.at(0));
    if (!cond.isNumeric()) {
      error(node.children.at(0)->range.begin, "while condition must be numeric");
    }
    ++loopDepth_;
    analyzeStmt(*node.children.at(1));
    --loopDepth_;
    return;
  }
  if (node.kind == "BreakStmt" || node.kind == "ContinueStmt") {
    if (loopDepth_ == 0) {
      error(node.range.begin, node.kind == "BreakStmt" ? "`break` outside loop"
                                                       : "`continue` outside loop");
    }
    return;
  }
  if (node.kind == "ReturnStmt") {
    if (currentFunction_ == nullptr) {
      error(node.range.begin, "`return` outside function");
    }
    bool hasValue = !node.children.empty();
    if (currentFunction_->returnType.isVoid()) {
      if (hasValue) {
        error(node.range.begin, "void function cannot return a value");
      }
    } else {
      if (!hasValue) {
        error(node.range.begin, "non-void function must return a value");
      }
      Type value = checkExpr(*node.children.front());
      if (!canAssign(currentFunction_->returnType, value)) {
        error(node.range.begin, "cannot return " + value.str() + " from function returning " +
                                  currentFunction_->returnType.str());
      }
    }
    return;
  }

  error(node.range.begin, "unknown statement kind `" + node.kind + "`");
}

void SemanticAnalyzer::analyzeInitializer(const AstNode& init, const Type& target,
                                          bool constantRequired) {
  Type element = target;
  element.dims.clear();

  auto visit = [&](const AstNode& node, const auto& self) -> std::size_t {
    if (node.kind == "InitExpr" || node.kind == "ConstInitExpr") {
      if (target.isArray()) {
        if (node.children.empty()) {
          error(node.range.begin, "initializer expression is empty");
        }
        Type value = checkExpr(*node.children.front());
        if (!canAssign(element, value)) {
          error(node.range.begin, "initializer has type " + value.str() + ", expected " +
                                    element.str());
        }
        if (constantRequired && !evalConstExpr(*node.children.front()).known) {
          error(node.range.begin, "initializer must be a constant expression");
        }
        return 1;
      }
      Type value = checkExpr(*node.children.front());
      if (!canAssign(target, value)) {
        error(node.range.begin, "initializer has type " + value.str() + ", expected " +
                                  target.str());
      }
      if (constantRequired && !evalConstExpr(*node.children.front()).known) {
        error(node.range.begin, "initializer must be a constant expression");
      }
      return 1;
    }

    if (node.kind == "InitList" || node.kind == "ConstInitList") {
      if (!target.isArray()) {
        error(node.range.begin, "scalar initializer cannot be a list");
      }
      std::size_t count = 0;
      for (const auto& child : node.children) {
        count += self(*child, self);
      }
      return count;
    }

    error(node.range.begin, "unknown initializer kind `" + node.kind + "`");
  };

  if (target.isArray()) {
    if (init.kind != "InitList" && init.kind != "ConstInitList") {
      error(init.range.begin, "array initializer must be a list");
    }
    std::size_t leaves = visit(init, visit);
    std::size_t capacity = leafCapacity(target);
    if (leaves > capacity) {
      error(init.range.begin, "too many elements in array initializer");
    }
  } else {
    visit(init, visit);
  }
}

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

void SemanticAnalyzer::enterScope() {
  scopes_.push_back({});
}

void SemanticAnalyzer::leaveScope() {
  scopes_.pop_back();
}

void SemanticAnalyzer::declareSymbol(const Symbol& symbol, SourceLocation where) {
  auto& scope = scopes_.back();
  if (scope.find(symbol.name) != scope.end()) {
    error(where, "duplicate symbol `" + symbol.name + "` in this scope");
  }
  scope.emplace(symbol.name, symbol);
}

const SemanticAnalyzer::Symbol* SemanticAnalyzer::lookupSymbol(const std::string& name) const {
  for (auto it = scopes_.rbegin(); it != scopes_.rend(); ++it) {
    auto found = it->find(name);
    if (found != it->end()) {
      return &found->second;
    }
  }
  return nullptr;
}

std::string SemanticAnalyzer::attr(const AstNode& node, const std::string& name) const {
  for (const auto& item : node.attributes) {
    if (item.first == name) {
      return item.second;
    }
  }
  return "";
}

const AstNode* SemanticAnalyzer::firstChildKind(const AstNode& node, const std::string& kind) const {
  for (const auto& child : node.children) {
    if (child->kind == kind) {
      return child.get();
    }
  }
  return nullptr;
}

bool SemanticAnalyzer::hasChildKind(const AstNode& node, const std::string& kind) const {
  return firstChildKind(node, kind) != nullptr;
}

void SemanticAnalyzer::setType(const AstNode& node, const Type& type) {
  result_.nodeTypes[&node] = type;
}

void SemanticAnalyzer::error(SourceLocation where, const std::string& message) const {
  throw CompileError(source_.path, where, message);
}

}  // namespace mc
