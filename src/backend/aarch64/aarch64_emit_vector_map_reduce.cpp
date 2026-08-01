#include "aarch64_emitter_internal.h"

#include <algorithm>
#include <cstdint>
#include <map>
#include <set>
#include <sstream>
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

    auto emitExpression = [&](std::ostream& stream,
                              const std::vector<int>& registers, int scratch,
                              int productLow, int productHigh) {
        for (std::size_t index = 0; index < nodes.size(); ++index) {
            const CfgVectorExprNode& node = nodes[index];
            if (leafNode(node.opcode)) continue;
            const int destination = registers[index];
            const int lhs = node.lhs >= 0
                                ? registers[static_cast<std::size_t>(node.lhs)]
                                : -1;
            const int rhs = node.rhs >= 0
                                ? registers[static_cast<std::size_t>(node.rhs)]
                                : -1;
            switch (node.opcode) {
                case CfgVectorExprOpcode::Negate:
                    stream << "  neg v" << destination << ".4s, v" << lhs
                           << ".4s\n";
                    break;
                case CfgVectorExprOpcode::Add:
                    stream << "  add v" << destination << ".4s, v" << lhs
                           << ".4s, v" << rhs << ".4s\n";
                    break;
                case CfgVectorExprOpcode::Subtract:
                    stream << "  sub v" << destination << ".4s, v" << lhs
                           << ".4s, v" << rhs << ".4s\n";
                    break;
                case CfgVectorExprOpcode::Multiply:
                    stream << "  mul v" << destination << ".4s, v" << lhs
                           << ".4s, v" << rhs << ".4s\n";
                    break;
                case CfgVectorExprOpcode::BitAnd:
                    stream << "  and v" << destination << ".16b, v" << lhs
                           << ".16b, v" << rhs << ".16b\n";
                    break;
                case CfgVectorExprOpcode::BitOr:
                    stream << "  orr v" << destination << ".16b, v" << lhs
                           << ".16b, v" << rhs << ".16b\n";
                    break;
                case CfgVectorExprOpcode::BitXor:
                    stream << "  eor v" << destination << ".16b, v" << lhs
                           << ".16b, v" << rhs << ".16b\n";
                    break;
                case CfgVectorExprOpcode::ShiftLeftConstant:
                    stream << "  shl v" << destination << ".4s, v" << lhs
                           << ".4s, #" << node.immediate << '\n';
                    break;
                case CfgVectorExprOpcode::ShiftRightConstant:
                    stream << "  sshr v" << destination << ".4s, v" << lhs
                           << ".4s, #" << node.immediate << '\n';
                    break;
                case CfgVectorExprOpcode::SignedMinimum:
                    stream << "  smin v" << destination << ".4s, v" << lhs
                           << ".4s, v" << rhs << ".4s\n";
                    break;
                case CfgVectorExprOpcode::SignedMaximum:
                    stream << "  smax v" << destination << ".4s, v" << lhs
                           << ".4s, v" << rhs << ".4s\n";
                    break;
                case CfgVectorExprOpcode::SignedDivideConstant:
                case CfgVectorExprOpcode::SignedRemainderConstant: {
                    const std::int32_t divisor =
                        static_cast<std::int32_t>(node.immediate);
                    const DivisionConstants& materialized =
                        divisionConstants.at(divisor);
                    if (powerOfTwo(divisor)) {
                        stream << "  sshr v" << scratch << ".4s, v" << lhs
                               << ".4s, #31\n";
                        stream << "  and v" << scratch << ".16b, v" << scratch
                               << ".16b, v"
                               << materialized.biasMask << ".16b\n";
                        stream << "  add v" << destination << ".4s, v" << lhs
                               << ".4s, v" << scratch << ".4s\n";
                        stream << "  sshr v" << destination << ".4s, v"
                               << destination << ".4s, #"
                               << exactLog2(static_cast<std::uint64_t>(divisor))
                               << '\n';
                    } else {
                        const SignedDivisionMagic magic =
                            signedDivisionMagic(divisor);
                        stream << "  smull v" << productLow << ".2d, v" << lhs
                               << ".2s, v" << materialized.magicMultiplier
                               << ".2s\n";
                        stream << "  smull2 v" << productHigh << ".2d, v" << lhs
                               << ".4s, v" << materialized.magicMultiplier
                               << ".4s\n";
                        stream << "  uzp2 v" << destination << ".4s, v"
                               << productLow << ".4s, v" << productHigh
                               << ".4s\n";
                        if (magic.multiplier < 0) {
                            stream << "  add v" << destination << ".4s, v"
                                   << destination << ".4s, v" << lhs
                                   << ".4s\n";
                        }
                        if (magic.shift != 0) {
                            stream << "  sshr v" << destination << ".4s, v"
                                   << destination << ".4s, #" << magic.shift
                                   << '\n';
                        }
                        stream << "  ushr v" << scratch << ".4s, v"
                               << destination << ".4s, #31\n";
                        stream << "  add v" << destination << ".4s, v"
                               << destination << ".4s, v" << scratch << ".4s\n";
                    }
                    if (node.opcode ==
                        CfgVectorExprOpcode::SignedRemainderConstant) {
                        stream << "  mul v" << scratch << ".4s, v"
                               << destination << ".4s, v"
                               << materialized.divisor << ".4s\n";
                        stream << "  sub v" << destination << ".4s, v" << lhs
                               << ".4s, v" << scratch << ".4s\n";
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

    std::vector<int> secondNodeRegister = nodeRegister;
    for (std::size_t index = 0; index < nodes.size(); ++index) {
        if (nodes[index].opcode == CfgVectorExprOpcode::Induction) {
            secondNodeRegister[index] = 8;
        } else if (nodeRegister[index] >= 24 && nodeRegister[index] <= 27) {
            secondNodeRegister[index] = 9 + nodeRegister[index] - 24;
        }
    }
    auto expressionLines = [&](const std::vector<int>& registers, int scratch,
                               int productLow, int productHigh) {
        std::ostringstream assembly;
        emitExpression(assembly, registers, scratch, productLow, productHigh);
        std::vector<std::string> result;
        std::istringstream input(assembly.str());
        std::string line;
        while (std::getline(input, line)) result.push_back(std::move(line));
        return result;
    };
    const std::vector<std::string> firstExpression =
        expressionLines(nodeRegister, 28, 30, 31);
    const std::vector<std::string> secondExpression =
        expressionLines(secondNodeRegister, 13, 14, 15);
    if (firstExpression.size() != secondExpression.size()) {
        throw std::runtime_error(
            "vector map-reduction expression instances disagree");
    }
    auto emitExpressionPair = [&]() {
        for (std::size_t line = 0; line < firstExpression.size(); ++line) {
            out_ << firstExpression[line] << '\n';
            out_ << secondExpression[line] << '\n';
        }
    };
    auto emitSingleExpression = [&]() {
        for (const std::string& line : firstExpression) out_ << line << '\n';
    };

    std::string zero = localLabel("map_reduce_zero");
    std::string vectorLoop = localLabel("map_reduce_vector_pair");
    std::string vectorSingle = localLabel("map_reduce_vector_single");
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
    out_ << "  and w12, w15, #1\n";
    out_ << "  lsr x17, x15, #1\n";
    out_ << "  cbz x17, " << vectorSingle << '\n';
    out_ << vectorLoop << ":\n";
    out_ << "  add v8.4s, v0.4s, v1.4s\n";
    emitExpressionPair();
    out_ << "  saddw v2.2d, v2.2d, v" << nodeRegister[root]
         << ".2s\n";
    out_ << "  saddw2 v3.2d, v3.2d, v" << nodeRegister[root]
         << ".4s\n";
    out_ << "  saddw v2.2d, v2.2d, v" << secondNodeRegister[root]
         << ".2s\n";
    out_ << "  saddw2 v3.2d, v3.2d, v" << secondNodeRegister[root]
         << ".4s\n";
    out_ << "  add v0.4s, v8.4s, v1.4s\n";
    out_ << "  subs x17, x17, #1\n";
    out_ << "  b.ne " << vectorLoop << '\n';
    out_ << vectorSingle << ":\n";
    out_ << "  cbz w12, " << tail << '\n';
    emitSingleExpression();
    out_ << "  saddw v2.2d, v2.2d, v" << nodeRegister[root]
         << ".2s\n";
    out_ << "  saddw2 v3.2d, v3.2d, v" << nodeRegister[root]
         << ".4s\n";
    out_ << "  add v0.4s, v0.4s, v1.4s\n";
    out_ << tail << ":\n";
    out_ << "  cbz w13, " << reduce << '\n';
    emitSingleExpression();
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
