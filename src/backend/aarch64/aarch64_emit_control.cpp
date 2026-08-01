#include "aarch64_emitter_internal.h"

#include <array>
#include <stdexcept>

namespace mc::aarch64_detail {

void FunctionEmitter::emitTerminator(const MachineTerminator& terminator, int blockId) {
    int fallthrough = blockId + 1;
    switch (terminator.kind) {
        case MachineTerminatorKind::Branch:
            if (terminator.target != fallthrough) {
                out_ << "  b " << blockLabel(terminator.target) << '\n';
            }
            return;
        case MachineTerminatorKind::CondBranch: {
            std::string condition = readOperand(terminator.condition, 0);
            if (!needsLongConditionalBranches() && terminator.trueTarget == fallthrough) {
                out_ << "  cbz " << condition << ", " << blockLabel(terminator.falseTarget) << '\n';
                return;
            }
            if (!needsLongConditionalBranches() && terminator.falseTarget == fallthrough) {
                out_ << "  cbnz " << condition << ", " << blockLabel(terminator.trueTarget) << '\n';
                return;
            }
            std::string falseDispatch = localLabel("cond_false");
            out_ << "  cbz " << condition << ", " << falseDispatch << '\n';
            out_ << "  b " << blockLabel(terminator.trueTarget) << '\n';
            out_ << falseDispatch << ":\n";
            out_ << "  b " << blockLabel(terminator.falseTarget) << '\n';
            return;
        }
        case MachineTerminatorKind::CompareBranch: {
            std::string lhs = readOperand(terminator.compareOperands.at(0), 0);
            const MachineOperand& rhsOperand = terminator.compareOperands.at(1);
            std::uint16_t immediate = 0;
            bool shifted = false;
            if (!terminator.floatingCompare &&
                rhsOperand.kind == MachineOperandKind::IntegerImmediate &&
                encodeAddSubImmediate(absoluteMagnitude(rhsOperand.integer), immediate,
                                      shifted)) {
                out_ << "  " << (rhsOperand.integer < 0 ? "cmn " : "cmp ") << lhs << ", #"
                     << immediate;
                if (shifted) out_ << ", lsl #12";
                out_ << '\n';
            } else {
                std::string rhs = readOperand(rhsOperand, 1);
                out_ << "  " << (terminator.floatingCompare ? "fcmp " : "cmp ") << lhs
                     << ", " << rhs << '\n';
            }
            std::string condition = terminator.floatingCompare
                                        ? floatCondition(terminator.predicate)
                                        : intCondition(terminator.predicate);
            if (needsLongConditionalBranches()) {
                std::string inverse = terminator.floatingCompare
                                          ? invertedFloatCondition(terminator.predicate)
                                          : invertedIntCondition(terminator.predicate);
                std::string skip = localLabel("long_cond");
                out_ << "  b." << inverse << ' ' << skip << '\n';
                out_ << "  b " << blockLabel(terminator.trueTarget) << '\n';
                out_ << skip << ":\n";
                out_ << "  b " << blockLabel(terminator.falseTarget) << '\n';
                return;
            }
            if (terminator.trueTarget == fallthrough) {
                std::string inverse = terminator.floatingCompare
                                          ? invertedFloatCondition(terminator.predicate)
                                          : invertedIntCondition(terminator.predicate);
                out_ << "  b." << inverse << ' ' << blockLabel(terminator.falseTarget) << '\n';
                return;
            }
            out_ << "  b." << condition << ' ' << blockLabel(terminator.trueTarget) << '\n';
            if (terminator.falseTarget == fallthrough) return;
            out_ << "  b " << blockLabel(terminator.falseTarget) << '\n';
            return;
        }
        case MachineTerminatorKind::TestBitBranch: {
            std::string tested = readOperand(terminator.condition, 0);
            bool branchWhenZero = terminator.predicate == "eq";
            if (needsLongConditionalBranches()) {
                std::string skip = localLabel("long_bit");
                out_ << "  " << (branchWhenZero ? "tbnz " : "tbz ") << tested << ", #"
                     << terminator.bitIndex << ", " << skip << '\n';
                out_ << "  b " << blockLabel(terminator.trueTarget) << '\n';
                out_ << skip << ":\n";
                out_ << "  b " << blockLabel(terminator.falseTarget) << '\n';
                return;
            }
            if (terminator.trueTarget == fallthrough) {
                out_ << "  " << (branchWhenZero ? "tbnz " : "tbz ") << tested << ", #"
                     << terminator.bitIndex << ", " << blockLabel(terminator.falseTarget) << '\n';
                return;
            }
            out_ << "  " << (terminator.predicate == "eq" ? "tbz " : "tbnz ") << tested << ", #"
                 << terminator.bitIndex << ", " << blockLabel(terminator.trueTarget) << '\n';
            if (terminator.falseTarget == fallthrough) return;
            out_ << "  b " << blockLabel(terminator.falseTarget) << '\n';
            return;
        }
        case MachineTerminatorKind::Return:
            if (terminator.returnValue.kind != MachineOperandKind::Invalid) {
                MachineValueClass cls = terminator.returnValue.valueClass;
                std::string destination = isGpr(cls) ? gprName(0, cls) : fprName(0, cls);
                if (terminator.returnValue.kind == MachineOperandKind::IntegerImmediate) {
                    emitMoveImmediate(destination, cls, terminator.returnValue.integer);
                } else if (terminator.returnValue.kind == MachineOperandKind::FloatImmediate) {
                    emitMoveImmediate(destination, cls, 0, terminator.returnValue.bits);
                } else {
                    moveRegister(destination, readOperand(terminator.returnValue, 0), cls);
                }
            }
            out_ << "  b " << epilogueLabel() << '\n';
            return;
        case MachineTerminatorKind::Unreachable:
            out_ << "  brk #0\n";
            return;
    }
}

void FunctionEmitter::emitRegisterParameters() {
    struct RegisterCopy {
        int destinationPhysical = -1;
        int sourcePhysical = -1;
        MachineValueClass cls = MachineValueClass::Gpr32;
        std::string destination;
        std::string source;
    };

    std::vector<RegisterCopy> gprCopies;
    std::vector<RegisterCopy> fprCopies;
    for (const MachineBlock& block : function_.blocks) {
        for (const MachineInstruction& instruction : block.instructions) {
            if (instruction.opcode != MachineOpcode::ParameterRegister) continue;

            MachineValueClass cls = function_.virtualRegisters.at(
                static_cast<std::size_t>(instruction.definition));
            const MachineRegisterLocation& location = function_.allocation.at(
                static_cast<std::size_t>(instruction.definition));
            std::string source = isGpr(cls) ? gprName(instruction.abiRegister, cls)
                                            : fprName(instruction.abiRegister, cls);
            if (location.spilled) {
                commitDefinition(instruction.definition, source);
                continue;
            }

            int destinationPhysical = isGpr(cls) ? physicalGpr(location.physicalRegister)
                                                 : physicalFpr(location.physicalRegister);
            if (destinationPhysical == instruction.abiRegister) continue;
            RegisterCopy copy{destinationPhysical,
                              instruction.abiRegister,
                              cls,
                              physicalName(instruction.definition),
                              std::move(source)};
            (isGpr(cls) ? gprCopies : fprCopies).push_back(std::move(copy));
        }
    }

    auto emitParallelCopies = [&](std::vector<RegisterCopy>& copies) {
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
                std::string temporary = scratchName(cycle.cls, 0);
                moveRegister(temporary, cycle.source, cycle.cls);
                cycle.source = std::move(temporary);
                cycle.sourcePhysical = -1;
                continue;
            }

            RegisterCopy copy = std::move(copies[ready]);
            moveRegister(copy.destination, copy.source, copy.cls);
            copies.erase(copies.begin() + static_cast<std::ptrdiff_t>(ready));
        }
    };

    emitParallelCopies(gprCopies);
    emitParallelCopies(fprCopies);
}

