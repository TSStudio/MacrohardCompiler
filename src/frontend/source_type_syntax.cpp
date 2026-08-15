#include "source_type_syntax.h"

#include <charconv>
#include <limits>
#include <string_view>

namespace mc {

namespace {

constexpr std::string_view kAstVectorPrefix = "@fixed-vector:";

bool tokenIs(const std::vector<Token>& tokens, std::size_t index, TokenKind kind) {
    return index < tokens.size() && tokens[index].kind == kind;
}

bool identifierIs(const std::vector<Token>& tokens, std::size_t index,
                  std::string_view spelling) {
    return tokenIs(tokens, index, TokenKind::Identifier) &&
           tokens[index].lexeme == spelling;
}

SourceTypeMatch malformed(std::size_t offset, std::string diagnostic) {
    SourceTypeMatch result;
    result.recognizedStart = true;
    result.errorTokenOffset = offset;
    result.diagnostic = std::move(diagnostic);
    return result;
}

std::optional<std::size_t> parseLaneCount(std::string_view text) {
    std::size_t result = 0;
    const char* begin = text.data();
    const char* end = begin + text.size();
    auto parsed = std::from_chars(begin, end, result, 10);
    if (parsed.ec != std::errc() || parsed.ptr != end) return std::nullopt;
    return result;
}

std::optional<ScalarKind> vectorElementAt(const std::vector<Token>& tokens,
                                          std::size_t index) {
    if (tokenIs(tokens, index, TokenKind::KwInt)) return ScalarKind::Int;
    if (tokenIs(tokens, index, TokenKind::KwFloat)) return ScalarKind::Float;
    return std::nullopt;
}

SourceTypeMatch preparedVector(ScalarKind element, std::size_t lanes,
                               std::size_t tokenCount,
                               std::size_t laneTokenOffset) {
    SourceTypeMatch result;
    result.recognizedStart = true;
    result.type = Type::fixedVector(element, lanes);
    result.tokenCount = tokenCount;
    if (!isPreparedVectorType(result.type)) {
        result.errorTokenOffset = laneTokenOffset;
        result.diagnostic =
            "the prepared AArch64 backend currently supports 64-bit and 128-bit vectors";
    }
    return result;
}

std::optional<std::size_t> checkedLaneCount(const std::vector<Token>& tokens,
                                            std::size_t index) {
    if (!tokenIs(tokens, index, TokenKind::IntLiteral)) return std::nullopt;
    std::optional<std::size_t> lanes = parseLaneCount(tokens[index].lexeme);
    if (!lanes || *lanes > std::numeric_limits<std::uint16_t>::max()) {
        return std::nullopt;
    }
    return lanes;
}

SourceTypeMatch matchInternalExplicit(const std::vector<Token>& tokens,
                                      std::size_t begin) {
    if (!identifierIs(tokens, begin, kInternalVectorTypeMarker)) return {};
    if (!tokenIs(tokens, begin + 1, TokenKind::Less)) {
        return malformed(1, "expected '<' after internal vector type marker");
    }
    std::optional<ScalarKind> element = vectorElementAt(tokens, begin + 2);
    if (!element) return malformed(2, "vector element type must be 'int' or 'float'");
    if (!tokenIs(tokens, begin + 3, TokenKind::Comma)) {
        return malformed(3, "expected ',' after vector element type");
    }
    std::optional<std::size_t> lanes = checkedLaneCount(tokens, begin + 4);
    if (!lanes) return malformed(4, "vector lane count must be an integer literal");
    if (!tokenIs(tokens, begin + 5, TokenKind::Greater)) {
        return malformed(5, "expected '>' after vector lane count");
    }
    return preparedVector(*element, *lanes, 6, 4);
}

SourceTypeMatch matchCompact(const std::vector<Token>& tokens, std::size_t begin) {
    if (!tokenIs(tokens, begin, TokenKind::Identifier)) return {};
    const std::string_view name = tokens[begin].lexeme;
    ScalarKind element = ScalarKind::Invalid;
    std::size_t prefixLength = 0;
    if (name.rfind(kCompactIntVectorTypeMarker, 0) == 0) {
        element = ScalarKind::Int;
        prefixLength = kCompactIntVectorTypeMarker.size();
    } else if (name.rfind(kCompactFloatVectorTypeMarker, 0) == 0) {
        element = ScalarKind::Float;
        prefixLength = kCompactFloatVectorTypeMarker.size();
    } else {
        return {};
    }
    std::optional<std::size_t> lanes = parseLaneCount(name.substr(prefixLength));
    if (!lanes) return {};
    return preparedVector(element, *lanes, 1, 0);
}

SourceTypeMatch matchLanePrefixed(const std::vector<Token>& tokens,
                                  std::size_t begin) {
    if (!tokenIs(tokens, begin, TokenKind::Identifier)) return {};
    const std::string_view name = tokens[begin].lexeme;
    if (name.rfind(kLanePrefixedVectorTypeMarker, 0) != 0 ||
        name.size() == kLanePrefixedVectorTypeMarker.size()) {
        return {};
    }
    std::optional<std::size_t> lanes =
        parseLaneCount(name.substr(kLanePrefixedVectorTypeMarker.size()));
    if (!lanes) return {};
    if (!tokenIs(tokens, begin + 1, TokenKind::Less)) {
        return malformed(1, "expected '<' after lane-prefixed vector type");
    }
    std::optional<ScalarKind> element = vectorElementAt(tokens, begin + 2);
    if (!element) return malformed(2, "vector element type must be 'int' or 'float'");
    if (!tokenIs(tokens, begin + 3, TokenKind::Greater)) {
        return malformed(3, "expected '>' after vector element type");
    }
    return preparedVector(*element, *lanes, 4, 0);
}

SourceTypeMatch matchElementLane(const std::vector<Token>& tokens,
                                 std::size_t begin) {
    if (!identifierIs(tokens, begin, kFinalVectorTypeMarker)) return {};
    if (!tokenIs(tokens, begin + 1, TokenKind::Less)) {
        return malformed(1, "expected '<' after vector type marker");
    }
    std::optional<ScalarKind> element = vectorElementAt(tokens, begin + 2);
    if (!element) return malformed(2, "vector element type must be 'int' or 'float'");
    if (!tokenIs(tokens, begin + 3, TokenKind::Comma)) {
        return malformed(3, "expected ',' after vector element type");
    }
    std::optional<std::size_t> lanes = checkedLaneCount(tokens, begin + 4);
    if (!lanes) return malformed(4, "vector lane count must be an integer literal");
    if (!tokenIs(tokens, begin + 5, TokenKind::Greater)) {
        return malformed(5, "expected '>' after vector lane count");
    }
    return preparedVector(*element, *lanes, 6, 4);
}

SourceTypeMatch matchNestedLane(const std::vector<Token>& tokens,
                                std::size_t begin) {
    if (!identifierIs(tokens, begin, kFinalVectorTypeMarker)) return {};
    if (!tokenIs(tokens, begin + 1, TokenKind::Less)) {
        return malformed(1, "expected '<' after vector type marker");
    }
    std::optional<ScalarKind> element = vectorElementAt(tokens, begin + 2);
    if (!element) return malformed(2, "vector element type must be 'int' or 'float'");
    if (!tokenIs(tokens, begin + 3, TokenKind::Greater)) {
        return malformed(3, "expected '>' after vector element type");
    }
    if (!tokenIs(tokens, begin + 4, TokenKind::Less)) {
        return malformed(4, "expected '<' before vector lane count");
    }
    std::optional<std::size_t> lanes = checkedLaneCount(tokens, begin + 5);
    if (!lanes) return malformed(5, "vector lane count must be an integer literal");
    if (!tokenIs(tokens, begin + 6, TokenKind::Greater)) {
        return malformed(6, "expected '>' after vector lane count");
    }
    return preparedVector(*element, *lanes, 7, 5);
}

SourceTypeMatch matchFixedElement(const std::vector<Token>& tokens,
                                  std::size_t begin) {
    if (!identifierIs(tokens, begin, kFinalVectorTypeMarker)) return {};
    if (!tokenIs(tokens, begin + 1, TokenKind::Less)) {
        return malformed(1, "expected '<' after vector type marker");
    }
    std::optional<ScalarKind> element = vectorElementAt(tokens, begin + 2);
    if (!element) return malformed(2, "vector element type must be 'int' or 'float'");
    if (!tokenIs(tokens, begin + 3, TokenKind::Greater)) {
        return malformed(3, "expected '>' after vector element type");
    }
    if (tokenIs(tokens, begin + 4, TokenKind::Less) ||
        tokenIs(tokens, begin + 4, TokenKind::LBracket)) {
        return malformed(4,
                         "the selected vector type grammar fixes the lane count");
    }
    return preparedVector(*element, kFixedVectorLaneCount, 4, 0);
}

SourceTypeMatch matchBracketLane(const std::vector<Token>& tokens,
                                 std::size_t begin) {
    if (!identifierIs(tokens, begin, kFinalVectorTypeMarker)) return {};
    if (!tokenIs(tokens, begin + 1, TokenKind::Less)) {
        return malformed(1, "expected '<' after vector type marker");
    }
    std::optional<ScalarKind> element = vectorElementAt(tokens, begin + 2);
    if (!element) return malformed(2, "vector element type must be 'int' or 'float'");
    if (!tokenIs(tokens, begin + 3, TokenKind::Greater)) {
        return malformed(3, "expected '>' after vector element type");
    }
    if (!tokenIs(tokens, begin + 4, TokenKind::LBracket)) {
        return malformed(4, "expected '[' before vector lane count");
    }
    std::optional<std::size_t> lanes = checkedLaneCount(tokens, begin + 5);
    if (!lanes) return malformed(5, "vector lane count must be an integer literal");
    if (!tokenIs(tokens, begin + 6, TokenKind::RBracket)) {
        return malformed(6, "expected ']' after vector lane count");
    }
    return preparedVector(*element, *lanes, 7, 5);
}

SourceTypeMatch matchLaneFirst(const std::vector<Token>& tokens,
                               std::size_t begin) {
    if (!identifierIs(tokens, begin, kFinalVectorTypeMarker)) return {};
    if (!tokenIs(tokens, begin + 1, TokenKind::Less)) {
        return malformed(1, "expected '<' after vector type marker");
    }
    std::optional<std::size_t> lanes = checkedLaneCount(tokens, begin + 2);
    if (!lanes) return malformed(2, "vector lane count must be an integer literal");
    if (!tokenIs(tokens, begin + 3, TokenKind::Comma)) {
        return malformed(3, "expected ',' after vector lane count");
    }
    std::optional<ScalarKind> element = vectorElementAt(tokens, begin + 4);
    if (!element) return malformed(4, "vector element type must be 'int' or 'float'");
    if (!tokenIs(tokens, begin + 5, TokenKind::Greater)) {
        return malformed(5, "expected '>' after vector element type");
    }
    return preparedVector(*element, *lanes, 6, 2);
}

SourceTypeMatch matchBareI32x4(const std::vector<Token>& tokens,
                               std::size_t begin) {
    if (!identifierIs(tokens, begin, kFinalVectorTypeMarker)) return {};
    if (tokenIs(tokens, begin + 1, TokenKind::Less)) {
        return malformed(1, "the selected vector type grammar has no type arguments");
    }
    return preparedVector(ScalarKind::Int, kFixedVectorLaneCount, 1, 0);
}

SourceTypeMatch matchSelectedVectorType(const std::vector<Token>& tokens,
                                        std::size_t begin,
                                        SourceVectorTypeSyntax syntax) {
    switch (syntax) {
        case SourceVectorTypeSyntax::InternalExplicit:
            return matchInternalExplicit(tokens, begin);
        case SourceVectorTypeSyntax::Compact:
            return matchCompact(tokens, begin);
        case SourceVectorTypeSyntax::LanePrefixed:
            return matchLanePrefixed(tokens, begin);
        case SourceVectorTypeSyntax::ElementLane:
            return matchElementLane(tokens, begin);
        case SourceVectorTypeSyntax::NestedLane:
            return matchNestedLane(tokens, begin);
        case SourceVectorTypeSyntax::FixedElement:
            return matchFixedElement(tokens, begin);
        case SourceVectorTypeSyntax::BracketLane:
            return matchBracketLane(tokens, begin);
        case SourceVectorTypeSyntax::LaneFirst:
            return matchLaneFirst(tokens, begin);
        case SourceVectorTypeSyntax::BareI32x4:
            return matchBareI32x4(tokens, begin);
    }
    return {};
}

}  // namespace

bool isPreparedVectorType(const Type& type) {
    if (!type.isVector()) return false;
    constexpr std::size_t bytesPerLane = 4;
    const std::size_t bytes = type.vectorLanes * bytesPerLane;
    return bytes == 8 || bytes == 16;
}

SourceTypeMatch matchSourceTypeForVectorSyntax(
    const std::vector<Token>& tokens, std::size_t begin, bool allowVoid,
    SourceVectorTypeSyntax vectorSyntax) {
    SourceTypeMatch result;
    if (begin >= tokens.size()) return result;

    const Token& first = tokens[begin];
    if (first.kind == TokenKind::KwInt || first.kind == TokenKind::KwFloat ||
        (allowVoid && first.kind == TokenKind::KwVoid)) {
        result.recognizedStart = true;
        result.tokenCount = 1;
        if (first.kind == TokenKind::KwInt) result.type = Type::intType();
        if (first.kind == TokenKind::KwFloat) result.type = Type::floatType();
        if (first.kind == TokenKind::KwVoid) result.type = Type::voidType();
        return result;
    }
    return matchSelectedVectorType(tokens, begin, vectorSyntax);
}

SourceTypeMatch matchSourceType(const std::vector<Token>& tokens,
                                std::size_t begin, bool allowVoid) {
    return matchSourceTypeForVectorSyntax(tokens, begin, allowVoid,
                                          kConfiguredSourceVectorTypeSyntax);
}

std::string encodeAstType(const Type& type) {
    if (type.isVector()) {
        return std::string(kAstVectorPrefix) + scalarKindName(type.scalar) + ":" +
               std::to_string(type.vectorLanes);
    }
    if (type == Type::intType()) return "int";
    if (type == Type::floatType()) return "float";
    if (type == Type::voidType()) return "void";
    return "invalid";
}

Type decodeAstType(const std::string& encoding) {
    if (encoding == "int" || encoding == "i32") return Type::intType();
    if (encoding == "float" || encoding == "f32") return Type::floatType();
    if (encoding == "void") return Type::voidType();
    if (encoding == "string") return Type::stringType();
    if (encoding.rfind(kAstVectorPrefix, 0) != 0) return Type::invalid();

    std::string_view body(encoding.data() + kAstVectorPrefix.size(),
                          encoding.size() - kAstVectorPrefix.size());
    std::size_t separator = body.find(':');
    if (separator == std::string_view::npos) return Type::invalid();
    std::string_view elementName = body.substr(0, separator);
    std::optional<std::size_t> lanes = parseLaneCount(body.substr(separator + 1));
    if (!lanes) return Type::invalid();
    ScalarKind element = ScalarKind::Invalid;
    if (elementName == "i32") element = ScalarKind::Int;
    if (elementName == "f32") element = ScalarKind::Float;
    return Type::fixedVector(element, *lanes);
}

ProvisionalVectorExpr classifyProvisionalVectorExpr(const std::string& name) {
#if MC_FINAL_VEC_PROVISIONAL_INTRINSICS
    if (name == "__macrohard_vector") return ProvisionalVectorExpr::Construct;
    if (name == "__macrohard_splat") return ProvisionalVectorExpr::Splat;
    if (name == "__macrohard_extract") return ProvisionalVectorExpr::Extract;
    if (name == "__macrohard_insert") return ProvisionalVectorExpr::Insert;
#else
    (void)name;
#endif
    return ProvisionalVectorExpr::None;
}

}  // namespace mc
