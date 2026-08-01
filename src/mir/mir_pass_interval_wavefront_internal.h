#pragma once

#include "mir_pass_support.h"

namespace mc::mir_detail::interval_wavefront {

struct IntervalNest {
    MirStmt* outer = nullptr;
    MirStmt* inner = nullptr;
    MirStmt* innerInitialization = nullptr;
    MirStmt* outerLatch = nullptr;
    MirStmt* innerLatch = nullptr;
    std::string row;
    std::string column;
    std::vector<std::string> splitInductions;
    const MirExpr* upper = nullptr;
    std::int64_t lower = 0;
    std::string target;
};

bool proveIntervalNest(MirStmt& initialization, MirStmt& outer,
                       const MirFunction& function,
                       const std::set<std::string>& globals,
                       const std::set<std::string>& distinctPairs,
                       IntervalNest& nest);

}  // namespace mc::mir_detail::interval_wavefront
