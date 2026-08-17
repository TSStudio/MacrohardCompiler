#include "lexer.h"

#include <cctype>
#include <string>
#include <unordered_map>

#include "diagnostic.h"
#include "finals_vector_syntax.h"

namespace mc {

namespace {

bool isIdentifierStart(char c) {
    unsigned char ch = static_cast<unsigned char>(c);
    return c == '_' || std::isalpha(ch);
}

bool isIdentifierPart(char c) {
    unsigned char ch = static_cast<unsigned char>(c);
    return c == '_' || std::isalnum(ch);
}

bool isDecimalDigit(char c) {
    return c >= '0' && c <= '9';
}

bool isHexDigit(char c) {
    unsigned char ch = static_cast<unsigned char>(c);
    return std::isxdigit(ch);
}

TokenKind keywordKind(const std::string& word) {
    static const std::unordered_map<std::string, TokenKind> keywords = {
        {"const", TokenKind::KwConst},
        {"int", TokenKind::KwInt},
        {"float", TokenKind::KwFloat},
        {"void", TokenKind::KwVoid},
        {"if", TokenKind::KwIf},
        {"else", TokenKind::KwElse},
        {"while", TokenKind::KwWhile},
        {"break", TokenKind::KwBreak},
        {"continue", TokenKind::KwContinue},
        {"return", TokenKind::KwReturn},
    };
    auto it = keywords.find(word);
    if (it == keywords.end()) {
        return TokenKind::Identifier;
    }
    return it->second;
}

}  // namespace

Lexer::Lexer(const SourceFile& source) : source_(source) {}

std::vector<Token> Lexer::tokenize() {
    std::vector<Token> tokens;
    while (true) {
        Token token = nextToken();
        tokens.push_back(token);
        if (token.kind == TokenKind::End) {
            break;
        }
    }
    return tokens;
}

bool Lexer::eof(std::size_t lookahead) const {
    return pos_ + lookahead >= source_.text.size();
}

char Lexer::peek(std::size_t lookahead) const {
    if (eof(lookahead)) {
        return '\0';
    }
    return source_.text[pos_ + lookahead];
}

char Lexer::advance() {
    char c = peek();
    if (c == '\0') {
        return c;
    }
    ++pos_;
    ++loc_.offset;
    if (c == '\n') {
        ++loc_.line;
        loc_.column = 1;
    } else {
        ++loc_.column;
    }
    return c;
}

void Lexer::skipWhitespaceAndComments() {
    while (!eof()) {
        char c = peek();
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\v' || c == '\f') {
            advance();
            continue;
        }
        if (c == '/' && peek(1) == '/') {
            while (!eof() && peek() != '\n') {
                advance();
            }
            continue;
        }
        if (c == '/' && peek(1) == '*') {
            SourceLocation begin = loc_;
            advance();
            advance();
            while (!eof()) {
                if (peek() == '*' && peek(1) == '/') {
                    advance();
                    advance();
                    break;
                }
                advance();
            }
            if (eof() && !(source_.text.size() >= 2 && source_.text[source_.text.size() - 2] == '*' &&
                           source_.text[source_.text.size() - 1] == '/')) {
                error(begin, "unterminated block comment");
            }
            continue;
        }
        break;
    }
}

Token Lexer::nextToken() {
    skipWhitespaceAndComments();
    SourceLocation begin = loc_;
    std::size_t beginOffset = pos_;

    if (eof()) {
        return makeToken(TokenKind::End, begin, loc_, beginOffset);
    }

    char c = peek();
    if (isIdentifierStart(c)) {
        return lexIdentifierOrKeyword();
    }
    if (isDecimalDigit(c) || (c == '.' && isDecimalDigit(peek(1)))) {
        return lexNumber();
    }
    if (c == '"') {
        return lexString();
    }

    auto single = [&](TokenKind kind) {
        advance();
        return makeToken(kind, begin, loc_, beginOffset);
    };

    switch (c) {
        case '(':
            return single(TokenKind::LParen);
        case ')':
            return single(TokenKind::RParen);
        case '{':
            return single(TokenKind::LBrace);
        case '}':
            return single(TokenKind::RBrace);
        case '[':
            return single(TokenKind::LBracket);
        case ']':
            return single(TokenKind::RBracket);
        case ';':
            return single(TokenKind::Semicolon);
        case ',':
            return single(TokenKind::Comma);
#if MC_FINAL_VEC_SWIZZLE
        // FINAL_VEC_SWIZZLE_TEMPLATE: decimal literals have already been consumed
        // above, so a remaining dot is unambiguously a postfix lane selector.
        case '.':
            return single(TokenKind::Dot);
#endif
        case '+':
            return single(TokenKind::Plus);
        case '-':
            return single(TokenKind::Minus);
        case '*':
            return single(TokenKind::Star);
        case '/':
            return single(TokenKind::Slash);
        case '%':
            return single(TokenKind::Percent);
#if MC_FINAL_VECTOR_DOT_SYNTAX == MC_VECTOR_DOT_SYNTAX_CARET
        case '^':
            return single(TokenKind::VectorDotCaret);
#endif
        case '!':
            advance();
            if (peek() == '=') {
                advance();
                return makeToken(TokenKind::BangEqual, begin, loc_, beginOffset);
            }
            return makeToken(TokenKind::Bang, begin, loc_, beginOffset);
        case '=':
            advance();
            if (peek() == '=') {
                advance();
                return makeToken(TokenKind::EqualEqual, begin, loc_, beginOffset);
            }
            return makeToken(TokenKind::Assign, begin, loc_, beginOffset);
        case '<':
            advance();
            if (peek() == '=') {
                advance();
                return makeToken(TokenKind::LessEqual, begin, loc_, beginOffset);
            }
            return makeToken(TokenKind::Less, begin, loc_, beginOffset);
        case '>':
            advance();
            if (peek() == '=') {
                advance();
                return makeToken(TokenKind::GreaterEqual, begin, loc_, beginOffset);
            }
            return makeToken(TokenKind::Greater, begin, loc_, beginOffset);
        case '&':
            advance();
            if (peek() == '&') {
                advance();
                return makeToken(TokenKind::AndAnd, begin, loc_, beginOffset);
            }
            error(begin, "unexpected '&'; did you mean '&&'?");
        case '|':
            advance();
            if (peek() == '|') {
                advance();
                return makeToken(TokenKind::OrOr, begin, loc_, beginOffset);
            }
            error(begin, "unexpected '|'; did you mean '||'?");
#if !MC_FINAL_VEC_SWIZZLE
        case '.':
            error(begin, "unexpected '.'; floating literals like '.0' need a digit after '.'");
#endif
        default:
            error(begin, std::string("unexpected character '") + c + "'");
    }
}

