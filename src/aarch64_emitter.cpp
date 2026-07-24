#include "machine_ir.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <iomanip>
#include <limits>
#include <ostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>

namespace mc {

namespace {

bool isGpr(MachineValueClass valueClass) {
  return valueClass == MachineValueClass::Gpr32 || valueClass == MachineValueClass::Gpr64;
}

bool is64Bit(MachineValueClass valueClass) {
  return valueClass == MachineValueClass::Gpr64 || valueClass == MachineValueClass::Fpr64;
}

int exactLog2(std::uint64_t value) {
  int shift = 0;
  while (value > 1) {
    value >>= 1U;
    ++shift;
  }
  return shift;
}

bool isLogicalImmediate32(std::uint32_t value) {
  if (value == 0 || value == std::numeric_limits<std::uint32_t>::max()) return false;
  for (int width : {2, 4, 8, 16, 32}) {
    const std::uint32_t mask =
        width == 32 ? std::numeric_limits<std::uint32_t>::max()
                    : (std::uint32_t{1} << width) - 1U;
    const std::uint32_t pattern = value & mask;
    std::uint32_t repeated = 0;
    for (int bit = 0; bit < 32; bit += width) repeated |= pattern << bit;
    if (repeated != value || pattern == 0 || pattern == mask) continue;

    for (int ones = 1; ones < width; ++ones) {
      const std::uint32_t run = (std::uint32_t{1} << ones) - 1U;
      for (int rotate = 0; rotate < width; ++rotate) {
        const std::uint32_t rotated =
            rotate == 0
                ? run
                : ((run >> rotate) | (run << (width - rotate))) & mask;
        if (pattern == rotated) return true;
      }
    }
  }
  return false;
}

struct SignedDivisionMagic {
  std::int32_t multiplier = 0;
  int shift = 0;
};

struct SignedDivisionMagic64 {
  std::int64_t multiplier = 0;
  int shift = 0;
};

SignedDivisionMagic signedDivisionMagic(std::int32_t divisor) {
  std::uint32_t absolute = divisor < 0
                               ? static_cast<std::uint32_t>(-static_cast<std::int64_t>(divisor))
                               : static_cast<std::uint32_t>(divisor);
  std::uint32_t two31 = 0x80000000U;
  std::uint32_t threshold = two31 + (static_cast<std::uint32_t>(divisor) >> 31U);
  std::uint32_t anc = threshold - 1U - threshold % absolute;
  std::uint32_t quotient1 = two31 / anc;
  std::uint32_t remainder1 = two31 - quotient1 * anc;
  std::uint32_t quotient2 = two31 / absolute;
  std::uint32_t remainder2 = two31 - quotient2 * absolute;
  int power = 31;
  std::uint32_t delta = 0;
  do {
    ++power;
    quotient1 <<= 1U;
    remainder1 <<= 1U;
    if (remainder1 >= anc) {
      ++quotient1;
      remainder1 -= anc;
    }
    quotient2 <<= 1U;
    remainder2 <<= 1U;
    if (remainder2 >= absolute) {
      ++quotient2;
      remainder2 -= absolute;
    }
    delta = absolute - remainder2;
  } while (quotient1 < delta || (quotient1 == delta && remainder1 == 0));

  std::uint32_t bits = quotient2 + 1U;
  std::int32_t multiplier = static_cast<std::int32_t>(bits);
  if (divisor < 0) multiplier = static_cast<std::int32_t>(-multiplier);
  return {multiplier, power - 32};
}

SignedDivisionMagic64 signedDivisionMagic64(std::int64_t divisor) {
  const std::uint64_t absolute =
      divisor < 0 ? static_cast<std::uint64_t>(-(divisor + 1)) + 1U
                  : static_cast<std::uint64_t>(divisor);
  constexpr std::uint64_t two63 = 0x8000000000000000ULL;
  const std::uint64_t threshold =
      two63 + (static_cast<std::uint64_t>(divisor) >> 63U);
  const std::uint64_t anc = threshold - 1U - threshold % absolute;
  std::uint64_t quotient1 = two63 / anc;
  std::uint64_t remainder1 = two63 - quotient1 * anc;
  std::uint64_t quotient2 = two63 / absolute;
  std::uint64_t remainder2 = two63 - quotient2 * absolute;
  int power = 63;
  std::uint64_t delta = 0;
  do {
    ++power;
    quotient1 <<= 1U;
    remainder1 <<= 1U;
    if (remainder1 >= anc) {
      ++quotient1;
      remainder1 -= anc;
    }
    quotient2 <<= 1U;
    remainder2 <<= 1U;
    if (remainder2 >= absolute) {
      ++quotient2;
      remainder2 -= absolute;
    }
    delta = absolute - remainder2;
  } while (quotient1 < delta || (quotient1 == delta && remainder1 == 0));

  std::uint64_t bits = quotient2 + 1U;
  if (divisor < 0) bits = ~bits + 1U;
  const std::int64_t multiplier =
      bits <= static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())
          ? static_cast<std::int64_t>(bits)
          : -1 - static_cast<std::int64_t>(~bits);
  return {multiplier, power - 64};
}

std::size_t valueSize(MachineValueClass valueClass) {
  return is64Bit(valueClass) ? 8 : 4;
}

std::string sanitize(std::string name) {
  for (char& ch : name) {
    if (!std::isalnum(static_cast<unsigned char>(ch)) && ch != '_') ch = '_';
  }
  return name;
}

struct ParallelLayout {
  std::size_t captureBase = 16;
  std::size_t resultBase = 0;
  std::size_t threadBase = 0;
  std::size_t flagBase = 0;
  std::size_t size = 0;
};

ParallelLayout parallelLayout(const MachineParallelRegion& region) {
  ParallelLayout layout;
  layout.resultBase = layout.captureBase + region.captureClasses.size() * 8;
  layout.threadBase = layout.resultBase + 5 * 8;
  layout.flagBase = layout.threadBase + 3 * 8;
  layout.size = layout.flagBase + 3 * 8;
  return layout;
}

std::string parallelContextName(const MachineParallelRegion& region) {
  return "__macrohard_parallel_context_" + sanitize(region.name);
}

std::string parallelThunkName(const MachineParallelRegion& region) {
  return "__macrohard_parallel_thunk_" + sanitize(region.name);
}

class FunctionEmitter {
 public:
  FunctionEmitter(std::ostream& out, const MachineModule& module,
                  const MachineFunction& function)
      : out_(out), module_(module), function_(function) {}

  void run() {
    std::string symbol = externalSymbol(function_.name);
    if (apple()) {
      out_ << ".globl " << symbol << '\n';
    } else {
      out_ << ".global " << symbol << '\n';
      out_ << ".type " << symbol << ", %function\n";
    }
    out_ << ".p2align 2\n" << symbol << ":\n";
    emitPrologue();
    for (const MachineBlock& block : function_.blocks) {
      out_ << blockLabel(block.id) << ":\n";
      for (std::size_t index = 0; index < block.instructions.size();) {
        if (index + 1 < block.instructions.size() &&
            emitLoadStorePair(block.instructions[index], block.instructions[index + 1])) {
          index += 2;
        } else {
          emitInstruction(block.instructions[index]);
          ++index;
        }
      }
      emitTerminator(block.terminator, block.id);
    }
    out_ << epilogueLabel() << ":\n";
    emitEpilogue();
    if (!apple()) {
      out_ << ".size " << symbol << ", .-" << symbol << '\n';
    }
    out_ << '\n';
  }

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

  bool apple() const { return module_.target == AArch64Target::AppleSilicon; }

  bool omitFrameRecord() const {
    for (const MachineBlock& block : function_.blocks) {
      for (const MachineInstruction& instruction : block.instructions) {
        if (instruction.opcode == MachineOpcode::Call ||
            instruction.opcode == MachineOpcode::ParallelFor ||
            instruction.opcode == MachineOpcode::ParameterStack) {
          return false;
        }
      }
    }
    return true;
  }

  bool needsLongConditionalBranches() const { return function_.blocks.size() > 2048; }

  const MachineParallelRegion& parallelRegion(const std::string& name) const {
    for (const MachineParallelRegion& region : module_.parallelRegions) {
      if (region.name == name) return region;
    }
    throw std::runtime_error("missing machine parallel region `" + name + "`");
  }

  std::string externalSymbol(const std::string& name) const {
    std::string raw = !name.empty() && name.front() == '@' ? name.substr(1) : name;
    return apple() ? "_" + raw : raw;
  }

  std::string dataSymbol(const std::string& name) const {
    std::string raw = !name.empty() && name.front() == '@' ? name.substr(1) : name;
    if (raw.rfind(".str.", 0) == 0) {
      return apple() ? "L_str_" + sanitize(raw.substr(5)) : ".L.str." + sanitize(raw.substr(5));
    }
    return externalSymbol(raw);
  }

  std::string blockLabel(int id) const {
    std::string prefix = apple() ? "L" : ".L";
    return prefix + "_mc_" + sanitize(function_.name) + "_bb" + std::to_string(id);
  }

  std::string epilogueLabel() const {
    std::string prefix = apple() ? "L" : ".L";
    return prefix + "_mc_" + sanitize(function_.name) + "_epilogue";
  }

  std::string localLabel(const std::string& hint) {
    std::string prefix = apple() ? "L" : ".L";
    return prefix + "_mc_" + sanitize(function_.name) + "_" + hint + "_" +
           std::to_string(nextLocalLabel_++);
  }

  int physicalGpr(int color) const {
    if (!function_.callerSavedAllocation) return 19 + color;
    if (color < 9) return color;
    if (color == 9) return 13;
    return 19 + (color - 10);
  }
  int physicalFpr(int color) const { return function_.callerSavedAllocation ? color : 8 + color; }

  std::string gprName(int number, MachineValueClass valueClass) const {
    return std::string(valueClass == MachineValueClass::Gpr64 ? "x" : "w") +
           std::to_string(number);
  }

  std::string fprName(int number, MachineValueClass valueClass) const {
    return std::string(valueClass == MachineValueClass::Fpr64 ? "d" : "s") +
           std::to_string(number);
  }

  std::string physicalName(int virtualRegister) const {
    MachineValueClass cls = function_.virtualRegisters.at(static_cast<std::size_t>(virtualRegister));
    const MachineRegisterLocation& location =
        function_.allocation.at(static_cast<std::size_t>(virtualRegister));
    if (location.spilled || location.physicalRegister < 0) {
      throw std::runtime_error("requested physical name for spilled virtual register");
    }
    return isGpr(cls) ? gprName(physicalGpr(location.physicalRegister), cls)
                      : fprName(physicalFpr(location.physicalRegister), cls);
  }

  std::string scratchName(MachineValueClass valueClass, int index) const {
    if (isGpr(valueClass)) return gprName(9 + index, valueClass);
    return fprName(16 + index, valueClass);
  }

  int abiScratchIndex(int abiRegister) const {
    static constexpr int indices[] = {0, 1, 2, 3, 5, 6, 7, 8};
    return indices[abiRegister];
  }

  std::string abiScratchName(MachineValueClass cls, int abiRegister) const {
    return scratchName(cls, abiScratchIndex(abiRegister));
  }

  void emitLoadInteger(const std::string& destination, std::uint64_t value, bool wide) {
    if (!wide) value &= 0xffffffffULL;
    int chunkCount = wide ? 4 : 2;
    int first = -1;
    for (int chunk = 0; chunk < chunkCount; ++chunk) {
      if (((value >> (chunk * 16)) & 0xffffULL) != 0) {
        first = chunk;
        break;
      }
    }
    if (first < 0) {
      out_ << "  mov " << destination << ", " << (wide ? "xzr" : "wzr") << '\n';
      return;
    }
    out_ << "  movz " << destination << ", #" << ((value >> (first * 16)) & 0xffffULL);
    if (first != 0) out_ << ", lsl #" << first * 16;
    out_ << '\n';
    for (int chunk = 0; chunk < chunkCount; ++chunk) {
      if (chunk == first) continue;
      std::uint64_t part = (value >> (chunk * 16)) & 0xffffULL;
      if (part == 0) continue;
      out_ << "  movk " << destination << ", #" << part;
      if (chunk != 0) out_ << ", lsl #" << chunk * 16;
      out_ << '\n';
    }
  }

  void emitMoveImmediate(const std::string& destination, MachineValueClass valueClass,
                         std::int64_t integer, std::uint64_t bits = 0) {
    if (valueClass == MachineValueClass::Fpr32) {
      emitLoadInteger("w16", static_cast<std::uint32_t>(bits), false);
      out_ << "  fmov " << destination << ", w16\n";
    } else if (valueClass == MachineValueClass::Fpr64) {
      emitLoadInteger("x16", bits, true);
      out_ << "  fmov " << destination << ", x16\n";
    } else {
      emitLoadInteger(destination, static_cast<std::uint64_t>(integer),
                      valueClass == MachineValueClass::Gpr64);
    }
  }