void FunctionEmitter::emitPrologue() {
    if (!omitFrameRecord()) {
        out_ << "  stp x29, x30, [sp, #-16]!\n";
        out_ << "  mov x29, sp\n";
    }
    emitStackAdjust(true, function_.frameSize);
    std::size_t i = 0;
    for (; i + 1 < function_.usedGprColors.size(); i += 2) {
        std::size_t offset = function_.gprSaveOffsets[i];
        std::string address = "[sp, #" + std::to_string(offset) + "]";
        if (offset > 504 || offset % 8 != 0) {
            emitAddOffset("x17", "sp", static_cast<std::int64_t>(offset));
            address = "[x17]";
        }
        out_ << "  stp x" << physicalGpr(function_.usedGprColors[i]) << ", x"
             << physicalGpr(function_.usedGprColors[i + 1]) << ", " << address << '\n';
    }
    for (; i < function_.usedGprColors.size(); ++i) {
        MachineAddress address;
        address.base.kind = MachineOperandKind::StackObject;
        address.base.stackObject = -1;
        std::size_t offset = function_.gprSaveOffsets[i];
        if (offset <= 32760 && offset % 8 == 0) {
            out_ << "  str x" << physicalGpr(function_.usedGprColors[i]) << ", [sp, #" << offset
                 << "]\n";
        } else {
            emitAddOffset("x17", "sp", static_cast<std::int64_t>(offset));
            out_ << "  str x" << physicalGpr(function_.usedGprColors[i]) << ", [x17]\n";
        }
    }
    i = 0;
    for (; i + 1 < function_.usedFprColors.size(); i += 2) {
        std::size_t offset = function_.fprSaveOffsets[i];
        std::string address = "[sp, #" + std::to_string(offset) + "]";
        if (offset > 504 || offset % 8 != 0) {
            emitAddOffset("x17", "sp", static_cast<std::int64_t>(offset));
            address = "[x17]";
        }
        out_ << "  stp d" << physicalFpr(function_.usedFprColors[i]) << ", d"
             << physicalFpr(function_.usedFprColors[i + 1]) << ", " << address << '\n';
    }
    for (; i < function_.usedFprColors.size(); ++i) {
        std::size_t offset = function_.fprSaveOffsets[i];
        if (offset <= 32760 && offset % 8 == 0) {
            out_ << "  str d" << physicalFpr(function_.usedFprColors[i]) << ", [sp, #" << offset
                 << "]\n";
        } else {
            emitAddOffset("x17", "sp", static_cast<std::int64_t>(offset));
            out_ << "  str d" << physicalFpr(function_.usedFprColors[i]) << ", [x17]\n";
        }
    }
    emitRegisterParameters();
}

