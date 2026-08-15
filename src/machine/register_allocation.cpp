#include "machine_ir.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <queue>
#include <stdexcept>
#include <unordered_set>
#include <utility>

namespace mc {

namespace {

constexpr int kGprColorCount = 9;
constexpr int kLeafCallerSavedGprColorCount = 10;
constexpr int kLeafGprColorCount = 20;
constexpr int kFprColorCount = 8;
constexpr int kMixedFprColorCount = 16;

bool isGpr(MachineValueClass valueClass) {
    return valueClass == MachineValueClass::Gpr32 || valueClass == MachineValueClass::Gpr64;
}

bool isVector(MachineValueClass valueClass) {
    return valueClass == MachineValueClass::Vec64 ||
           valueClass == MachineValueClass::Vec128;
}

bool sameBank(MachineValueClass lhs, MachineValueClass rhs) {
    return isGpr(lhs) == isGpr(rhs);
}

std::size_t valueSize(MachineValueClass valueClass) {
    if (valueClass == MachineValueClass::Vec128) return 16;
    if (valueClass == MachineValueClass::Gpr64 || valueClass == MachineValueClass::Fpr64 ||
        valueClass == MachineValueClass::Vec64) {
        return 8;
    }
    return 4;
}

std::size_t alignTo(std::size_t value, std::size_t alignment) {
    return (value + alignment - 1) / alignment * alignment;
}

class BitSet {
public:
    explicit BitSet(std::size_t size = 0) : words_((size + 63) / 64, 0) {}

    void set(int bit) {
        if (bit >= 0) words_[static_cast<std::size_t>(bit) / 64] |= 1ULL << (bit % 64);
    }

    void reset(int bit) {
        if (bit >= 0) words_[static_cast<std::size_t>(bit) / 64] &= ~(1ULL << (bit % 64));
    }

    bool test(int bit) const {
        return bit >= 0 &&
               (words_[static_cast<std::size_t>(bit) / 64] & (1ULL << (bit % 64))) != 0;
    }

    void unite(const BitSet& other) {
        for (std::size_t i = 0; i < words_.size(); ++i) words_[i] |= other.words_[i];
    }

    void subtract(const BitSet& other) {
        for (std::size_t i = 0; i < words_.size(); ++i) words_[i] &= ~other.words_[i];
    }

    bool operator==(const BitSet& other) const { return words_ == other.words_; }
    bool operator!=(const BitSet& other) const { return !(*this == other); }

