#include "aarch64_emitter_internal.h"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <stdexcept>

namespace mc::aarch64_detail {

void FunctionEmitter::emitLoadInteger(const std::string& destination, std::uint64_t value, bool wide) {
  if (!wide) value &= 0xffffffffULL;
  const int chunkCount = wide ? 4 : 2;
  int nonzeroChunks = 0;
  int nononesChunks = 0;
  for (int chunk = 0; chunk < chunkCount; ++chunk) {
    const std::uint64_t part = (value >> (chunk * 16)) & 0xffffULL;
    nonzeroChunks += part != 0;
    nononesChunks += part != 0xffffULL;
  }
  if (nonzeroChunks == 0) {
    out_ << "  mov " << destination << ", " << (wide ? "xzr" : "wzr") << '\n';
    return;
  }

  const bool useMovn = nononesChunks < nonzeroChunks;
  int first = 0;
  while (first < chunkCount) {
    const std::uint64_t part = (value >> (first * 16)) & 0xffffULL;
    if ((useMovn && part != 0xffffULL) || (!useMovn && part != 0)) break;
    ++first;
  }
  if (first == chunkCount) first = 0;

  const std::uint64_t firstPart = (value >> (first * 16)) & 0xffffULL;
  out_ << "  " << (useMovn ? "movn " : "movz ") << destination << ", #"
       << (useMovn ? ((~firstPart) & 0xffffULL) : firstPart);
  if (first != 0) out_ << ", lsl #" << first * 16;
  out_ << '\n';
  for (int chunk = 0; chunk < chunkCount; ++chunk) {
    if (chunk == first) continue;
    const std::uint64_t part = (value >> (chunk * 16)) & 0xffffULL;
    if ((!useMovn && part == 0) || (useMovn && part == 0xffffULL)) continue;
    out_ << "  movk " << destination << ", #" << part;
    if (chunk != 0) out_ << ", lsl #" << chunk * 16;
    out_ << '\n';
  }
}

void FunctionEmitter::emitMoveImmediate(const std::string& destination, MachineValueClass valueClass,
                       std::int64_t integer, std::uint64_t bits) {
    if (isVector(valueClass)) {
        if (integer != 0 || bits != 0) {
            throw std::runtime_error("only zero fixed-vector immediates are supported");
        }
        out_ << "  movi " << vectorName(destination, valueClass, 32) << ", #0\n";
    } else if (valueClass == MachineValueClass::Fpr32) {
        if (static_cast<std::uint32_t>(bits) == 0) {
            out_ << "  fmov " << destination << ", wzr\n";
        } else {
            emitLoadInteger("w16", static_cast<std::uint32_t>(bits), false);
            out_ << "  fmov " << destination << ", w16\n";
        }
    } else if (valueClass == MachineValueClass::Fpr64) {
        if (bits == 0) {
            out_ << "  fmov " << destination << ", xzr\n";
        } else {
            emitLoadInteger("x16", bits, true);
            out_ << "  fmov " << destination << ", x16\n";
        }
    } else {
        emitLoadInteger(destination, static_cast<std::uint64_t>(integer),
                        valueClass == MachineValueClass::Gpr64);
    }
}

void FunctionEmitter::emitStackAdjust(bool subtract, std::size_t amount) {
  while (amount >= 4096) {
    std::size_t units = std::min<std::size_t>(amount >> 12U, 4095);
    out_ << "  " << (subtract ? "sub" : "add") << " sp, sp, #" << units
         << ", lsl #12\n";
    amount -= units << 12U;
  }
  if (amount != 0) {
    out_ << "  " << (subtract ? "sub" : "add") << " sp, sp, #" << amount << '\n';
  }
}

void FunctionEmitter::emitAddOffset(const std::string& destination, const std::string& base,
                   std::int64_t offset) {
  if (offset == 0) {
    if (destination != base) out_ << "  mov " << destination << ", " << base << '\n';
    return;
  }
  const bool subtract = offset < 0;
  const std::uint64_t magnitude = absoluteMagnitude(offset);
  std::uint16_t immediate = 0;
  bool shifted = false;
  if (encodeAddSubImmediate(magnitude, immediate, shifted)) {
    out_ << "  " << (subtract ? "sub" : "add") << ' ' << destination << ", " << base
         << ", #" << immediate;
    if (shifted) out_ << ", lsl #12";
    out_ << '\n';
    return;
  }
  const std::uint64_t high = magnitude >> 12U;
  const std::uint64_t low = magnitude & 0xfffU;
  if (high != 0 && high <= 4095) {
    out_ << "  " << (subtract ? "sub" : "add") << ' ' << destination << ", " << base
         << ", #" << high << ", lsl #12\n";
    if (low != 0) {
      out_ << "  " << (subtract ? "sub" : "add") << ' ' << destination << ", "
           << destination << ", #" << low << '\n';
    }
    return;
  }
  emitLoadInteger("x15", magnitude, true);
  out_ << "  " << (subtract ? "sub" : "add") << ' ' << destination << ", " << base
       << ", x15\n";
}

void FunctionEmitter::emitGlobalAddress(const std::string& destination, const std::string& symbol,
                       std::int64_t offset) {
  std::string mapped = dataSymbol(symbol);
  if (apple()) {
    out_ << "  adrp " << destination << ", " << mapped << "@PAGE\n";
    out_ << "  add " << destination << ", " << destination << ", " << mapped
         << "@PAGEOFF\n";
  } else {
    out_ << "  adrp " << destination << ", " << mapped << '\n';
    out_ << "  add " << destination << ", " << destination << ", :lo12:" << mapped
         << '\n';
  }
  if (offset != 0) emitAddOffset(destination, destination, offset);
}

FunctionEmitter::MemoryReference FunctionEmitter::memoryReference(
    const MachineAddress& address, std::size_t accessSize) {
  std::string base;
  std::int64_t offset = address.offset;
  if (address.base.kind == MachineOperandKind::StackObject) {
    const MachineStackObject& object =
        function_.stackObjects.at(static_cast<std::size_t>(address.base.stackObject));
    base = "sp";
    offset += static_cast<std::int64_t>(object.offset);
  } else if (address.base.kind == MachineOperandKind::Symbol) {
    emitGlobalAddress("x17", address.base.symbol);
    base = "x17";
  } else if (address.base.kind == MachineOperandKind::VirtualRegister) {
    base = readOperand(address.base, 7);
  } else {
    throw std::runtime_error("invalid machine memory base");
  }

  if (offset >= 0 && offset % static_cast<std::int64_t>(accessSize) == 0 &&
      offset / static_cast<std::int64_t>(accessSize) <= 4095) {
    return {"[" + base + ", #" + std::to_string(offset) + "]", false};
  }
  if (offset >= -256 && offset <= 255) {
    return {"[" + base + ", #" + std::to_string(offset) + "]", true};
  }
  emitAddOffset("x17", base, offset);
  return {"[x17]", false};
}

bool FunctionEmitter::sameOperand(const MachineOperand& lhs, const MachineOperand& rhs) const {
  if (lhs.kind != rhs.kind || lhs.valueClass != rhs.valueClass) return false;
  switch (lhs.kind) {
    case MachineOperandKind::VirtualRegister:
      return lhs.virtualRegister == rhs.virtualRegister;
    case MachineOperandKind::Symbol:
      return lhs.symbol == rhs.symbol;
    case MachineOperandKind::StackObject:
      return lhs.stackObject == rhs.stackObject;
    case MachineOperandKind::IntegerImmediate:
      return lhs.integer == rhs.integer;
    case MachineOperandKind::FloatImmediate:
      return lhs.bits == rhs.bits;
    case MachineOperandKind::Invalid:
      return true;
  }
  return false;
}

FunctionEmitter::MemoryReference FunctionEmitter::pairMemoryReference(
    const MachineAddress& address, std::size_t accessSize) {
  std::string base;
  std::int64_t offset = address.offset;
  if (address.base.kind == MachineOperandKind::StackObject) {
    const MachineStackObject& object =
        function_.stackObjects.at(static_cast<std::size_t>(address.base.stackObject));
    base = "sp";
    offset += static_cast<std::int64_t>(object.offset);
  } else if (address.base.kind == MachineOperandKind::Symbol) {
    emitGlobalAddress("x17", address.base.symbol);
    base = "x17";
  } else if (address.base.kind == MachineOperandKind::VirtualRegister) {
    base = readOperand(address.base, 7);
  } else {
    throw std::runtime_error("invalid paired machine memory base");
  }
  std::int64_t scaled = offset / static_cast<std::int64_t>(accessSize);
  if (offset % static_cast<std::int64_t>(accessSize) == 0 && scaled >= -64 && scaled <= 63) {
    return {"[" + base + ", #" + std::to_string(offset) + "]", false};
  }
  emitAddOffset("x17", base, offset);
  return {"[x17]", false};
}

bool FunctionEmitter::emitLoadStorePair(const MachineInstruction& first,
                       const MachineInstruction& second) {
  if (first.predicate == "indexed-sxtw" || second.predicate == "indexed-sxtw") {
    return false;
  }
  bool load = false;
  bool floating = false;
  bool wide = false;
  bool vector128 = false;
  switch (first.opcode) {
    case MachineOpcode::Load32:
      load = true;
      break;
    case MachineOpcode::Load64:
      load = wide = true;
      break;
    case MachineOpcode::LoadFloat32:
      load = floating = true;
      break;
    case MachineOpcode::LoadFloat64:
      load = floating = wide = true;
      break;
    case MachineOpcode::LoadVector64:
        load = floating = wide = true;
        break;
    case MachineOpcode::LoadVector128:
        load = floating = vector128 = true;
        break;
    case MachineOpcode::Store32:
      break;
    case MachineOpcode::Store64:
      wide = true;
      break;
    case MachineOpcode::StoreFloat32:
      floating = true;
      break;
    case MachineOpcode::StoreFloat64:
      floating = wide = true;
      break;
    case MachineOpcode::StoreVector64:
        floating = wide = true;
        break;
    case MachineOpcode::StoreVector128:
        floating = vector128 = true;
        break;
    default:
      return false;
  }
  if (second.opcode != first.opcode || !sameOperand(first.address.base, second.address.base)) {
    return false;
  }
  const std::int64_t accessSize = vector128 ? 16 : (wide ? 8 : 4);
  if (std::llabs(second.address.offset - first.address.offset) != accessSize) return false;

  const MachineInstruction* low = &first;
  const MachineInstruction* high = &second;
  if (first.address.offset > second.address.offset) std::swap(low, high);
  MachineValueClass cls =
      vector128 ? MachineValueClass::Vec128
                : (floating ? (wide ? MachineValueClass::Fpr64
                                    : MachineValueClass::Fpr32)
                            : (wide ? MachineValueClass::Gpr64
                                    : MachineValueClass::Gpr32));
  std::string lowRegister;
  std::string highRegister;
  if (load) {
    const MachineRegisterLocation& lowLocation = function_.allocation.at(
        static_cast<std::size_t>(low->definition));
    const MachineRegisterLocation& highLocation = function_.allocation.at(
        static_cast<std::size_t>(high->definition));
    if (lowLocation.spilled || highLocation.spilled) return false;
    lowRegister = physicalName(low->definition);
    highRegister = physicalName(high->definition);
    if (lowRegister == highRegister) return false;
  } else {
    const MachineOperand& lowOperand = low->operands.front();
    const MachineOperand& highOperand = high->operands.front();
    lowRegister = !floating &&
                          lowOperand.kind == MachineOperandKind::IntegerImmediate &&
                          lowOperand.integer == 0
                      ? (wide ? "xzr" : "wzr")
                      : readOperand(lowOperand, 0);
    highRegister = !floating &&
                           highOperand.kind == MachineOperandKind::IntegerImmediate &&
                           highOperand.integer == 0
                       ? (wide ? "xzr" : "wzr")
                       : readOperand(highOperand, 1);
  }
  MemoryReference reference = pairMemoryReference(low->address, static_cast<std::size_t>(accessSize));
  out_ << "  " << (load ? "ldp " : "stp ") << lowRegister << ", " << highRegister << ", "
       << reference.text << '\n';
  if (load) {
    commitDefinition(low->definition, lowRegister);
    commitDefinition(high->definition, highRegister);
  }
  (void)cls;
  return true;
}

void FunctionEmitter::emitZeroMemoryRange(
    const MachineInstruction& instruction) {
  if (instruction.immediate <= 0 || instruction.immediate % 4 != 0) {
    throw std::runtime_error("invalid fixed zero-memory range");
  }
  out_ << "  movi v16.2d, #0\n";
  std::int64_t offset = 0;
  for (; offset + 32 <= instruction.immediate; offset += 32) {
    MachineAddress address = instruction.address;
    address.offset += offset;
    MemoryReference reference = pairMemoryReference(address, 16);
    out_ << "  stp q16, q16, " << reference.text << '\n';
  }
  if (offset + 16 <= instruction.immediate) {
    MachineAddress address = instruction.address;
    address.offset += offset;
    MemoryReference reference = memoryReference(address, 16);
    out_ << "  str q16, " << reference.text << '\n';
    offset += 16;
  }
  if (offset + 8 <= instruction.immediate) {
    MachineAddress address = instruction.address;
    address.offset += offset;
    MemoryReference reference = memoryReference(address, 8);
    out_ << "  str xzr, " << reference.text << '\n';
    offset += 8;
  }
  if (offset + 4 <= instruction.immediate) {
    MachineAddress address = instruction.address;
    address.offset += offset;
    MemoryReference reference = memoryReference(address, 4);
    out_ << "  str wzr, " << reference.text << '\n';
  }
}

FunctionEmitter::MemoryReference FunctionEmitter::spillReference(int virtualRegister) {
  const MachineRegisterLocation& location =
      function_.allocation.at(static_cast<std::size_t>(virtualRegister));
  std::int64_t offset = static_cast<std::int64_t>(
      function_.spillOffsets.at(static_cast<std::size_t>(location.spillSlot)));
  std::size_t size = valueSize(
      function_.virtualRegisters.at(static_cast<std::size_t>(virtualRegister)));
  if (offset >= 0 && offset % static_cast<std::int64_t>(size) == 0 &&
      offset / static_cast<std::int64_t>(size) <= 4095) {
    return {"[sp, #" + std::to_string(offset) + "]", false};
  }
  if (offset >= -256 && offset <= 255) {
    return {"[sp, #" + std::to_string(offset) + "]", true};
  }
  emitAddOffset("x17", "sp", offset);
  return {"[x17]", false};
}

std::string FunctionEmitter::readOperand(const MachineOperand& operand, int scratchIndex) {
  MachineValueClass cls = operand.valueClass;
  std::string scratch = scratchName(cls, scratchIndex);
  switch (operand.kind) {
    case MachineOperandKind::VirtualRegister: {
      const MachineRegisterLocation& location =
          function_.allocation.at(static_cast<std::size_t>(operand.virtualRegister));
      if (!location.spilled) return physicalName(operand.virtualRegister);
      MemoryReference reference = spillReference(operand.virtualRegister);
      out_ << "  " << (reference.unscaled ? "ldur" : "ldr") << ' ' << scratch << ", "
           << reference.text << '\n';
      return scratch;
    }
    case MachineOperandKind::IntegerImmediate:
      emitMoveImmediate(scratch, cls, operand.integer);
      return scratch;
    case MachineOperandKind::FloatImmediate:
      emitMoveImmediate(scratch, cls, 0, operand.bits);
      return scratch;
    case MachineOperandKind::Symbol:
      emitGlobalAddress(scratch, operand.symbol);
      return scratch;
    case MachineOperandKind::StackObject: {
      const MachineStackObject& object =
          function_.stackObjects.at(static_cast<std::size_t>(operand.stackObject));
      emitAddOffset(scratch, "sp", static_cast<std::int64_t>(object.offset));
      return scratch;
    }
    case MachineOperandKind::Invalid:
      break;
  }
  throw std::runtime_error("attempted to read invalid machine operand");
}

std::string FunctionEmitter::definitionRegister(int definition, int scratchIndex) const {
  MachineValueClass cls = function_.virtualRegisters.at(static_cast<std::size_t>(definition));
  const MachineRegisterLocation& location =
      function_.allocation.at(static_cast<std::size_t>(definition));
  return location.spilled ? scratchName(cls, scratchIndex) : physicalName(definition);
}

void FunctionEmitter::commitDefinition(int definition, const std::string& sourceRegister) {
  if (definition < 0) return;
  const MachineRegisterLocation& location =
      function_.allocation.at(static_cast<std::size_t>(definition));
  if (!location.spilled) return;
  MachineValueClass cls = function_.virtualRegisters.at(static_cast<std::size_t>(definition));
  MemoryReference reference = spillReference(definition);
  out_ << "  " << (reference.unscaled ? "stur" : "str") << ' ' << sourceRegister << ", "
       << reference.text << '\n';
  (void)cls;
}

void FunctionEmitter::moveRegister(const std::string& destination, const std::string& source,
                  MachineValueClass cls) {
  if (destination == source) return;
  if (isVector(cls)) {
      out_ << "  mov " << vectorName(destination, cls, 8) << ", "
           << vectorName(source, cls, 8) << '\n';
      return;
  }
  out_ << "  " << (isGpr(cls) ? "mov " : "fmov ") << destination << ", " << source << '\n';
}

}  // namespace mc::aarch64_detail
