#include "token.h"

namespace mc {

std::string tokenKindName(TokenKind kind) {
    switch (kind) {
        case TokenKind::End:
            return "end of file";
        case TokenKind::Identifier:
            return "identifier";
        case TokenKind::IntLiteral:
            return "integer literal";
        case TokenKind::FloatLiteral:
            return "float literal";
        case TokenKind::StringLiteral:
            return "string literal";
        case TokenKind::KwConst:
            return "'const'";
        case TokenKind::KwInt:
            return "'int'";
        case TokenKind::KwFloat:
            return "'float'";
        case TokenKind::KwVoid:
            return "'void'";
        case TokenKind::KwIf:
            return "'if'";
        case TokenKind::KwElse:
            return "'else'";
        case TokenKind::KwWhile:
            return "'while'";
        case TokenKind::KwBreak:
            return "'break'";
        case TokenKind::KwContinue:
            return "'continue'";
        case TokenKind::KwReturn:
            return "'return'";
        case TokenKind::LParen:
            return "'('";
        case TokenKind::RParen:
            return "')'";
        case TokenKind::LBrace:
            return "'{'";
        case TokenKind::RBrace:
            return "'}'";
        case TokenKind::LBracket:
            return "'['";
        case TokenKind::RBracket:
            return "']'";
        case TokenKind::Semicolon:
            return "';'";
        case TokenKind::Comma:
            return "','";
#if MC_FINAL_VEC_SWIZZLE
        case TokenKind::Dot:
            return "'.'";
#endif
        case TokenKind::Plus:
            return "'+'";
        case TokenKind::Minus:
            return "'-'";
        case TokenKind::Star:
            return "'*'";
        case TokenKind::Slash:
            return "'/'";
        case TokenKind::Percent:
            return "'%'";
#if MC_FINAL_VECTOR_DOT_SYNTAX == MC_VECTOR_DOT_SYNTAX_CARET
        case TokenKind::VectorDotCaret:
            return "'^'";
#endif
        case TokenKind::Bang:
            return "'!'";
        case TokenKind::Assign:
            return "'='";
        case TokenKind::Less:
            return "'<'";
        case TokenKind::Greater:
            return "'>'";
        case TokenKind::LessEqual:
            return "'<='";
        case TokenKind::GreaterEqual:
            return "'>='";
        case TokenKind::EqualEqual:
            return "'=='";
        case TokenKind::BangEqual:
            return "'!='";
        case TokenKind::AndAnd:
            return "'&&'";
        case TokenKind::OrOr:
            return "'||'";
    }
    return "token";
}

}  // namespace mc
