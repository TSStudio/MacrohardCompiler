#pragma once

#include <cstdint>
#include <iosfwd>
#include <string>
#include <vector>

#include "cfg_ir.h"
#include "source.h"
#include "type.h"

namespace mc {

enum class AArch64Target {
    CortexA53Linux,
    AppleSilicon,
};

enum class MachineValueClass {
    Gpr32,
    Gpr64,
    Fpr32,
    Fpr64,
    Vec64,
    Vec128,
};

enum class MachineOperandKind {
    Invalid,
    VirtualRegister,
    IntegerImmediate,
    FloatImmediate,
    Symbol,
    StackObject,
};

struct MachineOperand {
    MachineOperandKind kind = MachineOperandKind::Invalid;
    MachineValueClass valueClass = MachineValueClass::Gpr32;
    int virtualRegister = -1;
    std::int64_t integer = 0;
    std::uint64_t bits = 0;
    std::string symbol;
    int stackObject = -1;
};

struct MachineAddress {
    MachineOperand base;
    std::int64_t offset = 0;
};

enum class MachineOpcode {
    Copy,
    ParameterRegister,
    ParameterStack,
    FrameAddress,
    GlobalAddress,
    Add32,
    AddShift32,
    Sub32,
    Mul32,
    MulAdd32,
    MulSub32,
    SignedMulHigh32,
    SignedDiv32,
    PrepareSignedDivAbs,
    PrepareSignedDivReciprocal,
    FastSignedDivInvariant,
    SignedRem32,
    And32,
    Or32,
    Xor32,
    ShiftLeft32,
    ShiftRightLogical32,
    ShiftRightArithmetic32,
    CountTrailingZeros32,
    Add64,
    Sub64,
    Mul64,
    SignedDiv64,
    SignedRem64,
    And64,
    Or64,
    Xor64,
    ShiftLeft64,
    ShiftRightArithmetic64,
    AddShift64,
    MulAddImmediate64,
    SignExtend32To64,
    ZeroExtend32To64,
    Truncate64To32,
    FloatAdd32,
    FloatSub32,
    FloatMul32,
    FloatDiv32,
    FloatNeg32,
    IntCompare32,
    FloatCompare32,
    Select32,
    SignedIntToFloat32,
    Float32ToSignedInt,
    VectorSignedIntToFloat32,
    VectorFloat32ToSignedInt,
    Float32ToFloat64,
    Load32,
    Load64,
    LoadFloat32,
    LoadFloat64,
    Store32,
    Store64,
    StoreFloat32,
    StoreFloat64,
    LoadVector64,
    LoadVector128,
    StoreVector64,
    StoreVector128,
    VectorAddI32,
    VectorSubI32,
    VectorMulI32,
    FixedVectorMulAddI32,
    FixedVectorDotI32,
    FixedVectorSignedDivConstantI32,
    VectorAnd,
    VectorOr,
    VectorXor,
    VectorAddF32,
    VectorSubF32,
    VectorMulF32,
    VectorDivF32,
    FixedVectorDotF32,
    VectorNegI32,
    VectorNegF32,
    VectorExtractI32,
    VectorExtractF32,
    VectorInsertI32,
    VectorInsertF32,
    ZeroMemoryRange,
    AtomicLoadAcquire32,
    AtomicStoreRelease32,
    AtomicOrRelease32,
    VectorMulAddI32,
    VectorDotI32,
    VectorConditionalDotI32,
    VectorConditionalDotRowI32,
    VectorDotRowI32,
    VectorCopyI32,
    VectorStencil2DI32,
    VectorPartitionedRowBlockI32,
    VectorFill2I32,
    VectorIotaFillI32,
    VectorAxpyI32,
    VectorAxpyF32,
    VectorAffineI32,
    VectorDivAddF32,
    VectorMapReduceI32,
    ParallelFor,
    Call,
};

struct MachineInstruction {
    SourceLocation loc;
    MachineOpcode opcode = MachineOpcode::Copy;
    // Ordinary MachineIR operations have at most one explicit definition.
    // Multi-register and writeback sequences remain atomic emitter pseudo-ops.
    int definition = -1;
    std::vector<MachineOperand> operands;
    MachineAddress address;
    std::string symbol;
    std::string predicate;
    std::int64_t immediate = 0;
    int abiRegister = -1;
    bool instrumentationBarrier = false;
    std::vector<CfgVectorExprNode> vectorExpression;
};

enum class MachineTerminatorKind {
    Branch,
    CondBranch,
    CompareBranch,
    TestBitBranch,
    Return,
    Unreachable,
};

struct MachineTerminator {
    MachineTerminatorKind kind = MachineTerminatorKind::Unreachable;
    SourceLocation loc;
    MachineOperand condition;
    std::vector<MachineOperand> compareOperands;
    std::string predicate;
    bool floatingCompare = false;
    int bitIndex = 0;
    MachineOperand returnValue;
    int target = -1;
    int trueTarget = -1;
    int falseTarget = -1;
};

struct MachineBlock {
    int id = -1;
    std::string name;
    std::vector<int> successors;
    std::vector<MachineInstruction> instructions;
    MachineTerminator terminator;
};

struct MachineStackObject {
    std::size_t size = 0;
    std::size_t alignment = 1;
    std::size_t offset = 0;
};

struct MachineRegisterLocation {
    bool spilled = false;
    int physicalRegister = -1;
    int spillSlot = -1;
};

struct MachineFunction {
    SourceLocation loc;
    std::string name;
    MachineValueClass returnClass = MachineValueClass::Gpr32;
    bool returnsVoid = false;
    bool callerSavedAllocation = false;
    std::vector<MachineValueClass> virtualRegisters;
    std::vector<double> spillWeights;
    std::vector<MachineStackObject> stackObjects;
    std::vector<MachineBlock> blocks;
    std::vector<MachineRegisterLocation> allocation;
    std::vector<std::size_t> spillOffsets;
    std::vector<int> usedGprColors;
    std::vector<int> usedFprColors;
    std::vector<std::size_t> gprSaveOffsets;
    std::vector<std::size_t> fprSaveOffsets;
    std::size_t outgoingStackSize = 0;
    std::size_t frameSize = 0;
};

struct MachineGlobal {
    std::string name;
    Type type;
    bool isConst = false;
    std::size_t elementCount = 0;
    bool zeroInitialized = false;
    std::vector<std::uint32_t> initializer;
};

struct MachineString {
    std::string name;
    std::string bytes;
};

struct MachineParallelRegion {
    std::string name;
    std::string worker;
    std::vector<MachineValueClass> captureClasses;
    std::string reductionOp;
    std::int64_t reductionModulus = 0;
    std::int64_t minTrip = 1;
    int strideCapture = -1;
    int cyclicStrideCapture = -1;
    int threadCount = 4;
    bool persistent = false;
};

struct MachineModule {
    AArch64Target target = AArch64Target::CortexA53Linux;
    std::string sourcePath;
    std::vector<MachineGlobal> globals;
    std::vector<MachineString> strings;
    std::vector<MachineParallelRegion> parallelRegions;
    std::vector<MachineFunction> functions;
};

MachineModule selectAArch64Instructions(const CfgModule& cfg, AArch64Target target);
void optimizeAArch64Machine(MachineModule& module);
void scheduleAArch64Machine(MachineModule& module);
void allocateAArch64Function(MachineFunction& function, AArch64Target target);
void allocateAArch64Registers(MachineModule& module);
void writeAArch64Assembly(std::ostream& out, const MachineModule& module);

}  // namespace mc
