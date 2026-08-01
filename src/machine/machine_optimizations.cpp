#include "machine_optimization_internal.h"

namespace mc {

void optimizeAArch64Machine(MachineModule& module) {
    using namespace machine_opt_detail;
    for (MachineFunction& function : module.functions) {
        simplifyMachineControlFlow(function);
        sinkPureComputations(function);
        FlowInfo flow = analyzeFlow(function);
        std::vector<MachineLoop> loops = findNaturalLoops(function, flow);
        if (expandLoopConstantDivision(function, loops)) {
            flow = analyzeFlow(function);
            loops = findNaturalLoops(function, flow);
        }
        scheduleVirtualLoopBlocks(function, loops, flow);
        applyLoopAwareWeights(function, loops);
        splitHighPressureLiveThroughValues(function, loops, flow);
    }
}

void scheduleAArch64Machine(MachineModule& module) {
    using namespace machine_opt_detail;
    for (MachineFunction& function : module.functions) {
        foldPostAllocationSelectDiamonds(function);
        retargetPostAllocationCopyDefinitions(function);
        removeCoalescedCopies(function);
        simplifyMachineControlFlow(function);
        FlowInfo flow = analyzeFlow(function);
        std::vector<MachineLoop> loops = findNaturalLoops(function, flow);
        if (loops.empty()) continue;
        scheduleLoopBlocks(function, loops);
        retargetPostAllocationCopyDefinitions(function);
        removeCoalescedCopies(function);
    }
}

}  // namespace mc
