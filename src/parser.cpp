#include "parser.h"

#include <sstream>

#include "diagnostic.h"

namespace mc {

namespace {

bool containsKind(const std::vector<TokenKind>& kinds, TokenKind kind) {
  for (TokenKind item : kinds) {
    if (item == kind) {
      return true;
    }
  }
  return false;
}

}  // namespace

Parser::Parser(const SourceFile& source, std::vector<Token> tokens)
    : source_(source), tokens_(std::move(tokens)) {}

AstPtr Parser::parseCompUnit() {
  auto node = makeNode("CompUnit", peek().range.begin);
  while (!check(TokenKind::End)) {
    if (isFuncDefStart()) {
      node->addChild(parseFuncDef());
    } else if (isDeclStart()) {
      node->addChild(parseDecl());
    } else {
      error(peek(), "expected declaration or function definition");
    }
  }
  finish(*node, peek().range.end);
  return node;
}

const Token& Parser::peek(std::size_t lookahead) const {
  std::size_t index = pos_ + lookahead;
  if (index >= tokens_.size()) {
    return tokens_.back();
  }
  return tokens_[index];
}

const Token& Parser::previous() const {
  return tokens_[pos_ == 0 ? 0 : pos_ - 1];
}

bool Parser::check(TokenKind kind, std::size_t lookahead) const {
  return peek(lookahead).kind == kind;
}

bool Parser::match(TokenKind kind) {
  if (!check(kind)) {
    return false;
  }
  ++pos_;
  return true;
}

Token Parser::expect(TokenKind kind, const std::string& message) {
  if (!check(kind)) {
    error(peek(), message);
  }
  return tokens_[pos_++];
}

bool Parser::isBType(TokenKind kind) const {
  return kind == TokenKind::KwInt || kind == TokenKind::KwFloat;
}

bool Parser::isFuncType(TokenKind kind) const {
  return isBType(kind) || kind == TokenKind::KwVoid;
}

bool Parser::isDeclStart() const {
  return check(TokenKind::KwConst) || isBType(peek().kind);
}

bool Parser::isFuncDefStart() const {
  if (!isFuncType(peek().kind) || !check(TokenKind::Identifier, 1)) {
    return false;
  }
  return check(TokenKind::LParen, 2);
}

bool Parser::isAssignmentStatement() const {
  if (!check(TokenKind::Identifier)) {
    return false;
  }

  std::size_t index = pos_ + 1;
  while (index < tokens_.size() && tokens_[index].kind == TokenKind::LBracket) {
    int depth = 1;
    ++index;
    while (index < tokens_.size() && depth > 0) {
      if (tokens_[index].kind == TokenKind::LBracket) {
        ++depth;
      } else if (tokens_[index].kind == TokenKind::RBracket) {
        --depth;
      }
      ++index;
    }
    if (depth != 0) {
      return false;
    }
  }
  return index < tokens_.size() && tokens_[index].kind == TokenKind::Assign;
}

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

std::string Parser::parseBType() {
  if (match(TokenKind::KwInt) || match(TokenKind::KwFloat)) {
    return previous().lexeme;
  }
  error(peek(), "expected basic type 'int' or 'float'");
}

std::string Parser::parseFuncType() {
  if (match(TokenKind::KwVoid) || match(TokenKind::KwInt) || match(TokenKind::KwFloat)) {
    return previous().lexeme;
  }
  error(peek(), "expected function return type");
}

AstPtr Parser::parseArrayDim(bool allowOmitted) {
  Token begin = expect(TokenKind::LBracket, "expected '['");
  auto node = makeNode("ArrayDim", begin.range.begin);
  if (allowOmitted && check(TokenKind::RBracket)) {
    node->addAttr("omitted", "true");
  } else {
    node->addAttr("omitted", "false");
    node->addChild(parseConstExp());
  }
  Token end = expect(TokenKind::RBracket, "expected ']' after array dimension");
  finish(*node, end.range.end);
  return node;
}

AstPtr Parser::parseBinaryRhs(AstPtr left, const std::vector<TokenKind>& operators,
                              AstPtr (Parser::*parseOperand)()) {
  while (containsKind(operators, peek().kind)) {
    Token op = tokens_[pos_++];
    auto right = (this->*parseOperand)();
    auto node = makeNode("BinaryExpr", left->range.begin);
    node->addAttr("op", op.lexeme);
    node->addChild(std::move(left));
    node->addChild(std::move(right));
    finish(*node, node->children.back()->range.end);
    left = std::move(node);
  }
  return left;
}

AstPtr Parser::makeNode(const std::string& kind, SourceLocation begin) const {
  return std::make_unique<AstNode>(kind, begin);
}

void Parser::finish(AstNode& node, SourceLocation end) const {
  node.range.end = end;
}

void Parser::error(const Token& token, const std::string& message) const {
  std::ostringstream out;
  out << message;
  if (token.kind != TokenKind::End) {
    out << ", got " << tokenKindName(token.kind) << " `" << token.lexeme << "`";
  } else {
    out << ", got end of file";
  }
  throw CompileError(source_.path, token.range.begin, out.str());
}

}  // namespace mc