void FunctionEmitter::emitEpilogue() {
    std::size_t i = 0;
    for (; i + 1 < function_.usedFprColors.size(); i += 2) {
        std::size_t offset = function_.fprSaveOffsets[i];
        std::string address = "[sp, #" + std::to_string(offset) + "]";
        if (offset > 504 || offset % 8 != 0) {
            emitAddOffset("x17", "sp", static_cast<std::int64_t>(offset));
            address = "[x17]";
        }
        out_ << "  ldp d" << physicalFpr(function_.usedFprColors[i]) << ", d"
             << physicalFpr(function_.usedFprColors[i + 1]) << ", " << address << '\n';
    }
    for (; i < function_.usedFprColors.size(); ++i) {
        std::size_t offset = function_.fprSaveOffsets[i];
        if (offset <= 32760 && offset % 8 == 0) {
            out_ << "  ldr d" << physicalFpr(function_.usedFprColors[i]) << ", [sp, #" << offset
                 << "]\n";
        } else {
            emitAddOffset("x17", "sp", static_cast<std::int64_t>(offset));
            out_ << "  ldr d" << physicalFpr(function_.usedFprColors[i]) << ", [x17]\n";
        }
    }
    i = 0;
    for (; i + 1 < function_.usedGprColors.size(); i += 2) {
        std::size_t offset = function_.gprSaveOffsets[i];
        std::string address = "[sp, #" + std::to_string(offset) + "]";
        if (offset > 504 || offset % 8 != 0) {
            emitAddOffset("x17", "sp", static_cast<std::int64_t>(offset));
            address = "[x17]";
        }
        out_ << "  ldp x" << physicalGpr(function_.usedGprColors[i]) << ", x"
             << physicalGpr(function_.usedGprColors[i + 1]) << ", " << address << '\n';
    }
    for (; i < function_.usedGprColors.size(); ++i) {
        std::size_t offset = function_.gprSaveOffsets[i];
        if (offset <= 32760 && offset % 8 == 0) {
            out_ << "  ldr x" << physicalGpr(function_.usedGprColors[i]) << ", [sp, #" << offset
                 << "]\n";
        } else {
            emitAddOffset("x17", "sp", static_cast<std::int64_t>(offset));
            out_ << "  ldr x" << physicalGpr(function_.usedGprColors[i]) << ", [x17]\n";
        }
    }
    emitStackAdjust(false, function_.frameSize);
    if (!omitFrameRecord()) out_ << "  ldp x29, x30, [sp], #16\n";
    out_ << "  ret\n";
}
}  // namespace mc::aarch64_detail
