#pragma once

#include <string>

#include "finals_vector_syntax.h"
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
#if MC_FINAL_VEC_SWIZZLE
    // FINAL_VEC_SWIZZLE_TEMPLATE: enable only if the finals EBNF uses members.
    Dot,
#endif

    Plus,
    Minus,
    Star,
    Slash,
    Percent,
#if MC_FINAL_VECTOR_DOT_SYNTAX == MC_VECTOR_DOT_SYNTAX_CARET
    VectorDotCaret,
#endif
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
