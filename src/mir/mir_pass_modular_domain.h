#pragma once

#include "mir_pass_support.h"

#include <optional>

namespace mc::mir_detail::modular_domain {

struct Interval {
    std::int64_t lower = 0;
    std::int64_t upper = 0;
};

// A semantic range fact consumed by bounded-remainder lowering.  The producer
// may discover it from recursion, an iterative stage, a guard, or another data-
// flow proof; the consumer deliberately does not inspect how it was proved.
struct Proof {
    std::string producer;
    std::string accessPattern;
    std::string versionGuard;
    std::string array;
    std::string offset;
    std::string extent;
    std::int64_t modulus = 0;
};

std::unordered_map<std::string, std::int64_t> collectIntegerConstants(
    const MirModule& module);
std::set<std::string> collectModuleNames(const MirModule& module);

void attachProof(MirStmt& loop, const Proof& proof);
std::optional<Proof> attachedProof(const MirStmt& loop);

bool canReduceLoop(
    const MirStmt& loop, const Proof& proof,
    const std::unordered_map<std::string, std::int64_t>& constants,
    const std::set<std::string>& names, std::size_t nextTemporary);

bool reduceAttachedDomains(
    MirModule& module,
    const std::unordered_map<std::string, std::int64_t>& constants,
    std::set<std::string>& names, std::size_t& nextTemporary);

}  // namespace mc::mir_detail::modular_domain
