#include "machine_ir.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <optional>
#include <set>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace mc {

namespace {

MachineValueClass valueClass(const std::string& type) {
  if (type == "i1" || type == "i32") return MachineValueClass::Gpr32;
  if (type == "i64" || type == "ptr") return MachineValueClass::Gpr64;
  if (type == "float") return MachineValueClass::Fpr32;
  if (type == "double") return MachineValueClass::Fpr64;
  throw std::runtime_error("unsupported machine value type `" + type + "`");
}

std::size_t valueSize(MachineValueClass valueClass) {
  return valueClass == MachineValueClass::Gpr64 || valueClass == MachineValueClass::Fpr64 ? 8
                                                                                         : 4;
}

std::size_t typeSize(const Type& type) {
  std::size_t size = 4;
  for (std::int64_t dim : type.dims) {
    if (dim < 0) throw std::runtime_error("unsized object in instruction selection");
    size *= static_cast<std::size_t>(dim);
  }
  return size;
}

std::uint64_t parseHexBits(const std::string& text) {
  return std::stoull(text.substr(2), nullptr, 16);
}

std::uint32_t floatBitsFromLlvm(const std::string& text) {
  std::uint64_t bits = parseHexBits(text);
  double value = 0.0;
  std::memcpy(&value, &bits, sizeof(bits));
  float rounded = static_cast<float>(value);
  std::uint32_t result = 0;
  std::memcpy(&result, &rounded, sizeof(result));
  return result;
}

bool isIntegerConstant(const CfgValue& value) {
  if (value.name.empty() || value.name == "undef") return true;
  if (value.name.front() == '%' || value.name.front() == '@') return false;
  if (value.type == "float" || value.type == "double") return false;
  return true;
}

std::int64_t integerConstant(const CfgValue& value) {
  if (value.name == "undef" || value.name.empty()) return 0;
  return std::stoll(value.name, nullptr, 10);
}

bool isPowerOfTwo(std::int64_t value) {
  return value > 0 && (value & (value - 1)) == 0;
}

int log2Exact(std::int64_t value) {
  int result = 0;
  while (value > 1) {
    value >>= 1;
    ++result;
  }
  return result;
}

std::uint64_t edgeKey(int predecessor, int successor) {
  return (static_cast<std::uint64_t>(static_cast<std::uint32_t>(predecessor)) << 32U) |
         static_cast<std::uint32_t>(successor);
}

struct AddressAlias {
  MachineOperand base;
  std::int64_t offset = 0;
  MachineOperand index;
  int indexShift = -1;
};

class FunctionSelector {
 public:
  FunctionSelector(const CfgFunction& cfg, AArch64Target target) : cfg_(cfg), target_(target) {
    result_.loc = cfg.loc;
    result_.name = cfg.name;
    result_.returnsVoid = cfg.returnType == "void";
    if (!result_.returnsVoid) result_.returnClass = valueClass(cfg.returnType);
  }

  MachineFunction run() {
    createBlocks();
    selectParameters();
    collectStackObjects();
    collectGlobalBases();
    for (const auto& block : cfg_.blocks) selectBlock(*block);
    createPhiEdgeBlocks();
    return std::move(result_);
  }

 private:
  const CfgFunction& cfg_;
  AArch64Target target_;
  MachineFunction result_;
  std::unordered_map<std::string, int> virtualRegisters_;
  std::unordered_map<std::string, AddressAlias> addresses_;
  std::unordered_map<std::uint64_t, int> edgeBlocks_;

  MachineBlock& block(int id) { return result_.blocks.at(static_cast<std::size_t>(id)); }

  int newVirtual(MachineValueClass valueClass) {
    int id = static_cast<int>(result_.virtualRegisters.size());
    result_.virtualRegisters.push_back(valueClass);
    result_.spillWeights.push_back(0.0);
    return id;
  }

  int virtualFor(const CfgValue& value) {
    auto found = virtualRegisters_.find(value.name);
    if (found != virtualRegisters_.end()) return found->second;
    int id = newVirtual(valueClass(value.type));
    virtualRegisters_[value.name] = id;
    return id;
  }

  MachineOperand virtualOperand(const CfgValue& value) {
    MachineOperand result;
    result.kind = MachineOperandKind::VirtualRegister;
    result.valueClass = valueClass(value.type);
    result.virtualRegister = virtualFor(value);
    return result;
  }

  MachineOperand immediateOperand(const CfgValue& value) {
    MachineOperand result;
    result.valueClass = valueClass(value.type);
    if (value.type == "float") {
      result.kind = MachineOperandKind::FloatImmediate;
      result.bits = floatBitsFromLlvm(value.name);
    } else if (value.type == "double") {
      result.kind = MachineOperandKind::FloatImmediate;
      result.bits = parseHexBits(value.name);
    } else {
      result.kind = MachineOperandKind::IntegerImmediate;
      result.integer = integerConstant(value);
    }
    return result;
  }

  MachineOperand rawOperand(const CfgValue& value) {
    if (!value.valid()) return {};
    if (value.name.front() == '%') return virtualOperand(value);
    if (value.name.front() == '@') {
      MachineOperand result;
      result.kind = MachineOperandKind::Symbol;
      result.valueClass = MachineValueClass::Gpr64;
      result.symbol = value.name;
      return result;
    }
    return immediateOperand(value);
  }

