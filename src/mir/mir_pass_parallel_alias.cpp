#include "mir_pass_support.h"

namespace mc::mir_detail {

std::string parallelAliasPair(std::string lhs, std::string rhs) {
    if (rhs < lhs) std::swap(lhs, rhs);
    return lhs + "\n" + rhs;
}

bool matchRowMajorIndex(const MirExpr& expr, const std::string& outer,
                        const std::string& inner, const std::string& stride) {
    if (expr.kind != MirExprKind::Binary || expr.op != "+" ||
        expr.operands.size() != 2) {
        return false;
    }
    auto matchesProduct = [&](const MirExpr& product) {
        if (product.kind != MirExprKind::Binary || product.op != "*" ||
            product.operands.size() != 2) {
            return false;
        }
        const std::string* lhs = scalarLoadName(product.operands[0].get());
        const std::string* rhs = scalarLoadName(product.operands[1].get());
        return (lhs && *lhs == outer && exprSummary(*product.operands[1]) == stride) ||
               (rhs && *rhs == outer && exprSummary(*product.operands[0]) == stride);
    };
    const std::string* lhs = scalarLoadName(expr.operands[0].get());
    const std::string* rhs = scalarLoadName(expr.operands[1].get());
    return (matchesProduct(*expr.operands[0]) && rhs && *rhs == inner) ||
           (matchesProduct(*expr.operands[1]) && lhs && *lhs == inner);
}

bool exprContainsAddress(const MirExpr* expr, const MirAddress* target);

bool addressContainsAddress(const MirAddress* address, const MirAddress* target) {
    if (!address) return false;
    if (address == target) return true;
    return std::any_of(address->indices.begin(), address->indices.end(),
                       [&](const MirExprPtr& index) {
                           return exprContainsAddress(index.get(), target);
                       });
}

bool exprContainsAddress(const MirExpr* expr, const MirAddress* target) {
    if (!expr) return false;
    if (addressContainsAddress(expr->address.get(), target)) return true;
    return std::any_of(expr->operands.begin(), expr->operands.end(),
                       [&](const MirExprPtr& operand) {
                           return exprContainsAddress(operand.get(), target);
                       });
}

bool initContainsAddress(const MirInit* init, const MirAddress* target) {
    if (!init) return false;
    if (exprContainsAddress(init->expr.get(), target)) return true;
    return std::any_of(init->children.begin(), init->children.end(),
                       [&](const MirInitPtr& child) {
                           return initContainsAddress(child.get(), target);
                       });
}

bool stmtContainsAddress(const MirStmt& stmt, const MirAddress* target) {
    if (addressContainsAddress(stmt.address.get(), target) ||
        addressContainsAddress(stmt.sourceAddress.get(), target) ||
        addressContainsAddress(stmt.coefficientAddress.get(), target) ||
        initContainsAddress(stmt.local.init.get(), target) ||
        exprContainsAddress(stmt.expr.get(), target) ||
        exprContainsAddress(stmt.secondaryExpr.get(), target) ||
        exprContainsAddress(stmt.condition.get(), target)) {
        return true;
    }
    for (const MirExprPtr& operand : stmt.operands) {
        if (exprContainsAddress(operand.get(), target)) return true;
    }
    if (stmt.thenStmt && stmtContainsAddress(*stmt.thenStmt, target)) return true;
    if (stmt.elseStmt && stmtContainsAddress(*stmt.elseStmt, target)) return true;
    if (stmt.body && stmtContainsAddress(*stmt.body, target)) return true;
    return std::any_of(stmt.statements.begin(), stmt.statements.end(),
                       [&](const MirStmtPtr& child) {
                           return stmtContainsAddress(*child, target);
                       });
}

bool addressUsesRowMajorPartition(const MirAddress& address, const std::string& outer,
                                  const MirStmt& stmt) {
    if (stmt.kind == MirStmtKind::While && stmt.metadata.find("canonical") != stmt.metadata.end() &&
        stmt.metadata.at("canonical") == "true" && stmt.metadata.at("lower") == "0" &&
        stmt.metadata.at("step") == "1" && stmt.metadata.at("bound_op") == "<" &&
        address.indices.size() == 1 && stmt.condition &&
        stmt.condition->kind == MirExprKind::Binary &&
        stmt.condition->operands.size() == 2) {
        const std::string inner = stmt.metadata.at("induction");
        const std::string stride = exprSummary(*stmt.condition->operands[1]);
        if (!inner.empty() && stmt.body && stmtContainsAddress(*stmt.body, &address) &&
            matchRowMajorIndex(*address.indices[0], outer, inner, stride)) {
            return true;
        }
    }
    if (stmt.thenStmt && addressUsesRowMajorPartition(address, outer, *stmt.thenStmt)) return true;
    if (stmt.elseStmt && addressUsesRowMajorPartition(address, outer, *stmt.elseStmt)) return true;
    if (stmt.body && addressUsesRowMajorPartition(address, outer, *stmt.body)) return true;
    for (const MirStmtPtr& child : stmt.statements) {
        if (addressUsesRowMajorPartition(address, outer, *child)) return true;
    }
    return false;
}

struct EqualSliceIndex {
    std::int64_t inductionCoefficient = 0;
    std::int64_t tripCoefficient = 0;
    std::vector<std::string> invariantTerms;
};

bool decomposeEqualSliceIndex(const MirExpr& expr, const std::string& induction,
                              const std::string& tripSummary, std::int64_t sign,
                              EqualSliceIndex& result) {
    if (expr.kind == MirExprKind::Binary && expr.operands.size() == 2 &&
        (expr.op == "+" || expr.op == "-")) {
        return decomposeEqualSliceIndex(*expr.operands[0], induction, tripSummary, sign,
                                        result) &&
               decomposeEqualSliceIndex(*expr.operands[1], induction, tripSummary,
                                        expr.op == "+" ? sign : -sign, result);
    }
    const std::string* loaded = scalarLoadName(&expr);
    if (loaded && *loaded == induction) {
        result.inductionCoefficient += sign;
        return true;
    }
    if (exprSummary(expr) == tripSummary) {
        result.tripCoefficient += sign;
        return true;
    }
    if (exprHasSideEffects(expr) || exprReadsName(&expr, induction)) return false;
    result.invariantTerms.push_back((sign < 0 ? "-" : "+") + exprSummary(expr));
    return true;
}

bool usesEqualLengthSlices(const std::vector<ParallelAccess>& accesses,
                           const std::string& base,
                           const std::string& induction,
                           const MirStmt& loop) {
    if (loop.metadata.find("lower") == loop.metadata.end() ||
        loop.metadata.at("lower") != "0" ||
        loop.metadata.find("step") == loop.metadata.end() ||
        loop.metadata.at("step") != "1" ||
        loop.metadata.find("bound_op") == loop.metadata.end() ||
        loop.metadata.at("bound_op") != "<" || !loop.condition ||
        loop.condition->kind != MirExprKind::Binary ||
        loop.condition->operands.size() != 2 ||
        exprHasSideEffects(*loop.condition->operands[1]) ||
        exprReadsName(loop.condition->operands[1].get(), induction)) {
        return false;
    }
    const std::string tripSummary = exprSummary(*loop.condition->operands[1]);
    std::vector<std::string> commonInvariant;
    bool found = false;
    for (const ParallelAccess& access : accesses) {
        if (!access.address || access.address->name != base) continue;
        if (access.address->indices.size() != 1) return false;
        EqualSliceIndex index;
        if (!decomposeEqualSliceIndex(*access.address->indices[0], induction,
                                      tripSummary, 1, index) ||
            index.inductionCoefficient != 1) {
            return false;
        }
        std::sort(index.invariantTerms.begin(), index.invariantTerms.end());
        if (!found) {
            commonInvariant = std::move(index.invariantTerms);
            found = true;
        } else if (index.invariantTerms != commonInvariant) {
            return false;
        }
    }
    return found;
}

bool disjointDotPrefixRead(const ParallelAccess& read,
                           const ParallelAccess& write,
                           const std::string& induction,
                           const MirStmt& loop) {
    if (read.write || !read.address || !write.address || !read.operation ||
        read.operation->kind != MirStmtKind::VectorMulAdd ||
        read.operation->metadata.find("mode") ==
            read.operation->metadata.end() ||
        read.operation->metadata.at("mode") != "dot-reduction-i32" ||
        read.operation->metadata.find("lower") ==
            read.operation->metadata.end() ||
        read.operation->metadata.at("lower") != "0" ||
        read.operation->metadata.find("bound_op") ==
            read.operation->metadata.end() ||
        read.operation->metadata.at("bound_op") != "<" ||
        read.operation->metadata.find("upper") ==
            read.operation->metadata.end() ||
        loop.metadata.find("lower") == loop.metadata.end() ||
        read.operation->metadata.at("upper") !=
            loop.metadata.at("lower") ||
        read.address->name != write.address->name ||
        read.address->indices.size() != write.address->indices.size()) {
        return false;
    }

    bool partitionDimension = false;
    for (std::size_t dimension = 0;
         dimension < write.address->indices.size(); ++dimension) {
        const MirExpr& readIndex = *read.address->indices[dimension];
        const MirExpr& writeIndex = *write.address->indices[dimension];
        const std::string* written = scalarLoadName(&writeIndex);
        if (written && *written == induction) {
            if (!isScalarConst(readIndex) || intValue(readIndex) != 0 ||
                partitionDimension) {
                return false;
            }
            partitionDimension = true;
        } else if (exprSummary(readIndex) != exprSummary(writeIndex)) {
            return false;
        }
    }
    return partitionDimension;
}

bool hasStrictPrefixInduction(const MirStmt& statement,
                              const std::string& induction,
                              const std::string& frontier) {
    auto metadataEquals = [&](const std::string& key,
                              const std::string& value) {
        const auto found = statement.metadata.find(key);
        return found != statement.metadata.end() && found->second == value;
    };
    if (statement.kind == MirStmtKind::While &&
        metadataEquals("canonical", "true") && metadataEquals("lower", "0") &&
        metadataEquals("step", "1") && metadataEquals("bound_op", "<") &&
        statement.metadata.find("induction") != statement.metadata.end() &&
        statement.metadata.at("induction") == induction && statement.condition &&
        statement.condition->kind == MirExprKind::Binary &&
        statement.condition->operands.size() == 2 &&
        isLoadOf(statement.condition->operands[1].get(), frontier)) {
        return true;
    }
    if (statement.thenStmt &&
        hasStrictPrefixInduction(*statement.thenStmt, induction, frontier)) {
        return true;
    }
    if (statement.elseStmt &&
        hasStrictPrefixInduction(*statement.elseStmt, induction, frontier)) {
        return true;
    }
    if (statement.body &&
        hasStrictPrefixInduction(*statement.body, induction, frontier)) {
        return true;
    }
    return std::any_of(statement.statements.begin(), statement.statements.end(),
                       [&](const MirStmtPtr& child) {
                           return hasStrictPrefixInduction(*child, induction,
                                                           frontier);
                       });
}

bool isStrictPrefixIndex(const MirExpr& index, const std::string& frontier,
                         const MirStmt& body) {
    const std::string* name = scalarLoadName(&index);
    if (name) {
        return *name == frontier ||
               hasStrictPrefixInduction(body, *name, frontier);
    }
    std::int64_t coefficient = 0;
    std::int64_t offset = 0;
    return affineInductionIndex(index, frontier, coefficient, offset) &&
           coefficient == 1 && offset <= 0;
}

bool isStrictPrefixVectorRead(const ParallelAccess& read,
                              std::size_t dimension,
                              const std::string& frontier) {
    if (!read.operation ||
        read.operation->kind != MirStmtKind::VectorMulAdd ||
        read.operation->metadata.find("mode") ==
            read.operation->metadata.end() ||
        read.operation->metadata.at("mode") != "dot-reduction-i32" ||
        read.operation->metadata.find("lower") ==
            read.operation->metadata.end() ||
        read.operation->metadata.at("lower") != "0" ||
        (read.operation->metadata.find("upper") ==
             read.operation->metadata.end() ||
         (read.operation->metadata.at("upper") != frontier &&
          !isLoadOf(read.operation->expr.get(), frontier))) ||
        dimension >= read.address->indices.size()) {
        return false;
    }
    return isIntegerConstant(read.address->indices[dimension].get(), 0);
}

bool disjointTriangularFrontierRead(const ParallelAccess& read,
                                    const ParallelAccess& write,
                                    const std::string& induction,
                                    const MirStmt& loop) {
    if (read.write || !read.address || !write.address || !loop.body ||
        loop.metadata.find("triangular_frontier") == loop.metadata.end() ||
        loop.metadata.at("triangular_frontier") != "independent-rows" ||
        read.address->name != write.address->name ||
        read.address->indices.size() != 2 ||
        write.address->indices.size() != 2) {
        return false;
    }

    int rowDimension = -1;
    for (int dimension = 0; dimension < 2; ++dimension) {
        if (isLoadOf(write.address->indices[dimension].get(), induction)) {
            if (rowDimension >= 0) return false;
            rowDimension = dimension;
        }
    }
    if (rowDimension < 0) return false;
    const int columnDimension = 1 - rowDimension;
    const std::string* frontier =
        scalarLoadName(write.address->indices[columnDimension].get());
    if (!frontier || *frontier == induction) return false;

    const MirExpr& readRow = *read.address->indices[rowDimension];
    if (isLoadOf(&readRow, induction)) {
        return isStrictPrefixIndex(*read.address->indices[columnDimension],
                                   *frontier, *loop.body) ||
               isStrictPrefixVectorRead(read, columnDimension, *frontier);
    }
    return isStrictPrefixIndex(readRow, *frontier, *loop.body) ||
           isStrictPrefixVectorRead(read, rowDimension, *frontier);
}

bool parallelMemoryIsPartitioned(const std::vector<ParallelAccess>& accesses,
                                 const std::string& induction,
                                 const std::set<std::string>& parameterArrays,
                                 const std::set<std::string>& globalArrays,
                                 const std::set<std::string>& distinctParameterPairs,
                                 const MirStmt* loopBody, const MirStmt* loop,
                                 bool* usedEqualSlices = nullptr) {
    auto symmetricWritesArePartitioned = [&](const std::string& base) {
        if (!loop) return false;
        auto domain = loop->metadata.find("symmetric_pair_domain");
        auto column = loop->metadata.find("symmetric_pair_column");
        auto output = loop->metadata.find("symmetric_pair_output");
        if (domain == loop->metadata.end() ||
            domain->second != "upper_mirrored" ||
            column == loop->metadata.end() || column->second.empty() ||
            output == loop->metadata.end() || output->second != base) {
            return false;
        }
        bool sawForward = false;
        bool sawMirror = false;
        for (const ParallelAccess& access : accesses) {
            if (!access.address || access.address->name != base) continue;
            if (!access.write || access.address->indices.size() != 2) {
                return false;
            }
            const bool forward =
                isLoadOf(access.address->indices[0].get(), induction) &&
                isLoadOf(access.address->indices[1].get(), column->second);
            const bool mirror =
                isLoadOf(access.address->indices[0].get(), column->second) &&
                isLoadOf(access.address->indices[1].get(), induction);
            if (!forward && !mirror) return false;
            sawForward |= forward;
            sawMirror |= mirror;
        }
        return sawForward && sawMirror;
    };

    std::set<std::string> writtenBases;
    for (const ParallelAccess& access : accesses) {
        if (access.write && access.address) writtenBases.insert(access.address->name);
    }
    for (const std::string& written : writtenBases) {
        for (const ParallelAccess& access : accesses) {
            if (!access.address || access.address->name == written) continue;
            const std::string& other = access.address->name;
            const bool mayAliasByParameter =
                (parameterArrays.count(written) != 0 &&
                 (parameterArrays.count(other) != 0 ||
                  globalArrays.count(other) != 0)) ||
                (globalArrays.count(written) != 0 &&
                 parameterArrays.count(other) != 0);
            if (mayAliasByParameter &&
                distinctParameterPairs.find(parallelAliasPair(written, other)) ==
                    distinctParameterPairs.end()) {
                return false;
            }
        }
    }
    std::set<std::string> equalSliceBases;
    if (loop != nullptr) {
        for (const std::string& written : writtenBases) {
            if (usesEqualLengthSlices(accesses, written, induction, *loop)) {
                equalSliceBases.insert(written);
            }
        }
    }
    for (const ParallelAccess& write : accesses) {
        if (!write.write || !write.address) continue;
        bool foundPartition =
            symmetricWritesArePartitioned(write.address->name);
        for (std::size_t dimension = 0; dimension < write.address->indices.size(); ++dimension) {
            std::int64_t expectedCoefficient = 0;
            std::int64_t expectedOffset = 0;
            if (!affineInductionIndex(*write.address->indices[dimension], induction,
                                      expectedCoefficient, expectedOffset) ||
                expectedCoefficient == 0) {
                continue;
            }
            bool commonSlice = true;
            for (const ParallelAccess& other : accesses) {
                if (!other.address || other.address->name != write.address->name) continue;
                if (other.address->indices.size() != write.address->indices.size()) {
                    commonSlice = false;
                    break;
                }
                std::int64_t coefficient = 0;
                std::int64_t offset = 0;
                if (!affineInductionIndex(*other.address->indices[dimension], induction,
                                          coefficient, offset) ||
                    coefficient != expectedCoefficient || offset != expectedOffset) {
                    if (loop && disjointDotPrefixRead(
                                    other, write, induction, *loop)) {
                        continue;
                    }
                    if (loop && disjointTriangularFrontierRead(
                                    other, write, induction, *loop)) {
                        continue;
                    }
                    commonSlice = false;
                    break;
                }
            }
            if (commonSlice) {
                foundPartition = true;
                break;
            }
        }
        if (!foundPartition &&
            equalSliceBases.find(write.address->name) != equalSliceBases.end()) {
            foundPartition = true;
            if (usedEqualSlices) *usedEqualSlices = true;
        }
        if (!foundPartition && loopBody &&
            addressUsesRowMajorPartition(*write.address, induction, *loopBody)) {
            foundPartition = std::all_of(
                accesses.begin(), accesses.end(), [&](const ParallelAccess& other) {
                    return !other.address || other.address->name != write.address->name ||
                           addressUsesRowMajorPartition(*other.address, induction, *loopBody);
                });
        }
        if (!foundPartition) return false;
    }
    return true;
}

std::string joinParallelNames(const std::set<std::string>& names) {
    std::string result;
    for (const std::string& name : names) {
        if (!result.empty()) result += ',';
        result += name;
    }
    return result;
}

void clearParallelMarkMetadata(MirStmt& stmt) {
    static const char* keys[] = {
        "parallel_candidate",
        "parallel_reason",
        "parallel_private",
        "parallel_reductions",
        "parallel_reduction_op",
        "parallel_reduction_modulus",
        "parallel_modular_contribution_nonnegative",
        "parallel_partition",
    };
    for (const char* key : keys) stmt.metadata.erase(key);
}

bool markParallelStmt(MirStmt& stmt, const std::set<std::string>& parameterArrays,
                      const std::set<std::string>& globalArrays,
                      const std::set<std::string>& distinctParameterPairs,
                      const std::unordered_map<std::string, bool>& pureFunctions) {
    bool changed = false;
    const bool isLoop = stmt.kind == MirStmtKind::While;
    MirMetadata originalMetadata;
    if (isLoop) {
        originalMetadata = stmt.metadata;
        clearParallelMarkMetadata(stmt);
    }
    if (stmt.kind == MirStmtKind::While &&
        stmt.metadata["fixed_point_support"] != "") {
        stmt.metadata["parallel_candidate"] = "false";
        stmt.metadata["parallel_reason"] = "fixed_point_support";
    } else if (stmt.kind == MirStmtKind::While &&
               (stmt.metadata["parallel_wavefront_proof"] ==
                    "affine-distance-negative" ||
                stmt.metadata["parallel_wavefront_proof"] ==
                    "contained-strict-subinterval")) {
        const bool effectsSafe =
            stmt.body &&
            stmtCallsOnlyPureScalarFunctions(*stmt.body, pureFunctions) &&
            !stmtHasEscapingLoopControl(*stmt.body);
        stmt.metadata["parallel_candidate"] = effectsSafe ? "true" : "false";
        stmt.metadata["parallel_private"] = "";
        stmt.metadata["parallel_reductions"] = "";
        stmt.metadata["parallel_reason"] =
            effectsSafe
                ? (stmt.metadata["parallel_wavefront_proof"] ==
                           "contained-strict-subinterval"
                       ? "wavefront_independent_intervals"
                       : "wavefront_independent_rows")
                : "side_effect_or_control";
    } else if (stmt.kind == MirStmtKind::While) {
        auto canonicalAttr = stmt.metadata.find("canonical");
        bool canonical = canonicalAttr != stmt.metadata.end() && canonicalAttr->second == "true";
        std::string induction = stmt.metadata["induction"];
        std::set<std::string> locals;
        if (stmt.body) collectDeclaredNames(*stmt.body, locals);
        ParallelScalarUse scalars;
        if (stmt.body) collectParallelScalars(*stmt.body, scalars);
        std::set<std::string> assigned;
        std::set<std::string> exposed;
        if (stmt.body) analyzePrivateAssignments(*stmt.body, assigned, exposed);
        std::set<std::string> privateScalars = locals;
        std::set<std::string> reductions;
        bool scalarSafe = canonical && stmt.body && !induction.empty() &&
                          !scalars.invalidReduction;
        const std::string partitionRecurrenceState =
            stmt.metadata["partition_recurrence_state"];
        for (const std::string& written : scalars.writes) {
            if (written == induction || locals.find(written) != locals.end()) continue;
            if (!partitionRecurrenceState.empty() &&
                written == partitionRecurrenceState) {
                privateScalars.insert(written);
                continue;
            }
            auto reduction = scalars.reductions.find(written);
            if (reduction != scalars.reductions.end() &&
                scalars.storeCounts[written] == scalars.reductionCounts[written]) {
                reductions.insert(written);
            } else if (exposed.find(written) == exposed.end()) {
                privateScalars.insert(written);
            } else {
                scalarSafe = false;
            }
        }
        std::vector<ParallelAccess> accesses;
        scalarSafe = scalarSafe && collectParallelStmtAccesses(*stmt.body, accesses);
        if (stmt.condition) {
            collectParallelExprAccesses(*stmt.condition, accesses);
        }
        const bool callsAreSafe = stmtCallsOnlyPureScalarFunctions(*stmt.body, pureFunctions);
        bool usedEqualSlices = false;
        const bool memoryPartitioned = parallelMemoryIsPartitioned(
            accesses, induction, parameterArrays, globalArrays,
            distinctParameterPairs,
            stmt.body.get(), &stmt, &usedEqualSlices);
        bool ok = scalarSafe && callsAreSafe &&
                  !stmtHasEscapingLoopControl(*stmt.body) &&
                  memoryPartitioned;
        stmt.metadata["parallel_candidate"] = ok ? "true" : "false";
        stmt.metadata["parallel_private"] = joinParallelNames(privateScalars);
        stmt.metadata["parallel_reductions"] = joinParallelNames(reductions);
        if (usedEqualSlices) {
            stmt.metadata["parallel_partition"] = "affine_equal_length_slices";
            stmt.metadata["parallel_threads"] = "4";
        }
        if (!reductions.empty()) {
            const std::string& reduction = *reductions.begin();
            stmt.metadata["parallel_reduction_op"] = scalars.reductions[reduction];
            auto modulus = scalars.reductionModuli.find(reduction);
            if (modulus != scalars.reductionModuli.end()) {
                stmt.metadata["parallel_reduction_modulus"] = std::to_string(modulus->second);
                if (scalars.nonnegativeModularContribution[reduction]) {
                    stmt.metadata["parallel_modular_contribution_nonnegative"] = "true";
                }
            }
        }
        const bool orderedSignedModularReduction =
            ok && stmt.metadata["parallel_reduction_op"] == "mod+" &&
            stmt.metadata["step"] != "1" &&
            stmt.metadata["parallel_modular_contribution_nonnegative"] != "true";
        if (orderedSignedModularReduction) {
            ok = false;
            stmt.metadata["parallel_candidate"] = "false";
        }
        if (!canonical)
            stmt.metadata["parallel_reason"] = "not_canonical";
        else if (!scalarSafe)
            stmt.metadata["parallel_reason"] = "loop_carried_scalar";
        else if (!callsAreSafe || stmtHasEscapingLoopControl(*stmt.body))
            stmt.metadata["parallel_reason"] = "side_effect_or_control";
        else if (orderedSignedModularReduction)
            stmt.metadata["parallel_reason"] =
                "signed_modular_stride_not_composable";
        else if (!memoryPartitioned)
            stmt.metadata["parallel_reason"] = "memory_dependence";
        else if (!reductions.empty())
            stmt.metadata["parallel_reason"] =
                stmt.metadata["parallel_reduction_op"] == "mod+"
                    ? "versioned_nonnegative_modular_reduction"
                    : "associative_integer_reduction";
        else
            stmt.metadata["parallel_reason"] = "doall_partitioned";
    }
    if (isLoop) changed |= stmt.metadata != originalMetadata;
    if (stmt.thenStmt) {
        changed |= markParallelStmt(*stmt.thenStmt, parameterArrays, globalArrays,
                                    distinctParameterPairs,
                                    pureFunctions);
    }
    if (stmt.elseStmt) {
        changed |= markParallelStmt(*stmt.elseStmt, parameterArrays, globalArrays,
                                    distinctParameterPairs,
                                    pureFunctions);
    }
    if (stmt.body) {
        changed |= markParallelStmt(*stmt.body, parameterArrays, globalArrays,
                                    distinctParameterPairs,
                                    pureFunctions);
    }
    for (auto& child : stmt.statements) {
        changed |= markParallelStmt(*child, parameterArrays, globalArrays,
                                    distinctParameterPairs,
                                    pureFunctions);
    }
    return changed;
}

}  // namespace mc::mir_detail
