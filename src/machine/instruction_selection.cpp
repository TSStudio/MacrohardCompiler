#include "instruction_selector_internal.h"

#include <utility>

namespace mc {

MachineModule selectAArch64Instructions(const CfgModule& cfg, AArch64Target target) {
    MachineModule result;
    result.target = target;
    result.sourcePath = cfg.sourcePath;
    for (const CfgGlobal& global : cfg.globals) {
        result.globals.push_back({global.name, global.type, global.isConst, global.elementCount,
                                  global.zeroInitialized, global.initializer});
    }
    for (const CfgString& string : cfg.strings) {
        result.strings.push_back({string.name, string.bytes});
    }
    for (const CfgParallelRegion& region : cfg.parallelRegions) {
        MachineParallelRegion selected;
        selected.name = region.name;
        selected.worker = region.worker;
        selected.reductionOp = region.reductionOp;
        selected.reductionModulus = region.reductionModulus;
        selected.minTrip = region.minTrip;
        selected.strideCapture = region.strideCapture;
        selected.cyclicStrideCapture = region.cyclicStrideCapture;
        selected.threadCount = region.threadCount;
        selected.persistent = region.persistent;
        for (const std::string& type : region.captureTypes) {
            selected.captureClasses.push_back(isel_detail::valueClass(type));
        }
        result.parallelRegions.push_back(std::move(selected));
    }
    for (const CfgFunction& function : cfg.functions) {
        isel_detail::FunctionSelector selector(function, target);
        result.functions.push_back(selector.run());
    }
    return result;
}

}  // namespace mc
