#include "ir.h"

#include <algorithm>
#include <ostream>
#include <utility>

#include "pugixml.hpp"

namespace mc {

namespace {

std::string attr(const AstNode& node, const std::string& name) {
  for (const auto& item : node.attributes) {
    if (item.first == name) {
      return item.second;
    }
  }
  return "";
}

const AstNode* firstChildKind(const AstNode& node, const std::string& kind) {
  for (const auto& child : node.children) {
    if (child->kind == kind) {
      return child.get();
    }
  }
  return nullptr;
}

void addLocation(pugi::xml_node node, SourceLocation loc) {
  node.append_attribute("line").set_value(loc.line);
  node.append_attribute("column").set_value(loc.column);
}

void addMetadata(pugi::xml_node node, const MirMetadata& metadata) {
  for (const auto& item : metadata) {
    if (!node.attribute(item.first.c_str())) {
      node.append_attribute(item.first.c_str()).set_value(item.second.c_str());
    }
  }
}

pugi::xml_node appendNode(pugi::xml_node parent, const char* name, SourceLocation loc,
                          const MirMetadata& metadata = {}) {
  pugi::xml_node node = parent.append_child(name);
  addLocation(node, loc);
  addMetadata(node, metadata);
  return node;
}

MirExprPtr buildExpr(const AstNode& expr, const SemanticResult& semantic);

std::unique_ptr<MirAddress> buildAddress(const AstNode& lval, const SemanticResult& semantic) {
  auto address = std::make_unique<MirAddress>();
  address->loc = lval.range.begin;
  address->name = attr(lval, "name");
  address->type = semantic.typeOf(lval);
  for (const auto& index : lval.children) {
    if (index->kind == "Index") {
      address->indices.push_back(buildExpr(*index->children.front(), semantic));
    }
  }
  return address;
}

MirExprPtr makeExpr(MirExprKind kind, SourceLocation loc, Type type) {
  auto expr = std::make_unique<MirExpr>();
  expr->kind = kind;
  expr->loc = loc;
  expr->type = std::move(type);
  return expr;
}

MirStmtPtr makeStmt(MirStmtKind kind, SourceLocation loc) {
  auto stmt = std::make_unique<MirStmt>();
  stmt->kind = kind;
  stmt->loc = loc;
  return stmt;
}

MirExprPtr buildExpr(const AstNode& expr, const SemanticResult& semantic) {
  if (expr.kind == "ConstExp" || expr.kind == "Cond" || expr.kind == "ParenExpr") {
    return buildExpr(*expr.children.front(), semantic);
  }

  Type type = semantic.typeOf(expr);
  if (expr.kind == "IntLiteral" || expr.kind == "FloatLiteral") {
    MirExprPtr node = makeExpr(MirExprKind::Const, expr.range.begin, type);
    node->value = attr(expr, "value");
    return node;
  }
  if (expr.kind == "StringLiteral") {
    MirExprPtr node = makeExpr(MirExprKind::String, expr.range.begin, type);
    node->value = attr(expr, "value");
    return node;
  }
  if (expr.kind == "LVal") {
    if (type.isArray()) {
      MirExprPtr node = makeExpr(MirExprKind::Address, expr.range.begin, type);
      node->address = buildAddress(expr, semantic);
      return node;
    }
    MirExprPtr node = makeExpr(MirExprKind::Load, expr.range.begin, type);
    node->address = buildAddress(expr, semantic);
    return node;
  }
  if (expr.kind == "UnaryExpr") {
    MirExprPtr node = makeExpr(MirExprKind::Unary, expr.range.begin, type);
    node->op = attr(expr, "op");
    node->operands.push_back(buildExpr(*expr.children.front(), semantic));
    return node;
  }
  if (expr.kind == "BinaryExpr") {
    std::vector<const AstNode*> leftSpine;
    const AstNode* cursor = &expr;
    while (cursor->kind == "BinaryExpr") {
      leftSpine.push_back(cursor);
      cursor = cursor->children.at(0).get();
    }
    MirExprPtr accumulated = buildExpr(*cursor, semantic);
    for (auto it = leftSpine.rbegin(); it != leftSpine.rend(); ++it) {
      const AstNode& binary = **it;
      MirExprPtr node =
          makeExpr(MirExprKind::Binary, binary.range.begin, semantic.typeOf(binary));
      node->op = attr(binary, "op");
      node->operands.push_back(std::move(accumulated));
      node->operands.push_back(buildExpr(*binary.children.at(1), semantic));
      accumulated = std::move(node);
    }
    return accumulated;
  }
  if (expr.kind == "CallExpr") {
    MirExprPtr node = makeExpr(MirExprKind::Call, expr.range.begin, type);
    node->callee = attr(expr, "callee");
    const AstNode* args = firstChildKind(expr, "Args");
    if (args != nullptr) {
      for (const auto& arg : args->children) {
        node->operands.push_back(buildExpr(*arg, semantic));
      }
    }
    return node;
  }

  MirExprPtr node = makeExpr(MirExprKind::Const, expr.range.begin, Type::invalid());
  node->value = "0";
  node->metadata["unknown_ast_kind"] = expr.kind;
  return node;
}

MirInitPtr buildInit(const AstNode& init, const SemanticResult& semantic) {
  auto node = std::make_unique<MirInit>();
  node->loc = init.range.begin;
  if (init.kind == "InitExpr" || init.kind == "ConstInitExpr") {
    node->kind = MirInitKind::Expr;
    node->expr = buildExpr(*init.children.front(), semantic);
    return node;
  }

  node->kind = MirInitKind::List;
  for (const auto& child : init.children) {
    node->children.push_back(buildInit(*child, semantic));
  }
  return node;
}

MirDecl buildDecl(const AstNode& def, bool isConst, const SemanticResult& semantic) {
  MirDecl decl;
  decl.loc = def.range.begin;
  decl.name = attr(def, "name");
  decl.type = semantic.typeOf(def);
  decl.isConst = isConst;
  for (const auto& child : def.children) {
    if (child->kind == "InitExpr" || child->kind == "InitList" || child->kind == "ConstInitExpr" ||
        child->kind == "ConstInitList") {
      decl.init = buildInit(*child, semantic);
    }
  }
  return decl;
}

void buildGlobalDecls(std::vector<MirDecl>& out, const AstNode& decl, const SemanticResult& semantic) {
  bool isConst = decl.kind == "ConstDecl";
  for (const auto& def : decl.children) {
    if (def->kind == "ConstDef" || def->kind == "VarDef") {
      out.push_back(buildDecl(*def, isConst, semantic));
    }
  }
}

MirStmtPtr buildStmt(const AstNode& stmt, const SemanticResult& semantic);

void appendLocalDecls(MirStmt& block, const AstNode& decl, const SemanticResult& semantic) {
  bool isConst = decl.kind == "ConstDecl";
  for (const auto& def : decl.children) {
    if (def->kind != "ConstDef" && def->kind != "VarDef") {
      continue;
    }
    MirStmtPtr local = makeStmt(MirStmtKind::Local, def->range.begin);
    local->local = buildDecl(*def, isConst, semantic);
    block.statements.push_back(std::move(local));
  }
}

MirStmtPtr buildBlock(const AstNode& blockAst, const SemanticResult& semantic) {
  MirStmtPtr block = makeStmt(MirStmtKind::Block, blockAst.range.begin);
  for (const auto& child : blockAst.children) {
    if (child->kind == "ConstDecl" || child->kind == "VarDecl") {
      appendLocalDecls(*block, *child, semantic);
    } else {
      block->statements.push_back(buildStmt(*child, semantic));
    }
  }
  return block;
}

MirStmtPtr buildStmt(const AstNode& stmt, const SemanticResult& semantic) {
  if (stmt.kind == "Block") {
    return buildBlock(stmt, semantic);
  }
  if (stmt.kind == "EmptyStmt") {
    return makeStmt(MirStmtKind::Nop, stmt.range.begin);
  }
  if (stmt.kind == "ExprStmt") {
    MirStmtPtr node = makeStmt(MirStmtKind::Eval, stmt.range.begin);
    if (!stmt.children.empty()) {
      node->expr = buildExpr(*stmt.children.front(), semantic);
    }
    return node;
  }
  if (stmt.kind == "AssignStmt") {
    MirStmtPtr node = makeStmt(MirStmtKind::Store, stmt.range.begin);
    node->address = buildAddress(*stmt.children.at(0), semantic);
    node->expr = buildExpr(*stmt.children.at(1), semantic);
    return node;
  }
  if (stmt.kind == "IfStmt") {
    MirStmtPtr node = makeStmt(MirStmtKind::If, stmt.range.begin);
    node->condition = buildExpr(*stmt.children.at(0), semantic);
    node->thenStmt = buildStmt(*stmt.children.at(1), semantic);
    if (stmt.children.size() > 2 && stmt.children.at(2)->kind == "Else") {
      node->elseStmt = buildStmt(*stmt.children.at(2)->children.front(), semantic);
    }
    return node;
  }
  if (stmt.kind == "WhileStmt") {
    MirStmtPtr node = makeStmt(MirStmtKind::While, stmt.range.begin);
    node->condition = buildExpr(*stmt.children.at(0), semantic);
    node->body = buildStmt(*stmt.children.at(1), semantic);
    node->metadata["parallel_candidate"] = "unknown";
    return node;
  }
  if (stmt.kind == "BreakStmt") {
    return makeStmt(MirStmtKind::Break, stmt.range.begin);
  }
  if (stmt.kind == "ContinueStmt") {
    return makeStmt(MirStmtKind::Continue, stmt.range.begin);
  }
  if (stmt.kind == "ReturnStmt") {
    MirStmtPtr node = makeStmt(MirStmtKind::Return, stmt.range.begin);
    if (!stmt.children.empty()) {
      node->expr = buildExpr(*stmt.children.front(), semantic);
    }
    return node;
  }
  MirStmtPtr node = makeStmt(MirStmtKind::Nop, stmt.range.begin);
  node->metadata["unknown_ast_kind"] = stmt.kind;
  return node;
}

MirFunction buildFunction(const AstNode& fn, const SemanticResult& semantic) {
  const FunctionInfo& info = semantic.functions.at(attr(fn, "name"));
  MirFunction result;
  result.loc = fn.range.begin;
  result.name = info.name;
  result.returnType = info.returnType;
  result.params = info.params;
  const AstNode* block = firstChildKind(fn, "Block");
  if (block != nullptr) {
    result.body = buildBlock(*block, semantic);
  }
  return result;
}

void appendExprXml(pugi::xml_node parent, const MirExpr& expr);

void appendAddressXml(pugi::xml_node parent, const MirAddress& address) {
  pugi::xml_node node = appendNode(parent, "Address", address.loc, address.metadata);
  node.append_attribute("name").set_value(address.name.c_str());
  node.append_attribute("type").set_value(address.type.str().c_str());
  for (const auto& index : address.indices) {
    pugi::xml_node indexNode = appendNode(node, "Index", index->loc);
    appendExprXml(indexNode, *index);
  }
}

void appendExprXml(pugi::xml_node parent, const MirExpr& expr) {
  if (expr.kind == MirExprKind::Const) {
    pugi::xml_node node = appendNode(parent, "Const", expr.loc, expr.metadata);
    node.append_attribute("type").set_value(expr.type.str().c_str());
    node.append_attribute("value").set_value(expr.value.c_str());
    return;
  }
  if (expr.kind == MirExprKind::String) {
    pugi::xml_node node = appendNode(parent, "String", expr.loc, expr.metadata);
    node.append_attribute("type").set_value(expr.type.str().c_str());
    node.append_attribute("value").set_value(expr.value.c_str());
    return;
  }
  if (expr.kind == MirExprKind::Address) {
    if (expr.address) {
      appendAddressXml(parent, *expr.address);
    }
    return;
  }
  if (expr.kind == MirExprKind::Load) {
    pugi::xml_node node = appendNode(parent, "Load", expr.loc, expr.metadata);
    node.append_attribute("type").set_value(expr.type.str().c_str());
    if (expr.address) {
      appendAddressXml(node, *expr.address);
    }
    return;
  }
  if (expr.kind == MirExprKind::Unary) {
    pugi::xml_node node = appendNode(parent, "Unary", expr.loc, expr.metadata);
    node.append_attribute("op").set_value(expr.op.c_str());
    node.append_attribute("type").set_value(expr.type.str().c_str());
    if (!expr.operands.empty()) {
      appendExprXml(node, *expr.operands.front());
    }
    return;
  }
  if (expr.kind == MirExprKind::Binary) {
    pugi::xml_node node = appendNode(parent, "Binary", expr.loc, expr.metadata);
    node.append_attribute("op").set_value(expr.op.c_str());
    node.append_attribute("type").set_value(expr.type.str().c_str());
    for (const auto& operand : expr.operands) {
      appendExprXml(node, *operand);
    }
    return;
  }
  if (expr.kind == MirExprKind::Select) {
    pugi::xml_node node = appendNode(parent, "Select", expr.loc, expr.metadata);
    node.append_attribute("type").set_value(expr.type.str().c_str());
    static const char* names[] = {"Condition", "Then", "Else"};
    for (std::size_t i = 0; i < expr.operands.size() && i < 3; ++i) {
      pugi::xml_node child = appendNode(node, names[i], expr.operands[i]->loc);
      appendExprXml(child, *expr.operands[i]);
    }
    return;
  }
  if (expr.kind == MirExprKind::WideMulMod) {
    pugi::xml_node node = appendNode(parent, "WideMulMod", expr.loc, expr.metadata);
    node.append_attribute("type").set_value(expr.type.str().c_str());
    for (const auto& operand : expr.operands) appendExprXml(node, *operand);
    return;
  }
  if (expr.kind == MirExprKind::RepeatedDivRemPow2) {
    pugi::xml_node node = appendNode(parent, "RepeatedDivRemPow2", expr.loc, expr.metadata);
    node.append_attribute("type").set_value(expr.type.str().c_str());
    node.append_attribute("shift").set_value(expr.op.c_str());
    for (const auto& operand : expr.operands) appendExprXml(node, *operand);
    return;
  }
  if (expr.kind == MirExprKind::CountTrailingZeros) {
    pugi::xml_node node = appendNode(parent, "CountTrailingZeros", expr.loc, expr.metadata);
    node.append_attribute("type").set_value(expr.type.str().c_str());
    for (const auto& operand : expr.operands) appendExprXml(node, *operand);
    return;
  }
  if (expr.kind == MirExprKind::Call) {
    pugi::xml_node node = appendNode(parent, "Call", expr.loc, expr.metadata);
    node.append_attribute("callee").set_value(expr.callee.c_str());
    node.append_attribute("type").set_value(expr.type.str().c_str());
    for (const auto& arg : expr.operands) {
      pugi::xml_node argNode = appendNode(node, "Arg", arg->loc);
      argNode.append_attribute("type").set_value(arg->type.str().c_str());
      appendExprXml(argNode, *arg);
    }
  }
}

void appendInitXml(pugi::xml_node parent, const MirInit& init) {
  if (init.kind == MirInitKind::Expr) {
    pugi::xml_node node = appendNode(parent, "InitValue", init.loc, init.metadata);
    if (init.expr) {
      appendExprXml(node, *init.expr);
    }
    return;
  }
  pugi::xml_node list = appendNode(parent, "InitList", init.loc, init.metadata);
  for (const auto& child : init.children) {
    appendInitXml(list, *child);
  }
}

pugi::xml_node appendDeclXml(pugi::xml_node parent, const MirDecl& decl, const char* name) {
  pugi::xml_node node = appendNode(parent, name, decl.loc, decl.metadata);
  node.append_attribute("name").set_value(decl.name.c_str());
  node.append_attribute("type").set_value(decl.type.str().c_str());
  node.append_attribute("const").set_value(decl.isConst);
  if (decl.init) {
    appendInitXml(node, *decl.init);
  }
  return node;
}

void appendStmtXml(pugi::xml_node parent, const MirStmt& stmt);

void appendBlockXml(pugi::xml_node parent, const MirStmt& block) {
  pugi::xml_node node = appendNode(parent, "Block", block.loc, block.metadata);
  for (const auto& child : block.statements) {
    appendStmtXml(node, *child);
  }
}

void appendStmtXml(pugi::xml_node parent, const MirStmt& stmt) {
  switch (stmt.kind) {
    case MirStmtKind::Nop:
      appendNode(parent, "Nop", stmt.loc, stmt.metadata);
      return;
    case MirStmtKind::Local:
      addMetadata(appendDeclXml(parent, stmt.local, "Local"), stmt.metadata);
      return;
    case MirStmtKind::Store: {
      pugi::xml_node node = appendNode(parent, "Store", stmt.loc, stmt.metadata);
      if (stmt.address) {
        appendAddressXml(node, *stmt.address);
      }
      pugi::xml_node value = node.append_child("Value");
      if (stmt.expr) {
        appendExprXml(value, *stmt.expr);
      }
      return;
    }
    case MirStmtKind::Eval: {
      pugi::xml_node node = appendNode(parent, "Eval", stmt.loc, stmt.metadata);
      if (stmt.expr) {
        appendExprXml(node, *stmt.expr);
      }
      return;
    }
    case MirStmtKind::VectorMulAdd: {
      pugi::xml_node node = appendNode(parent, "VectorMulAdd", stmt.loc, stmt.metadata);
      if (stmt.address) appendAddressXml(node.append_child("Destination"), *stmt.address);
      if (stmt.sourceAddress) {
        appendAddressXml(node.append_child("Source"), *stmt.sourceAddress);
      }
      if (stmt.coefficientAddress) {
        appendAddressXml(node.append_child("Coefficient"), *stmt.coefficientAddress);
      }
      pugi::xml_node count = node.append_child("Count");
      if (stmt.expr) appendExprXml(count, *stmt.expr);
      if (stmt.secondaryExpr) {
        appendExprXml(node.append_child("ReductionCount"), *stmt.secondaryExpr);
      }
      if (!stmt.operands.empty()) {
        pugi::xml_node operands = node.append_child("Operands");
        for (const MirExprPtr& operand : stmt.operands) {
          appendExprXml(operands, *operand);
        }
      }
      return;
    }
    case MirStmtKind::VectorFill: {
      pugi::xml_node node = appendNode(parent, "VectorFill", stmt.loc, stmt.metadata);
      if (stmt.address) appendAddressXml(node.append_child("Destination0"), *stmt.address);
      if (stmt.sourceAddress) {
        appendAddressXml(node.append_child("Destination1"), *stmt.sourceAddress);
      }
      pugi::xml_node value0 = node.append_child("Value0");
      if (stmt.condition) appendExprXml(value0, *stmt.condition);
      pugi::xml_node value1 = node.append_child("Value1");
      if (stmt.secondaryExpr) appendExprXml(value1, *stmt.secondaryExpr);
      pugi::xml_node count = node.append_child("Count");
      if (stmt.expr) appendExprXml(count, *stmt.expr);
      return;
    }
    case MirStmtKind::VectorAxpy: {
      pugi::xml_node node = appendNode(parent, "VectorAxpy", stmt.loc, stmt.metadata);
      if (stmt.address) appendAddressXml(node.append_child("Destination"), *stmt.address);
      if (stmt.sourceAddress) appendAddressXml(node.append_child("Source"), *stmt.sourceAddress);
      if (stmt.coefficientAddress) {
        appendAddressXml(node.append_child("Source2"), *stmt.coefficientAddress);
      }
      pugi::xml_node coefficient = node.append_child("Coefficient");
      if (stmt.condition) appendExprXml(coefficient, *stmt.condition);
      if (stmt.secondaryExpr) {
        pugi::xml_node coefficient2 = node.append_child("Coefficient2");
        appendExprXml(coefficient2, *stmt.secondaryExpr);
      }
      pugi::xml_node count = node.append_child("Count");
      if (stmt.expr) appendExprXml(count, *stmt.expr);
      return;
    }
    case MirStmtKind::VectorDivAdd: {
      pugi::xml_node node = appendNode(parent, "VectorDivAdd", stmt.loc, stmt.metadata);
      if (stmt.address) appendAddressXml(node.append_child("Destination"), *stmt.address);
      pugi::xml_node divisor = node.append_child("Divisor");
      if (stmt.condition) appendExprXml(divisor, *stmt.condition);
      pugi::xml_node addend = node.append_child("Addend");
      if (stmt.secondaryExpr) appendExprXml(addend, *stmt.secondaryExpr);
      pugi::xml_node count = node.append_child("Count");
      if (stmt.expr) appendExprXml(count, *stmt.expr);
      return;
    }
    case MirStmtKind::ParallelFor: {
      pugi::xml_node node = appendNode(parent, "ParallelFor", stmt.loc, stmt.metadata);
      pugi::xml_node lower = node.append_child("Lower");
      if (stmt.expr) appendExprXml(lower, *stmt.expr);
      pugi::xml_node upper = node.append_child("Upper");
      if (stmt.secondaryExpr) appendExprXml(upper, *stmt.secondaryExpr);
      pugi::xml_node captures = node.append_child("Captures");
      for (std::size_t index = 0; index < stmt.operands.size(); ++index) {
        pugi::xml_node capture = captures.append_child("Capture");
        if (index < stmt.captures.size()) {
          capture.append_attribute("name").set_value(stmt.captures[index].name.c_str());
          capture.append_attribute("type").set_value(stmt.captures[index].type.str().c_str());
        }
        appendExprXml(capture, *stmt.operands[index]);
      }
      return;
    }
    case MirStmtKind::If: {
      pugi::xml_node node = appendNode(parent, "If", stmt.loc, stmt.metadata);
      pugi::xml_node cond = node.append_child("Condition");
      if (stmt.condition) {
        appendExprXml(cond, *stmt.condition);
      }
      pugi::xml_node thenNode = node.append_child("Then");
      if (stmt.thenStmt) {
        appendStmtXml(thenNode, *stmt.thenStmt);
      }
      if (stmt.elseStmt) {
        pugi::xml_node elseNode = node.append_child("Else");
        appendStmtXml(elseNode, *stmt.elseStmt);
      }
      return;
    }
    case MirStmtKind::While: {
      const char* nodeName = "While";
      auto found = stmt.metadata.find("canonical");
      if (found != stmt.metadata.end() && found->second == "true") {
        nodeName = "CanonicalLoop";
      }
      pugi::xml_node node = appendNode(parent, nodeName, stmt.loc, stmt.metadata);
      if (!node.attribute("parallel_candidate")) {
        node.append_attribute("parallel_candidate").set_value("unknown");
      }
      pugi::xml_node cond = node.append_child("Condition");
      if (stmt.condition) {
        appendExprXml(cond, *stmt.condition);
      }
      pugi::xml_node body = node.append_child("Body");
      if (stmt.body) {
        appendStmtXml(body, *stmt.body);
      }
      return;
    }
    case MirStmtKind::Break:
      appendNode(parent, "Break", stmt.loc, stmt.metadata);
      return;
    case MirStmtKind::Continue:
      appendNode(parent, "Continue", stmt.loc, stmt.metadata);
      return;
    case MirStmtKind::Return: {
      pugi::xml_node node = appendNode(parent, "Return", stmt.loc, stmt.metadata);
      if (stmt.expr) {
        appendExprXml(node, *stmt.expr);
      }
      return;
    }
    case MirStmtKind::Block:
      appendBlockXml(parent, stmt);
      return;
  }
}

void appendExternals(pugi::xml_node module, const MirModule& mir) {
  pugi::xml_node externals = module.append_child("Externals");
  for (const FunctionInfo& fn : mir.externals) {
    pugi::xml_node ext = externals.append_child("Extern");
    ext.append_attribute("name").set_value(fn.name.c_str());
    ext.append_attribute("return").set_value(fn.returnType.str().c_str());
    ext.append_attribute("variadic").set_value(fn.variadic);
    for (const ParameterInfo& param : fn.params) {
      pugi::xml_node p = ext.append_child("Param");
      p.append_attribute("type").set_value(param.type.str().c_str());
    }
  }
}

}  // namespace

std::unique_ptr<MirAddress> cloneMirAddress(const MirAddress& address) {
  auto result = std::make_unique<MirAddress>();
  result->loc = address.loc;
  result->name = address.name;
  result->type = address.type;
  result->metadata = address.metadata;
  for (const auto& index : address.indices) {
    result->indices.push_back(cloneMirExpr(*index));
  }
  return result;
}

MirExprPtr cloneMirExpr(const MirExpr& expr) {
  MirExprPtr result = makeExpr(expr.kind, expr.loc, expr.type);
  result->value = expr.value;
  result->op = expr.op;
  result->callee = expr.callee;
  result->metadata = expr.metadata;
  if (expr.address) {
    result->address = cloneMirAddress(*expr.address);
  }
  for (const auto& operand : expr.operands) {
    result->operands.push_back(cloneMirExpr(*operand));
  }
  return result;
}

MirInitPtr cloneMirInit(const MirInit& init) {
  auto result = std::make_unique<MirInit>();
  result->kind = init.kind;
  result->loc = init.loc;
  result->metadata = init.metadata;
  if (init.expr) {
    result->expr = cloneMirExpr(*init.expr);
  }
  for (const auto& child : init.children) {
    result->children.push_back(cloneMirInit(*child));
  }
  return result;
}

MirStmtPtr cloneMirStmt(const MirStmt& stmt) {
  MirStmtPtr result = makeStmt(stmt.kind, stmt.loc);
  result->metadata = stmt.metadata;
  result->local.loc = stmt.local.loc;
  result->local.name = stmt.local.name;
  result->local.type = stmt.local.type;
  result->local.isConst = stmt.local.isConst;
  result->local.metadata = stmt.local.metadata;
  if (stmt.local.init) {
    result->local.init = cloneMirInit(*stmt.local.init);
  }
  if (stmt.address) {
    result->address = cloneMirAddress(*stmt.address);
  }
  if (stmt.sourceAddress) {
    result->sourceAddress = cloneMirAddress(*stmt.sourceAddress);
  }
  if (stmt.coefficientAddress) {
    result->coefficientAddress = cloneMirAddress(*stmt.coefficientAddress);
  }
  if (stmt.expr) {
    result->expr = cloneMirExpr(*stmt.expr);
  }
  if (stmt.secondaryExpr) {
    result->secondaryExpr = cloneMirExpr(*stmt.secondaryExpr);
  }
  if (stmt.condition) {
    result->condition = cloneMirExpr(*stmt.condition);
  }
  for (const MirExprPtr& operand : stmt.operands) {
    result->operands.push_back(cloneMirExpr(*operand));
  }
  result->captures = stmt.captures;
  if (stmt.thenStmt) {
    result->thenStmt = cloneMirStmt(*stmt.thenStmt);
  }
  if (stmt.elseStmt) {
    result->elseStmt = cloneMirStmt(*stmt.elseStmt);
  }
  if (stmt.body) {
    result->body = cloneMirStmt(*stmt.body);
  }
  for (const auto& child : stmt.statements) {
    result->statements.push_back(cloneMirStmt(*child));
  }
  return result;
}

MirModule buildMacroIr(const AstNode& root, const SemanticResult& semantic,
                       const std::string& sourcePath) {
  MirModule module;
  module.sourcePath = sourcePath;

  std::vector<std::string> externalNames;
  for (const auto& item : semantic.functions) {
    if (item.second.builtin) {
      externalNames.push_back(item.first);
    }
  }
  std::sort(externalNames.begin(), externalNames.end());
  for (const std::string& name : externalNames) {
    module.externals.push_back(semantic.functions.at(name));
  }

  for (const auto& child : root.children) {
    if (child->kind == "ConstDecl" || child->kind == "VarDecl") {
      buildGlobalDecls(module.globals, *child, semantic);
    } else if (child->kind == "FuncDef") {
      module.functions.push_back(buildFunction(*child, semantic));
    }
  }

  return module;
}

void writeMacroIrXml(std::ostream& out, const MirModule& mir) {
  pugi::xml_document document;
  pugi::xml_node declaration = document.append_child(pugi::node_declaration);
  declaration.append_attribute("version").set_value("1.0");
  declaration.append_attribute("encoding").set_value("UTF-8");

  pugi::xml_node module = document.append_child("MacroIR");
  module.append_attribute("source").set_value(mir.sourcePath.c_str());
  module.append_attribute("format").set_value("structured");
  addMetadata(module, mir.metadata);

  appendExternals(module, mir);

  pugi::xml_node globals = module.append_child("Globals");
  for (const MirDecl& global : mir.globals) {
    appendDeclXml(globals, global, "Global");
  }

  pugi::xml_node functions = module.append_child("Functions");
  for (const MirFunction& fn : mir.functions) {
    pugi::xml_node node = appendNode(functions, "Function", fn.loc, fn.metadata);
    node.append_attribute("name").set_value(fn.name.c_str());
    node.append_attribute("return").set_value(fn.returnType.str().c_str());
    pugi::xml_node paramsNode = node.append_child("Params");
    for (const ParameterInfo& param : fn.params) {
      pugi::xml_node p = paramsNode.append_child("Param");
      p.append_attribute("name").set_value(param.name.c_str());
      p.append_attribute("type").set_value(param.type.str().c_str());
    }
    if (fn.body) {
      appendStmtXml(node, *fn.body);
    }
  }

  document.save(out, "  ", pugi::format_default, pugi::encoding_utf8);
}

void writeMacroIrXml(std::ostream& out, const AstNode& root, const SemanticResult& semantic,
                     const std::string& sourcePath) {
  MirModule module = buildMacroIr(root, semantic, sourcePath);
  writeMacroIrXml(out, module);
}

}  // namespace mc
