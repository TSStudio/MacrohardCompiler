#include "semantic.h"

#include "diagnostic.h"

namespace mc {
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
