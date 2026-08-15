#pragma once

#include "machine_ir.h"

#include <cstddef>
#include <unordered_set>
#include <vector>

namespace mc::machine_opt_detail {

struct FlowInfo {
    std::vector<std::vector<int>> predecessors;
    std::vector<std::vector<bool>> dominators;
    std::vector<std::unordered_set<int>> liveIn;
    std::vector<std::unordered_set<int>> liveOut;
};

struct MachineLoop {
    int header = -1;
    int latch = -1;
    int preheader = -1;
    int exit = -1;
    std::unordered_set<int> blocks;
};

enum class A53IssueClass {
    SimpleInteger,
    MultiplyDivide,
    LoadStore,
    FloatingPoint,
    Other,
};

bool isGpr(MachineValueClass cls);
void rebuildMachineSuccessors(MachineBlock& block);
void simplifyMachineControlFlow(MachineFunction& function);

void collectOperand(const MachineOperand& operand, std::vector<int>& uses);
std::vector<int> instructionUses(const MachineInstruction& instruction);
std::vector<int> terminatorUses(const MachineTerminator& terminator);
bool isSinkable(const MachineInstruction& instruction);
bool isTimingCall(const MachineInstruction& instruction);
bool instructionUsesValue(const MachineInstruction& instruction, int value);
bool isLoad(const MachineInstruction& instruction);
bool isStore(const MachineInstruction& instruction);
bool isMemoryBarrier(const MachineInstruction& instruction);
bool sameOperand(const MachineOperand& lhs, const MachineOperand& rhs);
bool mayFormLoadStorePair(const MachineInstruction& lhs,
                          const MachineInstruction& rhs);
A53IssueClass issueClass(const MachineInstruction& instruction);
int instructionLatency(const MachineInstruction& instruction);
int estimatedRequiredInstructionGap(const MachineInstruction& instruction);
bool complementaryIssueClasses(A53IssueClass lhs, A53IssueClass rhs);

void sinkPureComputations(MachineFunction& function);
void formAdjacentStorePairs(MachineFunction& function);
bool expandLoopConstantDivision(MachineFunction& function,
                                const std::vector<MachineLoop>& loops);
bool materializeLoopMultiplyConstants(
    MachineFunction& function, const std::vector<MachineLoop>& loops);
FlowInfo analyzeFlow(const MachineFunction& function);
std::vector<MachineLoop> findNaturalLoops(const MachineFunction& function,
                                          const FlowInfo& flow);

bool sameAllocatedRegister(const MachineFunction& function, int lhs, int rhs);
void retargetPostAllocationCopyDefinitions(MachineFunction& function);
void removeCoalescedCopies(MachineFunction& function);
void foldPostAllocationSelectDiamonds(MachineFunction& function);

bool definitionConflictsWithUses(const MachineFunction& function, int definition,
                                 const std::vector<int>& uses);
bool hasSpilledOperand(const MachineFunction& function,
                       const MachineInstruction& instruction);
bool isSchedulingBarrier(const MachineFunction& function,
                         const MachineInstruction& instruction);
void scheduleA53Region(const MachineFunction& function,
                       std::vector<MachineInstruction>& instructions,
                       std::size_t begin, std::size_t end);
void scheduleLoopBlocks(MachineFunction& function,
                        const std::vector<MachineLoop>& loops);
void scheduleVirtualLoopBlocks(MachineFunction& function,
                               const std::vector<MachineLoop>& loops,
                               const FlowInfo& flow);

void applyLoopAwareWeights(MachineFunction& function,
                           const std::vector<MachineLoop>& loops);
bool dominates(const FlowInfo& flow, int dominator, int block);
void rewriteOperand(MachineOperand& operand, int from, int to);
void rewriteDominatedUses(MachineFunction& function, const FlowInfo& flow, int exit,
                          int from, int to);
MachineOpcode loadOpcode(MachineValueClass cls);
MachineOpcode storeOpcode(MachineValueClass cls);
std::size_t classSize(MachineValueClass cls);
void splitHighPressureLiveThroughValues(MachineFunction& function,
                                        const std::vector<MachineLoop>& loops,
                                        const FlowInfo& flow);

}  // namespace mc::machine_opt_detail
