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
#if MC_FINAL_VEC_SWIZZLE
    // FINAL_VEC_SWIZZLE_TEMPLATE: encode a writable member as an Index node.
    // The semantic layer, not the parser, decides whether this is a vector
    // lane; this keeps v.w = value on the ordinary assignment path.
    if (match(TokenKind::Dot)) {
        Token member = expect(TokenKind::Identifier, "expected x, y, z, or w after '.'");
        std::int64_t lane = -1;
        if (member.lexeme == "x") lane = 0;
        if (member.lexeme == "y") lane = 1;
        if (member.lexeme == "z") lane = 2;
        if (member.lexeme == "w") lane = 3;
        if (lane < 0) error(member, "vector member must be x, y, z, or w");
        auto index = makeNode("Index", member.range.begin);
        index->addAttr("vectorMember", member.lexeme);
        index->addChild(makeVectorLaneLiteral(member, lane));
        finish(*index, member.range.end);
        node->addChild(std::move(index));
    }
#endif
    finish(*node, previous().range.end);
    return node;
}

AstPtr Parser::parsePrimaryExp() {
#if MC_FINAL_VEC_BRACE_EXPRESSION
    // FINAL_VEC_BRACE_EXPRESSION_TEMPLATE: braces are unambiguous here because
    // this function is entered only in expression context, never for a block.
    if (check(TokenKind::LBrace)) return parseBraceVectorExpr();
#endif
#if MC_FINAL_VEC_BRACKET_EXPRESSION
    // Some vector languages use [a, b, c, d] as an expression literal. In
    // primary-expression position it cannot be confused with an LVal index.
    if (check(TokenKind::LBracket)) return parseBracketVectorExpr();
#endif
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
#if MC_FINAL_VECTOR_DOT_SYNTAX == MC_VECTOR_DOT_SYNTAX_FUNCTION
    if (check(TokenKind::Identifier) &&
        peek().lexeme == kFinalVectorDotFunctionMarker &&
        check(TokenKind::LParen, 1)) {
        return parseVectorDotCall();
    }
#endif
    if (check(TokenKind::Identifier)) {
        ProvisionalVectorExpr operation = classifyProvisionalVectorExpr(peek().lexeme);
        if (operation != ProvisionalVectorExpr::None && check(TokenKind::LParen, 1)) {
            AstPtr result = parseProvisionalVectorExpr(operation);
#if MC_FINAL_VEC_SWIZZLE
            return parseVectorPostfix(std::move(result));
#else
            return result;
#endif
        }
    }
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
#if MC_FINAL_VEC_SWIZZLE
        return parseVectorPostfix(std::move(node));
#else
        return node;
#endif
    }

    if (match(TokenKind::Plus) || match(TokenKind::Minus) || match(TokenKind::Bang)) {
        Token op = previous();
        auto node = makeNode("UnaryExpr", op.range.begin);
        node->addAttr("op", op.lexeme);
        node->addChild(parseUnaryExp());
        finish(*node, previous().range.end);
        return node;
    }

    AstPtr result = parsePrimaryExp();
#if MC_FINAL_VEC_SWIZZLE
    return parseVectorPostfix(std::move(result));
#else
    return result;
#endif
}

AstPtr Parser::parseVectorDotCall() {
    Token name = expect(TokenKind::Identifier, "expected vector dot-product name");
    auto node = makeNode("VectorDotExpr", name.range.begin);
    expect(TokenKind::LParen, "expected '(' after vector dot-product name");
    node->addChild(parseExp());
    expect(TokenKind::Comma, "expected ',' between vector dot-product operands");
    node->addChild(parseExp());
    Token end = expect(TokenKind::RParen,
                       "expected ')' after vector dot-product operands");
    finish(*node, end.range.end);
    return node;
}

#if MC_FINAL_VEC_BRACE_EXPRESSION
AstPtr Parser::parseBraceVectorExpr() {
    Token begin = expect(TokenKind::LBrace, "expected '{' to start vector literal");
    auto node = makeNode("VectorConstructExpr", begin.range.begin);
    if (check(TokenKind::RBrace)) {
        error(peek(), "vector literal cannot be empty");
    }
    node->addChild(parseExp());
    while (match(TokenKind::Comma)) node->addChild(parseExp());
    Token end = expect(TokenKind::RBrace, "expected '}' after vector literal");
    finish(*node, end.range.end);
    return node;
}
#endif

