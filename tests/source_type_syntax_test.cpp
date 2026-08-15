#include "source_type_syntax.h"

#include <iostream>
#include <string>
#include <utility>
#include <vector>

namespace {

using mc::SourceVectorTypeSyntax;
using mc::Token;
using mc::TokenKind;

Token token(TokenKind kind, std::string spelling) {
    Token result;
    result.kind = kind;
    result.lexeme = std::move(spelling);
    return result;
}

struct SyntaxCase {
    SourceVectorTypeSyntax syntax;
    const char* name;
    std::vector<Token> tokens;
    std::size_t tokenCount;
};

std::vector<SyntaxCase> syntaxCases() {
    constexpr TokenKind Identifier = TokenKind::Identifier;
    constexpr TokenKind IntLiteral = TokenKind::IntLiteral;
    constexpr TokenKind KwInt = TokenKind::KwInt;
    constexpr TokenKind LBracket = TokenKind::LBracket;
    constexpr TokenKind RBracket = TokenKind::RBracket;
    constexpr TokenKind Comma = TokenKind::Comma;
    constexpr TokenKind Less = TokenKind::Less;
    constexpr TokenKind Greater = TokenKind::Greater;
    return {
        {SourceVectorTypeSyntax::InternalExplicit, "internal-explicit", {token(Identifier, "__macrohard_vec"), token(Less, "<"), token(KwInt, "int"), token(Comma, ","), token(IntLiteral, "4"), token(Greater, ">")}, 6},
        {SourceVectorTypeSyntax::Compact, "compact", {token(Identifier, "int4")}, 1},
        {SourceVectorTypeSyntax::LanePrefixed, "lane-prefixed", {token(Identifier, "Vec4"), token(Less, "<"), token(KwInt, "int"), token(Greater, ">")}, 4},
        {SourceVectorTypeSyntax::ElementLane, "element-lane", {token(Identifier, "VecType"), token(Less, "<"), token(KwInt, "int"), token(Comma, ","), token(IntLiteral, "4"), token(Greater, ">")}, 6},
        {SourceVectorTypeSyntax::NestedLane, "nested-lane", {token(Identifier, "VecType"), token(Less, "<"), token(KwInt, "int"), token(Greater, ">"), token(Less, "<"), token(IntLiteral, "4"), token(Greater, ">")}, 7},
        {SourceVectorTypeSyntax::FixedElement, "fixed-element", {token(Identifier, "VecType"), token(Less, "<"), token(KwInt, "int"), token(Greater, ">")}, 4},
        {SourceVectorTypeSyntax::BracketLane, "bracket-lane", {token(Identifier, "VecType"), token(Less, "<"), token(KwInt, "int"), token(Greater, ">"), token(LBracket, "["), token(IntLiteral, "4"), token(RBracket, "]")}, 7},
        {SourceVectorTypeSyntax::LaneFirst, "lane-first", {token(Identifier, "VecType"), token(Less, "<"), token(IntLiteral, "4"), token(Comma, ","), token(KwInt, "int"), token(Greater, ">")}, 6},
        {SourceVectorTypeSyntax::BareI32x4, "bare-i32x4", {token(Identifier, "VecType")}, 1},
    };
}

bool checkAllProfiles() {
    bool ok = true;
    for (const SyntaxCase& test : syntaxCases()) {
        mc::SourceTypeMatch explicitMatch = mc::matchSourceTypeForVectorSyntax(
            test.tokens, 0, false, test.syntax);
        if (!explicitMatch.valid() ||
            explicitMatch.type != mc::Type::fixedVector(mc::ScalarKind::Int, 4) ||
            explicitMatch.tokenCount != test.tokenCount) {
            std::cerr << "profile did not recognize its spelling: " << test.name << '\n';
            ok = false;
        }

        mc::SourceTypeMatch configured =
            mc::matchSourceType(test.tokens, 0, false);
        const bool shouldMatch = test.syntax == mc::kConfiguredSourceVectorTypeSyntax;
        if (configured.valid() != shouldMatch) {
            std::cerr << "configured parser acceptance mismatch for: " << test.name << '\n';
            ok = false;
        }
    }
    return ok;
}

bool checkCanonicalEncoding() {
    mc::Type vector = mc::Type::fixedVector(mc::ScalarKind::Float, 2);
    const std::string encoded = mc::encodeAstType(vector);
    if (encoded != "@fixed-vector:f32:2" || mc::decodeAstType(encoded) != vector) {
        std::cerr << "vector AST type encoding did not round-trip\n";
        return false;
    }
    return true;
}

bool checkMalformedLaneCount() {
    std::vector<Token> tokens = {
        token(TokenKind::Identifier, "VecType"), token(TokenKind::Less, "<"),
        token(TokenKind::KwInt, "int"), token(TokenKind::Comma, ","),
        token(TokenKind::IntLiteral, "8"), token(TokenKind::Greater, ">")};
    mc::SourceTypeMatch match = mc::matchSourceTypeForVectorSyntax(
        tokens, 0, false, SourceVectorTypeSyntax::ElementLane);
    if (match.valid() || !match.recognizedStart || match.diagnostic.empty()) {
        std::cerr << "unsupported vector width was not diagnosed\n";
        return false;
    }
    return true;
}

}  // namespace

int main() {
    return checkAllProfiles() && checkCanonicalEncoding() &&
                   checkMalformedLaneCount()
               ? 0
               : 1;
}