  void noteUse(const MachineOperand& operand, double weight = 1.0) {
    if (operand.kind == MachineOperandKind::VirtualRegister) {
      result_.spillWeights.at(static_cast<std::size_t>(operand.virtualRegister)) += weight;
    }
  }

  MachineInstruction& append(int blockId, MachineOpcode opcode, int definition,
                             SourceLocation loc = {}) {
    MachineInstruction instruction;
    instruction.loc = loc;
    instruction.opcode = opcode;
    instruction.definition = definition;
    block(blockId).instructions.push_back(std::move(instruction));
    return block(blockId).instructions.back();
  }

  MachineOperand materializeAddress(const AddressAlias& address, int blockId,
                                    SourceLocation loc) {
    if (address.index.kind != MachineOperandKind::Invalid) {
      MachineOperand base = materializeAddress({address.base, 0, {}, -1}, blockId, loc);
      int extended = newVirtual(MachineValueClass::Gpr64);
      MachineInstruction& extend =
          append(blockId, MachineOpcode::SignExtend32To64, extended, loc);
      extend.operands = {address.index};
      noteUse(address.index);
      MachineOperand extendedOperand;
      extendedOperand.kind = MachineOperandKind::VirtualRegister;
      extendedOperand.valueClass = MachineValueClass::Gpr64;
      extendedOperand.virtualRegister = extended;
      int next = newVirtual(MachineValueClass::Gpr64);
      MachineInstruction& add = append(blockId, MachineOpcode::AddShift64, next, loc);
      add.operands = {base, extendedOperand};
      add.immediate = address.indexShift;
      noteUse(base);
      noteUse(extendedOperand);
      MachineOperand result;
      result.kind = MachineOperandKind::VirtualRegister;
      result.valueClass = MachineValueClass::Gpr64;
      result.virtualRegister = next;
      if (address.offset == 0) return result;
      return materializeAddress({result, address.offset, {}, -1}, blockId, loc);
    }
    if (address.base.kind == MachineOperandKind::VirtualRegister && address.offset == 0) {
      noteUse(address.base);
      return address.base;
    }
    int destination = newVirtual(MachineValueClass::Gpr64);
    MachineInstruction* instruction = nullptr;
    if (address.base.kind == MachineOperandKind::StackObject) {
      instruction = &append(blockId, MachineOpcode::FrameAddress, destination, loc);
      instruction->address = {address.base, address.offset};
    } else if (address.base.kind == MachineOperandKind::Symbol) {
      instruction = &append(blockId, MachineOpcode::GlobalAddress, destination, loc);
      instruction->symbol = address.base.symbol;
      instruction->immediate = address.offset;
    } else {
      instruction = &append(blockId, MachineOpcode::Add64, destination, loc);
      instruction->operands = {address.base};
      MachineOperand offset;
      offset.kind = MachineOperandKind::IntegerImmediate;
      offset.valueClass = MachineValueClass::Gpr64;
      offset.integer = address.offset;
      instruction->operands.push_back(offset);
      noteUse(address.base);
    }
    MachineOperand result;
    result.kind = MachineOperandKind::VirtualRegister;
    result.valueClass = MachineValueClass::Gpr64;
    result.virtualRegister = destination;
    return result;
  }

  AddressAlias addressOf(const CfgValue& value) {
    auto found = addresses_.find(value.name);
    if (found != addresses_.end()) return found->second;
    return {rawOperand(value), 0, {}, -1};
  }

  MachineOperand operand(const CfgValue& value, int blockId, bool materializePointer = true,
                         SourceLocation loc = {}) {
    if (value.type == "ptr") {
      AddressAlias address = addressOf(value);
      if (materializePointer) return materializeAddress(address, blockId, loc);
      return address.base;
    }
    MachineOperand result = rawOperand(value);
    noteUse(result);
    return result;
  }

  void createBlocks() {
    result_.blocks.reserve(cfg_.blocks.size() + 16);
    for (const auto& cfgBlock : cfg_.blocks) {
      MachineBlock machineBlock;
      machineBlock.id = static_cast<int>(cfgBlock->id);
      machineBlock.name = cfgBlock->name;
      result_.blocks.push_back(std::move(machineBlock));
    }
    for (const auto& successor : cfg_.blocks) {
      if (successor->phis.empty()) continue;
      for (std::size_t predecessor : successor->predecessors) {
        MachineBlock edge;
        edge.id = static_cast<int>(result_.blocks.size());
        edge.name = "phi.edge." + std::to_string(predecessor) + "." +
                    std::to_string(successor->id);
        edgeBlocks_[edgeKey(static_cast<int>(predecessor), static_cast<int>(successor->id))] =
            edge.id;
        result_.blocks.push_back(std::move(edge));
      }
    }
  }

