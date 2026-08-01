#include "aarch64_emitter_internal.h"

#include <algorithm>
#include <cstdint>
#include <map>
#include <set>
#include <stdexcept>
#include <vector>

namespace mc::aarch64_detail {
namespace {

bool powerOfTwo(std::int64_t value) {
    return value > 0 && (value & (value - 1)) == 0;
}

bool leafNode(CfgVectorExprOpcode opcode) {
    return opcode == CfgVectorExprOpcode::Constant ||
           opcode == CfgVectorExprOpcode::Induction ||
           opcode == CfgVectorExprOpcode::Invariant;
}

}  // namespace

void FunctionEmitter::emitVectorMapReduce(
    const MachineInstruction& instruction) {
    if (instruction.operands.size() < 3 ||
        instruction.vectorExpression.empty() || instruction.immediate <= 1) {
        throw std::runtime_error("invalid vector map-reduction pseudo-op");
    }
    int root = -1;
    try {
        root = std::stoi(instruction.symbol);
    } catch (const std::exception&) {
        throw std::runtime_error("invalid vector map-reduction root");
    }
    const auto& nodes = instruction.vectorExpression;
    if (root < 0 || static_cast<std::size_t>(root) >= nodes.size()) {
        throw std::runtime_error("vector map-reduction root is out of range");
    }

    // Preserve all scalar inputs before entering the fixed-register NEON kernel.
    for (int index = 0; index < 3; ++index) {
        const std::string source =
            readOperand(instruction.operands[static_cast<std::size_t>(index)],
                        index);
        moveRegister("w" + std::to_string(14 + index), source,
                     MachineValueClass::Gpr32);
    }
    out_ << "  mov w9, w14\n";
    out_ << "  mov w10, w15\n";
    out_ << "  mov w11, w16\n";

    std::vector<int> nodeRegister(nodes.size(), -1);
    for (std::size_t index = 0; index < nodes.size(); ++index) {
        if (nodes[index].opcode == CfgVectorExprOpcode::Induction) {
            nodeRegister[index] = 0;
        }
    }

    const std::vector<int> persistentRegisters = {
        4, 5, 6, 7, 16, 17, 18, 19, 20, 21, 22, 23};
    std::size_t nextPersistent = 0;
    std::map<std::int64_t, int> constants;
    std::map<int, int> invariants;
    auto materializeConstant = [&](std::int64_t value) {
        auto found = constants.find(value);
        if (found != constants.end()) return found->second;
        if (nextPersistent >= persistentRegisters.size()) {
            throw std::runtime_error(
                "vector map-reduction has too many invariant constants");
        }
        const int reg = persistentRegisters[nextPersistent++];
        emitLoadInteger("w14", static_cast<std::uint32_t>(value), false);
        out_ << "  dup v" << reg << ".4s, w14\n";
        constants.emplace(value, reg);
        return reg;
    };
    for (std::size_t index = 0; index < nodes.size(); ++index) {
        const CfgVectorExprNode& node = nodes[index];
        if (node.opcode == CfgVectorExprOpcode::Constant) {
            nodeRegister[index] = materializeConstant(node.immediate);
        } else if (node.opcode == CfgVectorExprOpcode::Invariant) {
            auto found = invariants.find(node.operandIndex);
            if (found != invariants.end()) {
                nodeRegister[index] = found->second;
                continue;
            }
            if (node.operandIndex < 3 ||
                static_cast<std::size_t>(node.operandIndex) >=
                    instruction.operands.size() ||
                nextPersistent >= persistentRegisters.size()) {
                throw std::runtime_error(
                    "invalid vector map-reduction invariant");
            }
            const int reg = persistentRegisters[nextPersistent++];
            const std::string source = readOperand(
                instruction.operands[static_cast<std::size_t>(
                    node.operandIndex)],
                node.operandIndex);
            out_ << "  dup v" << reg << ".4s, " << source << '\n';
            invariants.emplace(node.operandIndex, reg);
            nodeRegister[index] = reg;
        }
    }

    struct DivisionConstants {
        int biasMask = -1;
        int magicMultiplier = -1;
        int divisor = -1;
    };
    std::map<std::int32_t, DivisionConstants> divisionConstants;
    for (const CfgVectorExprNode& node : nodes) {
        if (node.opcode != CfgVectorExprOpcode::SignedDivideConstant &&
            node.opcode != CfgVectorExprOpcode::SignedRemainderConstant) {
            continue;
        }
        const std::int32_t divisor =
            static_cast<std::int32_t>(node.immediate);
        if (divisor <= 1) {
            throw std::runtime_error(
                "vector map-reduction requires a positive constant divisor");
        }
        DivisionConstants& materialized = divisionConstants[divisor];
        if (powerOfTwo(divisor)) {
            if (materialized.biasMask < 0) {
                materialized.biasMask = materializeConstant(divisor - 1);
            }
        } else if (materialized.magicMultiplier < 0) {
            const SignedDivisionMagic magic = signedDivisionMagic(divisor);
            materialized.magicMultiplier =
                materializeConstant(magic.multiplier);
        }
        if (node.opcode == CfgVectorExprOpcode::SignedRemainderConstant &&
            materialized.divisor < 0) {
            materialized.divisor = materializeConstant(divisor);
        }
    }

    std::vector<int> uses(nodes.size(), 0);
    for (const CfgVectorExprNode& node : nodes) {
        if (node.lhs >= 0) ++uses[static_cast<std::size_t>(node.lhs)];
        if (node.rhs >= 0) ++uses[static_cast<std::size_t>(node.rhs)];
    }
    std::set<int> freeRegisters = {24, 25, 26, 27};
    auto temporary = [&](int node) {
        const int reg = nodeRegister[static_cast<std::size_t>(node)];
        return reg >= 24 && reg <= 27;
    };
    for (std::size_t index = 0; index < nodes.size(); ++index) {
        const CfgVectorExprNode& node = nodes[index];
        if (leafNode(node.opcode)) continue;
        int destination = -1;
        const bool cannotReuse =
            node.opcode == CfgVectorExprOpcode::SignedDivideConstant ||
            node.opcode == CfgVectorExprOpcode::SignedRemainderConstant;
        if (!cannotReuse && node.lhs >= 0 &&
            uses[static_cast<std::size_t>(node.lhs)] == 1 &&
            temporary(node.lhs)) {
            destination =
                nodeRegister[static_cast<std::size_t>(node.lhs)];
        } else if (!cannotReuse && node.rhs >= 0 &&
                   uses[static_cast<std::size_t>(node.rhs)] == 1 &&
                   temporary(node.rhs)) {
            destination =
                nodeRegister[static_cast<std::size_t>(node.rhs)];
        } else {
            if (freeRegisters.empty()) {
                throw std::runtime_error(
                    "vector map-reduction expression exceeds register budget");
            }
            destination = *freeRegisters.begin();
            freeRegisters.erase(freeRegisters.begin());
        }
        nodeRegister[index] = destination;
        for (int operand : {node.lhs, node.rhs}) {
            if (operand < 0) continue;
            int& remaining = uses[static_cast<std::size_t>(operand)];
            --remaining;
            const int reg = nodeRegister[static_cast<std::size_t>(operand)];
            if (remaining == 0 && temporary(operand) && reg != destination) {
                freeRegisters.insert(reg);
            }
        }
    }

    auto emitExpression = [&]() {
        for (std::size_t index = 0; index < nodes.size(); ++index) {
            const CfgVectorExprNode& node = nodes[index];
            if (leafNode(node.opcode)) continue;
            const int destination = nodeRegister[index];
            const int lhs = node.lhs >= 0
                                ? nodeRegister[static_cast<std::size_t>(node.lhs)]
                                : -1;
            const int rhs = node.rhs >= 0
                                ? nodeRegister[static_cast<std::size_t>(node.rhs)]
                                : -1;
            switch (node.opcode) {
                case CfgVectorExprOpcode::Negate:
                    out_ << "  neg v" << destination << ".4s, v" << lhs
                         << ".4s\n";
                    break;
                case CfgVectorExprOpcode::Add:
                    out_ << "  add v" << destination << ".4s, v" << lhs
                         << ".4s, v" << rhs << ".4s\n";
                    break;
                case CfgVectorExprOpcode::Subtract:
                    out_ << "  sub v" << destination << ".4s, v" << lhs
                         << ".4s, v" << rhs << ".4s\n";
                    break;
                case CfgVectorExprOpcode::Multiply:
                    out_ << "  mul v" << destination << ".4s, v" << lhs
                         << ".4s, v" << rhs << ".4s\n";
                    break;
                case CfgVectorExprOpcode::BitAnd:
                    out_ << "  and v" << destination << ".16b, v" << lhs
                         << ".16b, v" << rhs << ".16b\n";
                    break;
                case CfgVectorExprOpcode::BitOr:
                    out_ << "  orr v" << destination << ".16b, v" << lhs
                         << ".16b, v" << rhs << ".16b\n";
                    break;
                case CfgVectorExprOpcode::BitXor:
                    out_ << "  eor v" << destination << ".16b, v" << lhs
                         << ".16b, v" << rhs << ".16b\n";
                    break;
                case CfgVectorExprOpcode::ShiftLeftConstant:
                    out_ << "  shl v" << destination << ".4s, v" << lhs
                         << ".4s, #" << node.immediate << '\n';
                    break;
                case CfgVectorExprOpcode::ShiftRightConstant:
                    out_ << "  sshr v" << destination << ".4s, v" << lhs
                         << ".4s, #" << node.immediate << '\n';
                    break;
                case CfgVectorExprOpcode::SignedMinimum:
                    out_ << "  smin v" << destination << ".4s, v" << lhs
                         << ".4s, v" << rhs << ".4s\n";
                    break;
                case CfgVectorExprOpcode::SignedMaximum:
                    out_ << "  smax v" << destination << ".4s, v" << lhs
                         << ".4s, v" << rhs << ".4s\n";
                    break;
                case CfgVectorExprOpcode::SignedDivideConstant:
                case CfgVectorExprOpcode::SignedRemainderConstant: {
                    const std::int32_t divisor =
                        static_cast<std::int32_t>(node.immediate);
                    const DivisionConstants& materialized =
                        divisionConstants.at(divisor);
                    if (powerOfTwo(divisor)) {
                        out_ << "  sshr v28.4s, v" << lhs << ".4s, #31\n";
                        out_ << "  and v28.16b, v28.16b, v"
                             << materialized.biasMask << ".16b\n";
                        out_ << "  add v" << destination << ".4s, v" << lhs
                             << ".4s, v28.4s\n";
                        out_ << "  sshr v" << destination << ".4s, v"
                             << destination << ".4s, #"
                             << exactLog2(static_cast<std::uint64_t>(divisor))
                             << '\n';
                    } else {
                        const SignedDivisionMagic magic =
                            signedDivisionMagic(divisor);
                        out_ << "  smull v30.2d, v" << lhs
                             << ".2s, v" << materialized.magicMultiplier
                             << ".2s\n";
                        out_ << "  smull2 v31.2d, v" << lhs
                             << ".4s, v" << materialized.magicMultiplier
                             << ".4s\n";
                        out_ << "  uzp2 v" << destination
                             << ".4s, v30.4s, v31.4s\n";
                        if (magic.multiplier < 0) {
                            out_ << "  add v" << destination << ".4s, v"
                                 << destination << ".4s, v" << lhs
                                 << ".4s\n";
                        }
                        if (magic.shift != 0) {
                            out_ << "  sshr v" << destination << ".4s, v"
                                 << destination << ".4s, #" << magic.shift
                                 << '\n';
                        }
                        out_ << "  ushr v28.4s, v" << destination
                             << ".4s, #31\n";
                        out_ << "  add v" << destination << ".4s, v"
                             << destination << ".4s, v28.4s\n";
                    }
                    if (node.opcode ==
                        CfgVectorExprOpcode::SignedRemainderConstant) {
                        out_ << "  mul v28.4s, v" << destination
                             << ".4s, v" << materialized.divisor << ".4s\n";
                        out_ << "  sub v" << destination << ".4s, v" << lhs
                             << ".4s, v28.4s\n";
                    }
                    break;
                }
                case CfgVectorExprOpcode::Constant:
                case CfgVectorExprOpcode::Induction:
                case CfgVectorExprOpcode::Invariant:
                    break;
            }
        }
    };

    std::string zero = localLabel("map_reduce_zero");
    std::string vectorLoop = localLabel("map_reduce_vector");
    std::string tail = localLabel("map_reduce_tail");
    std::string reduce = localLabel("map_reduce_reduce");
    std::string done = localLabel("map_reduce_done");
    out_ << "  cmp w11, #0\n";
    out_ << "  b.le " << zero << '\n';
    out_ << "  cmp w9, w10\n";
    out_ << "  b.ge " << zero << '\n';
    out_ << "  sxtw x12, w10\n";
    out_ << "  sxtw x13, w9\n";
    out_ << "  sub x12, x12, x13\n";
    out_ << "  sxtw x14, w11\n";
    out_ << "  add x15, x12, x14\n";
    out_ << "  sub x15, x15, #1\n";
    out_ << "  sdiv x12, x15, x14\n";
    out_ << "  lsr x15, x12, #2\n";
    out_ << "  and w13, w12, #3\n";
    out_ << "  dup v0.4s, w9\n";
    out_ << "  add w14, w9, w11\n";
    out_ << "  ins v0.s[1], w14\n";
    out_ << "  add w14, w14, w11\n";
    out_ << "  ins v0.s[2], w14\n";
    out_ << "  add w14, w14, w11\n";
    out_ << "  ins v0.s[3], w14\n";
    out_ << "  lsl w14, w11, #2\n";
    out_ << "  dup v1.4s, w14\n";
    out_ << "  movi v2.2d, #0\n";
    out_ << "  movi v3.2d, #0\n";
    out_ << "  cbz x15, " << tail << '\n';
    out_ << vectorLoop << ":\n";
    emitExpression();
    out_ << "  saddw v2.2d, v2.2d, v" << nodeRegister[root]
         << ".2s\n";
    out_ << "  saddw2 v3.2d, v3.2d, v" << nodeRegister[root]
         << ".4s\n";
    out_ << "  add v0.4s, v0.4s, v1.4s\n";
    out_ << "  subs x15, x15, #1\n";
    out_ << "  b.ne " << vectorLoop << '\n';
    out_ << tail << ":\n";
    out_ << "  cbz w13, " << reduce << '\n';
    emitExpression();
    out_ << "  movi v28.4s, #0\n";
    out_ << "  mov w14, #1\n";
    out_ << "  ins v28.s[1], w14\n";
    out_ << "  mov w14, #2\n";
    out_ << "  ins v28.s[2], w14\n";
    out_ << "  mov w14, #3\n";
    out_ << "  ins v28.s[3], w14\n";
    out_ << "  dup v29.4s, w13\n";
    out_ << "  cmgt v29.4s, v29.4s, v28.4s\n";
    out_ << "  and v" << nodeRegister[root] << ".16b, v"
         << nodeRegister[root] << ".16b, v29.16b\n";
    out_ << "  saddw v2.2d, v2.2d, v" << nodeRegister[root]
         << ".2s\n";
    out_ << "  saddw2 v3.2d, v3.2d, v" << nodeRegister[root]
         << ".4s\n";
    out_ << reduce << ":\n";
    out_ << "  add v2.2d, v2.2d, v3.2d\n";
    out_ << "  addp d2, v2.2d\n";
    out_ << "  fmov x9, d2\n";
    emitLoadInteger("x10", static_cast<std::uint64_t>(instruction.immediate),
                    true);
    out_ << "  sdiv x11, x9, x10\n";
    out_ << "  msub x9, x11, x10, x9\n";
    out_ << "  b " << done << '\n';
    out_ << zero << ":\n";
    out_ << "  mov w9, wzr\n";
    out_ << done << ":\n";
    std::string destination = definitionRegister(instruction.definition);
    moveRegister(destination, "w9", MachineValueClass::Gpr32);
    commitDefinition(instruction.definition, destination);
}

}  // namespace mc::aarch64_detail
