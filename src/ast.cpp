#include "ast.h"

namespace mc {

AstNode::AstNode(std::string nodeKind, SourceLocation begin) : kind(std::move(nodeKind)) {
  range.begin = begin;
  range.end = begin;
}

void AstNode::addAttr(std::string name, std::string value) {
  attributes.emplace_back(std::move(name), std::move(value));
}

void AstNode::addChild(std::unique_ptr<AstNode> child) {
  if (child) {
    children.push_back(std::move(child));
  }
}

}  // namespace mc

