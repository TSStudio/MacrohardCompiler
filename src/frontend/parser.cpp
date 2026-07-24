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
