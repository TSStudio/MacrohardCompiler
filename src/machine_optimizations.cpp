#include "machine_ir.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <iterator>
#include <limits>
#include <set>
#include <unordered_set>
#include <vector>

namespace mc {

namespace {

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

void simplifyMachineControlFlow(MachineFunction& function) {
  auto forwardedTarget = [&](int target) {
    std::unordered_set<int> visited;
    while (target >= 0 && static_cast<std::size_t>(target) < function.blocks.size() &&
           visited.insert(target).second) {
      const MachineBlock& block = function.blocks[static_cast<std::size_t>(target)];
      if (!block.instructions.empty() ||
          block.terminator.kind != MachineTerminatorKind::Branch ||
          block.terminator.target == target) {
        break;
      }
      target = block.terminator.target;
    }
    return target;
  };

  for (MachineBlock& block : function.blocks) {
    switch (block.terminator.kind) {
      case MachineTerminatorKind::Branch:
        block.terminator.target = forwardedTarget(block.terminator.target);
        break;
      case MachineTerminatorKind::CondBranch:
      case MachineTerminatorKind::CompareBranch:
      case MachineTerminatorKind::TestBitBranch:
        block.terminator.trueTarget = forwardedTarget(block.terminator.trueTarget);
        block.terminator.falseTarget = forwardedTarget(block.terminator.falseTarget);
        break;
      case MachineTerminatorKind::Return:
      case MachineTerminatorKind::Unreachable:
        break;
    }
    rebuildMachineSuccessors(block);
  }

  for (;;) {
    std::vector<std::vector<int>> predecessors(function.blocks.size());
    for (const MachineBlock& block : function.blocks) {
      if (block.terminator.kind == MachineTerminatorKind::Unreachable) continue;
      for (int successor : block.successors) {
        if (successor >= 0 && static_cast<std::size_t>(successor) < predecessors.size()) {
          predecessors[static_cast<std::size_t>(successor)].push_back(block.id);
        }
      }
    }

    bool merged = false;
    for (MachineBlock& block : function.blocks) {
      if (block.terminator.kind != MachineTerminatorKind::Branch) continue;
      const int targetId = block.terminator.target;
      if (targetId < 0 || targetId == block.id ||
          static_cast<std::size_t>(targetId) >= function.blocks.size() ||
          predecessors[static_cast<std::size_t>(targetId)].size() != 1) {
        continue;
      }
      MachineBlock& target = function.blocks[static_cast<std::size_t>(targetId)];
      if (target.terminator.kind == MachineTerminatorKind::Unreachable) continue;
      block.instructions.insert(block.instructions.end(),
                                std::make_move_iterator(target.instructions.begin()),
                                std::make_move_iterator(target.instructions.end()));
      target.instructions.clear();
      block.terminator = target.terminator;
      rebuildMachineSuccessors(block);
      target.terminator = {};
      target.terminator.kind = MachineTerminatorKind::Unreachable;
      target.successors.clear();
      merged = true;
      break;
    }
    if (!merged) break;
  }

  std::vector<bool> reachable(function.blocks.size(), false);
  std::vector<int> work;
  if (!function.blocks.empty()) work.push_back(0);
  while (!work.empty()) {
    int id = work.back();
    work.pop_back();
    if (id < 0 || static_cast<std::size_t>(id) >= reachable.size() || reachable[id]) continue;
    reachable[id] = true;
    for (int successor : function.blocks[static_cast<std::size_t>(id)].successors) {
      work.push_back(successor);
    }
  }

  std::vector<int> mapping(function.blocks.size(), -1);
  std::vector<MachineBlock> compact;
  compact.reserve(function.blocks.size());
  for (std::size_t old = 0; old < function.blocks.size(); ++old) {
    if (!reachable[old]) continue;
    mapping[old] = static_cast<int>(compact.size());
    compact.push_back(std::move(function.blocks[old]));
  }
  for (MachineBlock& block : compact) {
    block.id = mapping[static_cast<std::size_t>(block.id)];
    if (block.terminator.kind == MachineTerminatorKind::Branch) {
      block.terminator.target = mapping[static_cast<std::size_t>(block.terminator.target)];
    } else if (block.terminator.kind == MachineTerminatorKind::CondBranch ||
               block.terminator.kind == MachineTerminatorKind::CompareBranch ||
               block.terminator.kind == MachineTerminatorKind::TestBitBranch) {
      block.terminator.trueTarget =
          mapping[static_cast<std::size_t>(block.terminator.trueTarget)];
      block.terminator.falseTarget =
          mapping[static_cast<std::size_t>(block.terminator.falseTarget)];
    }
    rebuildMachineSuccessors(block);
  }
  function.blocks = std::move(compact);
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
    case MachineOpcode::Sub32:
    case MachineOpcode::Mul32:
    case MachineOpcode::MulAdd32:
    case MachineOpcode::MulSub32:
    case MachineOpcode::And32:
    case MachineOpcode::Or32:
    case MachineOpcode::Xor32:
    case MachineOpcode::ShiftLeft32:
    case MachineOpcode::Add64:
    case MachineOpcode::Mul64:
    case MachineOpcode::AddShift64:
    case MachineOpcode::MulAddImmediate64:
    case MachineOpcode::SignExtend32To64:
    case MachineOpcode::Truncate64To32:
    case MachineOpcode::IntCompare32:
    case MachineOpcode::Select32:
      return instruction.definition >= 0;
    default:
      return false;
  }
}

bool isTimingCall(const MachineInstruction& instruction) {
  return instruction.opcode == MachineOpcode::Call &&
         (instruction.symbol == "_sysy_starttime" ||
          instruction.symbol == "_sysy_stoptime");
}

bool instructionUsesValue(const MachineInstruction& instruction, int value) {
  std::vector<int> uses = instructionUses(instruction);
  return std::find(uses.begin(), uses.end(), value) != uses.end();
}

bool isLoad(const MachineInstruction& instruction) {
  return instruction.opcode == MachineOpcode::Load32 ||
         instruction.opcode == MachineOpcode::Load64 ||
         instruction.opcode == MachineOpcode::LoadFloat32 ||
         instruction.opcode == MachineOpcode::LoadFloat64;
}

bool isStore(const MachineInstruction& instruction) {
  return instruction.opcode == MachineOpcode::Store32 ||
         instruction.opcode == MachineOpcode::Store64 ||
         instruction.opcode == MachineOpcode::StoreFloat32 ||
         instruction.opcode == MachineOpcode::StoreFloat64;
}

bool isMemoryBarrier(const MachineInstruction& instruction) {
  return instruction.opcode == MachineOpcode::ParameterRegister ||
         instruction.opcode == MachineOpcode::ParameterStack ||
         instruction.opcode == MachineOpcode::Call ||
         instruction.opcode == MachineOpcode::ParallelFor ||
         instruction.opcode == MachineOpcode::VectorMulAddI32 ||
         instruction.opcode == MachineOpcode::VectorConditionalDotI32 ||
         instruction.opcode == MachineOpcode::VectorConditionalDotRowI32 ||
         instruction.opcode == MachineOpcode::VectorFill2I32 ||
         instruction.opcode == MachineOpcode::VectorIotaFillI32 ||
         instruction.opcode == MachineOpcode::VectorAxpyI32 ||
         instruction.opcode == MachineOpcode::VectorAxpyF32 ||
         instruction.opcode == MachineOpcode::VectorAffineI32 ||
         instruction.opcode == MachineOpcode::VectorDivAddF32 ||
         instruction.opcode == MachineOpcode::RepeatDivRemPow2;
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

bool areAdjacentMemoryOperations(const MachineInstruction& lhs,
                                 const MachineInstruction& rhs) {
  if (lhs.opcode != rhs.opcode || (!isLoad(lhs) && !isStore(lhs)) ||
      lhs.predicate == "indexed-sxtw" || rhs.predicate == "indexed-sxtw" ||
      !sameOperand(lhs.address.base, rhs.address.base)) {
    return false;
  }
  std::int64_t size = lhs.opcode == MachineOpcode::Load64 ||
                              lhs.opcode == MachineOpcode::LoadFloat64 ||
                              lhs.opcode == MachineOpcode::Store64 ||
                              lhs.opcode == MachineOpcode::StoreFloat64
                          ? 8
                          : 4;
  return std::llabs(lhs.address.offset - rhs.address.offset) == size;
}

enum class A53IssueClass {
  SimpleInteger,
  MultiplyDivide,
  LoadStore,
  FloatingPoint,
  Other,
};

A53IssueClass issueClass(const MachineInstruction& instruction) {
  if (isLoad(instruction) || isStore(instruction)) return A53IssueClass::LoadStore;
  switch (instruction.opcode) {
    case MachineOpcode::Mul32:
    case MachineOpcode::MulAdd32:
    case MachineOpcode::MulSub32:
    case MachineOpcode::SignedDiv32:
    case MachineOpcode::SignedRem32:
    case MachineOpcode::Mul64:
    case MachineOpcode::SignedRem64:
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
      return A53IssueClass::FloatingPoint;
    case MachineOpcode::Copy:
    case MachineOpcode::FrameAddress:
    case MachineOpcode::GlobalAddress:
    case MachineOpcode::Add32:
    case MachineOpcode::Sub32:
    case MachineOpcode::And32:
    case MachineOpcode::Or32:
    case MachineOpcode::Xor32:
    case MachineOpcode::ShiftLeft32:
    case MachineOpcode::Add64:
    case MachineOpcode::AddShift64:
    case MachineOpcode::SignExtend32To64:
    case MachineOpcode::Truncate64To32:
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
    case MachineOpcode::FloatDiv32:
      return 8;
    case MachineOpcode::Mul32:
    case MachineOpcode::MulAdd32:
    case MachineOpcode::MulSub32:
    case MachineOpcode::Mul64:
    case MachineOpcode::MulAddImmediate64:
    case MachineOpcode::FloatMul32:
      return 3;
    case MachineOpcode::FloatAdd32:
    case MachineOpcode::FloatSub32:
    case MachineOpcode::SignedIntToFloat32:
    case MachineOpcode::Float32ToSignedInt:
      return 2;
    default:
      return 1;
  }
}

int requiredSeparation(const MachineInstruction& instruction) {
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

void sinkPureComputations(MachineFunction& function) {
  for (MachineBlock& block : function.blocks) {
    bool changed = true;
    while (changed) {
      changed = false;
      const std::size_t count = block.instructions.size();
      const std::vector<int> blockTerminatorUses = terminatorUses(block.terminator);
      std::vector<std::size_t> lastUse(function.virtualRegisters.size(), 0);
      std::vector<bool> hasUse(function.virtualRegisters.size(), false);
      for (std::size_t index = 0; index < count; ++index) {
        for (int use : instructionUses(block.instructions[index])) {
          lastUse[static_cast<std::size_t>(use)] = index;
          hasUse[static_cast<std::size_t>(use)] = true;
        }
      }
      for (int use : blockTerminatorUses) {
        lastUse[static_cast<std::size_t>(use)] = count;
        hasUse[static_cast<std::size_t>(use)] = true;
      }

      std::size_t bestIndex = count;
      std::size_t bestUse = count;
      double bestBenefit = 0.0;
      for (std::size_t index = 0; index < count; ++index) {
        const MachineInstruction& instruction = block.instructions[index];
        if (!isSinkable(instruction) ||
            !hasUse[static_cast<std::size_t>(instruction.definition)]) {
          continue;
        }
        std::size_t firstUse = count + 1;
        for (std::size_t candidate = index + 1; candidate < count; ++candidate) {
          if (instructionUsesValue(block.instructions[candidate], instruction.definition)) {
            firstUse = candidate;
            break;
          }
        }
        if (firstUse == count + 1 &&
            std::find(blockTerminatorUses.begin(), blockTerminatorUses.end(),
                      instruction.definition) != blockTerminatorUses.end()) {
          firstUse = count;
        }
        if (firstUse <= index + 1 || firstUse > count) continue;

        bool crossesTimingCall = false;
        int crossedCalls = 0;
        for (std::size_t between = index + 1; between < firstUse; ++between) {
          crossesTimingCall |= isTimingCall(block.instructions[between]);
          crossedCalls += block.instructions[between].opcode == MachineOpcode::Call ? 1 : 0;
        }
        if (crossesTimingCall) continue;

        double benefit = static_cast<double>(firstUse - index - 1 + crossedCalls * 4);
        std::unordered_set<int> operands;
        for (int operand : instructionUses(instruction)) operands.insert(operand);
        for (int operand : operands) {
          std::size_t oldLast = lastUse[static_cast<std::size_t>(operand)];
          if (oldLast < firstUse - 1) {
            benefit -= static_cast<double>(firstUse - 1 - oldLast);
          }
          for (std::size_t between = index + 1; between < firstUse; ++between) {
            if (block.instructions[between].opcode == MachineOpcode::Call &&
                oldLast < between) {
              benefit -= 4.0;
            }
          }
        }
        if (benefit > bestBenefit) {
          bestBenefit = benefit;
          bestIndex = index;
          bestUse = firstUse;
        }
      }

      if (bestIndex != count && bestBenefit >= 2.0) {
        MachineInstruction instruction = std::move(block.instructions[bestIndex]);
        block.instructions.erase(block.instructions.begin() +
                                 static_cast<std::ptrdiff_t>(bestIndex));
        block.instructions.insert(block.instructions.begin() +
                                      static_cast<std::ptrdiff_t>(bestUse - 1),
                                  std::move(instruction));
        changed = true;
      }
    }
  }
}

struct FlowInfo {
  std::vector<std::vector<int>> predecessors;
  std::vector<std::vector<bool>> dominators;
  std::vector<std::unordered_set<int>> liveIn;
  std::vector<std::unordered_set<int>> liveOut;
};

FlowInfo analyzeFlow(const MachineFunction& function) {
  const std::size_t count = function.blocks.size();
  FlowInfo result;
  result.predecessors.resize(count);
  result.dominators.assign(count, std::vector<bool>(count, true));
  result.liveIn.resize(count);
  result.liveOut.resize(count);
  for (const MachineBlock& block : function.blocks) {
    for (int successor : block.successors) {
      result.predecessors[static_cast<std::size_t>(successor)].push_back(block.id);
    }
  }

  if (count != 0) {
    std::fill(result.dominators[0].begin(), result.dominators[0].end(), false);
    result.dominators[0][0] = true;
  }
  bool changed = true;
  while (changed) {
    changed = false;
    for (std::size_t block = 1; block < count; ++block) {
      std::vector<bool> next(count, true);
      if (result.predecessors[block].empty()) {
        std::fill(next.begin(), next.end(), false);
      } else {
        for (int predecessor : result.predecessors[block]) {
          for (std::size_t bit = 0; bit < count; ++bit) {
            next[bit] = next[bit] &&
                        result.dominators[static_cast<std::size_t>(predecessor)][bit];
          }
        }
      }
      next[block] = true;
      if (next != result.dominators[block]) {
        result.dominators[block] = std::move(next);
        changed = true;
      }
    }
  }

  std::vector<std::unordered_set<int>> blockUse(count);
  std::vector<std::unordered_set<int>> blockDef(count);
  for (const MachineBlock& block : function.blocks) {
    auto& uses = blockUse[static_cast<std::size_t>(block.id)];
    auto& defs = blockDef[static_cast<std::size_t>(block.id)];
    for (const MachineInstruction& instruction : block.instructions) {
      for (int use : instructionUses(instruction)) {
        if (defs.find(use) == defs.end()) uses.insert(use);
      }
      if (instruction.definition >= 0) defs.insert(instruction.definition);
    }
    for (int use : terminatorUses(block.terminator)) {
      if (defs.find(use) == defs.end()) uses.insert(use);
    }
  }

  changed = true;
  while (changed) {
    changed = false;
    for (std::size_t reverse = count; reverse-- > 0;) {
      const MachineBlock& block = function.blocks[reverse];
      std::unordered_set<int> nextOut;
      for (int successor : block.successors) {
        const auto& successorIn = result.liveIn[static_cast<std::size_t>(successor)];
        nextOut.insert(successorIn.begin(), successorIn.end());
      }
      std::unordered_set<int> nextIn = blockUse[reverse];
      for (int value : nextOut) {
        if (blockDef[reverse].find(value) == blockDef[reverse].end()) nextIn.insert(value);
      }
      if (nextIn != result.liveIn[reverse] || nextOut != result.liveOut[reverse]) {
        result.liveIn[reverse] = std::move(nextIn);
        result.liveOut[reverse] = std::move(nextOut);
        changed = true;
      }
    }
  }
  return result;
}

struct MachineLoop {
  int header = -1;
  int latch = -1;
  int preheader = -1;
  int exit = -1;
  std::unordered_set<int> blocks;
};

std::vector<MachineLoop> findNaturalLoops(const MachineFunction& function,
                                          const FlowInfo& flow) {
  std::vector<MachineLoop> loops;
  for (const MachineBlock& tail : function.blocks) {
    for (int header : tail.successors) {
      if (!flow.dominators[static_cast<std::size_t>(tail.id)]
                           [static_cast<std::size_t>(header)]) {
        continue;
      }
      MachineLoop loop;
      loop.header = header;
      loop.latch = tail.id;
      loop.blocks = {header, tail.id};
      std::vector<int> work = {tail.id};
      while (!work.empty()) {
        int block = work.back();
        work.pop_back();
        for (int predecessor : flow.predecessors[static_cast<std::size_t>(block)]) {
          if (loop.blocks.insert(predecessor).second && predecessor != header) {
            work.push_back(predecessor);
          }
        }
      }

      std::vector<int> outsidePredecessors;
      for (int predecessor : flow.predecessors[static_cast<std::size_t>(header)]) {
        if (loop.blocks.find(predecessor) == loop.blocks.end()) {
          outsidePredecessors.push_back(predecessor);
        }
      }
      if (outsidePredecessors.size() == 1 &&
          function.blocks[static_cast<std::size_t>(outsidePredecessors[0])].successors.size() ==
              1) {
        loop.preheader = outsidePredecessors[0];
      }

      std::set<int> exits;
      for (int block : loop.blocks) {
        for (int successor : function.blocks[static_cast<std::size_t>(block)].successors) {
          if (loop.blocks.find(successor) == loop.blocks.end()) exits.insert(successor);
        }
      }
      if (exits.size() == 1) loop.exit = *exits.begin();
      loops.push_back(std::move(loop));
    }
  }
  std::sort(loops.begin(), loops.end(), [](const MachineLoop& lhs, const MachineLoop& rhs) {
    return lhs.blocks.size() < rhs.blocks.size();
  });
  return loops;
}

bool sameAllocatedRegister(const MachineFunction& function, int lhs, int rhs) {
  if (lhs < 0 || rhs < 0) return false;
  if (lhs == rhs) return true;
  const MachineRegisterLocation& lhsLocation =
      function.allocation[static_cast<std::size_t>(lhs)];
  const MachineRegisterLocation& rhsLocation =
      function.allocation[static_cast<std::size_t>(rhs)];
  return !lhsLocation.spilled && !rhsLocation.spilled &&
         isGpr(function.virtualRegisters[static_cast<std::size_t>(lhs)]) ==
             isGpr(function.virtualRegisters[static_cast<std::size_t>(rhs)]) &&
         lhsLocation.physicalRegister == rhsLocation.physicalRegister;
}

void retargetPostAllocationCopyDefinitions(MachineFunction& function) {
  std::vector<std::size_t> useCounts(function.virtualRegisters.size(), 0);
  std::vector<std::size_t> definitionCounts(function.virtualRegisters.size(), 0);
  for (const MachineBlock& block : function.blocks) {
    for (const MachineInstruction& instruction : block.instructions) {
      if (instruction.definition >= 0) {
        ++definitionCounts[static_cast<std::size_t>(instruction.definition)];
      }
      for (int use : instructionUses(instruction)) {
        ++useCounts[static_cast<std::size_t>(use)];
      }
    }
    for (int use : terminatorUses(block.terminator)) {
      ++useCounts[static_cast<std::size_t>(use)];
    }
  }

  for (MachineBlock& block : function.blocks) {
    auto& instructions = block.instructions;
    for (std::size_t index = 0; index + 1 < instructions.size();) {
      MachineInstruction& producer = instructions[index];
      const MachineInstruction& copy = instructions[index + 1];
      if (!isSinkable(producer) || producer.definition < 0 ||
          definitionCounts[static_cast<std::size_t>(producer.definition)] != 1 ||
          useCounts[static_cast<std::size_t>(producer.definition)] != 1 ||
          copy.opcode != MachineOpcode::Copy || copy.definition < 0 ||
          copy.operands.size() != 1 ||
          copy.operands.front().kind != MachineOperandKind::VirtualRegister ||
          copy.operands.front().virtualRegister != producer.definition ||
          function.virtualRegisters[static_cast<std::size_t>(producer.definition)] !=
              function.virtualRegisters[static_cast<std::size_t>(copy.definition)]) {
        ++index;
        continue;
      }

      MachineRegisterLocation& source =
          function.allocation[static_cast<std::size_t>(producer.definition)];
      const MachineRegisterLocation& destination =
          function.allocation[static_cast<std::size_t>(copy.definition)];
      if (source.spilled || destination.spilled || source.physicalRegister < 0 ||
          destination.physicalRegister < 0) {
        ++index;
        continue;
      }
      bool destructiveDefinition = false;
      for (int use : instructionUses(producer)) {
        destructiveDefinition |= sameAllocatedRegister(function, producer.definition, use);
      }
      if (destructiveDefinition) {
        ++index;
        continue;
      }
      source.physicalRegister = destination.physicalRegister;
      instructions.erase(instructions.begin() + static_cast<std::ptrdiff_t>(index + 1));
    }
  }
}

void removeCoalescedCopies(MachineFunction& function) {
  for (MachineBlock& block : function.blocks) {
    block.instructions.erase(
        std::remove_if(block.instructions.begin(), block.instructions.end(),
                       [&](const MachineInstruction& instruction) {
                         if (instruction.opcode != MachineOpcode::Copy ||
                             instruction.definition < 0 || instruction.operands.size() != 1 ||
                             instruction.operands.front().kind !=
                                 MachineOperandKind::VirtualRegister) {
                           return false;
                         }
                         if (function.virtualRegisters[static_cast<std::size_t>(
                                 instruction.definition)] !=
                             function.virtualRegisters[static_cast<std::size_t>(
                                 instruction.operands.front().virtualRegister)]) {
                           return false;
                         }
                         return sameAllocatedRegister(
                             function, instruction.definition,
                             instruction.operands.front().virtualRegister);
                       }),
        block.instructions.end());
  }
}

void foldPostAllocationSelectDiamonds(MachineFunction& function) {
  FlowInfo flow = analyzeFlow(function);
  for (MachineBlock& block : function.blocks) {
    MachineTerminator& terminator = block.terminator;
    if (terminator.kind != MachineTerminatorKind::CompareBranch ||
        terminator.floatingCompare || terminator.compareOperands.size() != 2 ||
        terminator.trueTarget == terminator.falseTarget) {
      continue;
    }
    int trueId = terminator.trueTarget;
    int falseId = terminator.falseTarget;
    if (trueId < 0 || falseId < 0 ||
        static_cast<std::size_t>(trueId) >= function.blocks.size() ||
        static_cast<std::size_t>(falseId) >= function.blocks.size() ||
        flow.predecessors[static_cast<std::size_t>(trueId)].size() != 1 ||
        flow.predecessors[static_cast<std::size_t>(falseId)].size() != 1) {
      continue;
    }
    MachineBlock& trueBlock = function.blocks[static_cast<std::size_t>(trueId)];
    MachineBlock& falseBlock = function.blocks[static_cast<std::size_t>(falseId)];
    if (trueBlock.instructions.empty() && falseBlock.instructions.empty() &&
        trueBlock.terminator.kind == MachineTerminatorKind::Return &&
        falseBlock.terminator.kind == MachineTerminatorKind::Return &&
        trueBlock.terminator.returnValue.kind != MachineOperandKind::Invalid &&
        falseBlock.terminator.returnValue.kind != MachineOperandKind::Invalid &&
        trueBlock.terminator.returnValue.valueClass == MachineValueClass::Gpr32 &&
        falseBlock.terminator.returnValue.valueClass == MachineValueClass::Gpr32) {
      const MachineOperand& trueValue = trueBlock.terminator.returnValue;
      const MachineOperand& falseValue = falseBlock.terminator.returnValue;
      const MachineOperand* destinationValue =
          trueValue.kind == MachineOperandKind::VirtualRegister
              ? &trueValue
              : (falseValue.kind == MachineOperandKind::VirtualRegister ? &falseValue : nullptr);
      if (destinationValue) {
        MachineInstruction select;
        select.loc = terminator.loc;
        select.opcode = MachineOpcode::Select32;
        select.definition = destinationValue->virtualRegister;
        select.predicate = terminator.predicate;
        select.operands = {terminator.compareOperands[0], terminator.compareOperands[1],
                           trueValue, falseValue};
        block.instructions.push_back(std::move(select));
        terminator.kind = MachineTerminatorKind::Return;
        terminator.returnValue = *destinationValue;
        terminator.trueTarget = -1;
        terminator.falseTarget = -1;
        terminator.compareOperands.clear();
        rebuildMachineSuccessors(block);
        continue;
      }
    }
    if (trueBlock.instructions.size() != 1 || falseBlock.instructions.size() != 1 ||
        trueBlock.terminator.kind != MachineTerminatorKind::Branch ||
        falseBlock.terminator.kind != MachineTerminatorKind::Branch ||
        trueBlock.terminator.target != falseBlock.terminator.target) {
      continue;
    }
    const MachineInstruction& trueCopy = trueBlock.instructions.front();
    const MachineInstruction& falseCopy = falseBlock.instructions.front();
    if (trueCopy.opcode != MachineOpcode::Copy || falseCopy.opcode != MachineOpcode::Copy ||
        trueCopy.definition < 0 || trueCopy.definition != falseCopy.definition ||
        trueCopy.operands.size() != 1 || falseCopy.operands.size() != 1 ||
        function.virtualRegisters[static_cast<std::size_t>(trueCopy.definition)] !=
            MachineValueClass::Gpr32) {
      continue;
    }

    MachineInstruction select;
    select.loc = terminator.loc;
    select.opcode = MachineOpcode::Select32;
    select.definition = trueCopy.definition;
    select.predicate = terminator.predicate;
    select.operands = {terminator.compareOperands[0], terminator.compareOperands[1],
                       trueCopy.operands[0], falseCopy.operands[0]};
    block.instructions.push_back(std::move(select));
    terminator.kind = MachineTerminatorKind::Branch;
    terminator.target = trueBlock.terminator.target;
    terminator.trueTarget = -1;
    terminator.falseTarget = -1;
    terminator.compareOperands.clear();
    rebuildMachineSuccessors(block);
    trueBlock.instructions.clear();
    falseBlock.instructions.clear();
  }
}

bool definitionConflictsWithUses(const MachineFunction& function, int definition,
                                 const std::vector<int>& uses) {
  return std::any_of(uses.begin(), uses.end(), [&](int use) {
    return sameAllocatedRegister(function, definition, use);
  });
}

bool hasSpilledOperand(const MachineFunction& function,
                       const MachineInstruction& instruction) {
  if (instruction.definition >= 0 &&
      function.allocation[static_cast<std::size_t>(instruction.definition)].spilled) {
    return true;
  }
  for (int use : instructionUses(instruction)) {
    if (function.allocation[static_cast<std::size_t>(use)].spilled) return true;
  }
  return false;
}

bool isSchedulingBarrier(const MachineFunction& function,
                         const MachineInstruction& instruction) {
  return isMemoryBarrier(instruction) || hasSpilledOperand(function, instruction);
}

void scheduleA53Region(const MachineFunction& function,
                       std::vector<MachineInstruction>& instructions, std::size_t begin,
                       std::size_t end) {
  const std::size_t count = end - begin;
  if (count < 2) return;

  std::vector<MachineInstruction> original;
  original.reserve(count);
  for (std::size_t index = begin; index < end; ++index) {
    original.push_back(instructions[index]);
  }

  std::vector<std::vector<int>> uses(count);
  for (std::size_t index = 0; index < count; ++index) {
    uses[index] = instructionUses(original[index]);
  }
  std::vector<std::vector<bool>> dependency(count, std::vector<bool>(count, false));
  std::vector<std::vector<std::size_t>> successors(count);
  std::vector<int> indegree(count, 0);
  auto addDependency = [&](std::size_t from, std::size_t to) {
    if (dependency[from][to]) return;
    dependency[from][to] = true;
    successors[from].push_back(to);
    ++indegree[to];
  };

  for (std::size_t earlier = 0; earlier < count; ++earlier) {
    for (std::size_t later = earlier + 1; later < count; ++later) {
      bool registerDependency =
          definitionConflictsWithUses(function, original[earlier].definition, uses[later]) ||
          definitionConflictsWithUses(function, original[later].definition, uses[earlier]) ||
          sameAllocatedRegister(function, original[earlier].definition,
                                original[later].definition);
      bool orderedMemory =
          ((isLoad(original[earlier]) || isStore(original[earlier])) &&
           (isLoad(original[later]) || isStore(original[later])) &&
           (isStore(original[earlier]) || isStore(original[later])));
      if (registerDependency || orderedMemory || isMemoryBarrier(original[earlier]) ||
          isMemoryBarrier(original[later])) {
        addDependency(earlier, later);
      }
    }
  }

  std::vector<int> criticalPath(count, 1);
  for (std::size_t reverse = count; reverse-- > 0;) {
    int successorPath = 0;
    for (std::size_t successor : successors[reverse]) {
      successorPath = std::max(successorPath, criticalPath[successor]);
    }
    criticalPath[reverse] = instructionLatency(original[reverse]) + successorPath;
  }

  std::vector<bool> scheduled(count, false);
  std::vector<std::size_t> order;
  order.reserve(count);
  while (order.size() != count) {
    std::size_t best = count;
    double bestScore = -std::numeric_limits<double>::infinity();
    for (std::size_t candidate = 0; candidate < count; ++candidate) {
      if (scheduled[candidate] || indegree[candidate] != 0) continue;

      double score = static_cast<double>(criticalPath[candidate]) * 2.0;
      score -= std::abs(static_cast<double>(candidate) -
                        static_cast<double>(order.size())) *
               0.35;
      if (!order.empty()) {
        std::size_t previous = order.back();
        if (!dependency[previous][candidate]) {
          score += static_cast<double>(
              std::min(36, instructionLatency(original[previous]) * 12));
        }
        if (complementaryIssueClasses(issueClass(original[previous]),
                                      issueClass(original[candidate]))) {
          score += 18.0;
        }
        bool pairableMemory =
            areAdjacentMemoryOperations(original[previous], original[candidate]);
        if (pairableMemory) {
          score += 80.0;
        } else if (isLoad(original[previous]) && isLoad(original[candidate])) {
          score -= 42.0;
        }
      }

      if (isLoad(original[candidate])) {
        bool hasIndependentFiller = false;
        for (std::size_t filler = 0; filler < count; ++filler) {
          if (filler == candidate || scheduled[filler] || indegree[filler] != 0 ||
              isLoad(original[filler])) {
            continue;
          }
          if (!dependency[candidate][filler] && !dependency[filler][candidate]) {
            hasIndependentFiller = true;
            break;
          }
        }
        if (hasIndependentFiller) score += 64.0;
        const std::size_t recentLoads = std::min<std::size_t>(order.size(), 3);
        for (std::size_t distance = 2; distance <= recentLoads; ++distance) {
          if (isLoad(original[order[order.size() - distance]])) score -= 8.0;
        }
      }

      const std::size_t recentCount = std::min<std::size_t>(order.size(), 6);
      for (std::size_t distance = 1; distance <= recentCount; ++distance) {
        std::size_t producer = order[order.size() - distance];
        if (!dependency[producer][candidate]) continue;
        int separation = requiredSeparation(original[producer]);
        if (static_cast<int>(distance) <= separation) {
          score -= static_cast<double>(separation + 1 - distance) * 28.0;
        }
      }

      if (score > bestScore || (score == bestScore && candidate < best)) {
        best = candidate;
        bestScore = score;
      }
    }
    if (best == count) {
      // All dependencies point forward, so this is only a defensive fallback.
      for (std::size_t candidate = 0; candidate < count; ++candidate) {
        if (!scheduled[candidate]) {
          best = candidate;
          break;
        }
      }
    }
    scheduled[best] = true;
    order.push_back(best);
    for (std::size_t successor : successors[best]) --indegree[successor];
  }

  for (std::size_t index = 0; index < count; ++index) {
    instructions[begin + index] = original[order[index]];
  }
}

void scheduleLoopBlocks(MachineFunction& function, const std::vector<MachineLoop>& loops) {
  constexpr std::size_t kScheduleWindow = 16;
  std::unordered_set<int> loopBlocks;
  for (const MachineLoop& loop : loops) {
    loopBlocks.insert(loop.blocks.begin(), loop.blocks.end());
  }
  for (int blockId : loopBlocks) {
    MachineBlock& block = function.blocks[static_cast<std::size_t>(blockId)];
    auto& instructions = block.instructions;
    std::size_t regionBegin = 0;
    while (regionBegin < instructions.size()) {
      if (isSchedulingBarrier(function, instructions[regionBegin])) {
        ++regionBegin;
        continue;
      }
      std::size_t barrier = regionBegin;
      while (barrier < instructions.size() &&
             !isSchedulingBarrier(function, instructions[barrier])) {
        ++barrier;
      }
      for (std::size_t window = regionBegin; window < barrier; window += kScheduleWindow) {
        scheduleA53Region(function, instructions, window,
                          std::min(barrier, window + kScheduleWindow));
      }
      regionBegin = barrier;
    }
  }
}

void applyLoopAwareWeights(MachineFunction& function, const std::vector<MachineLoop>& loops) {
  std::vector<int> depth(function.blocks.size(), 0);
  for (const MachineLoop& loop : loops) {
    for (int block : loop.blocks) ++depth[static_cast<std::size_t>(block)];
  }
  std::vector<double> weights(function.virtualRegisters.size(), 0.0);
  for (const MachineBlock& block : function.blocks) {
    double frequency = std::pow(8.0, std::min(depth[static_cast<std::size_t>(block.id)], 4));
    for (const MachineInstruction& instruction : block.instructions) {
      for (int use : instructionUses(instruction)) weights[static_cast<std::size_t>(use)] += frequency;
      if (instruction.definition >= 0) {
        weights[static_cast<std::size_t>(instruction.definition)] += frequency * 0.25;
      }
    }
    for (int use : terminatorUses(block.terminator)) {
      weights[static_cast<std::size_t>(use)] += frequency;
    }
  }
  for (std::size_t value = 0; value < weights.size(); ++value) {
    function.spillWeights[value] = std::max(function.spillWeights[value], weights[value]);
  }
}

bool dominates(const FlowInfo& flow, int dominator, int block) {
  return flow.dominators[static_cast<std::size_t>(block)]
                        [static_cast<std::size_t>(dominator)];
}

void rewriteOperand(MachineOperand& operand, int from, int to) {
  if (operand.kind == MachineOperandKind::VirtualRegister && operand.virtualRegister == from) {
    operand.virtualRegister = to;
  }
}

void rewriteDominatedUses(MachineFunction& function, const FlowInfo& flow, int exit,
                          int from, int to) {
  for (MachineBlock& block : function.blocks) {
    if (!dominates(flow, exit, block.id)) continue;
    for (MachineInstruction& instruction : block.instructions) {
      for (MachineOperand& operand : instruction.operands) rewriteOperand(operand, from, to);
      rewriteOperand(instruction.address.base, from, to);
    }
    rewriteOperand(block.terminator.condition, from, to);
    for (MachineOperand& operand : block.terminator.compareOperands) {
      rewriteOperand(operand, from, to);
    }
    rewriteOperand(block.terminator.returnValue, from, to);
  }
}

MachineOpcode loadOpcode(MachineValueClass cls) {
  if (cls == MachineValueClass::Gpr32) return MachineOpcode::Load32;
  if (cls == MachineValueClass::Gpr64) return MachineOpcode::Load64;
  if (cls == MachineValueClass::Fpr32) return MachineOpcode::LoadFloat32;
  return MachineOpcode::LoadFloat64;
}

MachineOpcode storeOpcode(MachineValueClass cls) {
  if (cls == MachineValueClass::Gpr32) return MachineOpcode::Store32;
  if (cls == MachineValueClass::Gpr64) return MachineOpcode::Store64;
  if (cls == MachineValueClass::Fpr32) return MachineOpcode::StoreFloat32;
  return MachineOpcode::StoreFloat64;
}

std::size_t classSize(MachineValueClass cls) {
  return cls == MachineValueClass::Gpr64 || cls == MachineValueClass::Fpr64 ? 8 : 4;
}

void splitHighPressureLiveThroughValues(MachineFunction& function,
                                        const std::vector<MachineLoop>& loops,
                                        const FlowInfo& flow) {
  for (const MachineLoop& loop : loops) {
    if (loop.preheader < 0 || loop.exit < 0) continue;
    bool exitOnlyFromLoop = true;
    for (int predecessor : flow.predecessors[static_cast<std::size_t>(loop.exit)]) {
      if (loop.blocks.find(predecessor) == loop.blocks.end()) exitOnlyFromLoop = false;
    }
    if (!exitOnlyFromLoop) continue;

    int gprPressure = 0;
    int fprPressure = 0;
    for (int value : flow.liveIn[static_cast<std::size_t>(loop.header)]) {
      (isGpr(function.virtualRegisters[static_cast<std::size_t>(value)]) ? gprPressure
                                                                        : fprPressure)++;
    }
    int gprToSplit = std::max(0, gprPressure - 18);
    int fprToSplit = std::max(0, fprPressure - 14);
    if (gprToSplit == 0 && fprToSplit == 0) continue;

    std::unordered_set<int> touchedInside;
    for (int blockId : loop.blocks) {
      const MachineBlock& block = function.blocks[static_cast<std::size_t>(blockId)];
      for (const MachineInstruction& instruction : block.instructions) {
        if (instruction.definition >= 0) touchedInside.insert(instruction.definition);
        for (int use : instructionUses(instruction)) touchedInside.insert(use);
      }
      for (int use : terminatorUses(block.terminator)) touchedInside.insert(use);
    }

    std::vector<int> candidates;
    for (int value : flow.liveIn[static_cast<std::size_t>(loop.header)]) {
      if (touchedInside.find(value) != touchedInside.end()) continue;
      bool usedAfter = false;
      for (const MachineBlock& block : function.blocks) {
        if (!dominates(flow, loop.exit, block.id)) continue;
        for (const MachineInstruction& instruction : block.instructions) {
          std::vector<int> uses = instructionUses(instruction);
          usedAfter |= std::find(uses.begin(), uses.end(), value) != uses.end();
        }
        std::vector<int> uses = terminatorUses(block.terminator);
        usedAfter |= std::find(uses.begin(), uses.end(), value) != uses.end();
      }
      if (usedAfter) candidates.push_back(value);
    }
    std::sort(candidates.begin(), candidates.end(), [&](int lhs, int rhs) {
      return function.spillWeights[static_cast<std::size_t>(lhs)] <
             function.spillWeights[static_cast<std::size_t>(rhs)];
    });

    for (int value : candidates) {
      MachineValueClass cls = function.virtualRegisters[static_cast<std::size_t>(value)];
      int& remaining = isGpr(cls) ? gprToSplit : fprToSplit;
      if (remaining == 0) continue;

      MachineStackObject object;
      object.size = classSize(cls);
      object.alignment = object.size;
      int stackObject = static_cast<int>(function.stackObjects.size());
      function.stackObjects.push_back(object);

      MachineOperand slot;
      slot.kind = MachineOperandKind::StackObject;
      slot.valueClass = MachineValueClass::Gpr64;
      slot.stackObject = stackObject;
      MachineOperand oldValue;
      oldValue.kind = MachineOperandKind::VirtualRegister;
      oldValue.valueClass = cls;
      oldValue.virtualRegister = value;

      MachineInstruction store;
      store.opcode = storeOpcode(cls);
      store.operands.push_back(oldValue);
      store.address.base = slot;
      function.blocks[static_cast<std::size_t>(loop.preheader)].instructions.push_back(
          std::move(store));

      int reloaded = static_cast<int>(function.virtualRegisters.size());
      function.virtualRegisters.push_back(cls);
      function.spillWeights.push_back(function.spillWeights[static_cast<std::size_t>(value)]);
      MachineInstruction load;
      load.opcode = loadOpcode(cls);
      load.definition = reloaded;
      load.address.base = slot;
      function.blocks[static_cast<std::size_t>(loop.exit)].instructions.insert(
          function.blocks[static_cast<std::size_t>(loop.exit)].instructions.begin(),
          std::move(load));
      rewriteDominatedUses(function, flow, loop.exit, value, reloaded);
      --remaining;
    }
  }
}

}  // namespace

void optimizeAArch64Machine(MachineModule& module) {
  for (MachineFunction& function : module.functions) {
    simplifyMachineControlFlow(function);
    sinkPureComputations(function);
    FlowInfo flow = analyzeFlow(function);
    std::vector<MachineLoop> loops = findNaturalLoops(function, flow);
    applyLoopAwareWeights(function, loops);
    splitHighPressureLiveThroughValues(function, loops, flow);
  }
}

void scheduleAArch64Machine(MachineModule& module) {
  for (MachineFunction& function : module.functions) {
    foldPostAllocationSelectDiamonds(function);
    retargetPostAllocationCopyDefinitions(function);
    removeCoalescedCopies(function);
    simplifyMachineControlFlow(function);
    FlowInfo flow = analyzeFlow(function);
    std::vector<MachineLoop> loops = findNaturalLoops(function, flow);
    if (loops.empty()) continue;
    scheduleLoopBlocks(function, loops);
    retargetPostAllocationCopyDefinitions(function);
    removeCoalescedCopies(function);
  }
}

}  // namespace mc