  void collectStackObjects() {
    for (const CfgInstruction& instruction : cfg_.entryPrologue) {
      if (instruction.opcode != "alloca") continue;
      MachineStackObject object;
      object.size = typeSize(instruction.objectType);
      object.alignment = instruction.objectType.isArray() ? 16 : valueSize(valueClass(instruction.resultValue.type));
      object.alignment = std::min<std::size_t>(object.alignment, 16);
      int id = static_cast<int>(result_.stackObjects.size());
      result_.stackObjects.push_back(object);
      MachineOperand base;
      base.kind = MachineOperandKind::StackObject;
      base.valueClass = MachineValueClass::Gpr64;
      base.stackObject = id;
      addresses_[instruction.resultValue.name] = {base, 0, {}, -1};
    }
  }

  void collectGlobalBases() {
    std::set<std::string> symbols;
    auto collect = [&](const CfgInstruction& instruction) {
      for (const CfgValue& operand : instruction.operands) {
        if (operand.type == "ptr" && !operand.name.empty() && operand.name.front() == '@') {
          symbols.insert(operand.name);
        }
      }
    };
    for (const CfgInstruction& instruction : cfg_.entryPrologue) collect(instruction);
    for (const auto& cfgBlock : cfg_.blocks) {
      for (const CfgInstruction& instruction : cfgBlock->instructions) collect(instruction);
    }
    for (const std::string& symbol : symbols) {
      int destination = newVirtual(MachineValueClass::Gpr64);
      MachineInstruction& instruction = append(0, MachineOpcode::GlobalAddress, destination);
      instruction.symbol = symbol;
      MachineOperand operand;
      operand.kind = MachineOperandKind::VirtualRegister;
      operand.valueClass = MachineValueClass::Gpr64;
      operand.virtualRegister = destination;
      addresses_[symbol] = {operand, 0, {}, -1};
    }
  }

  std::size_t alignTo(std::size_t value, std::size_t alignment) const {
    return (value + alignment - 1) / alignment * alignment;
  }

  void selectParameters() {
    int nextGpr = 0;
    int nextFpr = 0;
    std::size_t stackOffset = 0;
    for (const CfgParameter& parameter : cfg_.params) {
      MachineValueClass cls = valueClass(parameter.value.type);
      bool floating = cls == MachineValueClass::Fpr32 || cls == MachineValueClass::Fpr64;
      int& nextRegister = floating ? nextFpr : nextGpr;
      int destination = virtualFor(parameter.value);
      if (nextRegister < 8) {
        MachineInstruction& instruction =
            append(0, MachineOpcode::ParameterRegister, destination, cfg_.loc);
        instruction.abiRegister = nextRegister++;
      } else {
        std::size_t size = valueSize(cls);
        std::size_t alignment = target_ == AArch64Target::AppleSilicon ? size : 8;
        stackOffset = alignTo(stackOffset, alignment);
        MachineInstruction& instruction =
            append(0, MachineOpcode::ParameterStack, destination, cfg_.loc);
        instruction.immediate = static_cast<std::int64_t>(stackOffset);
        stackOffset += target_ == AArch64Target::AppleSilicon ? size : 8;
      }
    }
  }

  std::vector<std::int64_t> gepStrides(const CfgInstruction& instruction) const {
    std::vector<std::int64_t> strides;
    std::size_t count = instruction.operands.size() - 1;
    strides.reserve(count);
    if (instruction.flag) {
      strides.push_back(static_cast<std::int64_t>(typeSize(instruction.objectType)));
      for (std::size_t index = 1; index < count; ++index) {
        std::size_t size = 4;
        for (std::size_t dim = index; dim < instruction.objectType.dims.size(); ++dim) {
          size *= static_cast<std::size_t>(instruction.objectType.dims[dim]);
        }
        strides.push_back(static_cast<std::int64_t>(size));
      }
    } else {
      for (std::size_t index = 0; index < count; ++index) {
        std::size_t size = 4;
        for (std::size_t dim = index + 1; dim < instruction.objectType.dims.size(); ++dim) {
          size *= static_cast<std::size_t>(instruction.objectType.dims[dim]);
        }
        strides.push_back(static_cast<std::int64_t>(size));
      }
    }
    return strides;
  }