#if MC_FINAL_VEC_BRACKET_EXPRESSION
AstPtr Parser::parseBracketVectorExpr() {
    Token begin =
        expect(TokenKind::LBracket, "expected '[' to start vector literal");
    auto node = makeNode("VectorConstructExpr", begin.range.begin);
    if (check(TokenKind::RBracket)) {
        error(peek(), "vector literal cannot be empty");
    }
    node->addChild(parseExp());
    while (match(TokenKind::Comma)) node->addChild(parseExp());
    Token end = expect(TokenKind::RBracket, "expected ']' after vector literal");
    finish(*node, end.range.end);
    return node;
}
#endif

#if MC_FINAL_VEC_SWIZZLE
AstPtr Parser::makeVectorLaneLiteral(const Token& member, std::int64_t lane) {
    auto literal = makeNode("IntLiteral", member.range.begin);
    literal->addAttr("value", std::to_string(lane));
    finish(*literal, member.range.end);
    return literal;
}

AstPtr Parser::parseVectorPostfix(AstPtr base) {
    while (match(TokenKind::Dot)) {
        Token member = expect(TokenKind::Identifier, "expected x, y, z, or w after '.'");
        std::int64_t lane = -1;
        if (member.lexeme == "x") lane = 0;
        if (member.lexeme == "y") lane = 1;
        if (member.lexeme == "z") lane = 2;
        if (member.lexeme == "w") lane = 3;
        if (lane < 0) error(member, "vector member must be x, y, z, or w");
        auto extract = makeNode("VectorExtractExpr", base->range.begin);
        extract->addChild(std::move(base));
        extract->addChild(makeVectorLaneLiteral(member, lane));
        finish(*extract, member.range.end);
        base = std::move(extract);
    }
    return base;
}
#endif

AstPtr Parser::parseProvisionalVectorExpr(ProvisionalVectorExpr operation) {
    // These temporary intrinsic spellings exercise the complete backend before
    // the finals expression EBNF is published. The official parser should keep
    // producing these four AST kinds, so semantic analysis and later IR layers
    // remain independent of the final surface syntax.
    Token name = expect(TokenKind::Identifier, "expected temporary vector expression name");
    const char* kind = "VectorConstructExpr";
    std::size_t expected = 0;
    if (operation == ProvisionalVectorExpr::Splat) {
        kind = "VectorSplatExpr";
        expected = 2;
    } else if (operation == ProvisionalVectorExpr::Extract) {
        kind = "VectorExtractExpr";
        expected = 2;
    } else if (operation == ProvisionalVectorExpr::Insert) {
        kind = "VectorInsertExpr";
        expected = 3;
    }

    auto node = makeNode(kind, name.range.begin);
    expect(TokenKind::LParen, "expected '(' after temporary vector expression name");
    if (!check(TokenKind::RParen)) {
        node->addChild(parseExp());
        while (match(TokenKind::Comma)) node->addChild(parseExp());
    }
    Token end = expect(TokenKind::RParen, "expected ')' after temporary vector expression");
    finish(*node, end.range.end);
    if (operation == ProvisionalVectorExpr::Construct) {
        if (node->children.size() < 2) {
            error(name, "temporary vector constructor requires at least two lanes");
        }
    } else if (node->children.size() != expected) {
        error(name, "wrong number of operands for temporary vector expression");
    }
    return node;
}

AstPtr Parser::parseMulExp() {
#if MC_FINAL_VECTOR_DOT_SYNTAX == MC_VECTOR_DOT_SYNTAX_CARET
    AstPtr left = parseUnaryExp();
    while (check(TokenKind::Star) || check(TokenKind::Slash) ||
           check(TokenKind::Percent) || check(TokenKind::VectorDotCaret)) {
        Token op = tokens_[pos_++];
        AstPtr right = parseUnaryExp();
        // SysY has no source-level bitwise XOR. In the prepared caret grammar,
        // '^' is exclusively a vector dot product and never a BinaryExpr.
        const char* kind = op.kind == TokenKind::VectorDotCaret
                               ? "VectorDotExpr"
                               : "BinaryExpr";
        auto node = makeNode(kind, left->range.begin);
        if (op.kind != TokenKind::VectorDotCaret) node->addAttr("op", op.lexeme);
        node->addChild(std::move(left));
        node->addChild(std::move(right));
        finish(*node, node->children.back()->range.end);
        left = std::move(node);
    }
    return left;
#else
    return parseBinaryRhs(parseUnaryExp(), {TokenKind::Star, TokenKind::Slash, TokenKind::Percent},
                          &Parser::parseUnaryExp);
#endif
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
