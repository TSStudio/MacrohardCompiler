#pragma once

#include "integer_range.h"
#include "ir.h"

#include <unordered_map>

namespace mc::mir_detail {

using MirScalarRanges = std::unordered_map<std::string, IntegerRange>;

unsigned mirIntegerBitWidth(const Type& type);
IntegerRange mirIntegerTypeRange(const Type& type);
IntegerRange integerRangeFromMetadata(const MirExpr& expression);
IntegerRange integerRangeOf(const MirExpr& expression);
IntegerRange integerRangeOf(const MirExpr& expression,
                            const MirScalarRanges& scalars);
bool annotateMirIntegerRanges(MirModule& module);
void clearMirIntegerRanges(MirModule& module);

}  // namespace mc::mir_detail
