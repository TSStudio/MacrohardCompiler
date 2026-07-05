#pragma once

#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "source.h"

namespace mc {

struct AstNode {
  explicit AstNode(std::string nodeKind, SourceLocation begin);

  void addAttr(std::string name, std::string value);
  void addChild(std::unique_ptr<AstNode> child);

  std::string kind;
  SourceRange range;
  std::vector<std::pair<std::string, std::string>> attributes;
  std::vector<std::unique_ptr<AstNode>> children;
};

using AstPtr = std::unique_ptr<AstNode>;

}  // namespace mc

