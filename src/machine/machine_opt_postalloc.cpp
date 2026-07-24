#include "machine_optimization_internal.h"

#include <algorithm>
#include <cstddef>
#include <utility>

namespace mc::machine_opt_detail {

bool sameAllocatedRegister(const MachineFunction& function, int lhs, int rhs) {
  if (lhs < 0 || rhs < 0) return false;
  if (lhs == rhs) return true;
  const MachineRegisterLocation& lhsLocation =
      function.allocation.at(static_cast<std::size_t>(lhs));
  const MachineRegisterLocation& rhsLocation =
      function.allocation.at(static_cast<std::size_t>(rhs));
  return !lhsLocation.spilled && !rhsLocation.spilled &&
         isGpr(function.virtualRegisters.at(static_cast<std::size_t>(lhs))) ==
             isGpr(function.virtualRegisters.at(static_cast<std::size_t>(rhs))) &&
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

}  // namespace mc::machine_opt_detail
