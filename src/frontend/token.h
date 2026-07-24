#pragma once

#include <string>

#include "source.h"

namespace mc {

enum class TokenKind {
  End,
  Identifier,
  IntLiteral,
  FloatLiteral,
  StringLiteral,

  KwConst,
  KwInt,
  KwFloat,
  KwVoid,
  KwIf,
  KwElse,
  KwWhile,
  KwBreak,
  KwContinue,
  KwReturn,

  LParen,
  RParen,
  LBrace,
  RBrace,
  LBracket,
  RBracket,
  Semicolon,
  Comma,

  Plus,
  Minus,
  Star,
  Slash,
  Percent,
  Bang,
  Assign,

  Less,
  Greater,
  LessEqual,
  GreaterEqual,
  EqualEqual,
  BangEqual,
  AndAnd,
  OrOr,
};

struct Token {
  TokenKind kind = TokenKind::End;
  std::string lexeme;
  SourceRange range;
};

std::string tokenKindName(TokenKind kind);

}  // namespace mc