Token Lexer::lexIdentifierOrKeyword() {
    SourceLocation begin = loc_;
    std::size_t beginOffset = pos_;
    while (isIdentifierPart(peek())) {
        advance();
    }
    std::string text = source_.text.substr(beginOffset, pos_ - beginOffset);
    return makeToken(keywordKind(text), begin, loc_, beginOffset);
}

Token Lexer::lexNumber() {
    SourceLocation begin = loc_;
    std::size_t beginOffset = pos_;
    bool isFloat = false;

    if (peek() == '.') {
        isFloat = true;
        advance();
        consumeDecimalDigits();
        consumeDecimalExponent();
        return makeToken(TokenKind::FloatLiteral, begin, loc_, beginOffset);
    }

    if (peek() == '0' && (peek(1) == 'x' || peek(1) == 'X')) {
        advance();
        advance();
        consumeHexDigits();
        if (peek() == '.') {
            isFloat = true;
            advance();
            consumeHexDigits();
        }
        if (consumeHexExponent()) {
            isFloat = true;
        }
        return makeToken(isFloat ? TokenKind::FloatLiteral : TokenKind::IntLiteral, begin, loc_,
                         beginOffset);
    }

    consumeDecimalDigits();
    if (peek() == '.') {
        isFloat = true;
        advance();
        consumeDecimalDigits();
    }
    if (consumeDecimalExponent()) {
        isFloat = true;
    }
    return makeToken(isFloat ? TokenKind::FloatLiteral : TokenKind::IntLiteral, begin, loc_,
                     beginOffset);
}

Token Lexer::lexString() {
    SourceLocation begin = loc_;
    std::size_t beginOffset = pos_;
    advance();
    while (!eof()) {
        char c = peek();
        if (c == '"') {
            advance();
            return makeToken(TokenKind::StringLiteral, begin, loc_, beginOffset);
        }
        if (c == '\n' || c == '\r') {
            error(begin, "unterminated string literal");
        }
        if (c == '\\') {
            advance();
            if (eof()) {
                error(begin, "unterminated string literal");
            }
            advance();
            continue;
        }
        advance();
    }
    error(begin, "unterminated string literal");
}

void Lexer::consumeDecimalDigits() {
    while (isDecimalDigit(peek())) {
        advance();
    }
}

void Lexer::consumeHexDigits() {
    while (isHexDigit(peek())) {
        advance();
    }
}

bool Lexer::consumeDecimalExponent() {
    if (peek() != 'e' && peek() != 'E') {
        return false;
    }
    SourceLocation exponent = loc_;
    advance();
    if (peek() == '+' || peek() == '-') {
        advance();
    }
    if (!isDecimalDigit(peek())) {
        error(exponent, "expected decimal digits after exponent marker");
    }
    consumeDecimalDigits();
    return true;
}

bool Lexer::consumeHexExponent() {
    if (peek() != 'p' && peek() != 'P') {
        return false;
    }
    SourceLocation exponent = loc_;
    advance();
    if (peek() == '+' || peek() == '-') {
        advance();
    }
    if (!isDecimalDigit(peek())) {
        error(exponent, "expected decimal digits after hexadecimal float exponent marker");
    }
    consumeDecimalDigits();
    return true;
}

Token Lexer::makeToken(TokenKind kind, SourceLocation begin, SourceLocation end,
                       std::size_t beginOffset) const {
    Token token;
    token.kind = kind;
    token.range = {begin, end};
    token.lexeme = source_.text.substr(beginOffset, end.offset - beginOffset);
    return token;
}

void Lexer::error(SourceLocation location, const std::string& message) const {
    throw CompileError(source_.path, location, message);
}

}  // namespace mc
