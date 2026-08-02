#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "ir.h"

namespace mc::mir_detail {

struct AffineForm {
    std::int64_t slope = 0;
    std::int64_t intercept = 0;
};

struct AffineSegment {
    std::int64_t lowerInclusive = 0;
    std::int64_t upperExclusive = 0;
    AffineForm value;
};

bool matchAffineExpression(const MirExpr& expression,
                           const std::string& induction,
                           AffineForm& affine);

bool matchPiecewiseAffine(const MirExpr& expression,
                          const std::string& induction,
                          std::vector<AffineSegment>& segments);

bool sameAffineSegments(const std::vector<AffineSegment>& lhs,
                        const std::vector<AffineSegment>& rhs);

}  // namespace mc::mir_detail
