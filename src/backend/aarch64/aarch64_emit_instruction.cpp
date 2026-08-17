#include "aarch64_emitter_internal.h"

#include <cstdlib>
#include <stdexcept>

namespace mc::aarch64_detail {

void FunctionEmitter::emitInstruction(const MachineInstruction& instruction) {
    switch (instruction.opcode) {
        case MachineOpcode::Copy: {
            const MachineOperand& operand = instruction.operands.front();
            std::string destination = definitionRegister(instruction.definition);
            MachineValueClass cls =
                function_.virtualRegisters.at(static_cast<std::size_t>(instruction.definition));
            if (operand.kind == MachineOperandKind::IntegerImmediate) {
                emitMoveImmediate(destination, cls, operand.integer);
            } else if (operand.kind == MachineOperandKind::FloatImmediate) {
                emitMoveImmediate(destination, cls, 0, operand.bits);
            } else {
                moveRegister(destination, readOperand(operand, 0), cls);
            }
            commitDefinition(instruction.definition, destination);
            return;
        }
        case MachineOpcode::ParameterRegister: {
            // Register parameters are resolved together as a parallel copy in the prologue.
            return;
        }
        case MachineOpcode::ParameterStack: {
            MachineValueClass cls =
                function_.virtualRegisters.at(static_cast<std::size_t>(instruction.definition));
            std::string destination = definitionRegister(instruction.definition);
            std::int64_t offset = 16 + instruction.immediate;
            if (offset <= 4095 * static_cast<std::int64_t>(valueSize(cls)) &&
                offset % static_cast<std::int64_t>(valueSize(cls)) == 0) {
                out_ << "  ldr " << destination << ", [x29, #" << offset << "]\n";
            } else {
                emitAddOffset("x17", "x29", offset);
                out_ << "  ldr " << destination << ", [x17]\n";
            }
            commitDefinition(instruction.definition, destination);
            return;
        }
        case MachineOpcode::VectorMulAddI32:
            emitVectorMulAdd(instruction);
            return;
        case MachineOpcode::VectorDotI32:
            emitVectorDot(instruction);
            return;
        case MachineOpcode::FixedVectorDotI32:
            emitFixedVectorDot(instruction, false);
            return;
        case MachineOpcode::FixedVectorDotF32:
            emitFixedVectorDot(instruction, true);
            return;
        case MachineOpcode::FixedVectorSignedDivConstantI32:
            emitFixedVectorSignedConstantQuotient(instruction);
            return;
        case MachineOpcode::VectorConditionalDotI32:
            emitVectorConditionalDot(instruction);
            return;
        case MachineOpcode::VectorConditionalDotRowI32:
            emitVectorConditionalDotRow(instruction);
            return;
        case MachineOpcode::VectorDotRowI32:
            emitVectorDotRow(instruction);
            return;
        case MachineOpcode::VectorStencil2DI32:
            emitVectorStencil2D(instruction);
            return;
        case MachineOpcode::VectorCopyI32:
            emitVectorCopyI32(instruction);
            return;
        case MachineOpcode::VectorPartitionedRowBlockI32:
            emitVectorPartitionedRowBlock(instruction);
            return;
        case MachineOpcode::VectorFill2I32:
            emitVectorFill(instruction);
            return;
        case MachineOpcode::VectorIotaFillI32:
            emitVectorIotaFill(instruction);
            return;
        case MachineOpcode::VectorAxpyI32:
            emitVectorAxpy(instruction, false);
            return;
        case MachineOpcode::VectorAxpyF32:
            emitVectorAxpy(instruction, true);
            return;
        case MachineOpcode::VectorAffineI32:
            emitVectorAffine(instruction);
            return;
        case MachineOpcode::VectorDivAddF32:
            emitVectorDivAdd(instruction);
            return;
        case MachineOpcode::VectorMapReduceI32:
            emitVectorMapReduce(instruction);
            return;
        case MachineOpcode::CountTrailingZeros32:
            emitCountTrailingZeros(instruction);
            return;
        case MachineOpcode::ParallelFor:
            emitParallelFor(instruction);
            return;
        case MachineOpcode::AtomicLoadAcquire32:
            emitAtomicLoadAcquire(instruction);
            return;
        case MachineOpcode::AtomicStoreRelease32:
            emitAtomicStoreRelease(instruction);
            return;
        case MachineOpcode::AtomicOrRelease32:
            emitAtomicOrRelease(instruction);
            return;
        case MachineOpcode::FrameAddress: {
            const MachineStackObject& object = function_.stackObjects.at(
                static_cast<std::size_t>(instruction.address.base.stackObject));
            std::string destination = definitionRegister(instruction.definition);
            emitAddOffset(destination, "sp", static_cast<std::int64_t>(object.offset) + instruction.address.offset);
            commitDefinition(instruction.definition, destination);
            return;
        }
        case MachineOpcode::GlobalAddress: {
            std::string destination = definitionRegister(instruction.definition);
            emitGlobalAddress(destination, instruction.symbol, instruction.immediate);
            commitDefinition(instruction.definition, destination);
            return;
        }
        case MachineOpcode::Add32:
            return emitBinary(instruction, "add");
        case MachineOpcode::AddShift32: {
            std::string base = readOperand(instruction.operands.at(0), 0);
            std::string index = readOperand(instruction.operands.at(1), 1);
            std::string destination = definitionRegister(instruction.definition);
            out_ << "  add " << destination << ", " << base << ", " << index
                 << ", lsl #" << instruction.immediate << '\n';
            commitDefinition(instruction.definition, destination);
            return;
        }
        case MachineOpcode::Sub32:
            return emitBinary(instruction, "sub");
        case MachineOpcode::Mul32:
            return emitBinary(instruction, "mul");
        case MachineOpcode::MulAdd32: {
            const MachineOperand& first = instruction.operands.at(0);
            const MachineOperand& second = instruction.operands.at(1);
            const MachineOperand& addendOperand = instruction.operands.at(2);
            const MachineOperand* multiplier = nullptr;
            const MachineOperand* variable = nullptr;
            if (first.kind == MachineOperandKind::IntegerImmediate) {
                multiplier = &first;
                variable = &second;
            } else if (second.kind == MachineOperandKind::IntegerImmediate) {
                multiplier = &second;
                variable = &first;
            }
            if (multiplier && multiplier->integer != 0 &&
                sameOperand(*variable, addendOperand)) {
                const std::uint64_t magnitude = absoluteMagnitude(multiplier->integer);
                const bool powerOfTwo = (magnitude & (magnitude - 1U)) == 0;
                const int shift = powerOfTwo ? exactLog2(magnitude) : 32;
                if (shift < 32) {
                    std::string source = readOperand(*variable, 0);
                    std::string destination = definitionRegister(instruction.definition);
                    out_ << "  " << (multiplier->integer > 0 ? "add " : "sub ")
                         << destination << ", " << source << ", " << source << ", lsl #"
                         << shift << '\n';
                    commitDefinition(instruction.definition, destination);
                    return;
                }
            }
            if (multiplier && addendOperand.kind == MachineOperandKind::IntegerImmediate &&
                (multiplier->integer == 3 || multiplier->integer == 5 ||
                 multiplier->integer == 9) &&
                addendOperand.integer >= 0 && addendOperand.integer <= 4095) {
                std::string source = readOperand(*variable, 0);
                std::string destination = definitionRegister(instruction.definition);
                out_ << "  add " << destination << ", " << source << ", " << source << ", lsl #"
                     << exactLog2(static_cast<std::uint64_t>(multiplier->integer - 1)) << '\n';
                if (addendOperand.integer != 0) {
                    out_ << "  add " << destination << ", " << destination << ", #"
                         << addendOperand.integer << '\n';
                }
                commitDefinition(instruction.definition, destination);
                return;
            }
            std::string lhs = readOperand(instruction.operands.at(0), 0);
            std::string rhs = readOperand(instruction.operands.at(1), 1);
            std::string destination = definitionRegister(instruction.definition);
            if (addendOperand.kind == MachineOperandKind::IntegerImmediate &&
                addendOperand.integer == 0) {
                out_ << "  mul " << destination << ", " << lhs << ", " << rhs << '\n';
                commitDefinition(instruction.definition, destination);
                return;
            }
            std::string addend = readOperand(addendOperand, 3);
            out_ << "  madd " << destination << ", " << lhs << ", " << rhs << ", " << addend
                 << '\n';
            commitDefinition(instruction.definition, destination);
            return;
        }
        case MachineOpcode::MulSub32: {
            std::string lhs = readOperand(instruction.operands.at(0), 0);
            std::string rhs = readOperand(instruction.operands.at(1), 1);
            std::string destination = definitionRegister(instruction.definition);
            const MachineOperand& minuendOperand = instruction.operands.at(2);
            if (minuendOperand.kind == MachineOperandKind::IntegerImmediate &&
                minuendOperand.integer == 0) {
                out_ << "  mneg " << destination << ", " << lhs << ", " << rhs << '\n';
                commitDefinition(instruction.definition, destination);
                return;
            }
            std::string minuend = readOperand(minuendOperand, 3);
            out_ << "  msub " << destination << ", " << lhs << ", " << rhs << ", " << minuend
                 << '\n';
            commitDefinition(instruction.definition, destination);
            return;
        }
        case MachineOpcode::SignedMulHigh32: {
            std::string lhs = readOperand(instruction.operands.at(0), 0);
            std::string rhs = readOperand(instruction.operands.at(1), 1);
            std::string destination = definitionRegister(instruction.definition);
            std::string wideDestination = destination;
            if (!wideDestination.empty() && wideDestination.front() == 'w') {
                wideDestination.front() = 'x';
            }
            out_ << "  smull " << wideDestination << ", " << lhs << ", " << rhs
                 << '\n';
            out_ << "  asr " << wideDestination << ", " << wideDestination
                 << ", #32\n";
            commitDefinition(instruction.definition, destination);
            return;
        }
        case MachineOpcode::SignedDiv32: {
            if (instruction.operands.at(1).kind != MachineOperandKind::IntegerImmediate ||
                instruction.operands.at(1).integer == 0) {
                return emitBinary(instruction, "sdiv");
            }
            std::string dividend = readOperand(instruction.operands.at(0), 0);
            std::string destination = definitionRegister(instruction.definition);
            std::int32_t divisor =
                static_cast<std::int32_t>(instruction.operands.at(1).integer);
            std::uint32_t absolute =
                divisor < 0 ? static_cast<std::uint32_t>(-static_cast<std::int64_t>(divisor))
                            : static_cast<std::uint32_t>(divisor);
            if (instruction.predicate == "exact-power-of-two" &&
                absolute != 0 && (absolute & (absolute - 1U)) == 0) {
                out_ << "  asr " << destination << ", " << dividend << ", #"
                     << exactLog2(absolute) << '\n';
                if (divisor < 0) {
                    out_ << "  neg " << destination << ", " << destination << '\n';
                }
                commitDefinition(instruction.definition, destination);
                return;
            }
            if (destination != dividend && absolute != 0 &&
                (absolute & (absolute - 1U)) == 0) {
                const int shift = exactLog2(absolute);
                if (shift == 1) {
                    out_ << "  add " << destination << ", " << dividend << ", " << dividend
                         << ", lsr #31\n";
                } else {
                    out_ << "  asr " << destination << ", " << dividend << ", #31\n";
                    out_ << "  add " << destination << ", " << dividend << ", "
                         << destination << ", lsr #" << (32 - shift) << '\n';
                }
                out_ << "  asr " << destination << ", " << destination << ", #" << shift
                     << '\n';
                if (divisor < 0) {
                    out_ << "  neg " << destination << ", " << destination << '\n';
                }
                commitDefinition(instruction.definition, destination);
                return;
            }
            emitSignedConstantQuotient(dividend, divisor);
            moveRegister(destination, "w14", MachineValueClass::Gpr32);
            commitDefinition(instruction.definition, destination);
            return;
        }
        case MachineOpcode::PrepareSignedDivAbs: {
            moveRegister("w14", readOperand(instruction.operands.at(0), 0),
                         MachineValueClass::Gpr32);
            out_ << "  sxtw x14, w14\n";
            out_ << "  cmp x14, #0\n";
            out_ << "  cneg x14, x14, lt\n";
            std::string destination = definitionRegister(instruction.definition);
            moveRegister(destination, "x14", MachineValueClass::Gpr64);
            commitDefinition(instruction.definition, destination);
            return;
        }
        case MachineOpcode::PrepareSignedDivReciprocal: {
            moveRegister("x15", readOperand(instruction.operands.at(0), 0),
                         MachineValueClass::Gpr64);
            emitLoadInteger("x14", std::uint64_t{1} << 32U, true);
            out_ << "  udiv x14, x14, x15\n";
            std::string destination = definitionRegister(instruction.definition);
            moveRegister(destination, "x14", MachineValueClass::Gpr64);
            commitDefinition(instruction.definition, destination);
            return;
        }
        case MachineOpcode::FastSignedDivInvariant: {
            moveRegister("w9", readOperand(instruction.operands.at(0), 0),
                         MachineValueClass::Gpr32);
            moveRegister("w10", readOperand(instruction.operands.at(1), 1),
                         MachineValueClass::Gpr32);
            moveRegister("x11", readOperand(instruction.operands.at(2), 2),
                         MachineValueClass::Gpr64);
            moveRegister("x12", readOperand(instruction.operands.at(3), 3),
                         MachineValueClass::Gpr64);
            std::string fallback = localLabel("fast_div_fallback");
            std::string finish = localLabel("fast_div_finish");
            out_ << "  cbz w10, " << fallback << '\n';
            out_ << "  sxtw x14, w9\n";
            out_ << "  cmp x14, #0\n";
            out_ << "  cneg x15, x14, mi\n";
            out_ << "  mul x16, x15, x12\n";
            out_ << "  lsr x16, x16, #32\n";
            out_ << "  msub x17, x16, x11, x15\n";
            out_ << "  cmp x17, x11\n";
            out_ << "  cinc x16, x16, hs\n";
            out_ << "  eor w18, w9, w10\n";
            out_ << "  cmp w18, #0\n";
            out_ << "  cneg x16, x16, mi\n";
            out_ << "  b " << finish << '\n';
            out_ << fallback << ":\n";
            out_ << "  sdiv w16, w9, w10\n";
            out_ << finish << ":\n";
            std::string destination = definitionRegister(instruction.definition);
            moveRegister(destination, "w16", MachineValueClass::Gpr32);
            commitDefinition(instruction.definition, destination);
            return;
        }
        case MachineOpcode::Xor32:
            return emitBinary(instruction, "eor");
        case MachineOpcode::ShiftLeft32: {
            std::string source = readOperand(instruction.operands.at(0), 0);
            std::string destination = definitionRegister(instruction.definition);
            if (instruction.operands.at(1).kind == MachineOperandKind::IntegerImmediate) {
                out_ << "  lsl " << destination << ", " << source << ", #"
                     << instruction.operands.at(1).integer << '\n';
            } else {
                std::string shift = readOperand(instruction.operands.at(1), 1);
                out_ << "  lsl " << destination << ", " << source << ", " << shift << '\n';
            }
            commitDefinition(instruction.definition, destination);
            return;
        }
        case MachineOpcode::ShiftRightLogical32: {
            std::string source = readOperand(instruction.operands.at(0), 0);
            std::string destination = definitionRegister(instruction.definition);
            if (instruction.operands.at(1).kind ==
                MachineOperandKind::IntegerImmediate) {
                out_ << "  lsr " << destination << ", " << source << ", #"
                     << instruction.operands.at(1).integer << '\n';
            } else {
                std::string shift = readOperand(instruction.operands.at(1), 1);
                out_ << "  lsr " << destination << ", " << source << ", " << shift
                     << '\n';
            }
            commitDefinition(instruction.definition, destination);
            return;
        }
        case MachineOpcode::ShiftRightArithmetic32: {
            std::string source = readOperand(instruction.operands.at(0), 0);
            std::string destination = definitionRegister(instruction.definition);
            if (instruction.operands.at(1).kind ==
                MachineOperandKind::IntegerImmediate) {
                out_ << "  asr " << destination << ", " << source << ", #"
                     << instruction.operands.at(1).integer << '\n';
            } else {
                std::string shift = readOperand(instruction.operands.at(1), 1);
                out_ << "  asr " << destination << ", " << source << ", " << shift
                     << '\n';
            }
            commitDefinition(instruction.definition, destination);
            return;
        }
        case MachineOpcode::SignedRem32: {
            std::string lhs = readOperand(instruction.operands.at(0), 0);
            std::string destination = definitionRegister(instruction.definition);
            if (instruction.operands.at(1).kind == MachineOperandKind::IntegerImmediate &&
                instruction.operands.at(1).integer != 0) {
                std::int32_t divisor =
                    static_cast<std::int32_t>(instruction.operands.at(1).integer);
                const std::uint64_t absolute =
                    divisor < 0 ? static_cast<std::uint64_t>(-static_cast<std::int64_t>(divisor))
                                : static_cast<std::uint64_t>(divisor);
                if (absolute == 1) {
                    out_ << "  mov " << destination << ", wzr\n";
                } else if ((absolute & (absolute - 1U)) == 0) {
                    const std::uint32_t mask = static_cast<std::uint32_t>(absolute - 1U);
                    if (absolute == 2) {
                        out_ << "  cmp " << lhs << ", #0\n";
                        out_ << "  and " << destination << ", " << lhs << ", #1\n";
                        out_ << "  cneg " << destination << ", " << destination << ", lt\n";
                    } else {
                        out_ << "  cmp " << lhs << ", #0\n";
                        out_ << "  cneg " << destination << ", " << lhs << ", lt\n";
                        out_ << "  and " << destination << ", " << destination << ", #"
                             << mask << '\n';
                        out_ << "  cneg " << destination << ", " << destination << ", lt\n";
                    }
                } else {
                    emitSignedConstantQuotient(lhs, divisor);
                    emitLoadInteger("w15", static_cast<std::uint32_t>(divisor), false);
                    out_ << "  msub " << destination << ", w14, w15, " << lhs << '\n';
                }
            } else {
                std::string rhs = readOperand(instruction.operands.at(1), 1);
                out_ << "  sdiv w15, " << lhs << ", " << rhs << '\n';
                out_ << "  msub " << destination << ", w15, " << rhs << ", " << lhs << '\n';
            }
            commitDefinition(instruction.definition, destination);
            return;
        }
        case MachineOpcode::And32:
            return emitBinary(instruction, "and");
        case MachineOpcode::Or32:
            return emitBinary(instruction, "orr");
        case MachineOpcode::Add64:
            return emitBinary(instruction, "add");
        case MachineOpcode::Sub64:
            return emitBinary(instruction, "sub");
        case MachineOpcode::Mul64:
            return emitBinary(instruction, "mul");
        case MachineOpcode::SignedDiv64:
            return emitBinary(instruction, "sdiv");
        case MachineOpcode::And64:
            return emitBinary(instruction, "and");
        case MachineOpcode::Or64:
            return emitBinary(instruction, "orr");
        case MachineOpcode::Xor64:
            return emitBinary(instruction, "eor");
        case MachineOpcode::ShiftLeft64:
            return emitBinary(instruction, "lsl");
        case MachineOpcode::ShiftRightArithmetic64:
            return emitBinary(instruction, "asr");
        case MachineOpcode::SignedRem64: {
            std::string lhs = readOperand(instruction.operands.at(0), 0);
            std::string destination = definitionRegister(instruction.definition);
            if (instruction.operands.at(1).kind == MachineOperandKind::IntegerImmediate &&
                instruction.operands.at(1).integer != 0) {
                const std::int64_t divisor = instruction.operands.at(1).integer;
                const std::uint64_t absolute =
                    divisor < 0 ? static_cast<std::uint64_t>(-(divisor + 1)) + 1U
                                : static_cast<std::uint64_t>(divisor);
                if (absolute == 1) {
                    out_ << "  mov " << destination << ", xzr\n";
                } else if ((absolute & (absolute - 1U)) == 0) {
                    const std::uint64_t mask = absolute - 1U;
                    if (absolute == 2) {
                        out_ << "  cmp " << lhs << ", #0\n";
                        out_ << "  and " << destination << ", " << lhs << ", #1\n";
                        out_ << "  cneg " << destination << ", " << destination << ", lt\n";
                    } else {
                        out_ << "  cmp " << lhs << ", #0\n";
                        out_ << "  cneg " << destination << ", " << lhs << ", lt\n";
                        out_ << "  and " << destination << ", " << destination << ", #"
                             << mask << '\n';
                        out_ << "  cneg " << destination << ", " << destination << ", lt\n";
                    }
                } else {
                    emitSignedConstantQuotient64(lhs, divisor);
                    emitLoadInteger("x15", static_cast<std::uint64_t>(divisor), true);
                    out_ << "  msub " << destination << ", x14, x15, " << lhs << '\n';
                }
            } else {
                std::string rhs = readOperand(instruction.operands.at(1), 1);
                out_ << "  sdiv x15, " << lhs << ", " << rhs << '\n';
                out_ << "  msub " << destination << ", x15, " << rhs << ", " << lhs << '\n';
            }
            commitDefinition(instruction.definition, destination);
            return;
        }
        case MachineOpcode::AddShift64: {
            std::string base = readOperand(instruction.operands.at(0), 0);
            std::string index = readOperand(instruction.operands.at(1), 1);
            std::string destination = definitionRegister(instruction.definition);
            out_ << "  add " << destination << ", " << base << ", " << index << ", lsl #"
                 << instruction.immediate << '\n';
            commitDefinition(instruction.definition, destination);
            return;
        }
        case MachineOpcode::MulAddImmediate64: {
            std::string base = readOperand(instruction.operands.at(0), 0);
            std::string index = readOperand(instruction.operands.at(1), 1);
            std::string destination = definitionRegister(instruction.definition);
            emitLoadInteger("x15", static_cast<std::uint64_t>(instruction.immediate), true);
            out_ << "  madd " << destination << ", " << index << ", x15, " << base << '\n';
            commitDefinition(instruction.definition, destination);
            return;
        }
        case MachineOpcode::SignExtend32To64: {
            std::string source = readOperand(instruction.operands.front(), 0);
            std::string destination = definitionRegister(instruction.definition);
            out_ << "  sxtw " << destination << ", " << source << '\n';
            commitDefinition(instruction.definition, destination);
            return;
        }
        case MachineOpcode::ZeroExtend32To64: {
            std::string source = readOperand(instruction.operands.front(), 0);
            if (!source.empty() && source.front() == 'x') source.front() = 'w';
            std::string destination = definitionRegister(instruction.definition);
            std::string destination32 = destination;
            if (!destination32.empty() && destination32.front() == 'x') {
                destination32.front() = 'w';
            }
            moveRegister(destination32, source, MachineValueClass::Gpr32);
            commitDefinition(instruction.definition, destination);
            return;
        }
        case MachineOpcode::Truncate64To32: {
            std::string source = readOperand(instruction.operands.front(), 0);
            if (!source.empty() && source.front() == 'x') source.front() = 'w';
            std::string destination = definitionRegister(instruction.definition);
            moveRegister(destination, source, MachineValueClass::Gpr32);
            commitDefinition(instruction.definition, destination);
            return;
        }
        case MachineOpcode::FloatAdd32:
            return emitBinary(instruction, "fadd");
        case MachineOpcode::FloatSub32:
            return emitBinary(instruction, "fsub");
        case MachineOpcode::FloatMul32:
            return emitBinary(instruction, "fmul");
        case MachineOpcode::FloatDiv32:
            return emitBinary(instruction, "fdiv");
        case MachineOpcode::FloatNeg32: {
            std::string source = readOperand(instruction.operands.front(), 0);
            std::string destination = definitionRegister(instruction.definition);
            out_ << "  fneg " << destination << ", " << source << '\n';
            commitDefinition(instruction.definition, destination);
            return;
        }
        case MachineOpcode::IntCompare32:
            return emitCompare(instruction, false);
        case MachineOpcode::FloatCompare32:
            return emitCompare(instruction, true);
        case MachineOpcode::Select32:
            return emitSelect(instruction);
        case MachineOpcode::SignedIntToFloat32: {
            std::string source = readOperand(instruction.operands.front(), 0);
            std::string destination = definitionRegister(instruction.definition);
            out_ << "  scvtf " << destination << ", " << source << '\n';
            commitDefinition(instruction.definition, destination);
            return;
        }
        case MachineOpcode::Float32ToSignedInt: {
            std::string source = readOperand(instruction.operands.front(), 0);
            std::string destination = definitionRegister(instruction.definition);
            out_ << "  fcvtzs " << destination << ", " << source << '\n';
            commitDefinition(instruction.definition, destination);
            return;
        }
        case MachineOpcode::Float32ToFloat64: {
            std::string source = readOperand(instruction.operands.front(), 0);
            std::string destination = definitionRegister(instruction.definition);
            out_ << "  fcvt " << destination << ", " << source << '\n';
            commitDefinition(instruction.definition, destination);
            return;
        }
        case MachineOpcode::VectorAddI32:
            return emitFixedVectorBinary(instruction, "add");
        case MachineOpcode::VectorSubI32:
            return emitFixedVectorBinary(instruction, "sub");
        case MachineOpcode::VectorMulI32:
            return emitFixedVectorBinary(instruction, "mul");
        case MachineOpcode::FixedVectorMulAddI32:
            return emitFixedVectorMulAdd(instruction);
        case MachineOpcode::VectorAnd:
            return emitFixedVectorBinary(instruction, "and", 8);
        case MachineOpcode::VectorOr:
            return emitFixedVectorBinary(instruction, "orr", 8);
        case MachineOpcode::VectorXor:
            return emitFixedVectorBinary(instruction, "eor", 8);
        case MachineOpcode::VectorAddF32:
            return emitFixedVectorBinary(instruction, "fadd");
        case MachineOpcode::VectorSubF32:
            return emitFixedVectorBinary(instruction, "fsub");
        case MachineOpcode::VectorMulF32:
            return emitFixedVectorBinary(instruction, "fmul");
        case MachineOpcode::VectorDivF32:
            return emitFixedVectorBinary(instruction, "fdiv");
        case MachineOpcode::VectorNegI32:
            return emitFixedVectorUnary(instruction, "neg");
        case MachineOpcode::VectorNegF32:
            return emitFixedVectorUnary(instruction, "fneg");
        case MachineOpcode::VectorSignedIntToFloat32:
            return emitFixedVectorUnary(instruction, "scvtf");
        case MachineOpcode::VectorFloat32ToSignedInt:
            return emitFixedVectorUnary(instruction, "fcvtzs");
        case MachineOpcode::VectorExtractI32:
            return emitFixedVectorExtract(instruction, false);
        case MachineOpcode::VectorExtractF32:
            return emitFixedVectorExtract(instruction, true);
        case MachineOpcode::VectorInsertI32:
            return emitFixedVectorInsert(instruction, false);
        case MachineOpcode::VectorInsertF32:
            return emitFixedVectorInsert(instruction, true);
        case MachineOpcode::Load32:
            return emitLoadStore(instruction, true, false, false);
        case MachineOpcode::Load64:
            return emitLoadStore(instruction, true, false, true);
        case MachineOpcode::LoadFloat32:
            return emitLoadStore(instruction, true, true, false);
        case MachineOpcode::LoadFloat64:
            return emitLoadStore(instruction, true, true, true);
        case MachineOpcode::Store32:
            return emitLoadStore(instruction, false, false, false);
        case MachineOpcode::Store64:
            return emitLoadStore(instruction, false, false, true);
        case MachineOpcode::StoreFloat32:
            return emitLoadStore(instruction, false, true, false);
        case MachineOpcode::StoreFloat64:
            return emitLoadStore(instruction, false, true, true);
        case MachineOpcode::LoadVector64:
        case MachineOpcode::LoadVector128:
            return emitFixedVectorLoadStore(instruction, true);
        case MachineOpcode::StoreVector64:
        case MachineOpcode::StoreVector128:
            return emitFixedVectorLoadStore(instruction, false);
        case MachineOpcode::ZeroMemoryRange:
            return emitZeroMemoryRange(instruction);
        case MachineOpcode::Call:
            return emitCall(instruction);
    }
}

}  // namespace mc::aarch64_detail
