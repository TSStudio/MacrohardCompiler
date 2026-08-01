#include "machine_optimization_internal.h"

#include <cstdint>
#include <map>
#include <utility>

namespace mc::machine_opt_detail {
namespace {

struct SignedDivisionMagic {
    std::int32_t multiplier = 0;
    int shift = 0;
};

SignedDivisionMagic signedDivisionMagic(std::int32_t divisor) {
    const std::uint32_t absolute =
        divisor < 0
            ? static_cast<std::uint32_t>(-static_cast<std::int64_t>(divisor))
            : static_cast<std::uint32_t>(divisor);
    constexpr std::uint32_t two31 = 0x80000000U;
    const std::uint32_t threshold =
        two31 + (static_cast<std::uint32_t>(divisor) >> 31U);
    const std::uint32_t anc = threshold - 1U - threshold % absolute;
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
    } while (quotient1 < delta ||
             (quotient1 == delta && remainder1 == 0));

    std::int32_t multiplier =
        static_cast<std::int32_t>(quotient2 + 1U);
    if (divisor < 0) multiplier = static_cast<std::int32_t>(-multiplier);
    return {multiplier, power - 32};
}

int newVirtual(MachineFunction& function, double spillWeight) {
    const int result = static_cast<int>(function.virtualRegisters.size());
    function.virtualRegisters.push_back(MachineValueClass::Gpr32);
    function.spillWeights.push_back(spillWeight);
    return result;
}

MachineOperand virtualOperand(int value) {
    MachineOperand result;
    result.kind = MachineOperandKind::VirtualRegister;
    result.valueClass = MachineValueClass::Gpr32;
    result.virtualRegister = value;
    return result;
}

MachineOperand immediateOperand(std::int64_t value) {
    MachineOperand result;
    result.kind = MachineOperandKind::IntegerImmediate;
    result.valueClass = MachineValueClass::Gpr32;
    result.integer = value;
    return result;
}

MachineInstruction makeInstruction(SourceLocation loc, MachineOpcode opcode,
                                   int definition,
                                   std::vector<MachineOperand> operands) {
    MachineInstruction result;
    result.loc = loc;
    result.opcode = opcode;
    result.definition = definition;
    result.operands = std::move(operands);
    return result;
}

struct MaterializedDivisor {
    std::int32_t value = 1;
    int multiplier = -1;
    int divisor = -1;
    SignedDivisionMagic magic;
};

MaterializedDivisor& materializeDivisor(
    MachineFunction& function, MachineBlock& preheader, std::int32_t divisor,
    double spillWeight,
    std::map<std::int32_t, MaterializedDivisor>& materialized) {
    auto [found, inserted] = materialized.try_emplace(divisor);
    if (!inserted) return found->second;

    MaterializedDivisor& result = found->second;
    result.value = divisor;
    result.magic = signedDivisionMagic(divisor);
    result.multiplier = newVirtual(function, spillWeight);
    preheader.instructions.push_back(makeInstruction(
        preheader.terminator.loc, MachineOpcode::Copy, result.multiplier,
        {immediateOperand(result.magic.multiplier)}));
    result.divisor = newVirtual(function, spillWeight);
    preheader.instructions.push_back(makeInstruction(
        preheader.terminator.loc, MachineOpcode::Copy, result.divisor,
        {immediateOperand(divisor)}));
    return result;
}

bool expandInstruction(MachineFunction& function,
                       const MachineInstruction& instruction,
                       MaterializedDivisor& divisor,
                       std::vector<MachineInstruction>& replacement) {
    if (instruction.operands.size() != 2 ||
        instruction.operands[0].kind != MachineOperandKind::VirtualRegister) {
        return false;
    }
    const double weight =
        function.spillWeights[static_cast<std::size_t>(instruction.definition)];
    const MachineOperand dividend = instruction.operands[0];
    int quotient = newVirtual(function, weight);
    replacement.push_back(makeInstruction(
        instruction.loc, MachineOpcode::SignedMulHigh32, quotient,
        {dividend, virtualOperand(divisor.multiplier)}));

    if (divisor.value > 0 && divisor.magic.multiplier < 0) {
        const int adjusted = newVirtual(function, weight);
        replacement.push_back(makeInstruction(
            instruction.loc, MachineOpcode::Add32, adjusted,
            {virtualOperand(quotient), dividend}));
        quotient = adjusted;
    } else if (divisor.value < 0 && divisor.magic.multiplier > 0) {
        const int adjusted = newVirtual(function, weight);
        replacement.push_back(makeInstruction(
            instruction.loc, MachineOpcode::Sub32, adjusted,
            {virtualOperand(quotient), dividend}));
        quotient = adjusted;
    }
    if (divisor.magic.shift != 0) {
        const int shifted = newVirtual(function, weight);
        replacement.push_back(makeInstruction(
            instruction.loc, MachineOpcode::ShiftRightArithmetic32, shifted,
            {virtualOperand(quotient), immediateOperand(divisor.magic.shift)}));
        quotient = shifted;
    }
    const int sign = newVirtual(function, weight);
    replacement.push_back(makeInstruction(
        instruction.loc, MachineOpcode::ShiftRightLogical32, sign,
        {virtualOperand(quotient), immediateOperand(31)}));

    if (instruction.opcode == MachineOpcode::SignedDiv32) {
        replacement.push_back(makeInstruction(
            instruction.loc, MachineOpcode::Add32, instruction.definition,
            {virtualOperand(quotient), virtualOperand(sign)}));
        return true;
    }

    const int finalQuotient = newVirtual(function, weight);
    replacement.push_back(makeInstruction(
        instruction.loc, MachineOpcode::Add32, finalQuotient,
        {virtualOperand(quotient), virtualOperand(sign)}));
    replacement.push_back(makeInstruction(
        instruction.loc, MachineOpcode::MulSub32, instruction.definition,
        {virtualOperand(finalQuotient), virtualOperand(divisor.divisor),
         dividend}));
    return true;
}

}  // namespace

