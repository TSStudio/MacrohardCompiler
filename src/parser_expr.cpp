#include "parser.h"

namespace mc {
AstPtr Parser::parseExp() {
  return parseAddExp();
}

AstPtr Parser::parseCond() {
  auto node = makeNode("Cond", peek().range.begin);
  node->addChild(parseLOrExp());
  finish(*node, previous().range.end);
  return node;
}

AstPtr Parser::parseConstExp() {
  auto node = makeNode("ConstExp", peek().range.begin);
  node->addChild(parseAddExp());
  finish(*node, previous().range.end);
  return node;
}

AstPtr Parser::parseLVal() {
  Token name = expect(TokenKind::Identifier, "expected identifier");
  auto node = makeNode("LVal", name.range.begin);
  node->addAttr("name", name.lexeme);
  while (match(TokenKind::LBracket)) {
    Token begin = previous();
    auto index = makeNode("Index", begin.range.begin);
    index->addChild(parseExp());
    Token end = expect(TokenKind::RBracket, "expected ']' after array index");
    finish(*index, end.range.end);
    node->addChild(std::move(index));
  }
  finish(*node, previous().range.end);
  return node;
}

AstPtr Parser::parsePrimaryExp() {
  if (match(TokenKind::LParen)) {
    Token begin = previous();
    auto node = makeNode("ParenExpr", begin.range.begin);
    node->addChild(parseExp());
    Token end = expect(TokenKind::RParen, "expected ')' after expression");
    finish(*node, end.range.end);
    return node;
  }

  if (check(TokenKind::Identifier)) {
    return parseLVal();
  }

  if (match(TokenKind::IntLiteral)) {
    Token token = previous();
    auto node = makeNode("IntLiteral", token.range.begin);
    node->addAttr("value", token.lexeme);
    finish(*node, token.range.end);
    return node;
  }

  if (match(TokenKind::FloatLiteral)) {
    Token token = previous();
    auto node = makeNode("FloatLiteral", token.range.begin);
    node->addAttr("value", token.lexeme);
    finish(*node, token.range.end);
    return node;
  }

  error(peek(), "expected expression");
}

AstPtr Parser::parseUnaryExp() {
  if (check(TokenKind::Identifier) && check(TokenKind::LParen, 1)) {
    Token name = expect(TokenKind::Identifier, "expected function name");
    auto node = makeNode("CallExpr", name.range.begin);
    node->addAttr("callee", name.lexeme);
    expect(TokenKind::LParen, "expected '(' in function call");
    auto args = makeNode("Args", peek().range.begin);
    if (!check(TokenKind::RParen)) {
      args->addChild(parseCallArg());
      while (match(TokenKind::Comma)) {
        args->addChild(parseCallArg());
      }
    }
    Token end = expect(TokenKind::RParen, "expected ')' after function arguments");
    finish(*args, end.range.end);
    node->addChild(std::move(args));
    finish(*node, end.range.end);
    return node;
  }

  if (match(TokenKind::Plus) || match(TokenKind::Minus) || match(TokenKind::Bang)) {
    Token op = previous();
    auto node = makeNode("UnaryExpr", op.range.begin);
    node->addAttr("op", op.lexeme);
    node->addChild(parseUnaryExp());
    finish(*node, previous().range.end);
    return node;
  }

  return parsePrimaryExp();
}

AstPtr Parser::parseMulExp() {
  return parseBinaryRhs(parseUnaryExp(), {TokenKind::Star, TokenKind::Slash, TokenKind::Percent},
                        &Parser::parseUnaryExp);
}

AstPtr Parser::parseAddExp() {
  return parseBinaryRhs(parseMulExp(), {TokenKind::Plus, TokenKind::Minus}, &Parser::parseMulExp);
}

AstPtr Parser::parseRelExp() {
  return parseBinaryRhs(parseAddExp(),
                        {TokenKind::Less, TokenKind::Greater, TokenKind::LessEqual,
                         TokenKind::GreaterEqual},
                        &Parser::parseAddExp);
}

AstPtr Parser::parseEqExp() {
  return parseBinaryRhs(parseRelExp(), {TokenKind::EqualEqual, TokenKind::BangEqual},
                        &Parser::parseRelExp);
}

AstPtr Parser::parseLAndExp() {
  return parseBinaryRhs(parseEqExp(), {TokenKind::AndAnd}, &Parser::parseEqExp);
}

AstPtr Parser::parseLOrExp() {
  return parseBinaryRhs(parseLAndExp(), {TokenKind::OrOr}, &Parser::parseLAndExp);
}

AstPtr Parser::parseCallArg() {
  if (match(TokenKind::StringLiteral)) {
    Token token = previous();
    auto node = makeNode("StringLiteral", token.range.begin);
    node->addAttr("value", token.lexeme);
    finish(*node, token.range.end);
    return node;
  }
  return parseExp();
}


}  // namespace mc
