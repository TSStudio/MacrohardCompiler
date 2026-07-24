#include "parser.h"

namespace mc {
AstPtr Parser::parseDecl() {
  if (check(TokenKind::KwConst)) {
    return parseConstDecl();
  }
  return parseVarDecl();
}

AstPtr Parser::parseConstDecl() {
  Token begin = expect(TokenKind::KwConst, "expected 'const'");
  auto node = makeNode("ConstDecl", begin.range.begin);
  node->addAttr("type", parseBType());
  node->addChild(parseConstDef());
  while (match(TokenKind::Comma)) {
    node->addChild(parseConstDef());
  }
  Token end = expect(TokenKind::Semicolon, "expected ';' after const declaration");
  finish(*node, end.range.end);
  return node;
}

AstPtr Parser::parseConstDef() {
  Token name = expect(TokenKind::Identifier, "expected identifier in const definition");
  auto node = makeNode("ConstDef", name.range.begin);
  node->addAttr("name", name.lexeme);
  while (check(TokenKind::LBracket)) {
    node->addChild(parseArrayDim(false));
  }
  expect(TokenKind::Assign, "expected '=' in const definition");
  node->addChild(parseConstInitVal());
  finish(*node, previous().range.end);
  return node;
}

AstPtr Parser::parseConstInitVal() {
  if (check(TokenKind::LBrace)) {
    Token begin = expect(TokenKind::LBrace, "expected '{'");
    auto node = makeNode("ConstInitList", begin.range.begin);
    if (!check(TokenKind::RBrace)) {
      node->addChild(parseConstInitVal());
      while (match(TokenKind::Comma)) {
        node->addChild(parseConstInitVal());
      }
    }
    Token end = expect(TokenKind::RBrace, "expected '}' after const initializer list");
    finish(*node, end.range.end);
    return node;
  }
  auto node = makeNode("ConstInitExpr", peek().range.begin);
  node->addChild(parseConstExp());
  finish(*node, previous().range.end);
  return node;
}

AstPtr Parser::parseVarDecl() {
  auto node = makeNode("VarDecl", peek().range.begin);
  node->addAttr("type", parseBType());
  node->addChild(parseVarDef());
  while (match(TokenKind::Comma)) {
    node->addChild(parseVarDef());
  }
  Token end = expect(TokenKind::Semicolon, "expected ';' after variable declaration");
  finish(*node, end.range.end);
  return node;
}

AstPtr Parser::parseVarDef() {
  Token name = expect(TokenKind::Identifier, "expected identifier in variable definition");
  auto node = makeNode("VarDef", name.range.begin);
  node->addAttr("name", name.lexeme);
  while (check(TokenKind::LBracket)) {
    node->addChild(parseArrayDim(false));
  }
  if (match(TokenKind::Assign)) {
    node->addChild(parseInitVal());
  }
  finish(*node, previous().range.end);
  return node;
}

AstPtr Parser::parseInitVal() {
  if (check(TokenKind::LBrace)) {
    Token begin = expect(TokenKind::LBrace, "expected '{'");
    auto node = makeNode("InitList", begin.range.begin);
    if (!check(TokenKind::RBrace)) {
      node->addChild(parseInitVal());
      while (match(TokenKind::Comma)) {
        node->addChild(parseInitVal());
      }
    }
    Token end = expect(TokenKind::RBrace, "expected '}' after initializer list");
    finish(*node, end.range.end);
    return node;
  }
  auto node = makeNode("InitExpr", peek().range.begin);
  node->addChild(parseExp());
  finish(*node, previous().range.end);
  return node;
}

AstPtr Parser::parseFuncDef() {
  auto node = makeNode("FuncDef", peek().range.begin);
  node->addAttr("return", parseFuncType());
  Token name = expect(TokenKind::Identifier, "expected function name");
  node->addAttr("name", name.lexeme);
  expect(TokenKind::LParen, "expected '(' after function name");
  auto params = makeNode("Params", peek().range.begin);
  if (!check(TokenKind::RParen)) {
    params->addChild(parseFuncParam());
    while (match(TokenKind::Comma)) {
      params->addChild(parseFuncParam());
    }
  }
  Token rparen = expect(TokenKind::RParen, "expected ')' after function parameters");
  finish(*params, rparen.range.end);
  node->addChild(std::move(params));
  node->addChild(parseBlock());
  finish(*node, previous().range.end);
  return node;
}

AstPtr Parser::parseFuncParam() {
  auto node = makeNode("Param", peek().range.begin);
  node->addAttr("type", parseBType());
  Token name = expect(TokenKind::Identifier, "expected parameter name");
  node->addAttr("name", name.lexeme);
  if (check(TokenKind::LBracket)) {
    node->addAttr("array", "true");
    node->addChild(parseArrayDim(true));
    while (check(TokenKind::LBracket)) {
      node->addChild(parseArrayDim(false));
    }
  } else {
    node->addAttr("array", "false");
  }
  finish(*node, previous().range.end);
  return node;
}


}  // namespace mc
