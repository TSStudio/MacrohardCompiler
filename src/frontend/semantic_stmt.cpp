#include "semantic.h"

#include <algorithm>

#include "diagnostic.h"

namespace mc {

namespace {

std::size_t leafCapacity(const Type& type) {
  if (!type.isArray()) return 1;
  std::size_t product = 1;
  for (std::int64_t dim : type.dims) {
    if (dim < 0) return product;
    product *= static_cast<std::size_t>(dim);
  }
  return product;
}

}  // namespace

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
  auto isConstantValue = [&](const AstNode& expression) {
    if (expression.kind == "VectorConstructExpr") {
      return std::all_of(
          expression.children.begin(), expression.children.end(),
          [&](const std::unique_ptr<AstNode>& lane) {
            return evalConstExpr(*lane).known;
          });
    }
    return evalConstExpr(expression).known;
  };
#if MC_FINAL_VEC_BRACE_INITIALIZER
  // FINAL_VEC_BRACE_INITIALIZER_TEMPLATE: parser InitList nodes become one
  // first-class vector expression. Nested lists remain array initializers.
  if (target.isVector() &&
      (init.kind == "InitList" || init.kind == "ConstInitList")) {
    if (init.children.size() != target.vectorLanes) {
      error(init.range.begin, "vector initializer lane count does not match target type");
    }
    Type element = target.vectorElement();
    for (const auto& laneInit : init.children) {
      if (laneInit->kind != "InitExpr" && laneInit->kind != "ConstInitExpr") {
        error(laneInit->range.begin, "vector initializer lanes cannot be nested lists");
      }
      if (laneInit->children.empty()) {
        error(laneInit->range.begin, "vector initializer lane is empty");
      }
      const AstNode& laneExpr = *laneInit->children.front();
      Type lane = checkExpr(laneExpr);
      if (!canAssign(element, lane)) {
        error(laneExpr.range.begin, "vector initializer lane has type " + lane.str() +
                                        ", expected " + element.str());
      }
      if (constantRequired && !evalConstExpr(laneExpr).known) {
        error(laneExpr.range.begin, "initializer must be a constant expression");
      }
    }
    setType(init, target);
    return;
  }
#endif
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
      if (constantRequired && !isConstantValue(*node.children.front())) {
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


}  // namespace mc
