#include "parser.h"

namespace mc {
AstPtr Parser::parseBlock() {
  Token begin = expect(TokenKind::LBrace, "expected '{' to start block");
  auto node = makeNode("Block", begin.range.begin);
  while (!check(TokenKind::RBrace) && !check(TokenKind::End)) {
    node->addChild(parseBlockItem());
  }
  Token end = expect(TokenKind::RBrace, "expected '}' to end block");
  finish(*node, end.range.end);
  return node;
}

AstPtr Parser::parseBlockItem() {
  if (isDeclStart()) {
    return parseDecl();
  }
  return parseStmt();
}

AstPtr Parser::parseStmt() {
  if (check(TokenKind::LBrace)) {
    return parseBlock();
  }

  if (match(TokenKind::KwIf)) {
    Token begin = previous();
    auto node = makeNode("IfStmt", begin.range.begin);
    expect(TokenKind::LParen, "expected '(' after 'if'");
    node->addChild(parseCond());
    expect(TokenKind::RParen, "expected ')' after if condition");
    node->addChild(parseStmt());
    if (match(TokenKind::KwElse)) {
      auto elseNode = makeNode("Else", previous().range.begin);
      elseNode->addChild(parseStmt());
      finish(*elseNode, previous().range.end);
      node->addChild(std::move(elseNode));
    }
    finish(*node, previous().range.end);
    return node;
  }

  if (match(TokenKind::KwWhile)) {
    Token begin = previous();
    auto node = makeNode("WhileStmt", begin.range.begin);
    expect(TokenKind::LParen, "expected '(' after 'while'");
    node->addChild(parseCond());
    expect(TokenKind::RParen, "expected ')' after while condition");
    node->addChild(parseStmt());
    finish(*node, previous().range.end);
    return node;
  }

  if (match(TokenKind::KwBreak)) {
    Token begin = previous();
    auto node = makeNode("BreakStmt", begin.range.begin);
    Token end = expect(TokenKind::Semicolon, "expected ';' after 'break'");
    finish(*node, end.range.end);
    return node;
  }

  if (match(TokenKind::KwContinue)) {
    Token begin = previous();
    auto node = makeNode("ContinueStmt", begin.range.begin);
    Token end = expect(TokenKind::Semicolon, "expected ';' after 'continue'");
    finish(*node, end.range.end);
    return node;
  }

  if (match(TokenKind::KwReturn)) {
    Token begin = previous();
    auto node = makeNode("ReturnStmt", begin.range.begin);
    if (!check(TokenKind::Semicolon)) {
      node->addChild(parseExp());
    }
    Token end = expect(TokenKind::Semicolon, "expected ';' after return statement");
    finish(*node, end.range.end);
    return node;
  }

  if (match(TokenKind::Semicolon)) {
    Token semi = previous();
    auto node = makeNode("EmptyStmt", semi.range.begin);
    finish(*node, semi.range.end);
    return node;
  }

  if (isAssignmentStatement()) {
    auto node = makeNode("AssignStmt", peek().range.begin);
    node->addChild(parseLVal());
    expect(TokenKind::Assign, "expected '=' in assignment");
    node->addChild(parseExp());
    Token end = expect(TokenKind::Semicolon, "expected ';' after assignment");
    finish(*node, end.range.end);
    return node;
  }

  auto node = makeNode("ExprStmt", peek().range.begin);
  node->addChild(parseExp());
  Token end = expect(TokenKind::Semicolon, "expected ';' after expression statement");
  finish(*node, end.range.end);
  return node;
}

}  // namespace mc
