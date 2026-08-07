#include "machine_optimization_internal.h"

#include <algorithm>
#include <cmath>
#include <utility>

namespace mc::machine_opt_detail {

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
  if (cls == MachineValueClass::Fpr64) return MachineOpcode::LoadFloat64;
  if (cls == MachineValueClass::Vec64) return MachineOpcode::LoadVector64;
  return MachineOpcode::LoadVector128;
}

MachineOpcode storeOpcode(MachineValueClass cls) {
  if (cls == MachineValueClass::Gpr32) return MachineOpcode::Store32;
  if (cls == MachineValueClass::Gpr64) return MachineOpcode::Store64;
  if (cls == MachineValueClass::Fpr32) return MachineOpcode::StoreFloat32;
  if (cls == MachineValueClass::Fpr64) return MachineOpcode::StoreFloat64;
  if (cls == MachineValueClass::Vec64) return MachineOpcode::StoreVector64;
  return MachineOpcode::StoreVector128;
}

std::size_t classSize(MachineValueClass cls) {
    if (cls == MachineValueClass::Vec128) return 16;
    return cls == MachineValueClass::Gpr64 || cls == MachineValueClass::Fpr64 ||
                   cls == MachineValueClass::Vec64
               ? 8
               : 4;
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

}  // namespace mc::machine_opt_detail