  void selectGep(const CfgInstruction& instruction, int blockId) {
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
        foldedOffset == 0 && strides[dynamicPosition - 1] == 4) {
      MachineOperand index = rawOperand(instruction.operands[dynamicPosition]);
      addresses_[instruction.resultValue.name] = {base.base, 0, index, 2};
      return;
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

  int definitionFor(const CfgInstruction& instruction) {
    return instruction.resultValue.valid() ? virtualFor(instruction.resultValue) : -1;
  }

  void selectSimple(const CfgInstruction& instruction, int blockId, MachineOpcode opcode) {
    MachineInstruction& selected =
        append(blockId, opcode, definitionFor(instruction), instruction.loc);
    for (const CfgValue& value : instruction.operands) {
      selected.operands.push_back(operand(value, blockId, true, instruction.loc));
    }
  }

  void selectSelect(const CfgInstruction& instruction, const CfgInstruction* comparison,
                    int blockId) {
    MachineInstruction& selected =
        append(blockId, MachineOpcode::Select32, definitionFor(instruction), instruction.loc);
    if (comparison) {
      selected.predicate = comparison->symbol;
      for (const CfgValue& value : comparison->operands) {
        selected.operands.push_back(operand(value, blockId, true, comparison->loc));
      }
    } else {
      selected.operands.push_back(operand(instruction.operands.at(0), blockId, true,
                                          instruction.loc));
    }
    selected.operands.push_back(
        operand(instruction.operands.at(1), blockId, true, instruction.loc));
    selected.operands.push_back(
        operand(instruction.operands.at(2), blockId, true, instruction.loc));
  }

  void selectMulAdd(const CfgInstruction& multiply, const CfgInstruction& add, int blockId,
                    bool subtract) {
    MachineInstruction& selected =
        append(blockId, subtract ? MachineOpcode::MulSub32 : MachineOpcode::MulAdd32,
               definitionFor(add), add.loc);
    selected.operands.push_back(operand(multiply.operands[0], blockId, true, multiply.loc));
    selected.operands.push_back(operand(multiply.operands[1], blockId, true, multiply.loc));
    const CfgValue& addend = subtract ? add.operands[0]
                                     : (add.operands[0].name == multiply.resultValue.name
                                            ? add.operands[1]
                                            : add.operands[0]);
    selected.operands.push_back(operand(addend, blockId, true, add.loc));
  }

  void selectMemory(const CfgInstruction& instruction, int blockId, MachineOpcode opcode,
                    bool store) {
    const CfgValue& pointer = instruction.operands.at(store ? 1 : 0);
    AddressAlias address = addressOf(pointer);
    MachineInstruction& selected =
        append(blockId, opcode, store ? -1 : definitionFor(instruction), instruction.loc);
    selected.address = {address.base, address.offset};
    noteUse(address.base);
    if (store) {
      selected.operands.push_back(operand(instruction.operands.front(), blockId, true,
                                          instruction.loc));
    }
    if (address.index.kind != MachineOperandKind::Invalid) {
      selected.predicate = "indexed-sxtw";
      selected.immediate = address.indexShift;
      selected.operands.push_back(address.index);
      noteUse(address.index);
    }
  }

  void selectCall(const CfgInstruction& instruction, int blockId) {
    std::vector<MachineOperand> arguments;
    for (const CfgValue& argument : instruction.operands) {
      arguments.push_back(operand(argument, blockId, true, instruction.loc));
    }
    MachineInstruction& call =
        append(blockId, MachineOpcode::Call, definitionFor(instruction), instruction.loc);
    call.symbol = instruction.symbol;
    call.operands = std::move(arguments);
  }

  void selectInstruction(const CfgInstruction& instruction, int blockId) {
    if (instruction.opcode == "alloca") return;
    if (instruction.opcode == "getelementptr") return selectGep(instruction, blockId);
    if (instruction.opcode == "load") {
      MachineOpcode opcode = instruction.resultValue.type == "float" ? MachineOpcode::LoadFloat32
                                                                      : MachineOpcode::Load32;
      return selectMemory(instruction, blockId, opcode, false);
    }
    if (instruction.opcode == "store") {
      MachineOpcode opcode = instruction.operands.front().type == "float"
                                  ? MachineOpcode::StoreFloat32
                                  : MachineOpcode::Store32;
      return selectMemory(instruction, blockId, opcode, true);
    }
    if (instruction.opcode == "memset") {
      MachineOperand pointer =
          operand(instruction.operands.front(), blockId, true, instruction.loc);
      MachineInstruction& call = append(blockId, MachineOpcode::Call, -1, instruction.loc);
      call.symbol = "memset";
      call.operands.push_back(pointer);
      MachineOperand zero;
      zero.kind = MachineOperandKind::IntegerImmediate;
      zero.valueClass = MachineValueClass::Gpr32;
      call.operands.push_back(zero);
      MachineOperand size;
      size.kind = MachineOperandKind::IntegerImmediate;
      size.valueClass = MachineValueClass::Gpr64;
      size.integer = instruction.immediate;
      call.operands.push_back(size);
      return;
    }
    if (instruction.opcode == "vector_muladd_i32") {
      std::vector<MachineOperand> operands;
      for (const CfgValue& value : instruction.operands) {
        operands.push_back(operand(value, blockId, true, instruction.loc));
      }
      MachineInstruction& selected =
          append(blockId, MachineOpcode::VectorMulAddI32, definitionFor(instruction),
                 instruction.loc);
      selected.operands = std::move(operands);
      selected.predicate = instruction.symbol;
      return;
    }
    if (instruction.opcode == "vector_conditional_dot_i32") {
      std::vector<MachineOperand> operands;
      for (const CfgValue& value : instruction.operands) {
        operands.push_back(operand(value, blockId, true, instruction.loc));
      }
      MachineInstruction& selected =
          append(blockId, MachineOpcode::VectorConditionalDotI32,
                 definitionFor(instruction), instruction.loc);
      selected.operands = std::move(operands);
      return;
    }
    if (instruction.opcode == "vector_conditional_dot_row_i32") {
      std::vector<MachineOperand> operands;
      for (const CfgValue& value : instruction.operands) {
        operands.push_back(operand(value, blockId, true, instruction.loc));
      }
      MachineInstruction& selected =
          append(blockId, MachineOpcode::VectorConditionalDotRowI32,
                 definitionFor(instruction), instruction.loc);
      selected.operands = std::move(operands);
      return;
    }
    if (instruction.opcode == "vector_dot_row_i32") {
      std::vector<MachineOperand> operands;
      for (const CfgValue& value : instruction.operands) {
        operands.push_back(operand(value, blockId, true, instruction.loc));
      }
      MachineInstruction& selected =
          append(blockId, MachineOpcode::VectorDotRowI32, definitionFor(instruction),
                 instruction.loc);
      selected.operands = std::move(operands);
      return;
    }
    if (instruction.opcode == "vector_fill2_i32") {
      std::vector<MachineOperand> operands;
      for (const CfgValue& value : instruction.operands) {
        operands.push_back(operand(value, blockId, true, instruction.loc));
      }
      MachineInstruction& selected =
          append(blockId, MachineOpcode::VectorFill2I32, definitionFor(instruction),
                 instruction.loc);
      selected.operands = std::move(operands);
      return;
    }
    if (instruction.opcode == "vector_iota_fill_i32") {
      std::vector<MachineOperand> operands;
      for (const CfgValue& value : instruction.operands) {
        operands.push_back(operand(value, blockId, true, instruction.loc));
      }
      MachineInstruction& selected =
          append(blockId, MachineOpcode::VectorIotaFillI32, definitionFor(instruction),
                 instruction.loc);
      selected.operands = std::move(operands);
      return;
    }
    if (instruction.opcode == "vector_axpy_i32" || instruction.opcode == "vector_axpy_f32") {
      std::vector<MachineOperand> operands;
      for (const CfgValue& value : instruction.operands) {
        operands.push_back(operand(value, blockId, true, instruction.loc));
      }
      MachineOpcode opcode = instruction.opcode == "vector_axpy_f32"
                                 ? MachineOpcode::VectorAxpyF32
                                 : MachineOpcode::VectorAxpyI32;
      MachineInstruction& selected =
          append(blockId, opcode, definitionFor(instruction), instruction.loc);
      selected.operands = std::move(operands);
      selected.predicate = instruction.symbol;
      return;
    }
    if (instruction.opcode == "vector_affine_i32") {
      std::vector<MachineOperand> operands;
      for (const CfgValue& value : instruction.operands) {
        operands.push_back(operand(value, blockId, true, instruction.loc));
      }
      MachineInstruction& selected =
          append(blockId, MachineOpcode::VectorAffineI32, definitionFor(instruction),
                 instruction.loc);
      selected.operands = std::move(operands);
      return;
    }
    if (instruction.opcode == "vector_divadd_f32") {
      std::vector<MachineOperand> operands;
      for (const CfgValue& value : instruction.operands) {
        operands.push_back(operand(value, blockId, true, instruction.loc));
      }
      MachineInstruction& selected =
          append(blockId, MachineOpcode::VectorDivAddF32, definitionFor(instruction),
                 instruction.loc);
      selected.operands = std::move(operands);
      return;
    }
    if (instruction.opcode == "repeat_div_rem_pow2") {
      std::vector<MachineOperand> operands;
      for (const CfgValue& value : instruction.operands) {
        operands.push_back(operand(value, blockId, true, instruction.loc));
      }
      MachineInstruction& selected =
          append(blockId, MachineOpcode::RepeatDivRemPow2, definitionFor(instruction),
                 instruction.loc);
      selected.operands = std::move(operands);
      selected.immediate = instruction.immediate;
      return;
    }
    if (instruction.opcode == "cttz32") {
      MachineInstruction& selected =
          append(blockId, MachineOpcode::CountTrailingZeros32,
                 definitionFor(instruction), instruction.loc);
      selected.operands.push_back(
          operand(instruction.operands.at(0), blockId, true, instruction.loc));
      return;
    }
    if (instruction.opcode == "parallel_for") {
      std::vector<MachineOperand> operands;
      for (const CfgValue& value : instruction.operands) {
        operands.push_back(operand(value, blockId, true, instruction.loc));
      }
      MachineInstruction& selected =
          append(blockId, MachineOpcode::ParallelFor, definitionFor(instruction),
                 instruction.loc);
      selected.operands = std::move(operands);
      selected.symbol = instruction.symbol;
      selected.immediate = instruction.immediate;
      return;
    }
    if (instruction.opcode == "call") return selectCall(instruction, blockId);
    if (instruction.opcode == "prepare_sdiv_abs" ||
        instruction.opcode == "prepare_sdiv_reciprocal" ||
        instruction.opcode == "fast_sdiv_invariant") {
      MachineOpcode opcode = MachineOpcode::PrepareSignedDivAbs;
      if (instruction.opcode == "prepare_sdiv_reciprocal") {
        opcode = MachineOpcode::PrepareSignedDivReciprocal;
      } else if (instruction.opcode == "fast_sdiv_invariant") {
        opcode = MachineOpcode::FastSignedDivInvariant;
      }
      MachineInstruction& selected =
          append(blockId, opcode, definitionFor(instruction), instruction.loc);
      for (const CfgValue& value : instruction.operands) {
        selected.operands.push_back(operand(value, blockId, true, instruction.loc));
      }
      return;
    }
    if (instruction.opcode == "select") return selectSelect(instruction, nullptr, blockId);
    if (instruction.opcode == "add") return selectSimple(instruction, blockId, MachineOpcode::Add32);
    if (instruction.opcode == "sub") return selectSimple(instruction, blockId, MachineOpcode::Sub32);
    if (instruction.opcode == "mul") {
      return selectSimple(instruction, blockId,
                          instruction.resultValue.type == "i64" ? MachineOpcode::Mul64
                                                                : MachineOpcode::Mul32);
    }
    if (instruction.opcode == "sdiv") {
      selectSimple(instruction, blockId, MachineOpcode::SignedDiv32);
      if (instruction.flag) {
        block(blockId).instructions.back().predicate = "exact-power-of-two";
      }
      return;
    }
    if (instruction.opcode == "srem") {
      return selectSimple(instruction, blockId,
                          instruction.resultValue.type == "i64" ? MachineOpcode::SignedRem64
                                                                : MachineOpcode::SignedRem32);
    }
    if (instruction.opcode == "and") return selectSimple(instruction, blockId, MachineOpcode::And32);
    if (instruction.opcode == "or") return selectSimple(instruction, blockId, MachineOpcode::Or32);
    if (instruction.opcode == "xor") return selectSimple(instruction, blockId, MachineOpcode::Xor32);
    if (instruction.opcode == "shl") return selectSimple(instruction, blockId, MachineOpcode::ShiftLeft32);
    if (instruction.opcode == "ashr") {
      return selectSimple(instruction, blockId, MachineOpcode::ShiftRightArithmetic32);
    }
    if (instruction.opcode == "fadd") return selectSimple(instruction, blockId, MachineOpcode::FloatAdd32);
    if (instruction.opcode == "fsub") return selectSimple(instruction, blockId, MachineOpcode::FloatSub32);
    if (instruction.opcode == "fmul") return selectSimple(instruction, blockId, MachineOpcode::FloatMul32);
    if (instruction.opcode == "fdiv") return selectSimple(instruction, blockId, MachineOpcode::FloatDiv32);
    if (instruction.opcode == "fneg") return selectSimple(instruction, blockId, MachineOpcode::FloatNeg32);
    if (instruction.opcode == "sitofp") return selectSimple(instruction, blockId, MachineOpcode::SignedIntToFloat32);
    if (instruction.opcode == "fptosi") return selectSimple(instruction, blockId, MachineOpcode::Float32ToSignedInt);
    if (instruction.opcode == "fpext") return selectSimple(instruction, blockId, MachineOpcode::Float32ToFloat64);
    if (instruction.opcode == "sext") return selectSimple(instruction, blockId, MachineOpcode::SignExtend32To64);
    if (instruction.opcode == "trunc") return selectSimple(instruction, blockId, MachineOpcode::Truncate64To32);
    if (instruction.opcode == "zext") return selectSimple(instruction, blockId, MachineOpcode::Copy);
    if (instruction.opcode == "icmp" || instruction.opcode == "fcmp") {
      MachineOpcode opcode = instruction.opcode == "icmp" ? MachineOpcode::IntCompare32
                                                            : MachineOpcode::FloatCompare32;
      selectSimple(instruction, blockId, opcode);
      block(blockId).instructions.back().predicate = instruction.symbol;
      return;
    }
    throw std::runtime_error("unsupported CFG opcode in AArch64 selector: " + instruction.opcode);
  }

  int targetFor(int predecessor, std::size_t successor) const {
    auto found = edgeBlocks_.find(edgeKey(predecessor, static_cast<int>(successor)));
    return found == edgeBlocks_.end() ? static_cast<int>(successor) : found->second;
  }

  std::size_t cfgUseCount(const std::string& name) const {
    std::size_t count = 0;
    auto countValue = [&](const CfgValue& value) {
      if (value.name == name) ++count;
    };
    for (const auto& cfgBlock : cfg_.blocks) {
      for (const CfgPhi& phi : cfgBlock->phis) {
        for (const CfgPhiIncoming& incoming : phi.incoming) countValue(incoming.value);
      }
      for (const CfgInstruction& instruction : cfgBlock->instructions) {
        for (const CfgValue& value : instruction.operands) countValue(value);
      }
      countValue(cfgBlock->terminator.condition);
      countValue(cfgBlock->terminator.returnValue);
    }
    return count;
  }

  void selectBlock(const CfgBlock& cfgBlock) {
    int blockId = static_cast<int>(cfgBlock.id);
    if (cfgBlock.id == 0) {
      for (const CfgInstruction& instruction : cfg_.entryPrologue) {
        selectInstruction(instruction, blockId);
      }
    }
    const CfgInstruction* fusedComparison = nullptr;
    const CfgInstruction* fusedBitTest = nullptr;
    if (cfgBlock.terminator.kind == CfgTerminatorKind::CondBranch &&
        !cfgBlock.instructions.empty()) {
      const CfgInstruction& candidate = cfgBlock.instructions.back();
      if ((candidate.opcode == "icmp" || candidate.opcode == "fcmp") &&
          candidate.resultValue.name == cfgBlock.terminator.condition.name) {
        fusedComparison = &candidate;
        if (candidate.opcode == "icmp" &&
            (candidate.symbol == "eq" || candidate.symbol == "ne") &&
            candidate.operands.size() == 2 && cfgBlock.instructions.size() >= 2) {
          const CfgInstruction& mask = cfgBlock.instructions[cfgBlock.instructions.size() - 2];
          const CfgValue* tested = nullptr;
          if (isIntegerConstant(candidate.operands[1]) &&
              integerConstant(candidate.operands[1]) == 0 &&
              candidate.operands[0].name == mask.resultValue.name) {
            tested = &candidate.operands[0];
          } else if (isIntegerConstant(candidate.operands[0]) &&
                     integerConstant(candidate.operands[0]) == 0 &&
                     candidate.operands[1].name == mask.resultValue.name) {
            tested = &candidate.operands[1];
          }
          (void)tested;
          if (tested && mask.opcode == "and" && mask.operands.size() == 2 &&
              cfgUseCount(mask.resultValue.name) == 1) {
            int constantIndex = isIntegerConstant(mask.operands[1]) ? 1
                                : isIntegerConstant(mask.operands[0]) ? 0
                                                                      : -1;
            if (constantIndex >= 0 && isPowerOfTwo(integerConstant(mask.operands[constantIndex]))) {
              fusedBitTest = &mask;
            }
          }
        }
      }
    }
    std::unordered_map<const CfgInstruction*, const CfgInstruction*> fusedMultiplyAdds;
    std::unordered_set<const CfgInstruction*> fusedMultiplySubtracts;
    std::unordered_set<const CfgInstruction*> fusedMultiplies;
    std::unordered_map<const CfgInstruction*, const CfgInstruction*> fusedSelectComparisons;
    std::unordered_set<const CfgInstruction*> comparisonsUsedBySelect;
    for (const CfgInstruction& select : cfgBlock.instructions) {
      if (select.opcode != "select" || select.operands.size() != 3 ||
          cfgUseCount(select.operands[0].name) != 1) {
        continue;
      }
      auto comparison = std::find_if(
          cfgBlock.instructions.begin(), cfgBlock.instructions.end(),
          [&](const CfgInstruction& candidate) {
            return (candidate.opcode == "icmp" || candidate.opcode == "fcmp") &&
                   candidate.resultValue.name == select.operands[0].name;
          });
      if (comparison == cfgBlock.instructions.end() || comparison->opcode != "icmp") continue;
      fusedSelectComparisons[&select] = &*comparison;
      comparisonsUsedBySelect.insert(&*comparison);
    }
    for (std::size_t i = 1; i < cfgBlock.instructions.size(); ++i) {
      const CfgInstruction& multiply = cfgBlock.instructions[i - 1];
      const CfgInstruction& add = cfgBlock.instructions[i];
      if (multiply.operands.size() != 2 || add.operands.size() != 2) continue;
      bool addPattern = add.opcode == "add" &&
                        (add.operands[0].name == multiply.resultValue.name ||
                         add.operands[1].name == multiply.resultValue.name);
      bool subtractPattern =
          add.opcode == "sub" && add.operands[1].name == multiply.resultValue.name;
      if (multiply.opcode != "mul" || multiply.resultValue.type != "i32" ||
          (!addPattern && !subtractPattern) || add.resultValue.type != "i32" ||
          cfgUseCount(multiply.resultValue.name) != 1) {
        continue;
      }
      fusedMultiplyAdds[&add] = &multiply;
      if (subtractPattern) fusedMultiplySubtracts.insert(&add);
      fusedMultiplies.insert(&multiply);
    }
    for (const CfgInstruction& instruction : cfgBlock.instructions) {
      if (&instruction == fusedComparison || &instruction == fusedBitTest) continue;
      if (comparisonsUsedBySelect.find(&instruction) != comparisonsUsedBySelect.end()) continue;
      if (fusedMultiplies.find(&instruction) != fusedMultiplies.end()) continue;
      auto selectComparison = fusedSelectComparisons.find(&instruction);
      if (selectComparison != fusedSelectComparisons.end()) {
        selectSelect(instruction, selectComparison->second, blockId);
        continue;
      }
      auto fused = fusedMultiplyAdds.find(&instruction);
      if (fused != fusedMultiplyAdds.end()) {
        selectMulAdd(*fused->second, instruction, blockId,
                     fusedMultiplySubtracts.find(&instruction) != fusedMultiplySubtracts.end());
        continue;
      }
      selectInstruction(instruction, blockId);
    }

    const CfgTerminator& cfgTerminator = cfgBlock.terminator;
    MachineTerminator& term = block(blockId).terminator;
    term.loc = cfgTerminator.loc;
    switch (cfgTerminator.kind) {
      case CfgTerminatorKind::Branch:
        term.kind = MachineTerminatorKind::Branch;
        term.target = targetFor(blockId, cfgTerminator.target);
        block(blockId).successors = {term.target};
        return;
      case CfgTerminatorKind::CondBranch:
        if (fusedComparison) {
          if (fusedBitTest) {
            term.kind = MachineTerminatorKind::TestBitBranch;
            term.predicate = fusedComparison->symbol;
            int constantIndex = isIntegerConstant(fusedBitTest->operands[1]) ? 1 : 0;
            term.condition = operand(fusedBitTest->operands[1 - constantIndex], blockId, true,
                                     fusedBitTest->loc);
            term.bitIndex = log2Exact(integerConstant(fusedBitTest->operands[constantIndex]));
          } else {
            term.kind = MachineTerminatorKind::CompareBranch;
            term.floatingCompare = fusedComparison->opcode == "fcmp";
            term.predicate = fusedComparison->symbol;
            for (const CfgValue& value : fusedComparison->operands) {
              term.compareOperands.push_back(
                  operand(value, blockId, true, fusedComparison->loc));
            }
          }
        } else {
          term.kind = MachineTerminatorKind::CondBranch;
          term.condition = operand(cfgTerminator.condition, blockId, true, cfgTerminator.loc);
        }
        term.trueTarget = targetFor(blockId, cfgTerminator.trueTarget);
        term.falseTarget = targetFor(blockId, cfgTerminator.falseTarget);
        block(blockId).successors = {term.trueTarget, term.falseTarget};
        return;
      case CfgTerminatorKind::Return:
        term.kind = MachineTerminatorKind::Return;
        if (cfgTerminator.returnValue.valid()) {
          term.returnValue = operand(cfgTerminator.returnValue, blockId, true, cfgTerminator.loc);
        }
        return;
      case CfgTerminatorKind::Unreachable:
        term.kind = MachineTerminatorKind::Unreachable;
        return;
      case CfgTerminatorKind::None:
        break;
    }
    throw std::runtime_error("unterminated CFG block reached instruction selection");
  }

  struct PendingCopy {
    int destination = -1;
    MachineOperand source;
    SourceLocation loc;
  };

  void emitParallelCopies(int blockId, std::vector<PendingCopy> pending) {
    pending.erase(std::remove_if(pending.begin(), pending.end(), [](const PendingCopy& copy) {
                    return copy.source.kind == MachineOperandKind::VirtualRegister &&
                           copy.source.virtualRegister == copy.destination;
                  }),
                  pending.end());
    while (!pending.empty()) {
      auto ready = pending.end();
      for (auto it = pending.begin(); it != pending.end(); ++it) {
        bool destinationIsSource = false;
        for (const PendingCopy& other : pending) {
          if (other.source.kind == MachineOperandKind::VirtualRegister &&
              other.source.virtualRegister == it->destination) {
            destinationIsSource = true;
            break;
          }
        }
        if (!destinationIsSource) {
          ready = it;
          break;
        }
      }
      if (ready != pending.end()) {
        MachineInstruction& copy = append(blockId, MachineOpcode::Copy, ready->destination,
                                          ready->loc);
        copy.operands = {ready->source};
        noteUse(ready->source);
        pending.erase(ready);
        continue;
      }

      PendingCopy& cycle = pending.front();
      int temporary = newVirtual(
          result_.virtualRegisters.at(static_cast<std::size_t>(cycle.destination)));
      MachineOperand destinationValue;
      destinationValue.kind = MachineOperandKind::VirtualRegister;
      destinationValue.valueClass =
          result_.virtualRegisters.at(static_cast<std::size_t>(cycle.destination));
      destinationValue.virtualRegister = cycle.destination;
      MachineInstruction& save = append(blockId, MachineOpcode::Copy, temporary, cycle.loc);
      save.operands = {destinationValue};
      noteUse(destinationValue);
      for (PendingCopy& copy : pending) {
        if (copy.source.kind == MachineOperandKind::VirtualRegister &&
            copy.source.virtualRegister == cycle.destination) {
          copy.source.virtualRegister = temporary;
        }
      }
    }
  }

  void createPhiEdgeBlocks() {
    for (const auto& successor : cfg_.blocks) {
      if (successor->phis.empty()) continue;
      for (std::size_t predecessor : successor->predecessors) {
        int edgeId = edgeBlocks_.at(
            edgeKey(static_cast<int>(predecessor), static_cast<int>(successor->id)));
        std::vector<PendingCopy> copies;
        for (const CfgPhi& phi : successor->phis) {
          auto incoming = std::find_if(phi.incoming.begin(), phi.incoming.end(),
                                       [&](const CfgPhiIncoming& value) {
                                         return value.predecessor == predecessor;
                                       });
          if (incoming == phi.incoming.end()) {
            throw std::runtime_error("missing phi incoming during phi elimination");
          }
          PendingCopy copy;
          copy.destination = virtualFor(phi.result);
          copy.source = operand(incoming->value, edgeId, true, phi.loc);
          copy.loc = phi.loc;
          copies.push_back(std::move(copy));
        }
        emitParallelCopies(edgeId, std::move(copies));
        block(edgeId).terminator.kind = MachineTerminatorKind::Branch;
        block(edgeId).terminator.target = static_cast<int>(successor->id);
        block(edgeId).successors = {static_cast<int>(successor->id)};
      }
    }
  }
};

}  // namespace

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
    for (const std::string& type : region.captureTypes) {
      selected.captureClasses.push_back(valueClass(type));
    }
    result.parallelRegions.push_back(std::move(selected));
  }
  for (const CfgFunction& function : cfg.functions) {
    FunctionSelector selector(function, target);
    result.functions.push_back(selector.run());
  }
  return result;
}

}  // namespace mc
