#include "aarch64_emitter_internal.h"

#include <stdexcept>
#include <utility>

namespace mc::aarch64_detail {

FunctionEmitter::FunctionEmitter(std::ostream& out, const MachineModule& module,
                const MachineFunction& function)
    : out_(out), module_(module), function_(function) {}

void FunctionEmitter::run() {
  std::string symbol = externalSymbol(function_.name);
  if (apple()) {
    out_ << ".globl " << symbol << '\n';
  } else {
    out_ << ".global " << symbol << '\n';
    out_ << ".type " << symbol << ", %function\n";
  }
  out_ << ".p2align 2\n"
       << symbol << ":\n";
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

bool FunctionEmitter::apple() const { return module_.target == AArch64Target::AppleSilicon; }

bool FunctionEmitter::omitFrameRecord() const {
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

bool FunctionEmitter::needsLongConditionalBranches() const { return function_.blocks.size() > 2048; }

const MachineParallelRegion& FunctionEmitter::parallelRegion(const std::string& name) const {
  for (const MachineParallelRegion& region : module_.parallelRegions) {
    if (region.name == name) return region;
  }
  throw std::runtime_error("missing machine parallel region `" + name + "`");
}

std::string FunctionEmitter::externalSymbol(const std::string& name) const {
  std::string raw = !name.empty() && name.front() == '@' ? name.substr(1) : name;
  return apple() ? "_" + raw : raw;
}

std::string FunctionEmitter::dataSymbol(const std::string& name) const {
  std::string raw = !name.empty() && name.front() == '@' ? name.substr(1) : name;
  if (raw.rfind(".str.", 0) == 0) {
    return apple() ? "L_str_" + sanitize(raw.substr(5)) : ".L.str." + sanitize(raw.substr(5));
  }
  return externalSymbol(raw);
}

std::string FunctionEmitter::blockLabel(int id) const {
  std::string prefix = apple() ? "L" : ".L";
  return prefix + "_mc_" + sanitize(function_.name) + "_bb" + std::to_string(id);
}

std::string FunctionEmitter::epilogueLabel() const {
  std::string prefix = apple() ? "L" : ".L";
  return prefix + "_mc_" + sanitize(function_.name) + "_epilogue";
}

std::string FunctionEmitter::localLabel(const std::string& hint) {
  std::string prefix = apple() ? "L" : ".L";
  return prefix + "_mc_" + sanitize(function_.name) + "_" + hint + "_" +
         std::to_string(nextLocalLabel_++);
}

int FunctionEmitter::physicalGpr(int color) const {
  if (!function_.callerSavedAllocation) return 19 + color;
  if (color < 9) return color;
  if (color == 9) return 13;
  return 19 + (color - 10);
}
int FunctionEmitter::physicalFpr(int color) const { return function_.callerSavedAllocation ? color : 8 + color; }

std::string FunctionEmitter::gprName(int number, MachineValueClass valueClass) const {
  return std::string(valueClass == MachineValueClass::Gpr64 ? "x" : "w") +
         std::to_string(number);
}

std::string FunctionEmitter::fprName(int number, MachineValueClass valueClass) const {
    if (valueClass == MachineValueClass::Vec128) return "q" + std::to_string(number);
    return std::string(valueClass == MachineValueClass::Fpr64 ||
                               valueClass == MachineValueClass::Vec64
                           ? "d"
                           : "s") +
           std::to_string(number);
}

std::string FunctionEmitter::vectorName(const std::string& registerName,
                                        MachineValueClass valueClass,
                                        int elementBits) const {
    if (!isVector(valueClass) || registerName.size() < 2) {
        throw std::runtime_error("invalid fixed-vector register name");
    }
    const int lanes = static_cast<int>(valueSize(valueClass) * 8) / elementBits;
    const char laneKind = elementBits == 8 ? 'b' : (elementBits == 32 ? 's' : 'd');
    return "v" + registerName.substr(1) + "." + std::to_string(lanes) + laneKind;
}

std::string FunctionEmitter::physicalName(int virtualRegister) const {
  MachineValueClass cls = function_.virtualRegisters.at(static_cast<std::size_t>(virtualRegister));
  const MachineRegisterLocation& location =
      function_.allocation.at(static_cast<std::size_t>(virtualRegister));
  if (location.spilled || location.physicalRegister < 0) {
    throw std::runtime_error("requested physical name for spilled virtual register");
  }
  return isGpr(cls) ? gprName(physicalGpr(location.physicalRegister), cls)
                    : fprName(physicalFpr(location.physicalRegister), cls);
}

std::string FunctionEmitter::scratchName(MachineValueClass valueClass, int index) const {
  if (isGpr(valueClass)) return gprName(9 + index, valueClass);
  return fprName(16 + index, valueClass);
}

int FunctionEmitter::abiScratchIndex(int abiRegister) const {
  static constexpr int indices[] = {0, 1, 2, 3, 5, 6, 7, 8};
  return indices[abiRegister];
}

std::string FunctionEmitter::abiScratchName(MachineValueClass cls, int abiRegister) const {
  return scratchName(cls, abiScratchIndex(abiRegister));
}

}  // namespace mc::aarch64_detail
