#pragma once

#include "machine_ir.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace mc::isel_detail {

MachineValueClass valueClass(const std::string& type);
std::size_t valueSize(MachineValueClass valueClass);
bool isFixedVectorType(const std::string& type);
std::string fixedVectorElementType(const std::string& type);
std::size_t typeSize(const Type& type);
std::uint64_t parseHexBits(const std::string& text);
std::uint32_t floatBitsFromLlvm(const std::string& text);
bool isIntegerConstant(const CfgValue& value);
std::int64_t integerConstant(const CfgValue& value);
bool isPowerOfTwo(std::int64_t value);
int log2Exact(std::int64_t value);
std::uint64_t edgeKey(int predecessor, int successor);

struct AddressAlias {
  MachineOperand base;
  std::int64_t offset = 0;
  MachineOperand index;
  int indexShift = -1;
};

class FunctionSelector {
 public:
  FunctionSelector(const CfgFunction& cfg, AArch64Target target);
  MachineFunction run();

 private:
  struct PendingCopy {
    int destination = -1;
    MachineOperand source;
    SourceLocation loc;
  };

  const CfgFunction& cfg_;
  AArch64Target target_;
  MachineFunction result_;
  std::unordered_map<std::string, int> virtualRegisters_;
  std::unordered_map<std::string, AddressAlias> addresses_;
  std::unordered_map<std::uint64_t, int> edgeBlocks_;

  MachineBlock& block(int id);
  int newVirtual(MachineValueClass valueClass);
  int virtualFor(const CfgValue& value);
  MachineOperand virtualOperand(const CfgValue& value);
  MachineOperand immediateOperand(const CfgValue& value);
  MachineOperand rawOperand(const CfgValue& value);
  void noteUse(const MachineOperand& operand, double weight = 1.0);
  MachineInstruction& append(int blockId, MachineOpcode opcode, int definition,
                             SourceLocation loc = {});
  MachineOperand materializeAddress(const AddressAlias& address, int blockId,
                                    SourceLocation loc);
  AddressAlias addressOf(const CfgValue& value);
  MachineOperand operand(const CfgValue& value, int blockId,
                         bool materializePointer = true, SourceLocation loc = {});

  void createBlocks();
  void collectStackObjects();
  void collectGlobalBases();
  std::size_t alignTo(std::size_t value, std::size_t alignment) const;
  void selectParameters();

  std::vector<std::int64_t> gepStrides(const CfgInstruction& instruction) const;
  void selectGep(const CfgInstruction& instruction, int blockId);

  int definitionFor(const CfgInstruction& instruction);
  void selectSimple(const CfgInstruction& instruction, int blockId,
                    MachineOpcode opcode);
  void selectSelect(const CfgInstruction& instruction,
                    const CfgInstruction* comparison, int blockId);
  void selectMulAdd(const CfgInstruction& multiply, const CfgInstruction& add,
                    int blockId, bool subtract);
  void selectMemory(const CfgInstruction& instruction, int blockId,
                    MachineOpcode opcode, bool store);
  void selectCall(const CfgInstruction& instruction, int blockId);
  void selectInstruction(const CfgInstruction& instruction, int blockId);

  int targetFor(int predecessor, std::size_t successor) const;
  std::size_t cfgUseCount(const std::string& name) const;
  void selectBlock(const CfgBlock& cfgBlock);

  void emitParallelCopies(int blockId, std::vector<PendingCopy> pending);
  void createPhiEdgeBlocks();
};

}  // namespace mc::isel_detail
