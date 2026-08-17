#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "ast.h"
#include "finals_vector_syntax.h"
#include "source.h"
#include "source_type_syntax.h"
#include "token.h"

namespace mc {

class Parser {
public:
    Parser(const SourceFile& source, std::vector<Token> tokens);

    AstPtr parseCompUnit();

private:
    const SourceFile& source_;
    std::vector<Token> tokens_;
    std::size_t pos_ = 0;

    const Token& peek(std::size_t lookahead = 0) const;
    const Token& previous() const;
    bool check(TokenKind kind, std::size_t lookahead = 0) const;
    bool match(TokenKind kind);
    Token expect(TokenKind kind, const std::string& message);

    SourceTypeMatch sourceTypeAt(std::size_t lookahead, bool allowVoid) const;
    bool isBType(std::size_t lookahead = 0) const;
    bool isFuncType(std::size_t lookahead = 0) const;
    bool isDeclStart() const;
    bool isFuncDefStart() const;
    bool isAssignmentStatement() const;

    AstPtr parseDecl();
    AstPtr parseConstDecl();
    AstPtr parseConstDef();
    AstPtr parseConstInitVal();
    AstPtr parseVarDecl();
    AstPtr parseVarDef();
    AstPtr parseInitVal();

    AstPtr parseFuncDef();
    AstPtr parseFuncParam();
    AstPtr parseBlock();
    AstPtr parseBlockItem();
    AstPtr parseStmt();

    AstPtr parseExp();
    AstPtr parseCond();
    AstPtr parseConstExp();
    AstPtr parseLVal();
    AstPtr parsePrimaryExp();
#if MC_FINAL_VEC_BRACE_EXPRESSION
    AstPtr parseBraceVectorExpr();
#endif
#if MC_FINAL_VEC_BRACKET_EXPRESSION
    AstPtr parseBracketVectorExpr();
#endif
#if MC_FINAL_VEC_SWIZZLE
    AstPtr parseVectorPostfix(AstPtr base);
    AstPtr makeVectorLaneLiteral(const Token& member, std::int64_t lane);
#endif
    AstPtr parseUnaryExp();
    AstPtr parseVectorDotCall();
    AstPtr parseMulExp();
    AstPtr parseAddExp();
    AstPtr parseRelExp();
    AstPtr parseEqExp();
    AstPtr parseLAndExp();
    AstPtr parseLOrExp();
    AstPtr parseCallArg();
    AstPtr parseProvisionalVectorExpr(ProvisionalVectorExpr operation);

    std::string parseBType();
    std::string parseFuncType();
    AstPtr parseArrayDim(bool allowOmitted);
    AstPtr parseBinaryRhs(AstPtr left, const std::vector<TokenKind>& operators,
                          AstPtr (Parser::*parseOperand)());

    AstPtr makeNode(const std::string& kind, SourceLocation begin) const;
    void finish(AstNode& node, SourceLocation end) const;
    [[noreturn]] void error(const Token& token, const std::string& message) const;
};

}  // namespace mc
