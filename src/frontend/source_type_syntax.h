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

enum class ProvisionalVectorExpr {
    None,
    Construct,
    Splat,
    Extract,
    Insert,
};

SourceTypeMatch matchSourceType(const std::vector<Token>& tokens, std::size_t begin,
                                bool allowVoid);
std::string encodeAstType(const Type& type);
Type decodeAstType(const std::string& encoding);
bool isPreparedVectorType(const Type& type);
ProvisionalVectorExpr classifyProvisionalVectorExpr(const std::string& name);

}  // namespace mc
