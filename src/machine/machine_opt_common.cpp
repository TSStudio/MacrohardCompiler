#include "machine_optimization_internal.h"

#include <algorithm>
#include <cstdlib>

namespace mc::machine_opt_detail {

bool isGpr(MachineValueClass cls) {
    return cls == MachineValueClass::Gpr32 || cls == MachineValueClass::Gpr64;
}

void rebuildMachineSuccessors(MachineBlock& block) {
    block.successors.clear();
    switch (block.terminator.kind) {
        case MachineTerminatorKind::Branch:
            block.successors.push_back(block.terminator.target);
            return;
        case MachineTerminatorKind::CondBranch:
        case MachineTerminatorKind::CompareBranch:
        case MachineTerminatorKind::TestBitBranch:
            block.successors.push_back(block.terminator.trueTarget);
            if (block.terminator.falseTarget != block.terminator.trueTarget) {
                block.successors.push_back(block.terminator.falseTarget);
            }
            return;
        case MachineTerminatorKind::Return:
        case MachineTerminatorKind::Unreachable:
            return;
    }
}
void collectOperand(const MachineOperand& operand, std::vector<int>& uses) {
    if (operand.kind == MachineOperandKind::VirtualRegister) {
        uses.push_back(operand.virtualRegister);
    }
}

std::vector<int> instructionUses(const MachineInstruction& instruction) {
    std::vector<int> uses;
    for (const MachineOperand& operand : instruction.operands) collectOperand(operand, uses);
    collectOperand(instruction.address.base, uses);
    return uses;
}

std::vector<int> terminatorUses(const MachineTerminator& terminator) {
    std::vector<int> uses;
    collectOperand(terminator.condition, uses);
    for (const MachineOperand& operand : terminator.compareOperands) collectOperand(operand, uses);
    collectOperand(terminator.returnValue, uses);
    return uses;
}

bool isSinkable(const MachineInstruction& instruction) {
    switch (instruction.opcode) {
        case MachineOpcode::FrameAddress:
        case MachineOpcode::GlobalAddress:
        case MachineOpcode::Add32:
        case MachineOpcode::AddShift32:
        case MachineOpcode::Sub32:
        case MachineOpcode::Mul32:
        case MachineOpcode::MulAdd32:
        case MachineOpcode::MulSub32:
        case MachineOpcode::SignedMulHigh32:
        case MachineOpcode::And32:
        case MachineOpcode::Or32:
        case MachineOpcode::Xor32:
        case MachineOpcode::ShiftLeft32:
        case MachineOpcode::ShiftRightLogical32:
        case MachineOpcode::Add64:
        case MachineOpcode::Sub64:
        case MachineOpcode::Mul64:
        case MachineOpcode::And64:
        case MachineOpcode::Or64:
        case MachineOpcode::Xor64:
        case MachineOpcode::ShiftLeft64:
        case MachineOpcode::ShiftRightArithmetic64:
        case MachineOpcode::AddShift64:
        case MachineOpcode::MulAddImmediate64:
        case MachineOpcode::SignExtend32To64:
        case MachineOpcode::ZeroExtend32To64:
        case MachineOpcode::Truncate64To32:
        case MachineOpcode::IntCompare32:
        case MachineOpcode::Select32:
        case MachineOpcode::VectorAddI32:
        case MachineOpcode::VectorSubI32:
        case MachineOpcode::VectorMulI32:
        case MachineOpcode::FixedVectorMulAddI32:
        case MachineOpcode::FixedVectorDotI32:
        case MachineOpcode::FixedVectorSignedDivConstantI32:
        case MachineOpcode::VectorAnd:
        case MachineOpcode::VectorOr:
        case MachineOpcode::VectorXor:
        case MachineOpcode::VectorAddF32:
        case MachineOpcode::VectorSubF32:
        case MachineOpcode::VectorMulF32:
        case MachineOpcode::VectorDivF32:
        case MachineOpcode::FixedVectorDotF32:
        case MachineOpcode::VectorNegF32:
        case MachineOpcode::VectorSignedIntToFloat32:
        case MachineOpcode::VectorFloat32ToSignedInt:
        case MachineOpcode::VectorExtractI32:
        case MachineOpcode::VectorExtractF32:
        case MachineOpcode::VectorInsertI32:
        case MachineOpcode::VectorInsertF32:
            return instruction.definition >= 0;
        default:
            return false;
    }
}

bool instructionUsesValue(const MachineInstruction& instruction, int value) {
    std::vector<int> uses = instructionUses(instruction);
    return std::find(uses.begin(), uses.end(), value) != uses.end();
}

bool isLoad(const MachineInstruction& instruction) {
    return instruction.opcode == MachineOpcode::Load32 ||
           instruction.opcode == MachineOpcode::Load64 ||
           instruction.opcode == MachineOpcode::LoadFloat32 ||
           instruction.opcode == MachineOpcode::LoadFloat64 ||
           instruction.opcode == MachineOpcode::LoadVector64 ||
           instruction.opcode == MachineOpcode::LoadVector128;
}

bool isStore(const MachineInstruction& instruction) {
    return instruction.opcode == MachineOpcode::Store32 ||
           instruction.opcode == MachineOpcode::Store64 ||
           instruction.opcode == MachineOpcode::StoreFloat32 ||
           instruction.opcode == MachineOpcode::StoreFloat64 ||
           instruction.opcode == MachineOpcode::StoreVector64 ||
           instruction.opcode == MachineOpcode::StoreVector128 ||
           instruction.opcode == MachineOpcode::ZeroMemoryRange;
}

bool isMemoryBarrier(const MachineInstruction& instruction) {
    return instruction.opcode == MachineOpcode::ParameterRegister ||
           instruction.opcode == MachineOpcode::ParameterStack ||
           instruction.opcode == MachineOpcode::Call ||
           instruction.opcode == MachineOpcode::ParallelFor ||
           instruction.opcode == MachineOpcode::ZeroMemoryRange ||
           instruction.opcode == MachineOpcode::AtomicLoadAcquire32 ||
           instruction.opcode == MachineOpcode::AtomicStoreRelease32 ||
           instruction.opcode == MachineOpcode::AtomicOrRelease32 ||
           instruction.opcode == MachineOpcode::VectorMulAddI32 ||
           instruction.opcode == MachineOpcode::VectorDotI32 ||
           instruction.opcode == MachineOpcode::VectorConditionalDotI32 ||
           instruction.opcode == MachineOpcode::VectorConditionalDotRowI32 ||
           instruction.opcode == MachineOpcode::VectorDotRowI32 ||
           instruction.opcode == MachineOpcode::VectorCopyI32 ||
           instruction.opcode == MachineOpcode::VectorStencil2DI32 ||
           instruction.opcode == MachineOpcode::VectorPartitionedRowBlockI32 ||
           instruction.opcode == MachineOpcode::VectorFill2I32 ||
           instruction.opcode == MachineOpcode::VectorIotaFillI32 ||
           instruction.opcode == MachineOpcode::VectorAxpyI32 ||
           instruction.opcode == MachineOpcode::VectorAxpyF32 ||
           instruction.opcode == MachineOpcode::VectorAffineI32 ||
           instruction.opcode == MachineOpcode::VectorDivAddF32 ||
           instruction.opcode == MachineOpcode::VectorMapReduceI32;
}

bool sameOperand(const MachineOperand& lhs, const MachineOperand& rhs) {
    if (lhs.kind != rhs.kind || lhs.valueClass != rhs.valueClass) return false;
    if (lhs.kind == MachineOperandKind::VirtualRegister) {
        return lhs.virtualRegister == rhs.virtualRegister;
    }
    if (lhs.kind == MachineOperandKind::StackObject) return lhs.stackObject == rhs.stackObject;
    if (lhs.kind == MachineOperandKind::Symbol) return lhs.symbol == rhs.symbol;
    return false;
}

bool mayFormLoadStorePair(const MachineInstruction& lhs,
                          const MachineInstruction& rhs) {
    if (lhs.opcode != rhs.opcode || (!isLoad(lhs) && !isStore(lhs)) ||
        lhs.predicate == "indexed-sxtw" || rhs.predicate == "indexed-sxtw" ||
        !sameOperand(lhs.address.base, rhs.address.base)) {
        return false;
    }
    std::int64_t size = lhs.opcode == MachineOpcode::Load64 ||
                                lhs.opcode == MachineOpcode::LoadFloat64 ||
                                lhs.opcode == MachineOpcode::Store64 ||
                                lhs.opcode == MachineOpcode::StoreFloat64 ||
                                lhs.opcode == MachineOpcode::LoadVector64 ||
                                lhs.opcode == MachineOpcode::StoreVector64
                            ? 8
                            : (lhs.opcode == MachineOpcode::LoadVector128 ||
                                       lhs.opcode == MachineOpcode::StoreVector128
                                   ? 16
                                   : 4);
    return std::llabs(lhs.address.offset - rhs.address.offset) == size;
}

A53IssueClass issueClass(const MachineInstruction& instruction) {
    if (isLoad(instruction) || isStore(instruction)) return A53IssueClass::LoadStore;
    switch (instruction.opcode) {
        case MachineOpcode::Mul32:
        case MachineOpcode::MulAdd32:
        case MachineOpcode::MulSub32:
        case MachineOpcode::SignedMulHigh32:
        case MachineOpcode::SignedDiv32:
        case MachineOpcode::SignedRem32:
        case MachineOpcode::Mul64:
        case MachineOpcode::SignedRem64:
        case MachineOpcode::SignedDiv64:
        case MachineOpcode::MulAddImmediate64:
            return A53IssueClass::MultiplyDivide;
        case MachineOpcode::FloatAdd32:
        case MachineOpcode::FloatSub32:
        case MachineOpcode::FloatMul32:
        case MachineOpcode::FloatDiv32:
        case MachineOpcode::FloatNeg32:
        case MachineOpcode::FloatCompare32:
        case MachineOpcode::SignedIntToFloat32:
        case MachineOpcode::Float32ToSignedInt:
        case MachineOpcode::Float32ToFloat64:
        case MachineOpcode::VectorAddI32:
        case MachineOpcode::VectorSubI32:
        case MachineOpcode::VectorMulI32:
        case MachineOpcode::FixedVectorMulAddI32:
        case MachineOpcode::FixedVectorDotI32:
        case MachineOpcode::FixedVectorSignedDivConstantI32:
        case MachineOpcode::VectorAnd:
        case MachineOpcode::VectorOr:
        case MachineOpcode::VectorXor:
        case MachineOpcode::VectorAddF32:
        case MachineOpcode::VectorSubF32:
        case MachineOpcode::VectorMulF32:
        case MachineOpcode::VectorDivF32:
        case MachineOpcode::FixedVectorDotF32:
        case MachineOpcode::VectorNegF32:
        case MachineOpcode::VectorSignedIntToFloat32:
        case MachineOpcode::VectorFloat32ToSignedInt:
        case MachineOpcode::VectorExtractI32:
        case MachineOpcode::VectorExtractF32:
        case MachineOpcode::VectorInsertI32:
        case MachineOpcode::VectorInsertF32:
            return A53IssueClass::FloatingPoint;
        case MachineOpcode::Copy:
        case MachineOpcode::FrameAddress:
        case MachineOpcode::GlobalAddress:
        case MachineOpcode::Add32:
        case MachineOpcode::AddShift32:
        case MachineOpcode::Sub32:
        case MachineOpcode::And32:
        case MachineOpcode::Or32:
        case MachineOpcode::Xor32:
        case MachineOpcode::ShiftLeft32:
        case MachineOpcode::ShiftRightLogical32:
        case MachineOpcode::Add64:
        case MachineOpcode::Sub64:
        case MachineOpcode::AddShift64:
        case MachineOpcode::SignExtend32To64:
        case MachineOpcode::ZeroExtend32To64:
        case MachineOpcode::Truncate64To32:
        case MachineOpcode::And64:
        case MachineOpcode::Or64:
        case MachineOpcode::Xor64:
        case MachineOpcode::ShiftLeft64:
        case MachineOpcode::ShiftRightArithmetic64:
        case MachineOpcode::IntCompare32:
        case MachineOpcode::Select32:
            return A53IssueClass::SimpleInteger;
        default:
            return A53IssueClass::Other;
    }
}

int instructionLatency(const MachineInstruction& instruction) {
    if (isLoad(instruction)) return 3;
    switch (instruction.opcode) {
        case MachineOpcode::SignedDiv32:
        case MachineOpcode::SignedRem32:
        case MachineOpcode::SignedRem64:
        case MachineOpcode::SignedDiv64:
        case MachineOpcode::FloatDiv32:
            return 8;
        case MachineOpcode::Mul32:
        case MachineOpcode::MulAdd32:
        case MachineOpcode::MulSub32:
        case MachineOpcode::SignedMulHigh32:
        case MachineOpcode::Mul64:
        case MachineOpcode::MulAddImmediate64:
        case MachineOpcode::FloatMul32:
        case MachineOpcode::VectorMulI32:
        case MachineOpcode::FixedVectorMulAddI32:
        case MachineOpcode::FixedVectorDotI32:
        case MachineOpcode::FixedVectorSignedDivConstantI32:
        case MachineOpcode::VectorMulF32:
        case MachineOpcode::FixedVectorDotF32:
            return 3;
        case MachineOpcode::FloatAdd32:
        case MachineOpcode::FloatSub32:
        case MachineOpcode::SignedIntToFloat32:
        case MachineOpcode::Float32ToSignedInt:
        case MachineOpcode::VectorAddI32:
        case MachineOpcode::VectorSubI32:
        case MachineOpcode::VectorAddF32:
        case MachineOpcode::VectorSubF32:
        case MachineOpcode::VectorNegF32:
        case MachineOpcode::VectorSignedIntToFloat32:
        case MachineOpcode::VectorFloat32ToSignedInt:
        case MachineOpcode::VectorExtractI32:
        case MachineOpcode::VectorExtractF32:
        case MachineOpcode::VectorInsertI32:
        case MachineOpcode::VectorInsertF32:
            return 2;
        case MachineOpcode::VectorDivF32:
            return 8;
        default:
            return 1;
    }
}

int estimatedRequiredInstructionGap(const MachineInstruction& instruction) {
    return std::min(6, instructionLatency(instruction) - 1);
}

bool complementaryIssueClasses(A53IssueClass lhs, A53IssueClass rhs) {
    if (lhs == A53IssueClass::Other || rhs == A53IssueClass::Other) return false;
    if (lhs == A53IssueClass::LoadStore || rhs == A53IssueClass::LoadStore) {
        return lhs != rhs;
    }
    return (lhs == A53IssueClass::SimpleInteger &&
            (rhs == A53IssueClass::MultiplyDivide ||
             rhs == A53IssueClass::FloatingPoint)) ||
           (rhs == A53IssueClass::SimpleInteger &&
            (lhs == A53IssueClass::MultiplyDivide ||
             lhs == A53IssueClass::FloatingPoint));
}

}  // namespace mc::machine_opt_detail
