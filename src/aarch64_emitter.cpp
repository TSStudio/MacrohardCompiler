#include "machine_ir.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <iomanip>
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

std::size_t valueSize(MachineValueClass valueClass) {
  return is64Bit(valueClass) ? 8 : 4;
}

std::string sanitize(std::string name) {
  for (char& ch : name) {
    if (!std::isalnum(static_cast<unsigned char>(ch)) && ch != '_') ch = '_';
  }
  return name;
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
      for (const MachineInstruction& instruction : block.instructions) emitInstruction(instruction);
      emitTerminator(block.terminator);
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

  int physicalGpr(int color) const { return 19 + color; }
  int physicalFpr(int color) const { return 8 + color; }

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
      std::string source = readOperand(call.operands[i], 0);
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

  void emitBinary(const MachineInstruction& instruction, const std::string& mnemonic) {
    MachineOperand lhsOperand = instruction.operands.at(0);
    MachineOperand rhsOperand = instruction.operands.at(1);
    MachineValueClass cls =
        function_.virtualRegisters.at(static_cast<std::size_t>(instruction.definition));
    std::string destination = definitionRegister(instruction.definition);

    if ((mnemonic == "add" || mnemonic == "sub") &&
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

  void emitCompare(const MachineInstruction& instruction, bool floating) {
    std::string lhs = readOperand(instruction.operands.at(0), 0);
    std::string rhs = readOperand(instruction.operands.at(1), 1);
    out_ << "  " << (floating ? "fcmp " : "cmp ") << lhs << ", " << rhs << '\n';
    std::string destination = definitionRegister(instruction.definition);
    out_ << "  cset " << destination << ", "
         << (floating ? floatCondition(instruction.predicate)
                      : intCondition(instruction.predicate))
         << '\n';
    commitDefinition(instruction.definition, destination);
  }

  void emitLoadStore(const MachineInstruction& instruction, bool load, bool floating,
                     bool wide) {
    MachineValueClass cls = floating ? (wide ? MachineValueClass::Fpr64 : MachineValueClass::Fpr32)
                                     : (wide ? MachineValueClass::Gpr64 : MachineValueClass::Gpr32);
    MemoryReference reference = memoryReference(instruction.address, wide ? 8 : 4);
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
        std::string source = isGpr(cls) ? gprName(instruction.abiRegister, cls)
                                        : fprName(instruction.abiRegister, cls);
        std::string destination = definitionRegister(instruction.definition);
        moveRegister(destination, source, cls);
        commitDefinition(instruction.definition, destination);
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
      case MachineOpcode::SignedDiv32:
        return emitBinary(instruction, "sdiv");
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
      case MachineOpcode::SignedRem32: {
        std::string lhs = readOperand(instruction.operands.at(0), 0);
        std::string rhs = readOperand(instruction.operands.at(1), 1);
        std::string destination = definitionRegister(instruction.definition);
        out_ << "  sdiv w15, " << lhs << ", " << rhs << '\n';
        out_ << "  msub " << destination << ", w15, " << rhs << ", " << lhs << '\n';
        commitDefinition(instruction.definition, destination);
        return;
      }
      case MachineOpcode::Add64:
        return emitBinary(instruction, "add");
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

  void emitTerminator(const MachineTerminator& terminator) {
    switch (terminator.kind) {
      case MachineTerminatorKind::Branch:
        out_ << "  b " << blockLabel(terminator.target) << '\n';
        return;
      case MachineTerminatorKind::CondBranch: {
        std::string condition = readOperand(terminator.condition, 0);
        std::string falseDispatch = localLabel("cond_false");
        out_ << "  cbz " << condition << ", " << falseDispatch << '\n';
        out_ << "  b " << blockLabel(terminator.trueTarget) << '\n';
        out_ << falseDispatch << ":\n";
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
    out_ << "  stp x29, x30, [sp, #-16]!\n";
    out_ << "  mov x29, sp\n";
    emitStackAdjust(true, function_.frameSize);
    for (std::size_t i = 0; i < function_.usedGprColors.size(); ++i) {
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
    for (std::size_t i = 0; i < function_.usedFprColors.size(); ++i) {
      std::size_t offset = function_.fprSaveOffsets[i];
      if (offset <= 32760 && offset % 8 == 0) {
        out_ << "  str d" << physicalFpr(function_.usedFprColors[i]) << ", [sp, #" << offset
             << "]\n";
      } else {
        emitAddOffset("x17", "sp", static_cast<std::int64_t>(offset));
        out_ << "  str d" << physicalFpr(function_.usedFprColors[i]) << ", [x17]\n";
      }
    }
  }

  void emitEpilogue() {
    for (std::size_t i = function_.usedFprColors.size(); i-- > 0;) {
      std::size_t offset = function_.fprSaveOffsets[i];
      if (offset <= 32760 && offset % 8 == 0) {
        out_ << "  ldr d" << physicalFpr(function_.usedFprColors[i]) << ", [sp, #" << offset
             << "]\n";
      } else {
        emitAddOffset("x17", "sp", static_cast<std::int64_t>(offset));
        out_ << "  ldr d" << physicalFpr(function_.usedFprColors[i]) << ", [x17]\n";
      }
    }
    for (std::size_t i = function_.usedGprColors.size(); i-- > 0;) {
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
    out_ << "  ldp x29, x30, [sp], #16\n";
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

void writeGlobals(std::ostream& out, const MachineModule& module) {
  bool apple = module.target == AArch64Target::AppleSilicon;
  for (const MachineGlobal& global : module.globals) {
    std::string symbol = moduleDataSymbol(module, global.name);
    std::size_t byteSize = global.elementCount * 4;
    if (global.zeroInitialized && apple) {
      out << ".globl " << symbol << '\n';
      out << ".zerofill __DATA,__bss," << symbol << ',' << byteSize << ",2\n";
      continue;
    }
    out << (global.zeroInitialized ? ".bss\n" : (apple ? ".section __DATA,__data\n" : ".data\n"));
    out << ".globl " << symbol << '\n';
    out << ".p2align 2\n" << symbol << ":\n";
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
  writeGlobals(out, module);
  if (apple)
    out << ".subsections_via_symbols\n";
  else
    out << ".section .note.GNU-stack,\"\",%progbits\n";
}

}  // namespace mc
