#include "cfg_optimization_internal.h"

namespace mc::cfg_opt_detail {
void runEarlyScalarCleanup(CfgFunction& function) {
    for (int round = 0; round < 3; ++round) {
        bool changed = false;
        changed |= eliminateTrivialPhis(function);
        changed |= runSccp(function);
        changed |= runRangePropagation(function);
        changed |= runAlgebraicSimplify(function);
        changed |= runStrengthReduction(function);
        changed |= runShiftAddRecurrenceFusion(function);
        changed |= runRemainderTestSimplify(function);
        changed |= runLocalCse(function);
        changed |= runLocalMemoryForwarding(function);
        changed |= runSinglePredecessorCse(function);
        changed |= runSmallDiamondIfConversion(function);
        changed |= runDce(function);
        if (!changed) break;
    }
    rebuildEdges(function);
}

}  // namespace mc::cfg_opt_detail

namespace mc {

using namespace cfg_opt_detail;
void CfgOptimizationPipeline::run(CfgModule& module) {
    if (optLevel_ <= 0) return;
    propagateConstantScalarGlobals(module);
    runHotLeafInlining(module);
    runHotConstantArgumentInlining(module);
    for (CfgFunction& function : module.functions) runEarlyScalarCleanup(function);
    runHotConstantArgumentInlining(module);
    std::unordered_set<std::string> constantGlobals;
    for (const CfgGlobal& global : module.globals) {
        if (global.isConst) constantGlobals.insert("@" + global.name);
    }
    std::unordered_map<std::string, bool> pureFunctions;
    for (const CfgFunction& function : module.functions) pureFunctions[function.name] = true;
    bool purityChanged = true;
    while (purityChanged) {
        purityChanged = false;
        for (const CfgFunction& function : module.functions) {
            if (!pureFunctions[function.name]) continue;
            bool pure = true;
            for (const auto& block : function.blocks) {
                for (const CfgInstruction& instruction : block->instructions) {
                    if (instructionClobbersMemory(instruction)) {
                        pure = false;
                        break;
                    }
                    if (instruction.opcode == "load" &&
                        (instruction.operands.empty() ||
                         constantGlobals.find(instruction.operands[0].name) == constantGlobals.end())) {
                        pure = false;
                        break;
                    }
                    if (instruction.opcode == "call") {
                        auto callee = pureFunctions.find(instruction.symbol);
                        if (callee == pureFunctions.end() || !callee->second) {
                            pure = false;
                            break;
                        }
                    }
                }
                if (!pure) break;
            }
            if (!pure) {
                pureFunctions[function.name] = false;
                purityChanged = true;
            }
        }
    }
    for (CfgFunction& function : module.functions) {
        for (auto& block : function.blocks) {
            for (CfgInstruction& instruction : block->instructions) {
                if (instruction.opcode == "call") {
                    auto callee = pureFunctions.find(instruction.symbol);
                    instruction.pureCall = callee != pureFunctions.end() && callee->second;
                }
            }
        }
    }
    runGlobalScalarLocalization(module);
    for (CfgFunction& function : module.functions) {
        for (int round = 0; round < 4; ++round) {
            bool changed = false;
            changed |= eliminateTrivialPhis(function);
            changed |= runSccp(function);
            changed |= runRangePropagation(function);
            changed |= runAlgebraicSimplify(function);
            changed |= runStrengthReduction(function);
            changed |= runShiftAddRecurrenceFusion(function);
            changed |= runRemainderTestSimplify(function);
            changed |= runLocalCse(function);
            changed |= runLocalMemoryForwarding(function);
            changed |= runSinglePredecessorCse(function);
            changed |= runSmallDiamondIfConversion(function);
            changed |= analyzeLoopsAndLicm(function);
            changed |= runPointerInductionStrengthReduction(function, constantGlobals);
            changed |= runInductionStrengthReduction(function);
            changed |= runDce(function);
            if (!changed) break;
        }
        // Cortex-A53's pipelined SDIV is cheaper for the measured loop bodies than the
        // reciprocal sequence plus exact correction. Keep the transform available for
        // targets with a different division cost model, but do not enable it in A53 O1.
        rebuildEdges(function);
    }
}

}  // namespace mc
