#include "aarch64_emitter_internal.h"

#include <algorithm>
#include <limits>
#include <stdexcept>

namespace mc::aarch64_detail {

std::vector<FunctionEmitter::ArgumentLocation> FunctionEmitter::argumentLocations(
    const MachineInstruction& call) const {
    std::vector<ArgumentLocation> result;
    int nextGpr = 0;
    int nextFpr = 0;
    std::size_t stackOffset = 0;
    for (std::size_t i = 0; i < call.operands.size(); ++i) {
        MachineValueClass cls = call.operands[i].valueClass;
        bool floating = !isGpr(cls);
        bool appleVariadic = apple() && call.symbol == "putf" && i > 0;
        int& nextRegister = floating ? nextFpr : nextGpr;
        ArgumentLocation location;
        location.floating = floating;
        if (!appleVariadic && nextRegister < 8) {
            location.inRegister = true;
            location.index = nextRegister++;
        } else {
            std::size_t size = valueSize(cls);
            std::size_t alignment = apple() ? size : std::max<std::size_t>(8, size);
            stackOffset = (stackOffset + alignment - 1) / alignment * alignment;
            location.stackOffset = stackOffset;
            stackOffset += apple() ? size : std::max<std::size_t>(8, size);
        }
        result.push_back(location);
    }
    return result;
}

void FunctionEmitter::emitCall(const MachineInstruction& call) {
    struct RegisterCopy {
        int destinationPhysical = -1;
        int sourcePhysical = -1;
        MachineValueClass cls = MachineValueClass::Gpr32;
        std::string destination;
        std::string source;
    };

    std::vector<ArgumentLocation> locations = argumentLocations(call);
    for (std::size_t i = 0; i < call.operands.size(); ++i) {
        if (locations[i].inRegister) continue;
        std::string source = readOperand(call.operands[i], 0);
        out_ << "  str " << source << ", [sp, #" << locations[i].stackOffset << "]\n";
    }

    std::vector<RegisterCopy> gprCopies;
    std::vector<RegisterCopy> fprCopies;
    for (std::size_t i = 0; i < call.operands.size(); ++i) {
        if (!locations[i].inRegister) continue;
        const MachineOperand& operand = call.operands[i];
        MachineValueClass cls = call.operands[i].valueClass;
        std::string destination = isGpr(cls) ? gprName(locations[i].index, cls)
                                             : fprName(locations[i].index, cls);
        int sourcePhysical = -1;
        std::string source;
        if (operand.kind == MachineOperandKind::VirtualRegister &&
            !function_.allocation.at(static_cast<std::size_t>(operand.virtualRegister)).spilled) {
            source = physicalName(operand.virtualRegister);
            const MachineRegisterLocation& sourceLocation =
                function_.allocation.at(static_cast<std::size_t>(operand.virtualRegister));
            sourcePhysical = isGpr(cls) ? physicalGpr(sourceLocation.physicalRegister)
                                        : physicalFpr(sourceLocation.physicalRegister);
        } else {
            int scratchIndex = abiScratchIndex(locations[i].index);
            source = readOperand(operand, scratchIndex);
            std::string temporary = scratchName(cls, scratchIndex);
            moveRegister(temporary, source, cls);
            source = std::move(temporary);
            sourcePhysical = isGpr(cls) ? 9 + scratchIndex : 16 + scratchIndex;
        }

        if (sourcePhysical == locations[i].index) continue;
        RegisterCopy copy{locations[i].index,
                          sourcePhysical,
                          cls,
                          std::move(destination),
                          std::move(source)};
        (isGpr(cls) ? gprCopies : fprCopies).push_back(std::move(copy));
    }

    auto emitParallelCopies = [&](std::vector<RegisterCopy>& copies, bool gprBank) {
        while (!copies.empty()) {
            std::size_t ready = copies.size();
            for (std::size_t candidate = 0; candidate < copies.size(); ++candidate) {
                bool destinationStillNeeded = false;
                for (std::size_t other = 0; other < copies.size(); ++other) {
                    if (candidate != other &&
                        copies[other].sourcePhysical == copies[candidate].destinationPhysical) {
                        destinationStillNeeded = true;
                        break;
                    }
                }
                if (!destinationStillNeeded) {
                    ready = candidate;
                    break;
                }
            }

            if (ready == copies.size()) {
                RegisterCopy& cycle = copies.front();
                int scratchIndex = -1;
                for (int abi = 0; abi < 8 && scratchIndex < 0; ++abi) {
                    int candidate = abiScratchIndex(abi);
                    int physical = gprBank ? 9 + candidate : 16 + candidate;
                    bool used = false;
                    for (const RegisterCopy& copy : copies) {
                        if (copy.sourcePhysical == physical) {
                            used = true;
                            break;
                        }
                    }
                    if (!used) scratchIndex = candidate;
                }
                if (scratchIndex < 0) {
                    throw std::runtime_error("unable to resolve call argument register cycle");
                }
                std::string temporary = scratchName(cycle.cls, scratchIndex);
                moveRegister(temporary, cycle.source, cycle.cls);
                cycle.source = std::move(temporary);
                cycle.sourcePhysical = gprBank ? 9 + scratchIndex : 16 + scratchIndex;
                continue;
            }

            RegisterCopy copy = std::move(copies[ready]);
            moveRegister(copy.destination, copy.source, copy.cls);
            copies.erase(copies.begin() + static_cast<std::ptrdiff_t>(ready));
        }
    };

    emitParallelCopies(gprCopies, true);
    emitParallelCopies(fprCopies, false);
    out_ << "  bl " << externalSymbol(call.symbol) << '\n';
    if (call.definition >= 0) {
        MachineValueClass cls =
            function_.virtualRegisters.at(static_cast<std::size_t>(call.definition));
        std::string source = isGpr(cls) ? gprName(0, cls) : fprName(0, cls);
        std::string destination = definitionRegister(call.definition);
        moveRegister(destination, source, cls);
        commitDefinition(call.definition, destination);
    }
}

void FunctionEmitter::emitParallelFor(const MachineInstruction& instruction) {
    const MachineParallelRegion& region = parallelRegion(instruction.symbol);
    if (region.threadCount <= 0 || region.threadCount > kParallelThreadCount ||
        (region.threadCount & (region.threadCount - 1)) != 0) {
        throw std::runtime_error("invalid parallel region thread count");
    }
    const ParallelLayout layout = parallelLayout(region);
    if (instruction.operands.size() != region.captureClasses.size() + 2) {
        throw std::runtime_error("parallel region capture mismatch");
    }
    const std::string context = parallelContextName(region);
    const std::string thunk = parallelThunkName(region);
    std::string sequential = localLabel("parallel_sequential");
    std::string combine = localLabel("parallel_combine");
    std::string done = localLabel("parallel_done");
    emitGlobalAddress("x15", context, 0);
    for (std::size_t index = 0; index < instruction.operands.size(); ++index) {
        MachineValueClass cls = instruction.operands[index].valueClass;
        if (isVector(cls)) {
            throw std::runtime_error(
                "fixed-vector parallel captures require the published VecType runtime ABI");
        }
        std::string source = readOperand(instruction.operands[index], index % 4);
        std::string mnemonic = "str";
        out_ << "  " << mnemonic << ' ' << source << ", [x15, #" << index * 8 << "]\n";
        (void)cls;
    }
    out_ << "  ldr w13, [x15]\n";
    out_ << "  ldr w14, [x15, #8]\n";
    std::int64_t threshold = std::max<std::int64_t>(1, instruction.immediate);
    if (region.strideCapture >= 0) {
        std::size_t strideOffset =
            layout.captureBase + static_cast<std::size_t>(region.strideCapture) * 8;
        out_ << "  ldr w11, [x15, #" << strideOffset << "]\n";
        out_ << "  cmp w11, #0\n";
        out_ << "  b.le " << sequential << '\n';
        out_ << "  sxtw x12, w14\n";
        out_ << "  sxtw x13, w13\n";
        out_ << "  sub x12, x12, x13\n";
        out_ << "  cmp x12, #0\n";
        out_ << "  b.le " << sequential << '\n';
        out_ << "  sxtw x11, w11\n";
        out_ << "  add x10, x12, x11\n";
        out_ << "  sub x10, x10, #1\n";
        out_ << "  sdiv x12, x10, x11\n";
        out_ << "  sxtw x10, w14\n";
        out_ << "  add x10, x10, x11\n";
        out_ << "  sub x10, x10, #1\n";
        emitLoadInteger("x9", static_cast<std::uint64_t>(std::numeric_limits<std::int32_t>::max()),
                        true);
        out_ << "  cmp x10, x9\n";
        out_ << "  b.gt " << sequential << '\n';
    } else {
        out_ << "  subs w12, w14, w13\n";
        out_ << "  b.le " << sequential << '\n';
    }
    if (threshold <= 4095) {
        out_ << "  cmp " << (region.strideCapture >= 0 ? "x12" : "w12") << ", #"
             << threshold << '\n';
    } else {
        emitLoadInteger(region.strideCapture >= 0 ? "x11" : "w11",
                        static_cast<std::uint64_t>(threshold), region.strideCapture >= 0);
        out_ << "  cmp " << (region.strideCapture >= 0 ? "x12, x11" : "w12, w11") << '\n';
    }
    out_ << "  b.lt " << sequential << '\n';

    emitGlobalAddress("x0", thunk, 0);
    out_ << "  mov w1, #" << (region.persistent ? 1 : 0) << '\n';
    out_ << "  mov w2, #" << region.threadCount << '\n';
    out_ << "  bl " << externalSymbol("__macrohard_parallel_dispatch") << '\n';
    out_ << "  b " << combine << '\n';

    out_ << sequential << ":\n";
    out_ << "  mov x0, #" << kParallelThreadCount << '\n';
    out_ << "  bl " << externalSymbol(thunk) << '\n';
    out_ << "  b " << done << '\n';

    out_ << combine << ":\n";
    emitGlobalAddress("x15", context, 0);
    out_ << "  ldr w0, [x15, #" << layout.resultBase << "]\n";
    std::string invalidReduction = localLabel("parallel_reduction_invalid");
    std::string reductionDone = localLabel("parallel_reduction_done");
    const bool signedModularReduction = region.reductionOp == "signed-mod+";
    const bool modularReduction =
        signedModularReduction || region.reductionOp == "mod+";
    if (modularReduction) {
        if (!signedModularReduction) {
            out_ << "  cmp w0, #0\n";
            out_ << "  b.lt " << invalidReduction << '\n';
        }
        emitLoadInteger("w12", static_cast<std::uint32_t>(region.reductionModulus), false);
    }
    for (int tid = 1; tid < region.threadCount; ++tid) {
        out_ << "  ldr w14, [x15, #" << layout.resultBase + tid * 8 << "]\n";
        if (region.reductionOp == "+") out_ << "  add w0, w0, w14\n";
        if (region.reductionOp == "^") out_ << "  eor w0, w0, w14\n";
        if (region.reductionOp == "|") out_ << "  orr w0, w0, w14\n";
        if (region.reductionOp == "&") out_ << "  and w0, w0, w14\n";
        if (modularReduction) {
            if (!signedModularReduction) {
                out_ << "  cmp w14, #0\n";
                out_ << "  b.lt " << invalidReduction << '\n';
            }
            out_ << "  add w0, w0, w14\n";
            if (signedModularReduction) {
                out_ << "  sdiv w11, w0, w12\n";
                out_ << "  msub w0, w11, w12, w0\n";
            } else {
                out_ << "  sub w11, w0, w12\n";
                out_ << "  cmp w0, w12\n";
                out_ << "  csel w0, w11, w0, ge\n";
            }
        }
    }
    if (region.reductionOp == "mod+") {
        out_ << "  b " << reductionDone << '\n';
        out_ << invalidReduction << ":\n";
        out_ << "  mov w0, #-1\n";
        out_ << reductionDone << ":\n";
    }
    out_ << done << ":\n";
    if (instruction.definition >= 0) {
        std::string destination = definitionRegister(instruction.definition);
        moveRegister(destination, "w0", MachineValueClass::Gpr32);
        commitDefinition(instruction.definition, destination);
    }
}

}  // namespace mc::aarch64_detail
