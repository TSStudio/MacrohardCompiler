#include "mir_pass_support.h"

namespace mc::mir_detail {

class ParallelMarkPass final : public MirPass {
public:
    std::string name() const override { return "parallel-mark"; }

    bool run(MirModule& module) override {
        bool changed = false;
        const auto distinctPairs = computeDistinctArrayParameterPairs(module);
        const auto pureFunctions = analyzePureScalarFunctions(module);
        std::set<std::string> globalArrays;
        for (const MirDecl& global : module.globals) {
            if (global.type.isArray()) globalArrays.insert(global.name);
        }
        for (MirFunction& fn : module.functions) {
            if (fn.body) {
                std::set<std::string> parameterArrays;
                for (const ParameterInfo& parameter : fn.params) {
                    if (parameter.type.isArray()) parameterArrays.insert(parameter.name);
                }
                std::set<std::string> visibleGlobalArrays = globalArrays;
                std::set<std::string> localNames;
                collectDeclaredNames(*fn.body, localNames);
                for (const std::string& local : localNames) {
                    visibleGlobalArrays.erase(local);
                }
                for (const ParameterInfo& parameter : fn.params) {
                    visibleGlobalArrays.erase(parameter.name);
                }
                auto pairs = distinctPairs.find(fn.name);
                static const std::set<std::string> none;
                changed |= markParallelStmt(*fn.body, parameterArrays,
                                            visibleGlobalArrays,
                                            pairs == distinctPairs.end() ? none : pairs->second,
                                            pureFunctions);
            }
        }
        return changed;
    }
};

bool markConditionalModularAdds(MirStmtPtr& stmt) {
    if (!stmt) return false;
    bool changed = false;
    if (stmt->kind == MirStmtKind::While &&
        stmt->metadata["parallel_candidate"] == "true" &&
        stmt->metadata["parallel_reduction_op"] == "mod+") {
        changed |=
            stmt->metadata["parallel_modular_conditional_subtract"] != "true";
        stmt->metadata["parallel_modular_conditional_subtract"] = "true";
    }
    changed |= markConditionalModularAdds(stmt->thenStmt);
    changed |= markConditionalModularAdds(stmt->elseStmt);
    changed |= markConditionalModularAdds(stmt->body);
    for (MirStmtPtr& child : stmt->statements) {
        changed |= markConditionalModularAdds(child);
    }
    return changed;
}

class ModularAddStrengthReducePass final : public MirPass {
public:
    std::string name() const override { return "modular-add-strength-reduce"; }

    bool run(MirModule& module) override {
        bool changed = false;
        const auto pureFunctions = analyzePureScalarFunctions(module);
        for (MirFunction& function : module.functions) {
            if (!function.body) continue;
            changed |= markConditionalModularAdds(function.body);
            std::set<std::string> usedNames;
            collectFunctionLocalNames(*function.body, usedNames);
            for (const ParameterInfo& parameter : function.params) {
                usedNames.insert(parameter.name);
            }
            std::size_t nextTemporary = 0;
            changed |= strengthReduceSignedModularReductions(
                function.body, pureFunctions, usedNames, nextTemporary);
            changed |= strengthReduceBoundedRemainders(
                function.body, usedNames, nextTemporary);
        }
        return changed;
    }
};

bool containsIrregularNestedLoop(const MirStmt& stmt) {
    if (stmt.kind == MirStmtKind::While) {
        auto canonical = stmt.metadata.find("canonical");
        auto tailInline = stmt.metadata.find("tail_call_inline");
        const bool stateMachineLoop =
            (tailInline != stmt.metadata.end() && !tailInline->second.empty()) ||
            isIntegerConstant(stmt.condition.get(), 1);
        if ((canonical == stmt.metadata.end() || canonical->second != "true") &&
            stateMachineLoop) {
            return true;
        }
    }
    if (stmt.thenStmt && containsIrregularNestedLoop(*stmt.thenStmt)) return true;
    if (stmt.elseStmt && containsIrregularNestedLoop(*stmt.elseStmt)) return true;
    if (stmt.body && containsIrregularNestedLoop(*stmt.body)) return true;
    return std::any_of(stmt.statements.begin(), stmt.statements.end(),
                       [](const MirStmtPtr& child) {
                           return containsIrregularNestedLoop(*child);
                       });
}

bool markCyclicParallelSchedules(MirStmtPtr& stmt) {
    if (!stmt) return false;
    bool changed = false;
    changed |= markCyclicParallelSchedules(stmt->thenStmt);
    changed |= markCyclicParallelSchedules(stmt->elseStmt);
    changed |= markCyclicParallelSchedules(stmt->body);
    for (MirStmtPtr& child : stmt->statements) {
        changed |= markCyclicParallelSchedules(child);
    }
    if (stmt->kind == MirStmtKind::While &&
        stmt->metadata["parallel_candidate"] == "true" &&
        stmt->metadata["step"] == "1" && stmt->body &&
        containsIrregularNestedLoop(*stmt->body) &&
        stmt->metadata["parallel_schedule"] != "cyclic") {
        stmt->metadata["parallel_schedule"] = "cyclic";
        changed = true;
    }
    return changed;
}

class ParallelCyclicSchedulePass final : public MirPass {
public:
    std::string name() const override { return "parallel-cyclic-schedule"; }