  void emitStackAdjust(bool subtract, std::size_t amount) {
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

  void emitAddOffset(const std::string& destination, const std::string& base,
                     std::int64_t offset) {
    if (offset == 0) {
      if (destination != base) out_ << "  mov " << destination << ", " << base << '\n';
      return;
    }
    bool subtract = offset < 0;
    std::uint64_t magnitude = static_cast<std::uint64_t>(subtract ? -offset : offset);
    if (magnitude <= 4095) {
      out_ << "  " << (subtract ? "sub" : "add") << ' ' << destination << ", " << base
           << ", #" << magnitude << '\n';
      return;
    }
    emitLoadInteger("x15", magnitude, true);
    out_ << "  " << (subtract ? "sub" : "add") << ' ' << destination << ", " << base
         << ", x15\n";
  }

  void emitGlobalAddress(const std::string& destination, const std::string& symbol,
                         std::int64_t offset = 0) {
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

  MemoryReference memoryReference(const MachineAddress& address, std::size_t accessSize) {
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

  bool sameOperand(const MachineOperand& lhs, const MachineOperand& rhs) const {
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

  MemoryReference pairMemoryReference(const MachineAddress& address, std::size_t accessSize) {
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

  bool emitLoadStorePair(const MachineInstruction& first,
                         const MachineInstruction& second) {
    if (first.predicate == "indexed-sxtw" || second.predicate == "indexed-sxtw") {
      return false;
    }
    bool load = false;
    bool floating = false;
    bool wide = false;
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
      default:
        return false;
    }
    if (second.opcode != first.opcode || !sameOperand(first.address.base, second.address.base)) {
      return false;
    }
    const std::int64_t accessSize = wide ? 8 : 4;
    if (std::llabs(second.address.offset - first.address.offset) != accessSize) return false;

    const MachineInstruction* low = &first;
    const MachineInstruction* high = &second;
    if (first.address.offset > second.address.offset) std::swap(low, high);
    MachineValueClass cls = floating ? (wide ? MachineValueClass::Fpr64 : MachineValueClass::Fpr32)
                                     : (wide ? MachineValueClass::Gpr64 : MachineValueClass::Gpr32);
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
      lowRegister = readOperand(low->operands.front(), 0);
      highRegister = readOperand(high->operands.front(), 1);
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

  MemoryReference spillReference(int virtualRegister) {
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

  std::string readOperand(const MachineOperand& operand, int scratchIndex) {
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

  std::string definitionRegister(int definition, int scratchIndex = 2) const {
    MachineValueClass cls = function_.virtualRegisters.at(static_cast<std::size_t>(definition));
    const MachineRegisterLocation& location =
        function_.allocation.at(static_cast<std::size_t>(definition));
    return location.spilled ? scratchName(cls, scratchIndex) : physicalName(definition);
  }

  void commitDefinition(int definition, const std::string& sourceRegister) {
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

  void moveRegister(const std::string& destination, const std::string& source,
                    MachineValueClass cls) {
    if (destination == source) return;
    out_ << "  " << (isGpr(cls) ? "mov " : "fmov ") << destination << ", " << source << '\n';
  }

  std::vector<ArgumentLocation> argumentLocations(const MachineInstruction& call) const {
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
        std::size_t alignment = apple() ? size : 8;
        stackOffset = (stackOffset + alignment - 1) / alignment * alignment;
        location.stackOffset = stackOffset;
        stackOffset += apple() ? size : 8;
      }
      result.push_back(location);
    }
    return result;
  }

  void emitCall(const MachineInstruction& call) {
    std::vector<ArgumentLocation> locations = argumentLocations(call);
    for (std::size_t i = 0; i < call.operands.size(); ++i) {
      if (locations[i].inRegister) continue;
      std::string source = readOperand(call.operands[i], 0);
      out_ << "  str " << source << ", [sp, #" << locations[i].stackOffset << "]\n";
    }
    for (std::size_t i = 0; i < call.operands.size(); ++i) {
      if (!locations[i].inRegister) continue;
      MachineValueClass cls = call.operands[i].valueClass;
      std::string source =
          readOperand(call.operands[i], abiScratchIndex(locations[i].index));
      std::string temporary = abiScratchName(cls, locations[i].index);
      moveRegister(temporary, source, cls);
    }
    for (std::size_t i = 0; i < call.operands.size(); ++i) {
      if (!locations[i].inRegister) continue;
      MachineValueClass cls = call.operands[i].valueClass;
      std::string source = abiScratchName(cls, locations[i].index);
      std::string destination = isGpr(cls) ? gprName(locations[i].index, cls)
                                           : fprName(locations[i].index, cls);
      moveRegister(destination, source, cls);
    }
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

  void emitParallelFor(const MachineInstruction& instruction) {
    const MachineParallelRegion& region = parallelRegion(instruction.symbol);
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
    out_ << "  bl " << externalSymbol("__macrohard_parallel_dispatch") << '\n';
    out_ << "  b " << combine << '\n';

    out_ << sequential << ":\n";
    out_ << "  mov x0, #4\n";
    out_ << "  bl " << externalSymbol(thunk) << '\n';
    out_ << "  b " << done << '\n';

    out_ << combine << ":\n";
    emitGlobalAddress("x15", context, 0);
    out_ << "  ldr w0, [x15, #" << layout.resultBase << "]\n";
    std::string invalidReduction = localLabel("parallel_reduction_invalid");
    std::string reductionDone = localLabel("parallel_reduction_done");
    if (region.reductionOp == "mod+") {
      out_ << "  cmp w0, #0\n";
      out_ << "  b.lt " << invalidReduction << '\n';
      emitLoadInteger("w12", static_cast<std::uint32_t>(region.reductionModulus), false);
    }
    for (int tid = 1; tid < 4; ++tid) {
      out_ << "  ldr w14, [x15, #" << layout.resultBase + tid * 8 << "]\n";
      if (region.reductionOp == "+") out_ << "  add w0, w0, w14\n";
      if (region.reductionOp == "^") out_ << "  eor w0, w0, w14\n";
      if (region.reductionOp == "|") out_ << "  orr w0, w0, w14\n";
      if (region.reductionOp == "&") out_ << "  and w0, w0, w14\n";
      if (region.reductionOp == "mod+") {
        out_ << "  cmp w14, #0\n";
        out_ << "  b.lt " << invalidReduction << '\n';
        out_ << "  add w0, w0, w14\n";
        out_ << "  sdiv w11, w0, w12\n";
        out_ << "  msub w0, w11, w12, w0\n";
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

  void emitBinary(const MachineInstruction& instruction, const std::string& mnemonic) {
    MachineOperand lhsOperand = instruction.operands.at(0);
    MachineOperand rhsOperand = instruction.operands.at(1);
    MachineValueClass cls =
        function_.virtualRegisters.at(static_cast<std::size_t>(instruction.definition));
    std::string destination = definitionRegister(instruction.definition);

    const bool logical = mnemonic == "and" || mnemonic == "orr" || mnemonic == "eor";
    if (logical && lhsOperand.kind == MachineOperandKind::IntegerImmediate &&
        rhsOperand.kind != MachineOperandKind::IntegerImmediate) {
      std::swap(lhsOperand, rhsOperand);
    }

    if (logical && rhsOperand.kind == MachineOperandKind::IntegerImmediate &&
        isLogicalImmediate32(static_cast<std::uint32_t>(rhsOperand.integer))) {
      std::string lhs = readOperand(lhsOperand, 0);
      out_ << "  " << mnemonic << ' ' << destination << ", " << lhs << ", #"
           << static_cast<std::uint32_t>(rhsOperand.integer) << '\n';
    } else if (mnemonic == "mul" &&
               rhsOperand.kind == MachineOperandKind::IntegerImmediate &&
               (rhsOperand.integer == 3 || rhsOperand.integer == 5 ||
                rhsOperand.integer == 9)) {
      std::string lhs = readOperand(lhsOperand, 0);
      out_ << "  add " << destination << ", " << lhs << ", " << lhs << ", lsl #"
           << exactLog2(static_cast<std::uint64_t>(rhsOperand.integer - 1)) << '\n';
    } else if (mnemonic == "mul" &&
               lhsOperand.kind == MachineOperandKind::IntegerImmediate &&
               (lhsOperand.integer == 3 || lhsOperand.integer == 5 ||
                lhsOperand.integer == 9)) {
      std::string rhs = readOperand(rhsOperand, 0);
      out_ << "  add " << destination << ", " << rhs << ", " << rhs << ", lsl #"
           << exactLog2(static_cast<std::uint64_t>(lhsOperand.integer - 1)) << '\n';
    } else if ((mnemonic == "add" || mnemonic == "sub") &&
        rhsOperand.kind == MachineOperandKind::IntegerImmediate && rhsOperand.integer >= 0 &&
        rhsOperand.integer <= 4095) {
      std::string lhs = readOperand(lhsOperand, 0);
      out_ << "  " << mnemonic << ' ' << destination << ", " << lhs << ", #"
           << rhsOperand.integer << '\n';
    } else {
      std::string lhs = readOperand(lhsOperand, 0);
      std::string rhs = readOperand(rhsOperand, 1);
      out_ << "  " << mnemonic << ' ' << destination << ", " << lhs << ", " << rhs << '\n';
    }
    commitDefinition(instruction.definition, destination);
    (void)cls;
  }

  void emitSignedConstantQuotient(const std::string& dividend, std::int32_t divisor) {
    if (divisor == 1) {
      if (dividend != "w14") out_ << "  mov w14, " << dividend << '\n';
      return;
    }
    if (divisor == -1) {
      out_ << "  neg w14, " << dividend << '\n';
      return;
    }

    std::uint64_t absolute = divisor < 0
                                 ? static_cast<std::uint64_t>(-static_cast<std::int64_t>(divisor))
                                 : static_cast<std::uint64_t>(divisor);
    if ((absolute & (absolute - 1U)) == 0) {
      int shift = exactLog2(absolute);
      if (shift == 1) {
        out_ << "  add w14, " << dividend << ", " << dividend << ", lsr #31\n";
      } else {
        out_ << "  asr w14, " << dividend << ", #31\n";
        out_ << "  add w14, " << dividend << ", w14, lsr #" << (32 - shift) << '\n';
      }
      out_ << "  asr w14, w14, #" << shift << '\n';
      if (divisor < 0) out_ << "  neg w14, w14\n";
      return;
    }

    SignedDivisionMagic magic = signedDivisionMagic(divisor);
    emitLoadInteger("w15", static_cast<std::uint32_t>(magic.multiplier), false);
    out_ << "  smull x14, " << dividend << ", w15\n";
    out_ << "  asr x14, x14, #32\n";
    if (divisor > 0 && magic.multiplier < 0) {
      out_ << "  add w14, w14, " << dividend << '\n';
    } else if (divisor < 0 && magic.multiplier > 0) {
      out_ << "  sub w14, w14, " << dividend << '\n';
    }
    if (magic.shift != 0) out_ << "  asr w14, w14, #" << magic.shift << '\n';
    out_ << "  add w14, w14, w14, lsr #31\n";
  }

  void emitSignedConstantQuotient64(const std::string& dividend, std::int64_t divisor) {
    if (divisor == 1) {
      if (dividend != "x14") out_ << "  mov x14, " << dividend << '\n';
      return;
    }
    if (divisor == -1) {
      out_ << "  neg x14, " << dividend << '\n';
      return;
    }

    const std::uint64_t absolute =
        divisor < 0 ? static_cast<std::uint64_t>(-(divisor + 1)) + 1U
                    : static_cast<std::uint64_t>(divisor);
    if ((absolute & (absolute - 1U)) == 0) {
      const int shift = exactLog2(absolute);
      if (shift == 1) {
        out_ << "  add x14, " << dividend << ", " << dividend << ", lsr #63\n";
      } else {
        out_ << "  asr x14, " << dividend << ", #63\n";
        out_ << "  add x14, " << dividend << ", x14, lsr #" << (64 - shift) << '\n';
      }
      out_ << "  asr x14, x14, #" << shift << '\n';
      if (divisor < 0) out_ << "  neg x14, x14\n";
      return;
    }

    const SignedDivisionMagic64 magic = signedDivisionMagic64(divisor);
    emitLoadInteger("x15", static_cast<std::uint64_t>(magic.multiplier), true);
    out_ << "  smulh x14, " << dividend << ", x15\n";
    if (divisor > 0 && magic.multiplier < 0) {
      out_ << "  add x14, x14, " << dividend << '\n';
    } else if (divisor < 0 && magic.multiplier > 0) {
      out_ << "  sub x14, x14, " << dividend << '\n';
    }
    if (magic.shift != 0) out_ << "  asr x14, x14, #" << magic.shift << '\n';
    out_ << "  add x14, x14, x14, lsr #63\n";
  }

  std::string intCondition(const std::string& predicate) const {
    if (predicate == "eq") return "eq";
    if (predicate == "ne") return "ne";
    if (predicate == "slt") return "lt";
    if (predicate == "sgt") return "gt";
    if (predicate == "sle") return "le";
    if (predicate == "sge") return "ge";
    throw std::runtime_error("unknown integer comparison predicate");
  }

  std::string floatCondition(const std::string& predicate) const {
    if (predicate == "oeq") return "eq";
    if (predicate == "une") return "ne";
    if (predicate == "olt") return "mi";
    if (predicate == "ogt") return "gt";
    if (predicate == "ole") return "ls";
    if (predicate == "oge") return "ge";
    throw std::runtime_error("unknown floating comparison predicate");
  }

  std::string invertedIntCondition(const std::string& predicate) const {
    if (predicate == "eq") return "ne";
    if (predicate == "ne") return "eq";
    if (predicate == "slt") return "ge";
    if (predicate == "sgt") return "le";
    if (predicate == "sle") return "gt";
    if (predicate == "sge") return "lt";
    throw std::runtime_error("unknown integer comparison predicate");
  }

  std::string invertedFloatCondition(const std::string& predicate) const {
    if (predicate == "oeq") return "ne";
    if (predicate == "une") return "eq";
    if (predicate == "olt") return "pl";
    if (predicate == "ogt") return "le";
    if (predicate == "ole") return "hi";
    if (predicate == "oge") return "lt";
    throw std::runtime_error("unknown floating comparison predicate");
  }

  void emitCompare(const MachineInstruction& instruction, bool floating) {
    std::string lhs = readOperand(instruction.operands.at(0), 0);
    const MachineOperand& rhsOperand = instruction.operands.at(1);
    std::string rhs = !floating && rhsOperand.kind == MachineOperandKind::IntegerImmediate &&
                              rhsOperand.integer >= 0 && rhsOperand.integer <= 4095
                          ? "#" + std::to_string(rhsOperand.integer)
                          : readOperand(rhsOperand, 1);
    out_ << "  " << (floating ? "fcmp " : "cmp ") << lhs << ", " << rhs << '\n';
    std::string destination = definitionRegister(instruction.definition);
    out_ << "  cset " << destination << ", "
         << (floating ? floatCondition(instruction.predicate)
                      : intCondition(instruction.predicate))
         << '\n';
    commitDefinition(instruction.definition, destination);
  }

  void emitSelect(const MachineInstruction& instruction) {
    std::size_t valueOffset = instruction.predicate.empty() ? 1 : 2;
    if (instruction.predicate.empty()) {
      std::string condition = readOperand(instruction.operands.at(0), 0);
      out_ << "  cmp " << condition << ", #0\n";
    } else {
      std::string lhs = readOperand(instruction.operands.at(0), 0);
      const MachineOperand& rhsOperand = instruction.operands.at(1);
      std::string rhs = rhsOperand.kind == MachineOperandKind::IntegerImmediate &&
                                rhsOperand.integer >= 0 && rhsOperand.integer <= 4095
                            ? "#" + std::to_string(rhsOperand.integer)
                            : readOperand(rhsOperand, 1);
      out_ << "  cmp " << lhs << ", " << rhs << '\n';
    }
    std::string trueValue = readOperand(instruction.operands.at(valueOffset), 1);
    std::string falseValue = readOperand(instruction.operands.at(valueOffset + 1), 2);
    std::string destination = definitionRegister(instruction.definition);
    out_ << "  csel " << destination << ", " << trueValue << ", " << falseValue
         << ", " << (instruction.predicate.empty() ? "ne"
                                                   : intCondition(instruction.predicate))
         << '\n';
    commitDefinition(instruction.definition, destination);
  }

  void emitLoadStore(const MachineInstruction& instruction, bool load, bool floating,
                     bool wide) {
    MachineValueClass cls = floating ? (wide ? MachineValueClass::Fpr64 : MachineValueClass::Fpr32)
                                     : (wide ? MachineValueClass::Gpr64 : MachineValueClass::Gpr32);
    MemoryReference reference;
    if (instruction.predicate == "indexed-sxtw") {
      std::string base = readOperand(instruction.address.base, 7);
      const MachineOperand& indexOperand = instruction.operands.at(load ? 0 : 1);
      std::string index = readOperand(indexOperand, 6);
      reference = {"[" + base + ", " + index + ", sxtw #" +
                       std::to_string(instruction.immediate) + "]",
                   false};
    } else {
      reference = memoryReference(instruction.address, wide ? 8 : 4);
    }
    std::string mnemonic = reference.unscaled ? (load ? "ldur" : "stur")
                                              : (load ? "ldr" : "str");
    if (load) {
      std::string destination = definitionRegister(instruction.definition);
      out_ << "  " << mnemonic << ' ' << destination << ", " << reference.text << '\n';
      commitDefinition(instruction.definition, destination);
    } else {
      std::string source = readOperand(instruction.operands.front(), 0);
      out_ << "  " << mnemonic << ' ' << source << ", " << reference.text << '\n';
    }
    (void)cls;
  }

  void emitVectorMulAdd(const MachineInstruction& instruction) {
    const char* working[] = {"x9", "x10", "x11", "w12"};
    for (std::size_t i = 0; i < instruction.operands.size(); ++i) {
      std::string source = readOperand(instruction.operands[i], static_cast<int>(i));
      if (source != working[i]) out_ << "  mov " << working[i] << ", " << source << '\n';
    }

    std::string zero = localLabel("vector_zero");
    std::string sourceSafe = localLabel("vector_source_safe");
    std::string coefficientSafe = localLabel("vector_coefficient_safe");
    std::string vectorLoop = localLabel("vector_loop");
    std::string tail = localLabel("vector_tail");
    std::string tailLoop = localLabel("vector_tail_loop");
    std::string scalarLoop = localLabel("vector_scalar_loop");
    std::string done = localLabel("vector_done");

    out_ << "  cmp w12, #0\n";
    out_ << "  b.le " << zero << '\n';
    out_ << "  mov w17, w12\n";
    if (instruction.predicate != "proven-noalias") {
      out_ << "  sxtw x16, w12\n";
      out_ << "  lsl x16, x16, #2\n";
      out_ << "  add x14, x9, x16\n";
      out_ << "  add x15, x10, x16\n";
      out_ << "  cmp x9, x10\n";
      out_ << "  b.eq " << sourceSafe << '\n';
      out_ << "  cmp x9, x15\n";
      out_ << "  b.hs " << sourceSafe << '\n';
      out_ << "  cmp x10, x14\n";
      out_ << "  b.lo " << scalarLoop << '\n';
      out_ << sourceSafe << ":\n";
      out_ << "  cmp x11, x9\n";
      out_ << "  b.lo " << coefficientSafe << '\n';
      out_ << "  cmp x11, x14\n";
      out_ << "  b.lo " << scalarLoop << '\n';
      out_ << coefficientSafe << ":\n";
    }
    out_ << "  ldr w14, [x11]\n";
    out_ << "  dup v16.4s, w14\n";
    out_ << "  cmp w12, #4\n";
    out_ << "  b.lt " << tail << '\n';
    out_ << vectorLoop << ":\n";
    out_ << "  ldr q17, [x9], #16\n";
    out_ << "  ldr q18, [x10], #16\n";
    out_ << "  mla v18.4s, v17.4s, v16.4s\n";
    out_ << "  str q18, [x9, #-16]\n";
    out_ << "  sub w12, w12, #4\n";
    out_ << "  cmp w12, #4\n";
    out_ << "  b.ge " << vectorLoop << '\n';
    out_ << tail << ":\n";
    out_ << "  cbz w12, " << done << '\n';
    out_ << tailLoop << ":\n";
    out_ << "  ldr w15, [x9], #4\n";
    out_ << "  ldr w16, [x10], #4\n";
    out_ << "  madd w15, w15, w14, w16\n";
    out_ << "  str w15, [x9, #-4]\n";
    out_ << "  subs w12, w12, #1\n";
    out_ << "  b.ne " << tailLoop << '\n';
    out_ << "  b " << done << '\n';
    out_ << scalarLoop << ":\n";
    out_ << "  ldr w14, [x11]\n";
    out_ << "  ldr w15, [x9], #4\n";
    out_ << "  ldr w16, [x10], #4\n";
    out_ << "  madd w15, w15, w14, w16\n";
    out_ << "  str w15, [x9, #-4]\n";
    out_ << "  subs w12, w12, #1\n";
    out_ << "  b.ne " << scalarLoop << '\n';
    out_ << "  b " << done << '\n';
    out_ << zero << ":\n";
    out_ << "  mov w17, wzr\n";
    out_ << done << ":\n";
    std::string destination = definitionRegister(instruction.definition);
    moveRegister(destination, "w17", MachineValueClass::Gpr32);
    commitDefinition(instruction.definition, destination);
  }

  void emitVectorConditionalDot(const MachineInstruction& instruction) {
    const char* working[] = {"x9", "x10", "x11", "x12", "w13"};
    for (std::size_t i = 0; i < instruction.operands.size(); ++i) {
      std::string source = readOperand(instruction.operands[i], static_cast<int>(i));
      if (source != working[i]) out_ << "  mov " << working[i] << ", " << source << '\n';
    }

    std::string vector16 = localLabel("conditional_dot_vector16");
    std::string vector8 = localLabel("conditional_dot_vector8");
    std::string vector4 = localLabel("conditional_dot_vector4");
    std::string reduce = localLabel("conditional_dot_reduce");
    std::string scalar = localLabel("conditional_dot_scalar");
    std::string done = localLabel("conditional_dot_done");

    out_ << "  movi v16.4s, #0\n";
    out_ << "  movi v17.4s, #0\n";
    out_ << "  movi v18.4s, #0\n";
    out_ << "  movi v19.4s, #0\n";
    out_ << "  movi v20.4s, #1\n";
    out_ << "  cmp w13, #16\n";
    out_ << "  b.lt " << vector8 << '\n';
    out_ << vector16 << ":\n";
    out_ << "  ldp q21, q22, [x9], #32\n";
    out_ << "  ldp q23, q24, [x10], #32\n";
    out_ << "  and v21.16b, v21.16b, v23.16b\n";
    out_ << "  and v22.16b, v22.16b, v24.16b\n";
    out_ << "  and v21.16b, v21.16b, v20.16b\n";
    out_ << "  and v22.16b, v22.16b, v20.16b\n";
    out_ << "  cmeq v21.4s, v21.4s, #0\n";
    out_ << "  cmeq v22.4s, v22.4s, #0\n";
    out_ << "  ldp q23, q24, [x11], #32\n";
    out_ << "  ldp q25, q26, [x12], #32\n";
    out_ << "  mul v23.4s, v23.4s, v25.4s\n";
    out_ << "  mul v24.4s, v24.4s, v26.4s\n";
    out_ << "  and v23.16b, v23.16b, v21.16b\n";
    out_ << "  and v24.16b, v24.16b, v22.16b\n";
    out_ << "  add v16.4s, v16.4s, v23.4s\n";
    out_ << "  add v17.4s, v17.4s, v24.4s\n";
    out_ << "  ldp q21, q22, [x9], #32\n";
    out_ << "  ldp q23, q24, [x10], #32\n";
    out_ << "  and v21.16b, v21.16b, v23.16b\n";
    out_ << "  and v22.16b, v22.16b, v24.16b\n";
    out_ << "  and v21.16b, v21.16b, v20.16b\n";
    out_ << "  and v22.16b, v22.16b, v20.16b\n";
    out_ << "  cmeq v21.4s, v21.4s, #0\n";
    out_ << "  cmeq v22.4s, v22.4s, #0\n";
    out_ << "  ldp q23, q24, [x11], #32\n";
    out_ << "  ldp q25, q26, [x12], #32\n";
    out_ << "  mul v23.4s, v23.4s, v25.4s\n";
    out_ << "  mul v24.4s, v24.4s, v26.4s\n";
    out_ << "  and v23.16b, v23.16b, v21.16b\n";
    out_ << "  and v24.16b, v24.16b, v22.16b\n";
    out_ << "  add v18.4s, v18.4s, v23.4s\n";
    out_ << "  add v19.4s, v19.4s, v24.4s\n";
    out_ << "  sub w13, w13, #16\n";
    out_ << "  cmp w13, #16\n";
    out_ << "  b.ge " << vector16 << '\n';
    out_ << vector8 << ":\n";
    out_ << "  cmp w13, #8\n";
    out_ << "  b.lt " << vector4 << '\n';
    out_ << "  ldp q21, q22, [x9], #32\n";
    out_ << "  ldp q23, q24, [x10], #32\n";
    out_ << "  and v21.16b, v21.16b, v23.16b\n";
    out_ << "  and v22.16b, v22.16b, v24.16b\n";
    out_ << "  and v21.16b, v21.16b, v20.16b\n";
    out_ << "  and v22.16b, v22.16b, v20.16b\n";
    out_ << "  cmeq v21.4s, v21.4s, #0\n";
    out_ << "  cmeq v22.4s, v22.4s, #0\n";
    out_ << "  ldp q23, q24, [x11], #32\n";
    out_ << "  ldp q25, q26, [x12], #32\n";
    out_ << "  mul v23.4s, v23.4s, v25.4s\n";
    out_ << "  mul v24.4s, v24.4s, v26.4s\n";
    out_ << "  and v23.16b, v23.16b, v21.16b\n";
    out_ << "  and v24.16b, v24.16b, v22.16b\n";
    out_ << "  add v16.4s, v16.4s, v23.4s\n";
    out_ << "  add v17.4s, v17.4s, v24.4s\n";
    out_ << "  sub w13, w13, #8\n";
    out_ << vector4 << ":\n";
    out_ << "  cmp w13, #4\n";
    out_ << "  b.lt " << reduce << '\n';
    out_ << "  ldr q21, [x9], #16\n";
    out_ << "  ldr q23, [x10], #16\n";
    out_ << "  and v21.16b, v21.16b, v23.16b\n";
    out_ << "  and v21.16b, v21.16b, v20.16b\n";
    out_ << "  cmeq v21.4s, v21.4s, #0\n";
    out_ << "  ldr q23, [x11], #16\n";
    out_ << "  ldr q25, [x12], #16\n";
    out_ << "  mul v23.4s, v23.4s, v25.4s\n";
    out_ << "  and v23.16b, v23.16b, v21.16b\n";
    out_ << "  add v18.4s, v18.4s, v23.4s\n";
    out_ << "  sub w13, w13, #4\n";
    out_ << reduce << ":\n";
    out_ << "  add v16.4s, v16.4s, v17.4s\n";
    out_ << "  add v18.4s, v18.4s, v19.4s\n";
    out_ << "  add v16.4s, v16.4s, v18.4s\n";
    out_ << "  addv s16, v16.4s\n";
    out_ << "  mov w17, v16.s[0]\n";
    out_ << "  cbz w13, " << done << '\n';
    out_ << scalar << ":\n";
    out_ << "  ldr w14, [x9], #4\n";
    out_ << "  ldr w15, [x10], #4\n";
    out_ << "  and w14, w14, w15\n";
    out_ << "  tbnz w14, #0, 1f\n";
    out_ << "  ldr w14, [x11], #4\n";
    out_ << "  ldr w15, [x12], #4\n";
    out_ << "  madd w17, w14, w15, w17\n";
    out_ << "  b 2f\n";
    out_ << "1:\n";
    out_ << "  add x11, x11, #4\n";
    out_ << "  add x12, x12, #4\n";
    out_ << "2:\n";
    out_ << "  subs w13, w13, #1\n";
    out_ << "  b.ne " << scalar << '\n';
    out_ << done << ":\n";
    std::string destination = definitionRegister(instruction.definition);
    moveRegister(destination, "w17", MachineValueClass::Gpr32);
    commitDefinition(instruction.definition, destination);
  }

  void emitVectorConditionalDotRow(const MachineInstruction& instruction) {
    moveRegister("x9", readOperand(instruction.operands.at(0), 0),
                 MachineValueClass::Gpr64);
    moveRegister("x10", readOperand(instruction.operands.at(1), 1),
                 MachineValueClass::Gpr64);
    moveRegister("x11", readOperand(instruction.operands.at(2), 2),
                 MachineValueClass::Gpr64);
    moveRegister("x12", readOperand(instruction.operands.at(3), 3),
                 MachineValueClass::Gpr64);
    moveRegister("x14", readOperand(instruction.operands.at(4), 5),
                 MachineValueClass::Gpr64);
    moveRegister("w15", readOperand(instruction.operands.at(5), 6),
                 MachineValueClass::Gpr32);
    moveRegister("w16", readOperand(instruction.operands.at(6), 7),
                 MachineValueClass::Gpr32);
    moveRegister("w17", readOperand(instruction.operands.at(7), 8),
                 MachineValueClass::Gpr32);

    std::string block32 = localLabel("conditional_dot_row_block32");
    std::string block32Rows = localLabel("conditional_dot_row_block32_rows");
    std::string block8 = localLabel("conditional_dot_row_block8");
    std::string block8Rows = localLabel("conditional_dot_row_block8_rows");
    std::string block4 = localLabel("conditional_dot_row_block4");
    std::string block4Rows = localLabel("conditional_dot_row_block4_rows");
    std::string scalar = localLabel("conditional_dot_row_scalar");
    std::string scalarRows = localLabel("conditional_dot_row_scalar_rows");
    std::string scalarStore = localLabel("conditional_dot_row_scalar_store");
    std::string done = localLabel("conditional_dot_row_done");

    out_ << "  cmp w16, #0\n";
    out_ << "  b.le " << done << '\n';
    out_ << "  sxtw x17, w17\n";
    out_ << "  lsl x17, x17, #2\n";
    out_ << "  cmp w16, #32\n";
    out_ << "  b.lt " << block8 << '\n';
    out_ << block32 << ":\n";
    for (int accumulator = 16; accumulator < 24; ++accumulator) {
      out_ << "  movi v" << accumulator << ".4s, #0\n";
    }
    out_ << "  mov x0, x10\n";
    out_ << "  mov x1, x11\n";
    out_ << "  mov x2, x12\n";
    out_ << "  mov x3, x14\n";
    out_ << "  mov w4, w15\n";
    out_ << "  cbz w4, 3f\n";
    out_ << block32Rows << ":\n";
    out_ << "  ldr w5, [x2], #4\n";
    out_ << "  ldr w6, [x3], #4\n";
    out_ << "  dup v24.4s, w5\n";
    out_ << "  dup v25.4s, w6\n";
    for (int pair = 0; pair < 4; ++pair) {
      int offset = pair * 32;
      int accumulator = 16 + pair * 2;
      out_ << "  ldp q26, q27, [x0, #" << offset << "]\n";
      out_ << "  and v26.16b, v26.16b, v24.16b\n";
      out_ << "  and v27.16b, v27.16b, v24.16b\n";
      out_ << "  shl v26.4s, v26.4s, #31\n";
      out_ << "  shl v27.4s, v27.4s, #31\n";
      out_ << "  cmeq v26.4s, v26.4s, #0\n";
      out_ << "  cmeq v27.4s, v27.4s, #0\n";
      out_ << "  ldp q28, q29, [x1, #" << offset << "]\n";
      out_ << "  mul v28.4s, v28.4s, v25.4s\n";
      out_ << "  mul v29.4s, v29.4s, v25.4s\n";
      out_ << "  and v28.16b, v28.16b, v26.16b\n";
      out_ << "  and v29.16b, v29.16b, v27.16b\n";
      out_ << "  add v" << accumulator << ".4s, v" << accumulator
           << ".4s, v28.4s\n";
      out_ << "  add v" << accumulator + 1 << ".4s, v" << accumulator + 1
           << ".4s, v29.4s\n";
    }
    out_ << "  add x0, x0, x17\n";
    out_ << "  add x1, x1, x17\n";
    out_ << "  subs w4, w4, #1\n";
    out_ << "  b.ne " << block32Rows << '\n';
    out_ << "3:\n";
    out_ << "  stp q16, q17, [x9], #32\n";
    out_ << "  stp q18, q19, [x9], #32\n";
    out_ << "  stp q20, q21, [x9], #32\n";
    out_ << "  stp q22, q23, [x9], #32\n";
    out_ << "  add x10, x10, #128\n";
    out_ << "  add x11, x11, #128\n";
    out_ << "  sub w16, w16, #32\n";
    out_ << "  cmp w16, #32\n";
    out_ << "  b.ge " << block32 << '\n';

    out_ << block8 << ":\n";
    out_ << "  cmp w16, #8\n";
    out_ << "  b.lt " << block4 << '\n';
    out_ << "  movi v16.4s, #0\n";
    out_ << "  movi v17.4s, #0\n";
    out_ << "  mov x0, x10\n";
    out_ << "  mov x1, x11\n";
    out_ << "  mov x2, x12\n";
    out_ << "  mov x3, x14\n";
    out_ << "  mov w4, w15\n";
    out_ << "  cbz w4, 1f\n";
    out_ << block8Rows << ":\n";
    out_ << "  ldr w5, [x2], #4\n";
    out_ << "  ldr w6, [x3], #4\n";
    out_ << "  ldp q19, q20, [x0]\n";
    out_ << "  dup v18.4s, w5\n";
    out_ << "  add x0, x0, x17\n";
    out_ << "  and v19.16b, v19.16b, v18.16b\n";
    out_ << "  and v20.16b, v20.16b, v18.16b\n";
    out_ << "  shl v19.4s, v19.4s, #31\n";
    out_ << "  shl v20.4s, v20.4s, #31\n";
    out_ << "  cmeq v19.4s, v19.4s, #0\n";
    out_ << "  cmeq v20.4s, v20.4s, #0\n";
    out_ << "  ldp q21, q22, [x1]\n";
    out_ << "  dup v23.4s, w6\n";
    out_ << "  add x1, x1, x17\n";
    out_ << "  mul v21.4s, v21.4s, v23.4s\n";
    out_ << "  mul v22.4s, v22.4s, v23.4s\n";
    out_ << "  and v21.16b, v21.16b, v19.16b\n";
    out_ << "  and v22.16b, v22.16b, v20.16b\n";
    out_ << "  add v16.4s, v16.4s, v21.4s\n";
    out_ << "  add v17.4s, v17.4s, v22.4s\n";
    out_ << "  subs w4, w4, #1\n";
    out_ << "  b.ne " << block8Rows << '\n';
    out_ << "1:\n";
    out_ << "  stp q16, q17, [x9], #32\n";
    out_ << "  add x10, x10, #32\n";
    out_ << "  add x11, x11, #32\n";
    out_ << "  sub w16, w16, #8\n";
    out_ << "  cmp w16, #8\n";
    out_ << "  b.ge " << block8 << '\n';

    out_ << block4 << ":\n";
    out_ << "  cmp w16, #4\n";
    out_ << "  b.lt " << scalar << '\n';
    out_ << "  movi v16.4s, #0\n";
    out_ << "  mov x0, x10\n";
    out_ << "  mov x1, x11\n";
    out_ << "  mov x2, x12\n";
    out_ << "  mov x3, x14\n";
    out_ << "  mov w4, w15\n";
    out_ << "  cbz w4, 2f\n";
    out_ << block4Rows << ":\n";
    out_ << "  ldr w5, [x2], #4\n";
    out_ << "  ldr w6, [x3], #4\n";
    out_ << "  ldr q19, [x0]\n";
    out_ << "  dup v18.4s, w5\n";
    out_ << "  add x0, x0, x17\n";
    out_ << "  and v19.16b, v19.16b, v18.16b\n";
    out_ << "  shl v19.4s, v19.4s, #31\n";
    out_ << "  cmeq v19.4s, v19.4s, #0\n";
    out_ << "  ldr q21, [x1]\n";
    out_ << "  dup v23.4s, w6\n";
    out_ << "  add x1, x1, x17\n";
    out_ << "  mul v21.4s, v21.4s, v23.4s\n";
    out_ << "  and v21.16b, v21.16b, v19.16b\n";
    out_ << "  add v16.4s, v16.4s, v21.4s\n";
    out_ << "  subs w4, w4, #1\n";
    out_ << "  b.ne " << block4Rows << '\n';
    out_ << "2:\n";
    out_ << "  str q16, [x9], #16\n";
    out_ << "  add x10, x10, #16\n";
    out_ << "  add x11, x11, #16\n";
    out_ << "  sub w16, w16, #4\n";

    out_ << scalar << ":\n";
    out_ << "  cbz w16, " << done << '\n';
    out_ << "  mov w4, wzr\n";
    out_ << "  mov x0, x10\n";
    out_ << "  mov x1, x11\n";
    out_ << "  mov x2, x12\n";
    out_ << "  mov x3, x14\n";
    out_ << "  mov w8, w15\n";
    out_ << "  cbz w8, " << scalarStore << '\n';
    out_ << scalarRows << ":\n";
    out_ << "  ldr w5, [x2], #4\n";
    out_ << "  ldr w6, [x0]\n";
    out_ << "  ldr w7, [x3], #4\n";
    out_ << "  ldr w13, [x1]\n";
    out_ << "  and w5, w5, w6\n";
    out_ << "  mul w7, w7, w13\n";
    out_ << "  tst w5, #1\n";
    out_ << "  csel w7, w7, wzr, eq\n";
    out_ << "  add w4, w4, w7\n";
    out_ << "  add x0, x0, x17\n";
    out_ << "  add x1, x1, x17\n";
    out_ << "  subs w8, w8, #1\n";
    out_ << "  b.ne " << scalarRows << '\n';
    out_ << scalarStore << ":\n";
    out_ << "  str w4, [x9], #4\n";
    out_ << "  add x10, x10, #4\n";
    out_ << "  add x11, x11, #4\n";
    out_ << "  subs w16, w16, #1\n";
    out_ << "  b.ne " << scalar << '\n';
    out_ << done << ":\n";
    if (instruction.definition >= 0) {
      std::string destination = definitionRegister(instruction.definition);
      moveRegister(destination, "wzr", MachineValueClass::Gpr32);
      commitDefinition(instruction.definition, destination);
    }
  }

  void emitVectorFill(const MachineInstruction& instruction) {
    const char* working[] = {"x9", "x10", "w11", "w12", "w14"};
    const int scratchIndices[] = {0, 1, 2, 3, 5};
    for (std::size_t i = 0; i < instruction.operands.size(); ++i) {
      std::string source = readOperand(instruction.operands[i], scratchIndices[i]);
      if (source != working[i]) out_ << "  mov " << working[i] << ", " << source << '\n';
    }
    std::string zero = localLabel("fill_zero");
    std::string safe = localLabel("fill_safe");
    std::string vectorLoop = localLabel("fill_vector_loop");
    std::string tail = localLabel("fill_tail");
    std::string tailLoop = localLabel("fill_tail_loop");
    std::string scalarLoop = localLabel("fill_scalar_loop");
    std::string done = localLabel("fill_done");

    out_ << "  cmp w14, #0\n";
    out_ << "  b.le " << zero << '\n';
    out_ << "  sxtw x15, w14\n";
    out_ << "  lsl x15, x15, #2\n";
    out_ << "  add x16, x9, x15\n";
    out_ << "  add x17, x10, x15\n";
    out_ << "  cmp x9, x10\n";
    out_ << "  b.eq " << safe << '\n';
    out_ << "  cmp x9, x17\n";
    out_ << "  b.hs " << safe << '\n';
    out_ << "  cmp x10, x16\n";
    out_ << "  b.lo " << scalarLoop << '\n';
    out_ << safe << ":\n";
    out_ << "  dup v16.4s, w11\n";
    out_ << "  dup v17.4s, w12\n";
    out_ << "  mov w15, w14\n";
    out_ << "  cmp w15, #4\n";
    out_ << "  b.lt " << tail << '\n';
    out_ << vectorLoop << ":\n";
    out_ << "  str q16, [x9], #16\n";
    out_ << "  str q17, [x10], #16\n";
    out_ << "  sub w15, w15, #4\n";
    out_ << "  cmp w15, #4\n";
    out_ << "  b.ge " << vectorLoop << '\n';
    out_ << tail << ":\n";
    out_ << "  cbz w15, " << done << '\n';
    out_ << tailLoop << ":\n";
    out_ << "  str w11, [x9], #4\n";
    out_ << "  str w12, [x10], #4\n";
    out_ << "  subs w15, w15, #1\n";
    out_ << "  b.ne " << tailLoop << '\n';
    out_ << "  b " << done << '\n';
    out_ << scalarLoop << ":\n";
    out_ << "  mov w15, w14\n";
    std::string scalarBody = localLabel("fill_scalar_body");
    out_ << scalarBody << ":\n";
    out_ << "  str w11, [x9], #4\n";
    out_ << "  str w12, [x10], #4\n";
    out_ << "  subs w15, w15, #1\n";
    out_ << "  b.ne " << scalarBody << '\n';
    out_ << "  b " << done << '\n';
    out_ << zero << ":\n";
    out_ << "  mov w14, wzr\n";
    out_ << done << ":\n";
    std::string destination = definitionRegister(instruction.definition);
    moveRegister(destination, "w14", MachineValueClass::Gpr32);
    commitDefinition(instruction.definition, destination);
  }

  void emitVectorAxpy(const MachineInstruction& instruction, bool floating) {
    std::string destinationSource = readOperand(instruction.operands.at(0), 0);
    std::string sourceSource = readOperand(instruction.operands.at(1), 1);
    std::string coefficientSource = readOperand(instruction.operands.at(2), 2);
    std::string countSource = readOperand(instruction.operands.at(3), 3);
    moveRegister("x9", destinationSource, MachineValueClass::Gpr64);
    moveRegister("x10", sourceSource, MachineValueClass::Gpr64);
    if (floating)
      moveRegister("s20", coefficientSource, MachineValueClass::Fpr32);
    else
      moveRegister("w11", coefficientSource, MachineValueClass::Gpr32);
    moveRegister("w12", countSource, MachineValueClass::Gpr32);
    std::string zero = localLabel("axpy_zero");
    std::string safe = localLabel("axpy_safe");
    std::string scalar = localLabel("axpy_scalar");
    std::string vectorLoop = localLabel("axpy_vector");
    std::string tail = localLabel("axpy_tail");
    std::string done = localLabel("axpy_done");
    out_ << "  cmp w12, #0\n";
    out_ << "  b.le " << zero << '\n';
    out_ << "  mov w17, w12\n";
    out_ << "  sxtw x14, w12\n";
    out_ << "  lsl x14, x14, #2\n";
    out_ << "  add x15, x9, x14\n";
    out_ << "  add x16, x10, x14\n";
    out_ << "  cmp x9, x10\n";
    out_ << "  b.eq " << safe << '\n';
    out_ << "  cmp x9, x16\n";
    out_ << "  b.hs " << safe << '\n';
    out_ << "  cmp x10, x15\n";
    out_ << "  b.lo " << scalar << '\n';
    out_ << safe << ":\n";
    if (floating)
      out_ << "  dup v18.4s, v20.s[0]\n";
    else
      out_ << "  dup v18.4s, w11\n";
    out_ << "  cmp w12, #4\n";
    out_ << "  b.lt " << tail << '\n';
    out_ << vectorLoop << ":\n";
    out_ << "  ldr q16, [x9]\n";
    out_ << "  ldr q17, [x10], #16\n";
    if (floating) {
      out_ << "  fmul v17.4s, v17.4s, v18.4s\n";
      out_ << "  " << (instruction.predicate == "-" ? "fsub" : "fadd")
           << " v16.4s, v16.4s, v17.4s\n";
    } else {
      out_ << "  " << (instruction.predicate == "-" ? "mls" : "mla")
           << " v16.4s, v17.4s, v18.4s\n";
    }
    out_ << "  str q16, [x9], #16\n";
    out_ << "  sub w12, w12, #4\n";
    out_ << "  cmp w12, #4\n";
    out_ << "  b.ge " << vectorLoop << '\n';
    out_ << tail << ":\n";
    out_ << "  cbz w12, " << done << '\n';
    out_ << scalar << ":\n";
    if (floating) {
      out_ << "  ldr s17, [x9]\n";
      out_ << "  ldr s18, [x10], #4\n";
      out_ << "  fmul s18, s18, s20\n";
      out_ << "  " << (instruction.predicate == "-" ? "fsub" : "fadd")
           << " s17, s17, s18\n";
      out_ << "  str s17, [x9], #4\n";
    } else {
      out_ << "  ldr w14, [x9]\n";
      out_ << "  ldr w15, [x10], #4\n";
      out_ << "  mul w15, w15, w11\n";
      out_ << "  " << (instruction.predicate == "-" ? "sub" : "add")
           << " w14, w14, w15\n";
      out_ << "  str w14, [x9], #4\n";
    }
    out_ << "  subs w12, w12, #1\n";
    out_ << "  b.ne " << scalar << '\n';
    out_ << "  b " << done << '\n';
    out_ << zero << ":\n";
    out_ << "  mov w17, wzr\n";
    out_ << done << ":\n";
    std::string destination = definitionRegister(instruction.definition);
    moveRegister(destination, "w17", MachineValueClass::Gpr32);
    commitDefinition(instruction.definition, destination);
  }

  void emitVectorAffine(const MachineInstruction& instruction) {
    moveRegister("x9", readOperand(instruction.operands.at(0), 0), MachineValueClass::Gpr64);
    moveRegister("x10", readOperand(instruction.operands.at(1), 1), MachineValueClass::Gpr64);
    moveRegister("x11", readOperand(instruction.operands.at(2), 2), MachineValueClass::Gpr64);
    moveRegister("w12", readOperand(instruction.operands.at(3), 3), MachineValueClass::Gpr32);
    moveRegister("w13", readOperand(instruction.operands.at(4), 4), MachineValueClass::Gpr32);
    moveRegister("w14", readOperand(instruction.operands.at(5), 5), MachineValueClass::Gpr32);
    std::string zero = localLabel("affine_zero");
    std::string checkSecond = localLabel("affine_check_second");
    std::string safe = localLabel("affine_safe");
    std::string scalar = localLabel("affine_scalar");
    std::string vectorLoop = localLabel("affine_vector");
    std::string tail = localLabel("affine_tail");
    std::string done = localLabel("affine_done");
    out_ << "  cmp w14, #0\n";
    out_ << "  b.le " << zero << '\n';
    out_ << "  mov w17, w14\n";
    out_ << "  sxtw x15, w14\n";
    out_ << "  lsl x15, x15, #2\n";
    out_ << "  add x16, x9, x15\n";
    out_ << "  cmp x9, x10\n";
    out_ << "  b.eq " << checkSecond << '\n';
    out_ << "  add x17, x10, x15\n";
    out_ << "  cmp x9, x17\n";
    out_ << "  b.hs " << checkSecond << '\n';
    out_ << "  cmp x10, x16\n";
    out_ << "  b.lo " << scalar << '\n';
    out_ << checkSecond << ":\n";
    out_ << "  cmp x9, x11\n";
    out_ << "  b.eq " << safe << '\n';
    out_ << "  add x17, x11, x15\n";
    out_ << "  cmp x9, x17\n";
    out_ << "  b.hs " << safe << '\n';
    out_ << "  cmp x11, x16\n";
    out_ << "  b.lo " << scalar << '\n';
    out_ << safe << ":\n";
    out_ << "  dup v18.4s, w12\n";
    out_ << "  dup v19.4s, w13\n";
    out_ << "  cmp w14, #4\n";
    out_ << "  b.lt " << tail << '\n';
    out_ << vectorLoop << ":\n";
    out_ << "  ldr q16, [x10], #16\n";
    out_ << "  ldr q17, [x11], #16\n";
    out_ << "  mul v16.4s, v16.4s, v18.4s\n";
    out_ << "  mla v16.4s, v17.4s, v19.4s\n";
    out_ << "  str q16, [x9], #16\n";
    out_ << "  sub w14, w14, #4\n";
    out_ << "  cmp w14, #4\n";
    out_ << "  b.ge " << vectorLoop << '\n';
    out_ << tail << ":\n";
    out_ << "  cbz w14, " << done << '\n';
    out_ << scalar << ":\n";
    out_ << "  ldr w15, [x10], #4\n";
    out_ << "  ldr w16, [x11], #4\n";
    out_ << "  mul w15, w15, w12\n";
    out_ << "  madd w15, w16, w13, w15\n";
    out_ << "  str w15, [x9], #4\n";
    out_ << "  subs w14, w14, #1\n";
    out_ << "  b.ne " << scalar << '\n';
    out_ << "  b " << done << '\n';
    out_ << zero << ":\n";
    out_ << "  mov w17, wzr\n";
    out_ << done << ":\n";
    std::string destination = definitionRegister(instruction.definition);
    moveRegister(destination, "w17", MachineValueClass::Gpr32);
    commitDefinition(instruction.definition, destination);
  }

  void emitVectorDotRowRegisterBlock(const MachineInstruction& instruction) {
    moveRegister("x9", readOperand(instruction.operands.at(0), 0),
                 MachineValueClass::Gpr64);
    moveRegister("x10", readOperand(instruction.operands.at(1), 1),
                 MachineValueClass::Gpr64);
    moveRegister("x11", readOperand(instruction.operands.at(2), 2),
                 MachineValueClass::Gpr64);
    moveRegister("w12", readOperand(instruction.operands.at(3), 3),
                 MachineValueClass::Gpr32);
    moveRegister("w13", readOperand(instruction.operands.at(4), 4),
                 MachineValueClass::Gpr32);
    moveRegister("w14", readOperand(instruction.operands.at(5), 5),
                 MachineValueClass::Gpr32);
    out_ << "  sxtw x14, w14\n";
    out_ << "  lsl x14, x14, #2\n";
    out_ << "  mov w17, w13\n";

    std::string block8 = localLabel("dot_row_block8");
    std::string block8Rows = localLabel("dot_row_block8_rows");
    std::string block8Store = localLabel("dot_row_block8_store");
    std::string block4 = localLabel("dot_row_block4");
    std::string block4Rows = localLabel("dot_row_block4_rows");
    std::string block4Store = localLabel("dot_row_block4_store");
    std::string scalar = localLabel("dot_row_scalar");
    std::string scalarRows = localLabel("dot_row_scalar_rows");
    std::string scalarStore = localLabel("dot_row_scalar_store");
    std::string done = localLabel("dot_row_done");

    out_ << "  cmp w13, #8\n";
    out_ << "  b.lt " << block4 << '\n';
    out_ << block8 << ":\n";
    out_ << "  movi v16.4s, #0\n";
    out_ << "  movi v19.4s, #0\n";
    out_ << "  mov x15, x10\n";
    out_ << "  mov x16, x11\n";
    out_ << "  mov w7, w12\n";
    out_ << "  cbz w7, " << block8Store << '\n';
    out_ << block8Rows << ":\n";
    out_ << "  ldr w6, [x16], #4\n";
    out_ << "  ldp q17, q20, [x15]\n";
    out_ << "  dup v18.4s, w6\n";
    out_ << "  add x15, x15, x14\n";
    out_ << "  mla v16.4s, v17.4s, v18.4s\n";
    out_ << "  mla v19.4s, v20.4s, v18.4s\n";
    out_ << "  subs w7, w7, #1\n";
    out_ << "  b.ne " << block8Rows << '\n';
    out_ << block8Store << ":\n";
    out_ << "  stp q16, q19, [x9], #32\n";
    out_ << "  add x10, x10, #32\n";
    out_ << "  sub w13, w13, #8\n";
    out_ << "  cmp w13, #8\n";
    out_ << "  b.ge " << block8 << '\n';

    out_ << block4 << ":\n";
    out_ << "  cmp w13, #4\n";
    out_ << "  b.lt " << scalar << '\n';
    out_ << "  movi v16.4s, #0\n";
    out_ << "  mov x15, x10\n";
    out_ << "  mov x16, x11\n";
    out_ << "  mov w7, w12\n";
    out_ << "  cbz w7, " << block4Store << '\n';
    out_ << block4Rows << ":\n";
    out_ << "  ldr w6, [x16], #4\n";
    out_ << "  ldr q17, [x15]\n";
    out_ << "  dup v18.4s, w6\n";
    out_ << "  add x15, x15, x14\n";
    out_ << "  mla v16.4s, v17.4s, v18.4s\n";
    out_ << "  subs w7, w7, #1\n";
    out_ << "  b.ne " << block4Rows << '\n';
    out_ << block4Store << ":\n";
    out_ << "  str q16, [x9], #16\n";
    out_ << "  add x10, x10, #16\n";
    out_ << "  sub w13, w13, #4\n";

    out_ << scalar << ":\n";
    out_ << "  cbz w13, " << done << '\n';
    out_ << "  mov w6, wzr\n";
    out_ << "  mov x15, x10\n";
    out_ << "  mov x16, x11\n";
    out_ << "  mov w7, w12\n";
    out_ << "  cbz w7, " << scalarStore << '\n';
    out_ << scalarRows << ":\n";
    out_ << "  ldr w5, [x16], #4\n";
    out_ << "  ldr w4, [x15]\n";
    out_ << "  add x15, x15, x14\n";
    out_ << "  madd w6, w4, w5, w6\n";
    out_ << "  subs w7, w7, #1\n";
    out_ << "  b.ne " << scalarRows << '\n';
    out_ << scalarStore << ":\n";
    out_ << "  str w6, [x9], #4\n";
    out_ << "  add x10, x10, #4\n";
    out_ << "  subs w13, w13, #1\n";
    out_ << "  b.ne " << scalar << '\n';
    out_ << done << ":\n";
    std::string destination = definitionRegister(instruction.definition);
    moveRegister(destination, "w17", MachineValueClass::Gpr32);
    commitDefinition(instruction.definition, destination);
  }

  void emitVectorDotRowA53(const MachineInstruction& instruction) {
    moveRegister("x9", readOperand(instruction.operands.at(0), 0),
                 MachineValueClass::Gpr64);
    moveRegister("x10", readOperand(instruction.operands.at(1), 1),
                 MachineValueClass::Gpr64);
    moveRegister("x11", readOperand(instruction.operands.at(2), 2),
                 MachineValueClass::Gpr64);
    moveRegister("w12", readOperand(instruction.operands.at(3), 3),
                 MachineValueClass::Gpr32);
    moveRegister("w13", readOperand(instruction.operands.at(4), 4),
                 MachineValueClass::Gpr32);
    moveRegister("w14", readOperand(instruction.operands.at(5), 5),
                 MachineValueClass::Gpr32);

    std::string zeroTemp = localLabel("dot_row_a53_zero");
    std::string rows8 = localLabel("dot_row_a53_rows8");
    std::string rows8Block16 = localLabel("dot_row_a53_rows8_block16");
    std::string rows = localLabel("dot_row_a53_rows");
    std::string block8 = localLabel("dot_row_a53_block8");
    std::string block4 = localLabel("dot_row_a53_block4");
    std::string scalar = localLabel("dot_row_a53_scalar");
    std::string nextRow = localLabel("dot_row_a53_next_row");
    std::string copy = localLabel("dot_row_a53_copy");
    std::string copy8 = localLabel("dot_row_a53_copy8");
    std::string copy4 = localLabel("dot_row_a53_copy4");
    std::string copyScalar = localLabel("dot_row_a53_copy_scalar");
    std::string restore = localLabel("dot_row_a53_restore");
    std::string done = localLabel("dot_row_a53_done");

    out_ << "  mov w17, w13\n";
    out_ << "  cmp w13, #0\n";
    out_ << "  b.le " << done << '\n';
    out_ << "  sxtw x2, w14\n";
    out_ << "  lsl x2, x2, #2\n";
    out_ << "  sxtw x14, w13\n";
    out_ << "  lsl x14, x14, #2\n";
    out_ << "  add x14, x14, #15\n";
    out_ << "  and x14, x14, #-16\n";
    out_ << "  sub sp, sp, x14\n";

    out_ << "  movi v16.4s, #0\n";
    out_ << "  mov x15, sp\n";
    out_ << "  mov x16, x14\n";
    out_ << zeroTemp << ":\n";
    out_ << "  str q16, [x15], #16\n";
    out_ << "  subs x16, x16, #16\n";
    out_ << "  b.ne " << zeroTemp << '\n';

    out_ << "  mov x15, x10\n";
    out_ << "  mov x16, x11\n";
    out_ << "  mov w7, w12\n";
    out_ << "  cmp w7, #0\n";
    out_ << "  b.le " << copy << '\n';
    out_ << "  cmp w7, #8\n";
    out_ << "  b.lt " << rows << '\n';
    out_ << "  tst w13, #15\n";
    out_ << "  b.ne " << rows << '\n';

    // Four independent accumulators cover 16 columns. This keeps dependent MLA
    // operations far enough apart for the in-order A53 and halves coefficient
    // setup relative to two separate eight-column blocks.
    out_ << rows8 << ":\n";
    out_ << "  ldp w10, w11, [x16], #8\n";
    out_ << "  dup v20.4s, w10\n";
    out_ << "  dup v21.4s, w11\n";
    out_ << "  ldp w10, w11, [x16], #8\n";
    out_ << "  dup v22.4s, w10\n";
    out_ << "  dup v23.4s, w11\n";
    out_ << "  ldp w10, w11, [x16], #8\n";
    out_ << "  dup v24.4s, w10\n";
    out_ << "  dup v25.4s, w11\n";
    out_ << "  ldp w10, w11, [x16], #8\n";
    out_ << "  dup v26.4s, w10\n";
    out_ << "  dup v27.4s, w11\n";
    out_ << "  mov x0, sp\n";
    out_ << "  mov x1, x15\n";
    out_ << "  add x3, x1, x2\n";
    out_ << "  add x4, x3, x2\n";
    out_ << "  add x5, x4, x2\n";
    out_ << "  add x6, x5, x2\n";
    out_ << "  add x8, x6, x2\n";
    out_ << "  add x11, x8, x2\n";
    out_ << "  add x12, x11, x2\n";
    out_ << "  mov w10, w13\n";
    out_ << rows8Block16 << ":\n";
    out_ << "  ldp q16, q17, [x0]\n";
    out_ << "  ldp q18, q19, [x0, #32]\n";
    const std::array<const char*, 8> rowPointers = {
        "x1", "x3", "x4", "x5", "x6", "x8", "x11", "x12"};
    for (std::size_t row = 0; row < rowPointers.size(); ++row) {
      out_ << "  ldr q28, [" << rowPointers[row] << "], #16\n";
      out_ << "  ldr q29, [" << rowPointers[row] << "], #16\n";
      out_ << "  mla v16.4s, v28.4s, v" << (20 + row) << ".4s\n";
      out_ << "  ldr q28, [" << rowPointers[row] << "], #16\n";
      out_ << "  mla v17.4s, v29.4s, v" << (20 + row) << ".4s\n";
      out_ << "  ldr q29, [" << rowPointers[row] << "], #16\n";
      out_ << "  mla v18.4s, v28.4s, v" << (20 + row) << ".4s\n";
      out_ << "  mla v19.4s, v29.4s, v" << (20 + row) << ".4s\n";
    }
    out_ << "  sub w10, w10, #16\n";
    out_ << "  stp q16, q17, [x0]\n";
    out_ << "  stp q18, q19, [x0, #32]\n";
    out_ << "  add x0, x0, #64\n";
    out_ << "  cbnz w10, " << rows8Block16 << '\n';
    out_ << "  add x15, x15, x2, lsl #3\n";
    out_ << "  sub w7, w7, #8\n";
    out_ << "  cmp w7, #8\n";
    out_ << "  b.ge " << rows8 << '\n';
    out_ << "  cbz w7, " << copy << '\n';

    out_ << rows << ":\n";
    out_ << "  ldr w6, [x16], #4\n";
    out_ << "  dup v18.4s, w6\n";
    out_ << "  mov x0, sp\n";
    out_ << "  mov x1, x15\n";
    out_ << "  mov w5, w13\n";
    out_ << "  cmp w5, #8\n";
    out_ << "  b.lt " << block4 << '\n';
    out_ << block8 << ":\n";
    out_ << "  ldp q16, q17, [x0]\n";
    out_ << "  ldp q19, q20, [x1], #32\n";
    out_ << "  mla v16.4s, v19.4s, v18.4s\n";
    out_ << "  mla v17.4s, v20.4s, v18.4s\n";
    out_ << "  stp q16, q17, [x0], #32\n";
    out_ << "  sub w5, w5, #8\n";
    out_ << "  cmp w5, #8\n";
    out_ << "  b.ge " << block8 << '\n';
    out_ << block4 << ":\n";
    out_ << "  cmp w5, #4\n";
    out_ << "  b.lt " << scalar << '\n';
    out_ << "  ldr q16, [x0]\n";
    out_ << "  ldr q19, [x1], #16\n";
    out_ << "  mla v16.4s, v19.4s, v18.4s\n";
    out_ << "  str q16, [x0], #16\n";
    out_ << "  sub w5, w5, #4\n";
    out_ << scalar << ":\n";
    out_ << "  cbz w5, " << nextRow << '\n';
    out_ << "  ldr w4, [x0]\n";
    out_ << "  ldr w3, [x1], #4\n";
    out_ << "  madd w4, w3, w6, w4\n";
    out_ << "  str w4, [x0], #4\n";
    out_ << "  subs w5, w5, #1\n";
    out_ << "  b.ne " << scalar << '\n';
    out_ << nextRow << ":\n";
    out_ << "  add x15, x15, x2\n";
    out_ << "  subs w7, w7, #1\n";
    out_ << "  b.ne " << rows << '\n';

    out_ << copy << ":\n";
    out_ << "  mov x0, sp\n";
    out_ << "  mov x1, x9\n";
    out_ << "  mov w5, w13\n";
    out_ << "  cmp w5, #8\n";
    out_ << "  b.lt " << copy4 << '\n';
    out_ << copy8 << ":\n";
    out_ << "  ldp q16, q17, [x0], #32\n";
    out_ << "  stp q16, q17, [x1], #32\n";
    out_ << "  sub w5, w5, #8\n";
    out_ << "  cmp w5, #8\n";
    out_ << "  b.ge " << copy8 << '\n';
    out_ << copy4 << ":\n";
    out_ << "  cmp w5, #4\n";
    out_ << "  b.lt " << copyScalar << '\n';
    out_ << "  ldr q16, [x0], #16\n";
    out_ << "  str q16, [x1], #16\n";
    out_ << "  sub w5, w5, #4\n";
    out_ << copyScalar << ":\n";
    out_ << "  cbz w5, " << restore << '\n';
    out_ << "  ldr w4, [x0], #4\n";
    out_ << "  str w4, [x1], #4\n";
    out_ << "  subs w5, w5, #1\n";
    out_ << "  b.ne " << copyScalar << '\n';
    out_ << restore << ":\n";
    out_ << "  add sp, sp, x14\n";
    out_ << done << ":\n";
    std::string destination = definitionRegister(instruction.definition);
    moveRegister(destination, "w17", MachineValueClass::Gpr32);
    commitDefinition(instruction.definition, destination);
  }

  void emitVectorDotRow(const MachineInstruction& instruction) {
    if (apple()) {
      emitVectorDotRowRegisterBlock(instruction);
    } else {
      emitVectorDotRowA53(instruction);
    }
  }

  void emitVectorDivAdd(const MachineInstruction& instruction) {
    moveRegister("x9", readOperand(instruction.operands.at(0), 0),
                 MachineValueClass::Gpr64);
    moveRegister("s20", readOperand(instruction.operands.at(1), 1),
                 MachineValueClass::Fpr32);
    moveRegister("s21", readOperand(instruction.operands.at(2), 2),
                 MachineValueClass::Fpr32);
    moveRegister("w12", readOperand(instruction.operands.at(3), 3),
                 MachineValueClass::Gpr32);
    std::string zero = localLabel("divadd_zero");
    std::string vectorLoop = localLabel("divadd_vector");
    std::string tail = localLabel("divadd_tail");
    std::string scalar = localLabel("divadd_scalar");
    std::string done = localLabel("divadd_done");
    out_ << "  cmp w12, #0\n";
    out_ << "  b.le " << zero << '\n';
    out_ << "  mov w17, w12\n";
    out_ << "  dup v18.4s, v20.s[0]\n";
    out_ << "  dup v19.4s, v21.s[0]\n";
    out_ << "  cmp w12, #4\n";
    out_ << "  b.lt " << tail << '\n';
    out_ << vectorLoop << ":\n";
    out_ << "  ldr q16, [x9]\n";
    out_ << "  fdiv v16.4s, v16.4s, v18.4s\n";
    out_ << "  fadd v16.4s, v16.4s, v19.4s\n";
    out_ << "  str q16, [x9], #16\n";
    out_ << "  sub w12, w12, #4\n";
    out_ << "  cmp w12, #4\n";
    out_ << "  b.ge " << vectorLoop << '\n';
    out_ << tail << ":\n";
    out_ << "  cbz w12, " << done << '\n';
    out_ << scalar << ":\n";
    out_ << "  ldr s18, [x9]\n";
    out_ << "  fdiv s18, s18, s20\n";
    out_ << "  fadd s18, s18, s21\n";
    out_ << "  str s18, [x9], #4\n";
    out_ << "  subs w12, w12, #1\n";
    out_ << "  b.ne " << scalar << '\n';
    out_ << "  b " << done << '\n';
    out_ << zero << ":\n";
    out_ << "  mov w17, wzr\n";
    out_ << done << ":\n";
    std::string destination = definitionRegister(instruction.definition);
    moveRegister(destination, "w17", MachineValueClass::Gpr32);
    commitDefinition(instruction.definition, destination);
  }

  void emitVectorIotaFill(const MachineInstruction& instruction) {
    std::string pointer = readOperand(instruction.operands.at(0), 0);
    std::string count = readOperand(instruction.operands.at(1), 1);
    std::string replacement = readOperand(instruction.operands.at(2), 2);
    std::int64_t period = instruction.operands.at(3).integer;
    if (pointer != "x9") out_ << "  mov x9, " << pointer << '\n';
    if (count != "w10") out_ << "  mov w10, " << count << '\n';
    if (replacement != "w11") out_ << "  mov w11, " << replacement << '\n';

    std::string zero = localLabel("iota_zero");
    std::string tail = localLabel("iota_tail");
    std::string vectorLoop = localLabel("iota_vector_loop");
    std::string tailLoop = localLabel("iota_tail_loop");
    std::string done = localLabel("iota_done");
    out_ << "  cmp w10, #0\n";
    out_ << "  b.le " << zero << '\n';
    out_ << "  mov w12, w10\n";
    out_ << "  mov w13, wzr\n";
    out_ << "  cmp w12, #8\n";
    out_ << "  b.lt " << tail << '\n';
    out_ << "  movi v16.4s, #0\n";
    out_ << "  mov w14, #1\n";
    out_ << "  ins v16.s[1], w14\n";
    out_ << "  mov w14, #2\n";
    out_ << "  ins v16.s[2], w14\n";
    out_ << "  mov w14, #3\n";
    out_ << "  ins v16.s[3], w14\n";
    out_ << "  movi v17.4s, #4\n";
    out_ << "  add v17.4s, v16.4s, v17.4s\n";
    emitLoadInteger("w14", static_cast<std::uint32_t>(period - 1), false);
    out_ << "  dup v21.4s, w14\n";
    out_ << "  dup v22.4s, w11\n";
    out_ << "  movi v23.4s, #8\n";
    out_ << vectorLoop << ":\n";
    out_ << "  and v19.16b, v16.16b, v21.16b\n";
    out_ << "  and v20.16b, v17.16b, v21.16b\n";
    out_ << "  cmeq v19.4s, v19.4s, #0\n";
    out_ << "  cmeq v20.4s, v20.4s, #0\n";
    out_ << "  bsl v19.16b, v22.16b, v16.16b\n";
    out_ << "  bsl v20.16b, v22.16b, v17.16b\n";
    out_ << "  stp q19, q20, [x9], #32\n";
    out_ << "  add v16.4s, v16.4s, v23.4s\n";
    out_ << "  add v17.4s, v17.4s, v23.4s\n";
    out_ << "  add w13, w13, #8\n";
    out_ << "  sub w12, w12, #8\n";
    out_ << "  cmp w12, #8\n";
    out_ << "  b.ge " << vectorLoop << '\n';
    out_ << tail << ":\n";
    out_ << "  cbz w12, " << done << '\n';
    emitLoadInteger("w14", static_cast<std::uint32_t>(period - 1), false);
    out_ << tailLoop << ":\n";
    out_ << "  tst w13, w14\n";
    out_ << "  csel w15, w11, w13, eq\n";
    out_ << "  str w15, [x9], #4\n";
    out_ << "  add w13, w13, #1\n";
    out_ << "  subs w12, w12, #1\n";
    out_ << "  b.ne " << tailLoop << '\n';
    out_ << "  b " << done << '\n';
    out_ << zero << ":\n";
    out_ << "  mov w13, wzr\n";
    out_ << done << ":\n";
    std::string destination = definitionRegister(instruction.definition);
    moveRegister(destination, "w13", MachineValueClass::Gpr32);
    commitDefinition(instruction.definition, destination);
  }

  void emitRepeatDivRemPow2(const MachineInstruction& instruction) {
    std::string value = readOperand(instruction.operands.at(0), 0);
    if (value != "w9") out_ << "  mov w9, " << value << '\n';
    std::string count = readOperand(instruction.operands.at(1), 1);
    if (count != "w10") out_ << "  mov w10, " << count << '\n';
    int shift = static_cast<int>(instruction.immediate);
    int zeroThreshold = (32 + shift - 1) / shift;
    std::uint32_t remainderMask = (1U << shift) - 1U;
    std::string quotientReady = localLabel("repeat_div_quotient");
    std::string zero = localLabel("repeat_div_zero");
    std::string done = localLabel("repeat_div_done");

    out_ << "  cmp w10, #0\n";
    out_ << "  b.le " << quotientReady << '\n';
    out_ << "  cmp w10, #" << zeroThreshold << '\n';
    out_ << "  b.ge " << zero << '\n';
    emitLoadInteger("w11", static_cast<std::uint32_t>(shift), false);
    out_ << "  mul w10, w10, w11\n";
    out_ << "  asr w11, w9, #31\n";
    emitLoadInteger("w12", 0xffffffffU, false);
    out_ << "  lsl w12, w12, w10\n";
    out_ << "  mvn w12, w12\n";
    out_ << "  and w11, w11, w12\n";
    out_ << "  add w9, w9, w11\n";
    out_ << "  asr w9, w9, w10\n";
    out_ << quotientReady << ":\n";
    emitLoadInteger("w12", remainderMask, false);
    out_ << "  asr w11, w9, #31\n";
    out_ << "  and w11, w11, w12\n";
    out_ << "  add w9, w9, w11\n";
    out_ << "  and w9, w9, w12\n";
    out_ << "  sub w9, w9, w11\n";
    out_ << "  b " << done << '\n';
    out_ << zero << ":\n";
    out_ << "  mov w9, wzr\n";
    out_ << done << ":\n";
    std::string destination = definitionRegister(instruction.definition);
    moveRegister(destination, "w9", MachineValueClass::Gpr32);
    commitDefinition(instruction.definition, destination);
  }

  void emitCountTrailingZeros(const MachineInstruction& instruction) {
    std::string source = readOperand(instruction.operands.at(0), 0);
    std::string destination = definitionRegister(instruction.definition);
    out_ << "  rbit " << destination << ", " << source << '\n';
    out_ << "  clz " << destination << ", " << destination << '\n';
    commitDefinition(instruction.definition, destination);
  }

  void emitInstruction(const MachineInstruction& instruction) {
    switch (instruction.opcode) {
      case MachineOpcode::Copy: {
        std::string source = readOperand(instruction.operands.front(), 0);
        std::string destination = definitionRegister(instruction.definition);
        MachineValueClass cls =
            function_.virtualRegisters.at(static_cast<std::size_t>(instruction.definition));
        moveRegister(destination, source, cls);
        commitDefinition(instruction.definition, destination);
        return;
      }
      case MachineOpcode::ParameterRegister: {
        MachineValueClass cls =
            function_.virtualRegisters.at(static_cast<std::size_t>(instruction.definition));
        if (function_.callerSavedAllocation) {
          std::string source = abiScratchName(cls, instruction.abiRegister);
          const MachineRegisterLocation& location = function_.allocation.at(
              static_cast<std::size_t>(instruction.definition));
          if (location.spilled) {
            commitDefinition(instruction.definition, source);
          } else {
            moveRegister(physicalName(instruction.definition), source, cls);
          }
        } else {
          std::string destination = definitionRegister(instruction.definition);
          std::string source = isGpr(cls) ? gprName(instruction.abiRegister, cls)
                                          : fprName(instruction.abiRegister, cls);
          moveRegister(destination, source, cls);
          commitDefinition(instruction.definition, destination);
        }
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
      case MachineOpcode::VectorConditionalDotI32:
        emitVectorConditionalDot(instruction);
        return;
      case MachineOpcode::VectorConditionalDotRowI32:
        emitVectorConditionalDotRow(instruction);
        return;
      case MachineOpcode::VectorDotRowI32:
        emitVectorDotRow(instruction);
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
      case MachineOpcode::RepeatDivRemPow2:
        emitRepeatDivRemPow2(instruction);
        return;
      case MachineOpcode::CountTrailingZeros32:
        emitCountTrailingZeros(instruction);
        return;
      case MachineOpcode::ParallelFor:
        emitParallelFor(instruction);
        return;
      case MachineOpcode::FrameAddress: {
        const MachineStackObject& object = function_.stackObjects.at(
            static_cast<std::size_t>(instruction.address.base.stackObject));
        std::string destination = definitionRegister(instruction.definition);
        emitAddOffset(destination, "sp", static_cast<std::int64_t>(object.offset) +
                                             instruction.address.offset);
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
        std::string addend = readOperand(instruction.operands.at(2), 3);
        std::string destination = definitionRegister(instruction.definition);
        out_ << "  madd " << destination << ", " << lhs << ", " << rhs << ", " << addend
             << '\n';
        commitDefinition(instruction.definition, destination);
        return;
      }
      case MachineOpcode::MulSub32: {
        std::string lhs = readOperand(instruction.operands.at(0), 0);
        std::string rhs = readOperand(instruction.operands.at(1), 1);
        std::string minuend = readOperand(instruction.operands.at(2), 3);
        std::string destination = definitionRegister(instruction.definition);
        out_ << "  msub " << destination << ", " << lhs << ", " << rhs << ", " << minuend
             << '\n';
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
          out_ << "  asr w14, " << dividend << ", #" << exactLog2(absolute) << '\n';
          if (divisor < 0) out_ << "  neg w14, w14\n";
          moveRegister(destination, "w14", MachineValueClass::Gpr32);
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
        out_ << "  mov x14, #1\n";
        out_ << "  lsl x14, x14, #32\n";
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
      case MachineOpcode::ShiftRightArithmetic32: {
        emitBinary(instruction, "asr");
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
            out_ << "  cmp " << lhs << ", #0\n";
            if (absolute == 2) {
              out_ << "  and " << destination << ", " << lhs << ", #1\n";
            } else {
              out_ << "  cneg " << destination << ", " << lhs << ", lt\n";
              out_ << "  and " << destination << ", " << destination << ", #" << mask
                   << '\n';
            }
            out_ << "  cneg " << destination << ", " << destination << ", lt\n";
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
      case MachineOpcode::Mul64:
        return emitBinary(instruction, "mul");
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
            out_ << "  cmp " << lhs << ", #0\n";
            out_ << "  cneg " << destination << ", " << lhs << ", lt\n";
            out_ << "  and " << destination << ", " << destination << ", #"
                 << (absolute - 1U) << '\n';
            out_ << "  cneg " << destination << ", " << destination << ", lt\n";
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
      case MachineOpcode::Call:
        return emitCall(instruction);
    }
  }

  void emitTerminator(const MachineTerminator& terminator, int blockId) {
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
        std::string rhs = !terminator.floatingCompare &&
                                  rhsOperand.kind == MachineOperandKind::IntegerImmediate &&
                                  rhsOperand.integer >= 0 && rhsOperand.integer <= 4095
                              ? "#" + std::to_string(rhsOperand.integer)
                              : readOperand(rhsOperand, 1);
        out_ << "  " << (terminator.floatingCompare ? "fcmp " : "cmp ") << lhs << ", "
             << rhs << '\n';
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
          std::string source = readOperand(terminator.returnValue, 0);
          std::string destination = isGpr(cls) ? gprName(0, cls) : fprName(0, cls);
          moveRegister(destination, source, cls);
        }
        out_ << "  b " << epilogueLabel() << '\n';
        return;
      case MachineTerminatorKind::Unreachable:
        out_ << "  brk #0\n";
        return;
    }
  }

  void emitPrologue() {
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
    if (function_.callerSavedAllocation) {
      bool gprParameters[8] = {};
      bool fprParameters[8] = {};
      for (const MachineBlock& block : function_.blocks) {
        for (const MachineInstruction& instruction : block.instructions) {
          if (instruction.opcode != MachineOpcode::ParameterRegister) continue;
          MachineValueClass cls = function_.virtualRegisters.at(
              static_cast<std::size_t>(instruction.definition));
          (isGpr(cls) ? gprParameters : fprParameters)[instruction.abiRegister] = true;
        }
      }
      for (int abi = 0; abi < 8; ++abi) {
        if (gprParameters[abi]) {
          out_ << "  mov " << abiScratchName(MachineValueClass::Gpr64, abi) << ", x" << abi
               << '\n';
        }
        if (fprParameters[abi]) {
          out_ << "  fmov " << abiScratchName(MachineValueClass::Fpr64, abi) << ", d" << abi
               << '\n';
        }
      }
    }
  }

  void emitEpilogue() {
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
};

std::string escapedAssemblyString(const std::string& bytes) {
  std::ostringstream out;
  std::size_t end = !bytes.empty() && bytes.back() == '\0' ? bytes.size() - 1 : bytes.size();
  for (std::size_t i = 0; i < end; ++i) {
    unsigned char ch = static_cast<unsigned char>(bytes[i]);
    if (ch >= 32 && ch <= 126 && ch != '"' && ch != '\\') {
      out << static_cast<char>(ch);
    } else if (ch == '"' || ch == '\\') {
      out << '\\' << static_cast<char>(ch);
    } else {
      out << '\\' << std::oct << std::setw(3) << std::setfill('0') << static_cast<int>(ch)
          << std::dec;
    }
  }
  return out.str();
}

std::string moduleDataSymbol(const MachineModule& module, const std::string& name) {
  std::string raw = !name.empty() && name.front() == '@' ? name.substr(1) : name;
  if (raw.rfind(".str.", 0) == 0) {
    return module.target == AArch64Target::AppleSilicon
               ? "L_str_" + sanitize(raw.substr(5))
               : ".L.str." + sanitize(raw.substr(5));
  }
  return module.target == AArch64Target::AppleSilicon ? "_" + raw : raw;
}

void emitModuleAddress(std::ostream& out, const MachineModule& module,
                       const std::string& destination, const std::string& name) {
  std::string symbol = moduleDataSymbol(module, name);
  if (module.target == AArch64Target::AppleSilicon) {
    out << "  adrp " << destination << ", " << symbol << "@PAGE\n";
    out << "  add " << destination << ", " << destination << ", " << symbol
        << "@PAGEOFF\n";
  } else {
    out << "  adrp " << destination << ", " << symbol << '\n';
    out << "  add " << destination << ", " << destination << ", :lo12:" << symbol
        << '\n';
  }
}

void writeParallelRuntime(std::ostream& out, const MachineModule& module) {
  if (module.parallelRegions.empty()) return;
  bool apple = module.target == AArch64Target::AppleSilicon;
  std::string dispatch = moduleDataSymbol(module, "__macrohard_parallel_dispatch");
  std::string worker = moduleDataSymbol(module, "__macrohard_parallel_pool_worker");
  std::string pool = "__macrohard_parallel_pool";
  std::string wait = (apple ? "L" : ".L") + std::string("mc_parallel_pool_wait");
  std::string run = (apple ? "L" : ".L") + std::string("mc_parallel_pool_run");
  std::string retry = (apple ? "L" : ".L") + std::string("mc_parallel_pool_retry");
  std::string initialized =
      (apple ? "L" : ".L") + std::string("mc_parallel_pool_initialized");
  std::string dispatchTask =
      (apple ? "L" : ".L") + std::string("mc_parallel_pool_dispatch");
  std::string waitDone =
      (apple ? "L" : ".L") + std::string("mc_parallel_pool_wait_done");

  out << (apple ? ".globl " : ".global ") << worker << '\n';
  if (!apple) out << ".type " << worker << ", %function\n";
  out << ".p2align 2\n" << worker << ":\n";
  out << "  stp x19, x20, [sp, #-64]!\n";
  out << "  stp x21, x22, [sp, #16]\n";
  out << "  stp x23, x24, [sp, #32]\n";
  out << "  str x30, [sp, #48]\n";
  out << "  mov x19, x0\n";
  emitModuleAddress(out, module, "x21", pool);
  out << "  add x22, x21, #4\n";
  out << "  add x23, x21, #8\n";
  out << "  mov w20, wzr\n";
  out << "  mov w24, wzr\n";
  out << wait << ":\n";
  out << "  ldar w9, [x22]\n";
  out << "  cmp w9, w20\n";
  out << "  b.ne " << run << '\n';
  out << "  add w24, w24, #1\n";
  out << "  cmp w24, #64\n";
  out << "  b.lt " << wait << '\n';
  out << "  mov w24, wzr\n";
  out << "  bl " << moduleDataSymbol(module, "sched_yield") << '\n';
  out << "  b " << wait << '\n';
  out << run << ":\n";
  out << "  mov w20, w9\n";
  out << "  add x9, x21, #24\n";
  out << "  ldar x9, [x9]\n";
  out << "  mov x0, x19\n";
  out << "  blr x9\n";
  out << retry << ":\n";
  out << "  ldaxr w9, [x23]\n";
  out << "  add w9, w9, #1\n";
  out << "  stlxr w10, w9, [x23]\n";
  out << "  cbnz w10, " << retry << '\n';
  out << "  b " << wait << '\n';
  if (!apple) out << ".size " << worker << ", .-" << worker << '\n';
  out << '\n';

  out << (apple ? ".globl " : ".global ") << dispatch << '\n';
  if (!apple) out << ".type " << dispatch << ", %function\n";
  out << ".p2align 2\n" << dispatch << ":\n";
  out << "  stp x19, x20, [sp, #-64]!\n";
  out << "  stp x21, x22, [sp, #16]\n";
  out << "  stp x23, x24, [sp, #32]\n";
  out << "  stp x25, x30, [sp, #48]\n";
  out << "  mov x19, x0\n";
  emitModuleAddress(out, module, "x20", pool);
  out << "  ldar w9, [x20]\n";
  out << "  cbnz w9, " << initialized << '\n';
  out << "  mov w21, wzr\n";
  out << "  mov w22, wzr\n";
  for (int tid = 1; tid < 4; ++tid) {
    std::string failed = (apple ? "L" : ".L") + std::string("mc_parallel_create_failed_") +
                         std::to_string(tid);
    out << "  add x0, x20, #" << 32 + (tid - 1) * 8 << '\n';
    out << "  mov x1, #0\n";
    emitModuleAddress(out, module, "x2", "__macrohard_parallel_pool_worker");
    out << "  mov x3, #" << tid << '\n';
    out << "  bl " << moduleDataSymbol(module, "pthread_create") << '\n';
    out << "  cbnz w0, " << failed << '\n';
    out << "  add w21, w21, #1\n";
    out << "  orr w22, w22, #" << (1 << tid) << '\n';
    out << "  ldr x0, [x20, #" << 32 + (tid - 1) * 8 << "]\n";
    out << "  bl " << moduleDataSymbol(module, "pthread_detach") << '\n';
    out << failed << ":\n";
  }
  out << "  str w21, [x20, #12]\n";
  out << "  str w22, [x20, #16]\n";
  out << "  mov w9, #1\n";
  out << "  stlr w9, [x20]\n";
  out << initialized << ":\n";
  out << "  add x9, x20, #24\n";
  out << "  stlr x19, [x9]\n";
  out << "  str wzr, [x20, #8]\n";
  out << "  dmb ish\n";
  out << "  ldr w9, [x20, #4]\n";
  out << "  add w9, w9, #1\n";
  out << "  add x10, x20, #4\n";
  out << "  stlr w9, [x10]\n";
  out << "  mov x0, #0\n";
  out << "  blr x19\n";
  out << "  ldr w22, [x20, #16]\n";
  for (int tid = 1; tid < 4; ++tid) {
    std::string present = (apple ? "L" : ".L") + std::string("mc_parallel_present_") +
                          std::to_string(tid);
    out << "  tbnz w22, #" << tid << ", " << present << '\n';
    out << "  mov x0, #" << tid << '\n';
    out << "  blr x19\n";
    out << present << ":\n";
  }
  out << waitDone << ":\n";
  out << "  add x9, x20, #8\n";
  out << "  ldar w10, [x9]\n";
  out << "  ldr w11, [x20, #12]\n";
  out << "  cmp w10, w11\n";
  out << "  b.ge " << dispatchTask << '\n';
  out << "  bl " << moduleDataSymbol(module, "sched_yield") << '\n';
  out << "  b " << waitDone << '\n';
  out << dispatchTask << ":\n";
  out << "  ldp x25, x30, [sp, #48]\n";
  out << "  ldp x23, x24, [sp, #32]\n";
  out << "  ldp x21, x22, [sp, #16]\n";
  out << "  ldp x19, x20, [sp], #64\n";
  out << "  ret\n";
  if (!apple) out << ".size " << dispatch << ", .-" << dispatch << '\n';
  out << '\n';
}

void writeParallelThunks(std::ostream& out, const MachineModule& module) {
  bool apple = module.target == AArch64Target::AppleSilicon;
  for (const MachineParallelRegion& region : module.parallelRegions) {
    const ParallelLayout layout = parallelLayout(region);
    std::string thunk = moduleDataSymbol(module, parallelThunkName(region));
    std::string worker = moduleDataSymbol(module, region.worker);
    std::string full = (apple ? "L" : ".L") + sanitize(region.name) + "_parallel_full";
    std::string args = (apple ? "L" : ".L") + sanitize(region.name) + "_parallel_args";
    out << (apple ? ".globl " : ".global ") << thunk << '\n';
    if (!apple) out << ".type " << thunk << ", %function\n";
    out << ".p2align 2\n" << thunk << ":\n";
    out << "  stp x19, x30, [sp, #-16]!\n";
    out << "  mov x19, x0\n";
    emitModuleAddress(out, module, "x9", parallelContextName(region));
    out << "  ldr w10, [x9]\n";
    out << "  ldr w11, [x9, #8]\n";
    out << "  cmp x19, #4\n";
    out << "  b.eq " << full << '\n';
    if (region.cyclicStrideCapture >= 0) {
      out << "  add w0, w10, w19\n";
      out << "  mov w1, w11\n";
    } else if (region.strideCapture >= 0) {
      std::size_t strideOffset =
          layout.captureBase + static_cast<std::size_t>(region.strideCapture) * 8;
      out << "  ldr w15, [x9, #" << strideOffset << "]\n";
      out << "  sxtw x15, w15\n";
      out << "  sxtw x10, w10\n";
      out << "  sxtw x11, w11\n";
      out << "  sub x12, x11, x10\n";
      out << "  add x12, x12, x15\n";
      out << "  sub x12, x12, #1\n";
      out << "  sdiv x12, x12, x15\n";
      out << "  mul x13, x12, x19\n";
      out << "  asr x13, x13, #2\n";
      out << "  madd x0, x13, x15, x10\n";
      out << "  add x14, x19, #1\n";
      out << "  mul x13, x12, x14\n";
      out << "  asr x13, x13, #2\n";
      out << "  madd x1, x13, x15, x10\n";
    } else {
      out << "  sub w12, w11, w10\n";
      out << "  sxtw x12, w12\n";
      out << "  mul x13, x12, x19\n";
      out << "  asr x13, x13, #2\n";
      out << "  add w0, w10, w13\n";
      out << "  add x14, x19, #1\n";
      out << "  mul x13, x12, x14\n";
      out << "  asr x13, x13, #2\n";
      out << "  add w1, w10, w13\n";
    }
    out << "  b " << args << '\n';
    out << full << ":\n";
    out << "  mov w0, w10\n";
    out << "  mov w1, w11\n";
    out << args << ":\n";
    int nextGpr = 2;
    int nextFpr = 0;
    int cyclicStrideRegister = -1;
    for (std::size_t index = 0; index < region.captureClasses.size(); ++index) {
      MachineValueClass cls = region.captureClasses[index];
      std::size_t offset = layout.captureBase + index * 8;
      if (isGpr(cls)) {
        if (static_cast<int>(index) == region.cyclicStrideCapture) {
          cyclicStrideRegister = nextGpr;
        }
        out << "  ldr " << (is64Bit(cls) ? "x" : "w") << nextGpr << ", [x9, #" << offset
            << "]\n";
        ++nextGpr;
      } else {
        out << "  ldr " << (is64Bit(cls) ? "d" : "s") << nextFpr << ", [x9, #" << offset
            << "]\n";
        ++nextFpr;
      }
    }
    if (region.cyclicStrideCapture >= 0) {
      if (cyclicStrideRegister < 0) {
        throw std::runtime_error("cyclic parallel stride is not a GPR capture");
      }
      out << "  mov w15, #1\n";
      out << "  cmp x19, #4\n";
      out << "  csel w" << cyclicStrideRegister << ", w15, w"
          << cyclicStrideRegister << ", eq\n";
    }
    out << "  bl " << worker << '\n';
    emitModuleAddress(out, module, "x9", parallelContextName(region));
    out << "  add x9, x9, #" << layout.resultBase << '\n';
    out << "  add x9, x9, x19, lsl #3\n";
    out << "  str w0, [x9]\n";
    out << "  ldp x19, x30, [sp], #16\n";
    out << "  ret\n";
    if (!apple) out << ".size " << thunk << ", .-" << thunk << '\n';
    out << '\n';
  }
}

void writeParallelGlobals(std::ostream& out, const MachineModule& module) {
  bool apple = module.target == AArch64Target::AppleSilicon;
  if (!module.parallelRegions.empty()) {
    std::string pool = moduleDataSymbol(module, "__macrohard_parallel_pool");
    if (apple) {
      out << ".zerofill __DATA,__bss," << pool << ",64,3\n";
    } else {
      out << ".bss\n.p2align 3\n" << pool << ":\n  .zero 64\n";
      out << ".size " << pool << ", 64\n";
    }
  }
  for (const MachineParallelRegion& region : module.parallelRegions) {
    std::string symbol = moduleDataSymbol(module, parallelContextName(region));
    std::size_t size = parallelLayout(region).size;
    if (apple) {
      out << ".zerofill __DATA,__bss," << symbol << ',' << size << ",3\n";
    } else {
      out << ".bss\n.p2align 3\n" << symbol << ":\n";
      out << "  .zero " << size << '\n';
      out << ".size " << symbol << ", " << size << '\n';
    }
  }
}

void writeGlobals(std::ostream& out, const MachineModule& module) {
  bool apple = module.target == AArch64Target::AppleSilicon;
  for (const MachineGlobal& global : module.globals) {
    std::string symbol = moduleDataSymbol(module, global.name);
    std::size_t byteSize = global.elementCount * 4;
    int alignmentPower = byteSize >= 64 ? 6 : 2;
    if (global.zeroInitialized && apple) {
      out << ".globl " << symbol << '\n';
      out << ".zerofill __DATA,__bss," << symbol << ',' << byteSize << ',' << alignmentPower
          << '\n';
      continue;
    }
    out << (global.zeroInitialized ? ".bss\n" : (apple ? ".section __DATA,__data\n" : ".data\n"));
    out << ".globl " << symbol << '\n';
    out << ".p2align " << alignmentPower << '\n' << symbol << ":\n";
    if (global.zeroInitialized) {
      out << "  .zero " << byteSize << '\n';
    }
    std::size_t index = 0;
    while (!global.zeroInitialized && index < global.initializer.size()) {
      if (global.initializer[index] == 0) {
        std::size_t end = index;
        while (end < global.initializer.size() && global.initializer[end] == 0) ++end;
        if (end - index >= 4) {
          out << "  .zero " << (end - index) * 4 << '\n';
          index = end;
          continue;
        }
      }
      out << "  .long " << global.initializer[index++] << '\n';
    }
    if (!apple) {
      out << ".size " << symbol << ", " << byteSize << '\n';
    }
  }
  if (!module.strings.empty()) {
    out << (apple ? ".section __TEXT,__cstring,cstring_literals\n"
                  : ".section .rodata.str1.1,\"aMS\",@progbits,1\n");
  }
  for (const MachineString& string : module.strings) {
    out << moduleDataSymbol(module, string.name) << ":\n";
    out << "  .asciz \"" << escapedAssemblyString(string.bytes) << "\"\n";
  }
}

}  // namespace

void writeAArch64Assembly(std::ostream& out, const MachineModule& module) {
  bool apple = module.target == AArch64Target::AppleSilicon;
  out << "// Generated by MacrohardCompiler's handwritten AArch64 backend\n";
  if (apple) {
    out << ".section __TEXT,__text,regular,pure_instructions\n";
  } else {
    out << ".arch armv8-a\n.cpu cortex-a53\n.text\n";
  }
  for (const MachineFunction& function : module.functions) {
    FunctionEmitter emitter(out, module, function);
    emitter.run();
  }
  writeParallelRuntime(out, module);
  writeParallelThunks(out, module);
  writeGlobals(out, module);
  writeParallelGlobals(out, module);
  if (apple)
    out << ".subsections_via_symbols\n";
  else
    out << ".section .note.GNU-stack,\"\",%progbits\n";
}

}  // namespace mc
