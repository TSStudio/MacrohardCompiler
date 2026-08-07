#include "instruction_selector_internal.h"

namespace mc::isel_detail {

std::vector<std::int64_t> FunctionSelector::gepStrides(const CfgInstruction& instruction) const {
  std::vector<std::int64_t> strides;
  std::size_t count = instruction.operands.size() - 1;
  strides.reserve(count);
  const std::size_t elementBytes =
      (instruction.objectType.scalar == ScalarKind::Int64 ? 8 : 4) *
      instruction.objectType.vectorLanes;
  if (instruction.flag) {
    strides.push_back(static_cast<std::int64_t>(typeSize(instruction.objectType)));
    for (std::size_t index = 1; index < count; ++index) {
        std::size_t size = elementBytes;
        for (std::size_t dim = index; dim < instruction.objectType.dims.size(); ++dim) {
            size *= static_cast<std::size_t>(instruction.objectType.dims[dim]);
        }
      strides.push_back(static_cast<std::int64_t>(size));
    }
  } else {
    for (std::size_t index = 0; index < count; ++index) {
        std::size_t size = elementBytes;
        for (std::size_t dim = index + 1; dim < instruction.objectType.dims.size(); ++dim) {
            size *= static_cast<std::size_t>(instruction.objectType.dims[dim]);
        }
      strides.push_back(static_cast<std::int64_t>(size));
    }
  }
  return strides;
}

void FunctionSelector::selectGep(const CfgInstruction& instruction, int blockId) {
  AddressAlias base = addressOf(instruction.operands.front());
  std::vector<std::int64_t> strides = gepStrides(instruction);
  std::int64_t foldedOffset = base.offset;
  std::size_t dynamicCount = 0;
  std::size_t dynamicPosition = 0;
  for (std::size_t i = 1; i < instruction.operands.size(); ++i) {
    if (isIntegerConstant(instruction.operands[i])) {
      foldedOffset += integerConstant(instruction.operands[i]) * strides[i - 1];
    } else {
      ++dynamicCount;
      dynamicPosition = i;
    }
  }
  if (base.index.kind == MachineOperandKind::Invalid && dynamicCount == 1 &&
      foldedOffset == 0) {
      const std::int64_t directStride = strides[dynamicPosition - 1];
      const bool preservesScalarAddressing = directStride == 4;
      if ((preservesScalarAddressing || instruction.objectType.vectorLanes > 1) &&
          directStride > 0 && isPowerOfTwo(directStride) &&
          log2Exact(directStride) <= 4) {
          MachineOperand index = rawOperand(instruction.operands[dynamicPosition]);
          addresses_[instruction.resultValue.name] = {
              base.base, 0, index, log2Exact(directStride)};
          return;
      }
  }

  MachineOperand startingBase = base.base;
  std::int64_t startingOffset = base.offset;
  if (base.index.kind != MachineOperandKind::Invalid) {
    startingBase = materializeAddress(base, blockId, instruction.loc);
    startingOffset = 0;
  }
  std::int64_t constantOffset = startingOffset;
  MachineOperand current = startingBase;
  bool hasDynamic = false;

  for (std::size_t i = 1; i < instruction.operands.size(); ++i) {
    const CfgValue& index = instruction.operands[i];
    std::int64_t stride = strides[i - 1];
    if (isIntegerConstant(index)) {
      constantOffset += integerConstant(index) * stride;
      continue;
    }
    if (!hasDynamic) {
      current = materializeAddress({current, 0, {}, -1}, blockId, instruction.loc);
      hasDynamic = true;
    }
    MachineOperand index32 = operand(index, blockId, true, instruction.loc);
    int extended = newVirtual(MachineValueClass::Gpr64);
    MachineInstruction& extend =
        append(blockId, MachineOpcode::SignExtend32To64, extended, instruction.loc);
    extend.operands = {index32};
    MachineOperand extendedOperand;
    extendedOperand.kind = MachineOperandKind::VirtualRegister;
    extendedOperand.valueClass = MachineValueClass::Gpr64;
    extendedOperand.virtualRegister = extended;

    int next = newVirtual(MachineValueClass::Gpr64);
    if (stride == 1) {
      MachineInstruction& add = append(blockId, MachineOpcode::Add64, next, instruction.loc);
      add.operands = {current, extendedOperand};
    } else if (isPowerOfTwo(stride) && log2Exact(stride) <= 4) {
      MachineInstruction& add =
          append(blockId, MachineOpcode::AddShift64, next, instruction.loc);
      add.operands = {current, extendedOperand};
      add.immediate = log2Exact(stride);
    } else {
      MachineInstruction& add =
          append(blockId, MachineOpcode::MulAddImmediate64, next, instruction.loc);
      add.operands = {current, extendedOperand};
      add.immediate = stride;
    }
    noteUse(current);
    noteUse(extendedOperand);
    current = {};
    current.kind = MachineOperandKind::VirtualRegister;
    current.valueClass = MachineValueClass::Gpr64;
    current.virtualRegister = next;
  }
  addresses_[instruction.resultValue.name] = {current, constantOffset, {}, -1};
}

}  // namespace mc::isel_detail