    bool run(MirModule& module) override {
        bool changed = false;
        for (MirFunction& function : module.functions) {
            changed |= markCyclicParallelSchedules(function.body);
        }
        return changed;
    }
};

bool enableVersionedSignedModularLoops(MirStmtPtr& stmt) {
    if (!stmt) return false;
    bool changed = false;
    if (stmt->kind == MirStmtKind::While &&
        stmt->metadata["parallel_reason"] == "signed_modular_stride_not_composable" &&
        stmt->metadata["parallel_reduction_op"] == "mod+") {
        const std::set<std::string> reductions =
            splitParallelNames(stmt->metadata["parallel_reductions"]);
        const std::string reduction =
            reductions.size() == 1 ? *reductions.begin() : "";
        const std::int64_t modulus =
            parseInt(stmt->metadata["parallel_reduction_modulus"]);
        std::function<bool(const MirStmt*)> hasBoundedStep =
            [&](const MirStmt* candidate) {
                if (!candidate) return false;
                if (candidate->kind == MirStmtKind::Block &&
                    candidate->metadata.find("modular_add_strength_reduced") !=
                        candidate->metadata.end() &&
                    candidate->metadata.at("modular_add_strength_reduced") ==
                        "signed_single_correction" &&
                    candidate->metadata.find("modular_reduction") !=
                        candidate->metadata.end() &&
                    candidate->metadata.at("modular_reduction") == reduction &&
                    candidate->metadata.find("modular_modulus") !=
                        candidate->metadata.end() &&
                    parseInt(candidate->metadata.at("modular_modulus")) == modulus) {
                    return true;
                }
                if (hasBoundedStep(candidate->thenStmt.get()) ||
                    hasBoundedStep(candidate->elseStmt.get()) ||
                    hasBoundedStep(candidate->body.get())) {
                    return true;
                }
                return std::any_of(
                    candidate->statements.begin(), candidate->statements.end(),
                    [&](const MirStmtPtr& child) { return hasBoundedStep(child.get()); });
            };
        if (!reduction.empty() && modulus > 0 && hasBoundedStep(stmt->body.get())) {
            stmt->metadata["parallel_candidate"] = "true";
            stmt->metadata["parallel_reason"] =
                "bounded_signed_modular_reduction";
            stmt->metadata["parallel_reduction_op"] = "signed-mod+";
            stmt->metadata["parallel_modular_runtime_version"] = "true";
            changed = true;
        }
    }
    changed |= enableVersionedSignedModularLoops(stmt->thenStmt);
    changed |= enableVersionedSignedModularLoops(stmt->elseStmt);
    changed |= enableVersionedSignedModularLoops(stmt->body);
    for (MirStmtPtr& child : stmt->statements) {
        changed |= enableVersionedSignedModularLoops(child);
    }
    return changed;
}

class ParallelModularVersioningPass final : public MirPass {
public:
    std::string name() const override { return "parallel-modular-versioning"; }

    bool run(MirModule& module) override {
        bool changed = false;
        for (MirFunction& function : module.functions) {
            changed |= enableVersionedSignedModularLoops(function.body);
        }
        return changed;
    }
};

MC_DEFINE_MIR_PASS_FACTORY(ParallelMarkPass)
MC_DEFINE_MIR_PASS_FACTORY(ModularAddStrengthReducePass)
MC_DEFINE_MIR_PASS_FACTORY(ParallelCyclicSchedulePass)
MC_DEFINE_MIR_PASS_FACTORY(ParallelModularVersioningPass)

}  // namespace mc::mir_detail
