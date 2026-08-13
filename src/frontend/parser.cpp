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

SourceTypeMatch Parser::sourceTypeAt(std::size_t lookahead, bool allowVoid) const {
    return matchSourceType(tokens_, pos_ + lookahead, allowVoid);
}

bool Parser::isBType(std::size_t lookahead) const {
    SourceTypeMatch match = sourceTypeAt(lookahead, false);
    return match.recognizedStart;
}

bool Parser::isFuncType(std::size_t lookahead) const {
    SourceTypeMatch match = sourceTypeAt(lookahead, true);
    return match.recognizedStart;
}

bool Parser::isDeclStart() const {
    return check(TokenKind::KwConst) || isBType();
}

bool Parser::isFuncDefStart() const {
    SourceTypeMatch match = sourceTypeAt(0, true);
    if (!match.valid()) return false;
    return check(TokenKind::Identifier, match.tokenCount) &&
           check(TokenKind::LParen, match.tokenCount + 1);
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
#if MC_FINAL_VEC_SWIZZLE
    // FINAL_VEC_SWIZZLE_TEMPLATE: writable v.x/v.y/v.z/v.w is parsed through
    // the same LVal path as v[constant]. Semantic analysis decides whether
    // that Index denotes array memory or a vector lane.
    if (index + 1 < tokens_.size() && tokens_[index].kind == TokenKind::Dot &&
        tokens_[index + 1].kind == TokenKind::Identifier) {
        index += 2;
    }
#endif
    return index < tokens_.size() && tokens_[index].kind == TokenKind::Assign;
}

std::string Parser::parseBType() {
    SourceTypeMatch match = sourceTypeAt(0, false);
    if (match.valid()) {
        pos_ += match.tokenCount;
        return encodeAstType(match.type);
    }
    if (match.recognizedStart && !match.diagnostic.empty()) {
        error(peek(match.errorTokenOffset), match.diagnostic);
    }
    error(peek(), "expected basic type 'int' or 'float'");
}

std::string Parser::parseFuncType() {
    SourceTypeMatch match = sourceTypeAt(0, true);
    if (match.valid()) {
        pos_ += match.tokenCount;
        return encodeAstType(match.type);
    }
    if (match.recognizedStart && !match.diagnostic.empty()) {
        error(peek(match.errorTokenOffset), match.diagnostic);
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
