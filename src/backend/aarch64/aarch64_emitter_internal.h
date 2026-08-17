#pragma once

#include "machine_ir.h"
#include "parallel_config.h"

#include <cstddef>
#include <cstdint>
#include <ostream>
#include <string>
#include <vector>

namespace mc::aarch64_detail {

bool isGpr(MachineValueClass valueClass);
bool is64Bit(MachineValueClass valueClass);
bool isVector(MachineValueClass valueClass);
int exactLog2(std::uint64_t value);
bool isLogicalImmediate32(std::uint32_t value);
std::uint64_t absoluteMagnitude(std::int64_t value);
bool encodeAddSubImmediate(std::uint64_t magnitude, std::uint16_t& immediate,
                           bool& shifted);

struct SignedDivisionMagic {
    std::int32_t multiplier = 0;
    int shift = 0;
};

struct SignedDivisionMagic64 {
    std::int64_t multiplier = 0;
    int shift = 0;
};

SignedDivisionMagic signedDivisionMagic(std::int32_t divisor);
SignedDivisionMagic64 signedDivisionMagic64(std::int64_t divisor);
std::size_t valueSize(MachineValueClass valueClass);
std::string sanitize(std::string name);

struct ParallelLayout {
    std::size_t captureBase = 16;
    std::size_t resultBase = 0;
    std::size_t threadBase = 0;
    std::size_t flagBase = 0;
    std::size_t size = 0;
};

ParallelLayout parallelLayout(const MachineParallelRegion& region);
std::string parallelContextName(const MachineParallelRegion& region);
std::string parallelThunkName(const MachineParallelRegion& region);

class FunctionEmitter {
public:
    FunctionEmitter(std::ostream& out, const MachineModule& module,
                    const MachineFunction& function);
    void run();

private:
    struct ArgumentLocation {
        bool inRegister = false;
        bool floating = false;
        int index = -1;
        std::size_t stackOffset = 0;
    };

    struct MemoryReference {
        std::string text;
        bool unscaled = false;
    };

    std::ostream& out_;
    const MachineModule& module_;
    const MachineFunction& function_;
    int nextLocalLabel_ = 0;

    bool apple() const;
    bool omitFrameRecord() const;
    bool needsLongConditionalBranches() const;
    const MachineParallelRegion& parallelRegion(const std::string& name) const;
    std::string externalSymbol(const std::string& name) const;
    std::string dataSymbol(const std::string& name) const;
    std::string blockLabel(int id) const;
    std::string epilogueLabel() const;
    std::string localLabel(const std::string& hint);
    int physicalGpr(int color) const;
    int physicalFpr(int color) const;
    std::string gprName(int number, MachineValueClass valueClass) const;
    std::string fprName(int number, MachineValueClass valueClass) const;
    std::string vectorName(const std::string& registerName,
                           MachineValueClass valueClass,
                           int elementBits) const;
    std::string physicalName(int virtualRegister) const;
    std::string scratchName(MachineValueClass valueClass, int index) const;
    int abiScratchIndex(int abiRegister) const;
    std::string abiScratchName(MachineValueClass cls, int abiRegister) const;

    void emitLoadInteger(const std::string& destination, std::uint64_t value, bool wide);
    void emitMoveImmediate(const std::string& destination,
                           MachineValueClass valueClass, std::int64_t integer,
                           std::uint64_t bits = 0);
    void emitStackAdjust(bool subtract, std::size_t amount);
    void emitAddOffset(const std::string& destination, const std::string& base,
                       std::int64_t offset);
    void emitGlobalAddress(const std::string& destination, const std::string& symbol,
                           std::int64_t offset = 0);
    MemoryReference memoryReference(const MachineAddress& address,
                                    std::size_t accessSize);
    bool sameOperand(const MachineOperand& lhs, const MachineOperand& rhs) const;
    MemoryReference pairMemoryReference(const MachineAddress& address,
                                        std::size_t accessSize);
    bool emitLoadStorePair(const MachineInstruction& first,
                           const MachineInstruction& second);
    MemoryReference spillReference(int virtualRegister);
    std::string readOperand(const MachineOperand& operand, int scratchIndex);
    std::string definitionRegister(int definition, int scratchIndex = 2) const;
    void commitDefinition(int definition, const std::string& sourceRegister);
    void moveRegister(const std::string& destination, const std::string& source,
                      MachineValueClass cls);

