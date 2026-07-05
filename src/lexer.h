#pragma once

#include <vector>

#include "source.h"
#include "token.h"

namespace mc {

class Lexer {
 public:
  explicit Lexer(const SourceFile& source);

  std::vector<Token> tokenize();

 private:
  const SourceFile& source_;
  std::size_t pos_ = 0;
  SourceLocation loc_;

  bool eof(std::size_t lookahead = 0) const;
  char peek(std::size_t lookahead = 0) const;
  char advance();

  void skipWhitespaceAndComments();
  Token nextToken();
  Token lexIdentifierOrKeyword();
  Token lexNumber();
  Token lexString();

  void consumeDecimalDigits();
  void consumeHexDigits();
  bool consumeDecimalExponent();
  bool consumeHexExponent();

  Token makeToken(TokenKind kind, SourceLocation begin, SourceLocation end,
                  std::size_t beginOffset) const;
  [[noreturn]] void error(SourceLocation location, const std::string& message) const;
};

}  // namespace mc