bool expandLoopConstantDivision(MachineFunction& function,
                                const std::vector<MachineLoop>& loops) {
    bool changed = false;
    for (const MachineLoop& loop : loops) {
        if (loop.preheader < 0) continue;
        MachineBlock& preheader =
            function.blocks[static_cast<std::size_t>(loop.preheader)];
        std::map<std::int32_t, MaterializedDivisor> materialized;
        for (int blockId : loop.blocks) {
            MachineBlock& block = function.blocks[static_cast<std::size_t>(blockId)];
            std::vector<MachineInstruction> rewritten;
            rewritten.reserve(block.instructions.size());
            for (const MachineInstruction& instruction : block.instructions) {
                if ((instruction.opcode != MachineOpcode::SignedDiv32 &&
                     instruction.opcode != MachineOpcode::SignedRem32) ||
                    instruction.operands.size() != 2 ||
                    instruction.operands[1].kind !=
                        MachineOperandKind::IntegerImmediate ||
                    instruction.operands[1].integer == 0) {
                    rewritten.push_back(instruction);
                    continue;
                }
                const std::int32_t divisor = static_cast<std::int32_t>(
                    instruction.operands[1].integer);
                const std::uint32_t absolute =
                    divisor < 0
                        ? static_cast<std::uint32_t>(
                              -static_cast<std::int64_t>(divisor))
                        : static_cast<std::uint32_t>(divisor);
                if (absolute <= 1 || (absolute & (absolute - 1U)) == 0) {
                    rewritten.push_back(instruction);
                    continue;
                }
                const double weight =
                    function.spillWeights[static_cast<std::size_t>(
                        instruction.definition)];
                MaterializedDivisor& constants = materializeDivisor(
                    function, preheader, divisor, weight, materialized);
                if (!expandInstruction(function, instruction, constants, rewritten)) {
                    rewritten.push_back(instruction);
                    continue;
                }
                changed = true;
            }
            block.instructions = std::move(rewritten);
        }
    }
    return changed;
}

}  // namespace mc::machine_opt_detail