    std::vector<ArgumentLocation> argumentLocations(
        const MachineInstruction& call) const;
    void emitCall(const MachineInstruction& call);
    void emitParallelFor(const MachineInstruction& instruction);

    void emitBinary(const MachineInstruction& instruction,
                    const std::string& mnemonic);
    void emitSignedConstantQuotient(const std::string& dividend,
                                    std::int32_t divisor);
    void emitSignedConstantQuotient64(const std::string& dividend,
                                      std::int64_t divisor);
    std::string intCondition(const std::string& predicate) const;
    std::string floatCondition(const std::string& predicate) const;
    std::string invertedIntCondition(const std::string& predicate) const;
    std::string invertedFloatCondition(const std::string& predicate) const;
    void emitCompare(const MachineInstruction& instruction, bool floating);
    void emitSelect(const MachineInstruction& instruction);
    void emitLoadStore(const MachineInstruction& instruction, bool load,
                       bool floating, bool wide);
    void emitFixedVectorBinary(const MachineInstruction& instruction,
                               const std::string& mnemonic,
                               int elementBits = 32);
    void emitFixedVectorMulAdd(const MachineInstruction& instruction);
    void emitFixedVectorDot(const MachineInstruction& instruction,
                            bool floating);
    void emitFixedVectorSignedConstantQuotient(
        const MachineInstruction& instruction);
    void emitFixedVectorUnary(const MachineInstruction& instruction,
                              const std::string& mnemonic,
                              int elementBits = 32);
    void emitFixedVectorLoadStore(const MachineInstruction& instruction,
                                  bool load);
    void emitFixedVectorExtract(const MachineInstruction& instruction,
                                bool floating);
    void emitFixedVectorInsert(const MachineInstruction& instruction,
                               bool floating);
    void emitZeroMemoryRange(const MachineInstruction& instruction);
    void emitAtomicLoadAcquire(const MachineInstruction& instruction);
    void emitAtomicStoreRelease(const MachineInstruction& instruction);
    void emitAtomicOrRelease(const MachineInstruction& instruction);

    void emitVectorMulAdd(const MachineInstruction& instruction);
    void emitVectorDot(const MachineInstruction& instruction);
    void emitVectorConditionalDot(const MachineInstruction& instruction);
    void emitVectorConditionalDotRow(const MachineInstruction& instruction);
    void emitVectorFill(const MachineInstruction& instruction);
    void emitVectorAxpy(const MachineInstruction& instruction, bool floating);
    void emitVectorAffine(const MachineInstruction& instruction);
    void emitVectorDotRowRegisterBlock(const MachineInstruction& instruction);
    void emitVectorDotRowA53(const MachineInstruction& instruction);
    void emitVectorDotRow(const MachineInstruction& instruction);
    void emitVectorStencil2D(const MachineInstruction& instruction);
    void emitVectorCopyI32(const MachineInstruction& instruction);
    void emitVectorPartitionedRowBlock(
        const MachineInstruction& instruction);
    void emitVectorDivAdd(const MachineInstruction& instruction);
    void emitVectorIotaFill(const MachineInstruction& instruction);
    void emitVectorMapReduce(const MachineInstruction& instruction);
    void emitCountTrailingZeros(const MachineInstruction& instruction);

    void emitInstruction(const MachineInstruction& instruction);
    void emitTerminator(const MachineTerminator& terminator, int blockId);
    void emitRegisterParameters();
    void emitPrologue();
    void emitEpilogue();
};

std::string escapedAssemblyString(const std::string& bytes);
std::string moduleDataSymbol(const MachineModule& module, const std::string& name);
void emitModuleAddress(std::ostream& out, const MachineModule& module,
                       const std::string& destination, const std::string& name);
void writeParallelRuntime(std::ostream& out, const MachineModule& module);
void writeParallelThunks(std::ostream& out, const MachineModule& module);
void writeParallelGlobals(std::ostream& out, const MachineModule& module);
void writeGlobals(std::ostream& out, const MachineModule& module);

}  // namespace mc::aarch64_detail
