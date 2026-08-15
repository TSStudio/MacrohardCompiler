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

SourceTypeMatch malformed(std::size_t offset, std::string diagnostic) {
    SourceTypeMatch result;
    result.recognizedStart = true;
    result.errorTokenOffset = offset;
    result.diagnostic = std::move(diagnostic);
    return result;
}

std::optional<std::size_t> parseLaneCount(const std::string& text) {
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

std::optional<std::pair<ScalarKind, std::size_t>> compactVectorName(
    std::string_view name) {
    ScalarKind element = ScalarKind::Invalid;
    std::size_t prefix = 0;
    if (name.rfind("int", 0) == 0) {
        element = ScalarKind::Int;
        prefix = 3;
    } else if (name.rfind("float", 0) == 0) {
        element = ScalarKind::Float;
        prefix = 5;
    } else {
        return std::nullopt;
    }
    std::optional<std::size_t> lanes = parseLaneCount(std::string(name.substr(prefix)));
    if (!lanes) return std::nullopt;
    return std::pair<ScalarKind, std::size_t>{element, *lanes};
}

}  // namespace

bool isPreparedVectorType(const Type& type) {
    if (!type.isVector()) return false;
    const std::size_t bytesPerLane = 4;
    const std::size_t bytes = type.vectorLanes * bytesPerLane;
    return bytes == 8 || bytes == 16;
}

