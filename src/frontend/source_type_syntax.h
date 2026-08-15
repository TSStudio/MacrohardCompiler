#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <vector>

#include "token.h"
#include "type.h"

namespace mc {

// This is the only source-syntax adapter for the unpublished finals VecType.
// Everything after parsing consumes the canonical Type stored in astEncoding.
struct SourceTypeMatch {
    bool recognizedStart = false;
    Type type = Type::invalid();
    std::size_t tokenCount = 0;
    std::size_t errorTokenOffset = 0;
    std::string diagnostic;

    bool valid() const { return recognizedStart && type.isValid() && diagnostic.empty(); }
};

enum class SourceVectorTypeSyntax {
    InternalExplicit = MC_VECTOR_TYPE_SYNTAX_INTERNAL_EXPLICIT,
    Compact = MC_VECTOR_TYPE_SYNTAX_COMPACT,
    LanePrefixed = MC_VECTOR_TYPE_SYNTAX_LANE_PREFIXED,
    ElementLane = MC_VECTOR_TYPE_SYNTAX_ELEMENT_LANE,
    NestedLane = MC_VECTOR_TYPE_SYNTAX_NESTED_LANE,
    FixedElement = MC_VECTOR_TYPE_SYNTAX_FIXED_ELEMENT,
    BracketLane = MC_VECTOR_TYPE_SYNTAX_BRACKET_LANE,
    LaneFirst = MC_VECTOR_TYPE_SYNTAX_LANE_FIRST,
    BareI32x4 = MC_VECTOR_TYPE_SYNTAX_BARE_I32X4,
};

inline constexpr SourceVectorTypeSyntax kConfiguredSourceVectorTypeSyntax =
    static_cast<SourceVectorTypeSyntax>(MC_FINAL_VECTOR_TYPE_SYNTAX);

enum class ProvisionalVectorExpr {
    None,
    Construct,
    Splat,
    Extract,
    Insert,
};

SourceTypeMatch matchSourceType(const std::vector<Token>& tokens, std::size_t begin,
                                bool allowVoid);
SourceTypeMatch matchSourceTypeForVectorSyntax(
    const std::vector<Token>& tokens, std::size_t begin, bool allowVoid,
    SourceVectorTypeSyntax vectorSyntax);
std::string encodeAstType(const Type& type);
Type decodeAstType(const std::string& encoding);
bool isPreparedVectorType(const Type& type);
ProvisionalVectorExpr classifyProvisionalVectorExpr(const std::string& name);

}  // namespace mc
