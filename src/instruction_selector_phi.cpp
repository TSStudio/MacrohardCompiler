#include "instruction_selector_internal.h"

#include <algorithm>
#include <stdexcept>
#include <utility>

namespace mc::isel_detail {

void FunctionSelector::emitParallelCopies(int blockId, std::vector<PendingCopy> pending) {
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

void FunctionSelector::createPhiEdgeBlocks() {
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

}  // namespace mc::isel_detail