    template <typename Visitor>
    void forEach(Visitor visitor) const {
        for (std::size_t wordIndex = 0; wordIndex < words_.size(); ++wordIndex) {
            std::uint64_t word = words_[wordIndex];
            while (word != 0) {
                int bit = __builtin_ctzll(word);
                visitor(static_cast<int>(wordIndex * 64 + static_cast<std::size_t>(bit)));
                word &= word - 1;
            }
        }
    }

private:
    std::vector<std::uint64_t> words_;
};

void collectOperand(const MachineOperand& operand, std::vector<int>& uses) {
    if (operand.kind == MachineOperandKind::VirtualRegister) {
        uses.push_back(operand.virtualRegister);
    }
}

std::vector<int> instructionUses(const MachineInstruction& instruction) {
    std::vector<int> result;
    for (const MachineOperand& operand : instruction.operands) collectOperand(operand, result);
    collectOperand(instruction.address.base, result);
    return result;
}

std::vector<int> terminatorUses(const MachineTerminator& terminator) {
    std::vector<int> result;
    collectOperand(terminator.condition, result);
    for (const MachineOperand& operand : terminator.compareOperands) collectOperand(operand, result);
    collectOperand(terminator.returnValue, result);
    return result;
}

bool hasLegacyCallerSavedClobber(MachineOpcode opcode) {
    switch (opcode) {
        case MachineOpcode::Call:
        case MachineOpcode::ParallelFor:
        case MachineOpcode::VectorDotI32:
        case MachineOpcode::VectorConditionalDotI32:
        case MachineOpcode::VectorConditionalDotRowI32:
        case MachineOpcode::VectorCopyI32:
        case MachineOpcode::VectorStencil2DI32:
        case MachineOpcode::VectorPartitionedRowBlockI32:
        case MachineOpcode::VectorMapReduceI32:
            return true;
        default:
            return false;
    }
}

bool clobbersSimdBank(MachineOpcode opcode) {
    switch (opcode) {
        case MachineOpcode::VectorMulAddI32:
        case MachineOpcode::VectorDotI32:
        case MachineOpcode::VectorConditionalDotI32:
        case MachineOpcode::VectorConditionalDotRowI32:
        case MachineOpcode::VectorDotRowI32:
        case MachineOpcode::VectorCopyI32:
        case MachineOpcode::VectorStencil2DI32:
        case MachineOpcode::VectorPartitionedRowBlockI32:
        case MachineOpcode::VectorFill2I32:
        case MachineOpcode::VectorIotaFillI32:
        case MachineOpcode::VectorAxpyI32:
        case MachineOpcode::VectorAxpyF32:
        case MachineOpcode::VectorAffineI32:
        case MachineOpcode::VectorDivAddF32:
        case MachineOpcode::VectorMapReduceI32:
            return true;
        default:
            return false;
    }
}

void addInterference(std::vector<std::unordered_set<int>>& graph,
                     const std::vector<MachineValueClass>& classes, int lhs, int rhs) {
    if (lhs < 0 || rhs < 0 || lhs == rhs || !sameBank(classes[lhs], classes[rhs])) return;
    graph[lhs].insert(rhs);
    graph[rhs].insert(lhs);
}

struct AllocationGraph {
    std::vector<std::unordered_set<int>> interference;
    std::vector<std::unordered_set<int>> preferences;
    std::vector<int> abiColorPreferences;
    std::vector<bool> liveAcrossCall;
};

AllocationGraph buildGraph(const MachineFunction& function, AArch64Target target) {
    std::size_t registerCount = function.virtualRegisters.size();
    std::size_t blockCount = function.blocks.size();
    std::vector<BitSet> blockUse(blockCount, BitSet(registerCount));
    std::vector<BitSet> blockDef(blockCount, BitSet(registerCount));
    std::vector<BitSet> liveIn(blockCount, BitSet(registerCount));
    std::vector<BitSet> liveOut(blockCount, BitSet(registerCount));

    for (const MachineBlock& block : function.blocks) {
        BitSet& uses = blockUse[block.id];
        BitSet& defs = blockDef[block.id];
        for (const MachineInstruction& instruction : block.instructions) {
            for (int use : instructionUses(instruction)) {
                if (!defs.test(use)) uses.set(use);
            }
            if (instruction.definition >= 0) defs.set(instruction.definition);
        }
        for (int use : terminatorUses(block.terminator)) {
            if (!defs.test(use)) uses.set(use);
        }
    }

    bool changed = true;
    while (changed) {
        changed = false;
        for (std::size_t reverse = blockCount; reverse-- > 0;) {
            const MachineBlock& block = function.blocks[reverse];
            BitSet newOut(registerCount);
            for (int successor : block.successors) newOut.unite(liveIn[successor]);
            BitSet newIn = newOut;
            newIn.subtract(blockDef[reverse]);
            newIn.unite(blockUse[reverse]);
            if (newOut != liveOut[reverse] || newIn != liveIn[reverse]) {
                liveOut[reverse] = std::move(newOut);
                liveIn[reverse] = std::move(newIn);
                changed = true;
            }
        }
    }

    AllocationGraph result;
    result.interference.resize(registerCount);
    result.preferences.resize(registerCount);
    result.abiColorPreferences.resize(registerCount, -1);
    result.liveAcrossCall.resize(registerCount, false);
    auto preferAbiColor = [&](int value, int color) {
        if (value < 0) return;
        int& preference = result.abiColorPreferences[static_cast<std::size_t>(value)];
        if (preference == -1) {
            preference = color;
        } else if (preference >= 0 && preference != color) {
            preference = -2;
        }
    };
    for (const MachineBlock& block : function.blocks) {
        BitSet live = liveOut[block.id];
        for (int use : terminatorUses(block.terminator)) live.set(use);
        for (std::size_t reverse = block.instructions.size(); reverse-- > 0;) {
            const MachineInstruction& instruction = block.instructions[reverse];
            std::vector<int> uses = instructionUses(instruction);
            int definition = instruction.definition;
            const bool legacyClobber =
                hasLegacyCallerSavedClobber(instruction.opcode);
            if (legacyClobber || clobbersSimdBank(instruction.opcode)) {
                live.forEach([&](int value) {
                    if (value != definition &&
                        (legacyClobber ||
                         isVector(function.virtualRegisters[static_cast<std::size_t>(value)]))) {
                        result.liveAcrossCall[static_cast<std::size_t>(value)] = true;
                    }
                });
            }
            int copySource = -1;
            if (instruction.opcode == MachineOpcode::ParameterRegister && definition >= 0) {
                preferAbiColor(definition, instruction.abiRegister);
            }
            if (instruction.opcode == MachineOpcode::Call) {
                int nextGpr = 0;
                int nextFpr = 0;
                for (std::size_t index = 0; index < instruction.operands.size(); ++index) {
                    const MachineOperand& operand = instruction.operands[index];
                    bool floating = !isGpr(operand.valueClass);
                    bool appleVariadic = target == AArch64Target::AppleSilicon &&
                                         instruction.symbol == "putf" && index > 0;
                    int& nextRegister = floating ? nextFpr : nextGpr;
                    if (appleVariadic || nextRegister >= 8) continue;
                    if (operand.kind == MachineOperandKind::VirtualRegister) {
                        preferAbiColor(operand.virtualRegister, nextRegister);
                    }
                    ++nextRegister;
                }
                if (definition >= 0) preferAbiColor(definition, 0);
            }
            if (instruction.opcode == MachineOpcode::Copy && uses.size() == 1) {
                copySource = uses.front();
                if (definition >= 0 && sameBank(function.virtualRegisters[definition],
                                                function.virtualRegisters[copySource])) {
                    result.preferences[definition].insert(copySource);
                    result.preferences[copySource].insert(definition);
                }
            }
            if (instruction.opcode == MachineOpcode::FixedVectorMulAddI32 &&
                definition >= 0 && instruction.operands.size() == 3 &&
                instruction.operands[2].kind ==
                    MachineOperandKind::VirtualRegister) {
                const int addend = instruction.operands[2].virtualRegister;
                if (sameBank(function.virtualRegisters[definition],
                             function.virtualRegisters[addend])) {
                    result.preferences[definition].insert(addend);
                    result.preferences[addend].insert(definition);
                }
            }
            if (definition >= 0) {
                live.forEach([&](int value) {
                    if (value != copySource) {
                        addInterference(result.interference, function.virtualRegisters, definition, value);
                    }
                });
                live.reset(definition);
            }
            for (int use : uses) live.set(use);
        }
    }
    return result;
}

void colorBank(MachineFunction& function, const AllocationGraph& graph, bool gprBank) {
    int registerCount = static_cast<int>(function.virtualRegisters.size());
    int colorCount = gprBank ? (function.callerSavedAllocation ? kLeafGprColorCount
                                                               : kGprColorCount)
                             : (function.callerSavedAllocation ? kMixedFprColorCount
                                                               : kFprColorCount);
    auto firstAllowedColor = [&](int value) {
        if (!graph.liveAcrossCall[value]) return 0;
        if (isVector(function.virtualRegisters[value])) return colorCount;
        if (!function.callerSavedAllocation) return 0;
        return gprBank ? kLeafCallerSavedGprColorCount : kFprColorCount;
    };
    auto allowedColorCount = [&](int value) { return colorCount - firstAllowedColor(value); };
    std::vector<bool> active(registerCount, false);
    std::vector<int> degree(registerCount, 0);
    std::queue<int> lowDegree;
    int remaining = 0;

    for (int value = 0; value < registerCount; ++value) {
        if (isGpr(function.virtualRegisters[value]) != gprBank) continue;
        active[value] = true;
        degree[value] = static_cast<int>(graph.interference[value].size());
        ++remaining;
    }
    for (int value = 0; value < registerCount; ++value) {
        if (active[value] && degree[value] < allowedColorCount(value)) lowDegree.push(value);
    }

    std::vector<int> stack;
    stack.reserve(static_cast<std::size_t>(remaining));
    while (remaining > 0) {
        int selected = -1;
        while (!lowDegree.empty()) {
            int candidate = lowDegree.front();
            lowDegree.pop();
            if (active[candidate] && degree[candidate] < allowedColorCount(candidate)) {
                selected = candidate;
                break;
            }
        }
        if (selected < 0) {
            double bestCost = std::numeric_limits<double>::infinity();
            for (int candidate = 0; candidate < registerCount; ++candidate) {
                if (!active[candidate]) continue;
                double weight = std::max(1.0, function.spillWeights[candidate]);
                double cost = weight / std::max(1, degree[candidate]);
                if (cost < bestCost) {
                    bestCost = cost;
                    selected = candidate;
                }
            }
        }
        active[selected] = false;
        --remaining;
        stack.push_back(selected);
        for (int neighbor : graph.interference[selected]) {
            if (!active[neighbor]) continue;
            --degree[neighbor];
            if (degree[neighbor] < allowedColorCount(neighbor)) lowDegree.push(neighbor);
        }
    }

    while (!stack.empty()) {
        int value = stack.back();
        stack.pop_back();
        std::vector<bool> unavailable(static_cast<std::size_t>(colorCount), false);
        for (int candidate = 0; candidate < firstAllowedColor(value); ++candidate) {
            unavailable[static_cast<std::size_t>(candidate)] = true;
        }
        for (int neighbor : graph.interference[value]) {
            const MachineRegisterLocation& location = function.allocation[neighbor];
            if (!location.spilled && location.physicalRegister >= 0 &&
                isGpr(function.virtualRegisters[neighbor]) == gprBank) {
                unavailable[location.physicalRegister] = true;
            }
        }

        int color = -1;
        for (int partner : graph.preferences[value]) {
            const MachineRegisterLocation& preferred = function.allocation[partner];
            if (!preferred.spilled && preferred.physicalRegister >= 0 &&
                preferred.physicalRegister < colorCount && !unavailable[preferred.physicalRegister]) {
                color = preferred.physicalRegister;
                break;
            }
        }
        if (color < 0 && function.callerSavedAllocation) {
            int preferred = graph.abiColorPreferences[static_cast<std::size_t>(value)];
            if (preferred >= 0 && preferred < colorCount && !unavailable[preferred]) {
                color = preferred;
            }
        }
        if (color < 0) {
            for (int candidate = 0; candidate < colorCount; ++candidate) {
                if (!unavailable[candidate]) {
                    color = candidate;
                    break;
                }
            }
        }
        if (color < 0) {
            function.allocation[value].spilled = true;
        } else {
            function.allocation[value].physicalRegister = color;
        }
    }
}

std::size_t outgoingArgumentSize(const MachineInstruction& call, AArch64Target target) {
    int nextGpr = 0;
    int nextFpr = 0;
    std::size_t stackOffset = 0;
    for (std::size_t i = 0; i < call.operands.size(); ++i) {
        MachineValueClass cls = call.operands[i].valueClass;
        bool floating = !isGpr(cls);
        bool appleVariadic = target == AArch64Target::AppleSilicon && call.symbol == "putf" && i > 0;
        int& nextRegister = floating ? nextFpr : nextGpr;
        if (!appleVariadic && nextRegister < 8) {
            ++nextRegister;
            continue;
        }
        std::size_t size = valueSize(cls);
        std::size_t alignment = target == AArch64Target::AppleSilicon ? size : std::max<std::size_t>(8, size);
        stackOffset = alignTo(stackOffset, alignment);
        stackOffset += target == AArch64Target::AppleSilicon ? size : std::max<std::size_t>(8, size);
    }
    return alignTo(stackOffset, 16);
}

void layoutFrame(MachineFunction& function, AArch64Target target) {
    function.outgoingStackSize = 0;
    for (const MachineBlock& block : function.blocks) {
        for (const MachineInstruction& instruction : block.instructions) {
            if (instruction.opcode == MachineOpcode::Call ||
                instruction.opcode == MachineOpcode::ParallelFor) {
                function.outgoingStackSize =
                    std::max(function.outgoingStackSize, outgoingArgumentSize(instruction, target));
            }
        }
    }

    std::size_t offset = function.outgoingStackSize;
    for (MachineStackObject& object : function.stackObjects) {
        offset = alignTo(offset, object.alignment);
        object.offset = offset;
        offset += object.size;
    }

    function.spillOffsets.clear();
    for (std::size_t value = 0; value < function.allocation.size(); ++value) {
        MachineRegisterLocation& location = function.allocation[value];
        if (!location.spilled) continue;
        const std::size_t size =
            function.virtualRegisters[value] == MachineValueClass::Vec128 ? 16 : 8;
        offset = alignTo(offset, size);
        location.spillSlot = static_cast<int>(function.spillOffsets.size());
        function.spillOffsets.push_back(offset);
        offset += size;
    }

    std::unordered_set<int> gprColors;
    std::unordered_set<int> fprColors;
    for (std::size_t value = 0; value < function.allocation.size(); ++value) {
        const MachineRegisterLocation& location = function.allocation[value];
        if (location.spilled || location.physicalRegister < 0) continue;
        if (isGpr(function.virtualRegisters[value]))
            gprColors.insert(location.physicalRegister);
        else
            fprColors.insert(location.physicalRegister);
    }
    if (!function.callerSavedAllocation) {
        function.usedGprColors.assign(gprColors.begin(), gprColors.end());
        function.usedFprColors.assign(fprColors.begin(), fprColors.end());
    } else {
        for (int color : gprColors) {
            if (color >= kLeafCallerSavedGprColorCount) function.usedGprColors.push_back(color);
        }
        for (int color : fprColors) {
            if (color >= kFprColorCount) function.usedFprColors.push_back(color);
        }
    }
    std::sort(function.usedGprColors.begin(), function.usedGprColors.end());
    std::sort(function.usedFprColors.begin(), function.usedFprColors.end());

    for (int color : function.usedGprColors) {
        (void)color;
        offset = alignTo(offset, 8);
        function.gprSaveOffsets.push_back(offset);
        offset += 8;
    }
    for (int color : function.usedFprColors) {
        (void)color;
        offset = alignTo(offset, 8);
        function.fprSaveOffsets.push_back(offset);
        offset += 8;
    }
    function.frameSize = alignTo(offset, 16);
}

std::size_t spillCount(const MachineFunction& function) {
    return static_cast<std::size_t>(std::count_if(
        function.allocation.begin(), function.allocation.end(),
        [](const MachineRegisterLocation& location) { return location.spilled; }));
}

double weightedSpillCost(const MachineFunction& function) {
    double cost = 0.0;
    for (std::size_t value = 0; value < function.allocation.size(); ++value) {
        if (function.allocation[value].spilled) {
            cost += std::max(1.0, function.spillWeights[value]);
        }
    }
    return cost;
}

std::size_t nonCoalescedCopyCount(const MachineFunction& function) {
    std::size_t count = 0;
    for (const MachineBlock& block : function.blocks) {
        for (const MachineInstruction& instruction : block.instructions) {
            if (instruction.opcode == MachineOpcode::ParameterRegister) {
                const MachineRegisterLocation& destination =
                    function.allocation[static_cast<std::size_t>(instruction.definition)];
                if (destination.spilled || destination.physicalRegister < 0) {
                    ++count;
                    continue;
                }
                int physical = instruction.abiRegister;
                if (isGpr(function.virtualRegisters[static_cast<std::size_t>(
                        instruction.definition)])) {
                    if (!function.callerSavedAllocation) {
                        physical = 19 + destination.physicalRegister;
                    } else if (destination.physicalRegister < 9) {
                        physical = destination.physicalRegister;
                    } else if (destination.physicalRegister == 9) {
                        physical = 13;
                    } else {
                        physical = 19 + (destination.physicalRegister - 10);
                    }
                } else {
                    physical = function.callerSavedAllocation
                                   ? destination.physicalRegister
                                   : 8 + destination.physicalRegister;
                }
                if (physical != instruction.abiRegister) ++count;
                continue;
            }
            if (instruction.opcode != MachineOpcode::Copy || instruction.definition < 0 ||
                instruction.operands.size() != 1 ||
                instruction.operands.front().kind != MachineOperandKind::VirtualRegister) {
                continue;
            }
            const MachineRegisterLocation& destination =
                function.allocation[static_cast<std::size_t>(instruction.definition)];
            const MachineRegisterLocation& source = function.allocation[static_cast<std::size_t>(
                instruction.operands.front().virtualRegister)];
            if (destination.spilled || source.spilled ||
                destination.physicalRegister != source.physicalRegister) {
                ++count;
            }
        }
    }
    return count;
}

}  // namespace

void allocateAArch64Function(MachineFunction& function, AArch64Target target) {
    bool hasStackParameter = false;
    for (const MachineBlock& block : function.blocks) {
        for (const MachineInstruction& instruction : block.instructions) {
            if (instruction.opcode == MachineOpcode::ParameterStack) hasStackParameter = true;
        }
    }
    function.callerSavedAllocation = false;
    function.allocation.assign(function.virtualRegisters.size(), MachineRegisterLocation{});
    function.spillOffsets.clear();
    function.usedGprColors.clear();
    function.usedFprColors.clear();
    function.gprSaveOffsets.clear();
    function.fprSaveOffsets.clear();
    AllocationGraph graph = buildGraph(function, target);
    colorBank(function, graph, true);
    colorBank(function, graph, false);
    std::vector<MachineRegisterLocation> calleeAllocation = function.allocation;
    std::size_t calleeSpills = spillCount(function);
    double calleeSpillCost = weightedSpillCost(function);
    std::size_t calleeCopies = nonCoalescedCopyCount(function);
    if (!hasStackParameter) {
        function.callerSavedAllocation = true;
        function.allocation.assign(function.virtualRegisters.size(), MachineRegisterLocation{});
        colorBank(function, graph, true);
        colorBank(function, graph, false);
        std::size_t callerSpills = spillCount(function);
        double callerSpillCost = weightedSpillCost(function);
        std::size_t callerCopies = nonCoalescedCopyCount(function);
        bool improvesSpills = callerSpillCost + 0.001 < calleeSpillCost;
        bool equalSpills = std::abs(callerSpillCost - calleeSpillCost) <= 0.001;
        if (!improvesSpills &&
            !(equalSpills && (callerSpills < calleeSpills ||
                              (callerSpills == calleeSpills && callerCopies <= calleeCopies)))) {
            function.callerSavedAllocation = false;
            function.allocation = std::move(calleeAllocation);
        }
    }
    layoutFrame(function, target);
}

void allocateAArch64Registers(MachineModule& module) {
    for (MachineFunction& function : module.functions) {
        allocateAArch64Function(function, module.target);
    }
}

}  // namespace mc