SourceTypeMatch matchSourceType(const std::vector<Token>& tokens, std::size_t begin,
                                bool allowVoid) {
    // FINAL-SPEC SWITCHBOARD:
    // Keep every source spelling in this function and canonicalize it to Type.
    // Candidate A is int4, B is Vec4<int>, C is VecType<int,4>, D is
    // VecType<int><4>, and E is fixed-width VecType<int>. Once the official
    // EBNF is published, edit or retain the corresponding branch; do not
    // propagate its spelling into AST consumers, MIR, CFG, or the backend.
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

    if (first.kind != TokenKind::Identifier) return result;

    // Candidate A: int4 / float4.
    if (std::optional<std::pair<ScalarKind, std::size_t>> compact =
            compactVectorName(first.lexeme)) {
        return preparedVector(compact->first, compact->second, 1, 0);
    }

    // Candidate B: Vec4<int>.
    if (first.lexeme.rfind("Vec", 0) == 0 && first.lexeme.size() > 3) {
        std::optional<std::size_t> lanes = parseLaneCount(first.lexeme.substr(3));
        if (lanes) {
            if (!tokenIs(tokens, begin + 1, TokenKind::Less)) {
                return malformed(1, "expected '<' after VecN");
            }
            std::optional<ScalarKind> element = vectorElementAt(tokens, begin + 2);
            if (!element) return malformed(2, "VecN element type must be 'int' or 'float'");
            if (!tokenIs(tokens, begin + 3, TokenKind::Greater)) {
                return malformed(3, "expected '>' after VecN element type");
            }
            return preparedVector(*element, *lanes, 4, 0);
        }
    }

    const bool internalMarker = first.lexeme == "__macrohard_vec";
    const bool vecTypeMarker = first.lexeme == "VecType";
    if (!internalMarker && !vecTypeMarker) return result;

#if MC_FINAL_VEC_TYPE_BARE_I32X4
    // Candidate F: bare VecType, with both element and width fixed by EBNF.
    if (vecTypeMarker && !tokenIs(tokens, begin + 1, TokenKind::Less)) {
        return preparedVector(ScalarKind::Int, 4, 1, 0);
    }
#endif

    // Candidate C: __macrohard_vec<int, 4> or VecType<int, 4>.
    // Candidate D: VecType<int><4>.
    // Candidate E: VecType<int>, with the documented temporary default of 4.
    if (!tokenIs(tokens, begin + 1, TokenKind::Less)) {
        return malformed(1, "expected '<' after vector type marker");
    }
#if MC_FINAL_VEC_TYPE_LANE_FIRST
    // Candidate G: VecType<4, int>.
    if (vecTypeMarker && tokenIs(tokens, begin + 2, TokenKind::IntLiteral) &&
        tokenIs(tokens, begin + 3, TokenKind::Comma)) {
        std::optional<std::size_t> lanes =
            parseLaneCount(tokens[begin + 2].lexeme);
        std::optional<ScalarKind> laneFirstElement =
            vectorElementAt(tokens, begin + 4);
        if (!lanes || !laneFirstElement) {
            return malformed(4,
                             "lane-first vector type requires an integer lane "
                             "count and int/float element type");
        }
        if (!tokenIs(tokens, begin + 5, TokenKind::Greater)) {
            return malformed(5, "expected '>' after vector element type");
        }
        return preparedVector(*laneFirstElement, *lanes, 6, 2);
    }
#endif

    std::optional<ScalarKind> element = vectorElementAt(tokens, begin + 2);
    if (!element) {
        return malformed(2, "vector element type must be 'int' or 'float'");
    }

    if (tokenIs(tokens, begin + 3, TokenKind::Comma)) {
        if (!tokenIs(tokens, begin + 4, TokenKind::IntLiteral)) {
            return malformed(4, "vector lane count must be an integer literal");
        }
        std::optional<std::size_t> lanes = parseLaneCount(tokens[begin + 4].lexeme);
        if (!lanes || *lanes > std::numeric_limits<std::uint16_t>::max()) {
            return malformed(4, "invalid vector lane count");
        }
        if (!tokenIs(tokens, begin + 5, TokenKind::Greater)) {
            return malformed(5, "expected '>' after vector lane count");
        }
        return preparedVector(*element, *lanes, 6, 4);
    }

    if (!tokenIs(tokens, begin + 3, TokenKind::Greater)) {
        return malformed(3, "expected ',' or '>' after vector element type");
    }
#if MC_FINAL_VEC_TYPE_BRACKET_LANES
    // Candidate H: VecType<int>[4]. The bracket belongs to the type and must
    // be consumed here instead of becoming an ordinary array dimension.
    if (vecTypeMarker && tokenIs(tokens, begin + 4, TokenKind::LBracket)) {
        if (!tokenIs(tokens, begin + 5, TokenKind::IntLiteral)) {
            return malformed(5, "vector lane count must be an integer literal");
        }
        std::optional<std::size_t> lanes =
            parseLaneCount(tokens[begin + 5].lexeme);
        if (!lanes || *lanes > std::numeric_limits<std::uint16_t>::max()) {
            return malformed(5, "invalid vector lane count");
        }
        if (!tokenIs(tokens, begin + 6, TokenKind::RBracket)) {
            return malformed(6, "expected ']' after vector lane count");
        }
        return preparedVector(*element, *lanes, 7, 5);
    }
#endif
    if (!tokenIs(tokens, begin + 4, TokenKind::Less)) {
        if (!vecTypeMarker) {
            return malformed(4, "the internal vector spelling requires an explicit lane count");
        }
        return preparedVector(*element, 4, 4, 0);
    }
    if (!tokenIs(tokens, begin + 5, TokenKind::IntLiteral)) {
        return malformed(5, "vector lane count must be an integer literal");
    }
    std::optional<std::size_t> lanes = parseLaneCount(tokens[begin + 5].lexeme);
    if (!lanes || *lanes > std::numeric_limits<std::uint16_t>::max()) {
        return malformed(5, "invalid vector lane count");
    }
    if (!tokenIs(tokens, begin + 6, TokenKind::Greater)) {
        return malformed(6, "expected '>' after vector lane count");
    }
    return preparedVector(*element, *lanes, 7, 5);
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
    std::string laneText(body.substr(separator + 1));
    std::optional<std::size_t> lanes = parseLaneCount(laneText);
    if (!lanes) return Type::invalid();
    ScalarKind element = ScalarKind::Invalid;
    if (elementName == "i32") element = ScalarKind::Int;
    if (elementName == "f32") element = ScalarKind::Float;
    return Type::fixedVector(element, *lanes);
}

ProvisionalVectorExpr classifyProvisionalVectorExpr(const std::string& name) {
    if (name == "__macrohard_vector") return ProvisionalVectorExpr::Construct;
    if (name == "__macrohard_splat") return ProvisionalVectorExpr::Splat;
    if (name == "__macrohard_extract") return ProvisionalVectorExpr::Extract;
    if (name == "__macrohard_insert") return ProvisionalVectorExpr::Insert;
    return ProvisionalVectorExpr::None;
}

}  // namespace mc
