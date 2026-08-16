#include "cfg_optimization_internal.h"

namespace mc::cfg_opt_detail {
bool sameValue(const CfgValue& lhs, const CfgValue& rhs) {
    return lhs.type == rhs.type && lhs.name == rhs.name;
}

using PointerRoots = std::unordered_map<std::string, std::string>;

PointerRoots computePointerRoots(const CfgFunction& function) {
    PointerRoots roots;
    for (const CfgParameter& parameter : function.params) {
        if (parameter.value.type == "ptr") roots[parameter.value.name] = "external";
    }
    for (const CfgInstruction& instruction : function.entryPrologue) {
        if (instruction.opcode == "alloca" && instruction.resultValue.type == "ptr") {
            roots[instruction.resultValue.name] = "stack:" + instruction.resultValue.name;
        }
    }

    bool changed = true;
    while (changed) {
        changed = false;
        auto rootFor = [&](const CfgValue& value) -> std::string {
            if (value.type != "ptr") return {};
            if (!value.name.empty() && value.name.front() == '@') return "global:" + value.name;
            auto found = roots.find(value.name);
            return found == roots.end() ? std::string{} : found->second;
        };
        for (const auto& block : function.blocks) {
            for (const CfgPhi& phi : block->phis) {
                if (phi.result.type != "ptr" || roots.find(phi.result.name) != roots.end()) continue;
                std::string common;
                bool known = !phi.incoming.empty();
                for (const CfgPhiIncoming& incoming : phi.incoming) {
                    std::string root = rootFor(incoming.value);
                    if (root.empty() || (!common.empty() && root != common)) {
                        known = false;
                        break;
                    }
                    common = std::move(root);
                }
                if (known && !common.empty()) {
                    roots[phi.result.name] = std::move(common);
                    changed = true;
                }
            }
            for (const CfgInstruction& instruction : block->instructions) {
                if (instruction.opcode != "getelementptr" || instruction.resultValue.type != "ptr" ||
                    instruction.operands.empty() ||
                    roots.find(instruction.resultValue.name) != roots.end()) {
                    continue;
                }
                std::string root = rootFor(instruction.operands.front());
                if (!root.empty()) {
                    roots[instruction.resultValue.name] = std::move(root);
                    changed = true;
                }
            }
        }
    }
    return roots;
}

std::string pointerRoot(const CfgValue& pointer, const PointerRoots& roots) {
    if (!pointer.name.empty() && pointer.name.front() == '@') return "global:" + pointer.name;
    auto found = roots.find(pointer.name);
    return found == roots.end() ? std::string{} : found->second;
}

bool pointersMayAlias(const CfgValue& lhs, const CfgValue& rhs, const PointerRoots& roots) {
    if (lhs.name == rhs.name) return true;
    std::string lhsRoot = pointerRoot(lhs, roots);
    std::string rhsRoot = pointerRoot(rhs, roots);
    if (lhsRoot.empty() || rhsRoot.empty()) return true;
    if (lhsRoot == rhsRoot) return true;
    bool lhsStack = lhsRoot.rfind("stack:", 0) == 0;
    bool rhsStack = rhsRoot.rfind("stack:", 0) == 0;
    if (lhsStack || rhsStack) return false;
    bool lhsGlobal = lhsRoot.rfind("global:", 0) == 0;
    bool rhsGlobal = rhsRoot.rfind("global:", 0) == 0;
    return !(lhsGlobal && rhsGlobal);
}

struct AffineI32 {
    std::uint32_t constant = 0;
    std::map<std::string, std::uint32_t> terms;
};

AffineI32 affineAtom(const std::string& name) {
    AffineI32 result;
    result.terms[name] = 1;
    return result;
}

void addAffineTerm(AffineI32& expression, const std::string& name,
                   std::uint32_t coefficient) {
    coefficient += expression.terms[name];
    if (coefficient == 0)
        expression.terms.erase(name);
    else
        expression.terms[name] = coefficient;
}

AffineI32 addAffine(AffineI32 lhs, const AffineI32& rhs, std::uint32_t scale = 1) {
    lhs.constant += rhs.constant * scale;
    for (const auto& [name, coefficient] : rhs.terms) {
        addAffineTerm(lhs, name, coefficient * scale);
    }
    return lhs;
}

AffineI32 scaleAffine(AffineI32 expression, std::uint32_t scale) {
    expression.constant *= scale;
    for (auto& [name, coefficient] : expression.terms) coefficient *= scale;
    for (auto term = expression.terms.begin(); term != expression.terms.end();) {
        if (term->second == 0)
            term = expression.terms.erase(term);
        else
            ++term;
    }
    return expression;
}

std::string affineKey(const AffineI32& expression) {
    std::ostringstream out;
    out << expression.constant;
    for (const auto& [name, coefficient] : expression.terms) {
        out << ';' << name.size() << ':' << name << ':' << coefficient;
    }
    return out.str();
}

struct PointerExpression {
    std::string root;
    AffineI32 byteOffset;
};

std::string pointerExpressionKey(const PointerExpression& expression) {
    return std::to_string(expression.root.size()) + ":" + expression.root + "|" +
           affineKey(expression.byteOffset);
}

std::optional<std::uint32_t> gepStride(const CfgInstruction& instruction) {
    std::int64_t stride = cfgTypeSize(instruction.objectType);
    if (!instruction.flag) {
        if (instruction.objectType.dims.empty() || instruction.objectType.dims.front() <= 0) {
            return std::nullopt;
        }
        stride /= instruction.objectType.dims.front();
    }
    if (stride < 0 || static_cast<std::uint64_t>(stride) >
                          std::numeric_limits<std::uint32_t>::max()) {
        return std::nullopt;
    }
    return static_cast<std::uint32_t>(stride);
}

bool runLocalMemoryForwarding(CfgFunction& function) {
    bool changed = false;
    PointerRoots roots = computePointerRoots(function);
    std::unordered_map<std::string, CfgValue> replacements;
    for (auto& block : function.blocks) {
        std::unordered_map<std::string, std::pair<CfgValue, CfgValue>> available;
        std::unordered_map<std::string, AffineI32> affineValues;
        std::unordered_map<std::string, PointerExpression> pointerExpressions;
        auto affineValue = [&](const CfgValue& value) {
            if (isConstant(value)) {
                AffineI32 result;
                result.constant = static_cast<std::uint32_t>(intConstant(value));
                return result;
            }
            auto found = affineValues.find(value.name);
            return found == affineValues.end() ? affineAtom(value.name) : found->second;
        };
        auto pointerExpression = [&](const CfgValue& pointer) {
            auto found = pointerExpressions.find(pointer.name);
            if (found != pointerExpressions.end()) return found->second;
            return PointerExpression{pointer.name, {}};
        };
        auto pointerKey = [&](const CfgValue& pointer) {
            return pointerExpressionKey(pointerExpression(pointer));
        };
        auto& instructions = block->instructions;
        for (auto instruction = instructions.begin(); instruction != instructions.end();) {
            for (CfgValue& operand : instruction->operands) {
                auto replacement = replacements.find(operand.name);
                if (replacement != replacements.end()) operand = replacement->second;
            }
            if (instruction->instrumentationBarrier) available.clear();
            if (instruction->resultValue.type == "i32" && instruction->operands.size() == 2) {
                if (instruction->opcode == "add") {
                    affineValues[instruction->resultValue.name] =
                        addAffine(affineValue(instruction->operands[0]),
                                  affineValue(instruction->operands[1]));
                } else if (instruction->opcode == "sub") {
                    affineValues[instruction->resultValue.name] =
                        addAffine(affineValue(instruction->operands[0]),
                                  affineValue(instruction->operands[1]),
                                  std::numeric_limits<std::uint32_t>::max());
                } else if (instruction->opcode == "mul") {
                    if (isConstant(instruction->operands[0])) {
                        affineValues[instruction->resultValue.name] =
                            scaleAffine(affineValue(instruction->operands[1]),
                                        static_cast<std::uint32_t>(intConstant(instruction->operands[0])));
                    } else if (isConstant(instruction->operands[1])) {
                        affineValues[instruction->resultValue.name] =
                            scaleAffine(affineValue(instruction->operands[0]),
                                        static_cast<std::uint32_t>(intConstant(instruction->operands[1])));
                    }
                }
            }
            if (instruction->opcode == "getelementptr" && instruction->resultValue.type == "ptr" &&
                instruction->operands.size() == 2) {
                std::optional<std::uint32_t> stride = gepStride(*instruction);
                if (stride) {
                    PointerExpression expression = pointerExpression(instruction->operands[0]);
                    expression.byteOffset = addAffine(
                        std::move(expression.byteOffset), affineValue(instruction->operands[1]), *stride);
                    pointerExpressions[instruction->resultValue.name] = std::move(expression);
                }
            }
            if (instruction->opcode == "load" && instruction->operands.size() == 1) {
                const std::string pointer = pointerKey(instruction->operands[0]);
                auto found = available.find(pointer);
                if (found != available.end() &&
                    found->second.second.type == instruction->resultValue.type) {
                    replacements[instruction->resultValue.name] = found->second.second;
                    instruction = instructions.erase(instruction);
                    changed = true;
                    continue;
                }
                available[pointer] = {instruction->operands[0], instruction->resultValue};
            } else if (instruction->opcode == "store" && instruction->operands.size() == 2) {
                const CfgValue stored = instruction->operands[0];
                const CfgValue pointer = instruction->operands[1];
                const std::string key = pointerKey(pointer);
                auto found = available.find(key);
                if (found != available.end() && sameValue(found->second.second, stored)) {
                    instruction = instructions.erase(instruction);
                    changed = true;
                    continue;
                }
                for (auto value = available.begin(); value != available.end();) {
                    if (pointersMayAlias(value->second.first, pointer, roots))
                        value = available.erase(value);
                    else
                        ++value;
                }
                available[key] = {pointer, stored};
            } else if ((instruction->opcode == "call" && !instruction->pureCall) ||
                       instructionClobbersMemory(*instruction)) {
                available.clear();
            }
            ++instruction;
        }
    }
    if (changed) rewriteFunction(function, replacements);
    return changed;
}

bool instructionClobbersMemory(const CfgInstruction& instruction) {
    return instruction.opcode == "store" || instruction.opcode == "memset" ||
           instruction.opcode == "parallel_for" ||
           (instruction.opcode == "call" && !instruction.pureCall) ||
           instruction.opcode == "vector_muladd_i32" ||
           instruction.opcode == "vector_dot_i32" ||
           instruction.opcode == "vector_dot_row_i32" ||
           instruction.opcode == "vector_copy_i32" ||
           instruction.opcode == "vector_copy_i32_noalias" ||
           instruction.opcode == "vector_stencil2d_i32" ||
           instruction.opcode == "vector_partitioned_row_block_i32" ||
           instruction.opcode == "vector_fill2_i32" ||
           instruction.opcode == "vector_iota_fill_i32" ||
           instruction.opcode == "vector_axpy_i32" ||
           instruction.opcode == "vector_axpy_f32" ||
           instruction.opcode == "vector_affine_i32" ||
           instruction.opcode == "vector_conditional_dot_i32" ||
           instruction.opcode == "vector_conditional_dot_row_i32" ||
           instruction.opcode == "vector_conditional_dot_row_min_i32" ||
           instruction.opcode == "vector_divadd_f32";
}

bool runSinglePredecessorCse(CfgFunction& function) {
    bool changed = false;
    const Dominators dominators = computeDominators(function);
    std::unordered_map<std::string, CfgValue> replacements;
    for (auto& block : function.blocks) {
        if (block->predecessors.size() != 1) continue;
        const std::size_t predecessorId = block->predecessors.front();
        if (predecessorId >= function.blocks.size() || predecessorId == block->id) continue;
        if (block->terminator.kind == CfgTerminatorKind::Branch &&
            block->terminator.target < function.blocks.size() &&
            dominates(dominators, block->terminator.target, block->id)) {
            continue;
        }

        std::unordered_map<std::string, CfgValue> expressions;
        std::unordered_map<std::string, CfgValue> loads;
        for (const CfgInstruction& source : function.blocks[predecessorId]->instructions) {
            CfgInstruction instruction = source;
            for (CfgValue& operand : instruction.operands) {
                operand = resolveValue(operand, replacements);
            }
            if (instruction.instrumentationBarrier) {
                expressions.clear();
                loads.clear();
            }
            if (instructionClobbersMemory(instruction)) loads.clear();
            if (instruction.opcode == "load" && instruction.operands.size() == 1 &&
                instruction.resultValue.valid()) {
                loads[instruction.operands[0].name] = instruction.resultValue;
            }
            std::string key = expressionKey(instruction);
            if (!key.empty() && instruction.resultValue.valid()) {
                expressions[key] = instruction.resultValue;
            }
        }

        auto& instructions = block->instructions;
        for (auto instruction = instructions.begin(); instruction != instructions.end();) {
            for (CfgValue& operand : instruction->operands) {
                operand = resolveValue(operand, replacements);
            }
            if (instruction->instrumentationBarrier) {
                expressions.clear();
                loads.clear();
            }
            if (instruction->opcode == "load" && instruction->operands.size() == 1) {
                auto found = loads.find(instruction->operands[0].name);
                if (found != loads.end() &&
                    found->second.type == instruction->resultValue.type) {
                    replacements[instruction->resultValue.name] = found->second;
                    instruction = instructions.erase(instruction);
                    changed = true;
                    continue;
                }
            }

            std::string key = expressionKey(*instruction);
            if (!key.empty() && instruction->resultValue.valid()) {
                auto found = expressions.find(key);
                if (found != expressions.end()) {
                    replacements[instruction->resultValue.name] = found->second;
                    instruction = instructions.erase(instruction);
                    changed = true;
                    continue;
                }
                expressions[key] = instruction->resultValue;
            }
            if (instructionClobbersMemory(*instruction)) loads.clear();
            if (instruction->opcode == "load" && instruction->operands.size() == 1 &&
                instruction->resultValue.valid()) {
                loads[instruction->operands[0].name] = instruction->resultValue;
            }
            ++instruction;
        }
    }
    if (changed) rewriteFunction(function, replacements);
    return changed;
}

bool safeForSmallIfConversion(const CfgInstruction& instruction) {
    if (!instruction.resultValue.valid() || !isPure(instruction)) return false;
    static const std::unordered_set<std::string> safe = {
        "add", "sub", "mul", "and", "or", "xor", "shl", "ashr", "zext", "sext", "trunc",
        "sitofp", "fptosi", "fpext", "fneg", "fadd", "fsub", "fmul", "icmp", "fcmp",
        "getelementptr"};
    return safe.find(instruction.opcode) != safe.end();
}

bool runSmallDiamondIfConversion(CfgFunction& function) {
    bool anyChanged = false;
    for (;;) {
        bool changed = false;
        for (auto& headPointer : function.blocks) {
            CfgBlock& head = *headPointer;
            if (head.terminator.kind != CfgTerminatorKind::CondBranch) continue;
            const std::size_t trueId = head.terminator.trueTarget;
            const std::size_t falseId = head.terminator.falseTarget;
            if (trueId >= function.blocks.size() || falseId >= function.blocks.size() ||
                trueId == falseId) {
                continue;
            }

            std::size_t armId = trueId;
            std::size_t mergeId = falseId;
            bool armOnTrue = true;
            if (function.blocks[trueId]->terminator.kind != CfgTerminatorKind::Branch ||
                function.blocks[trueId]->terminator.target != falseId) {
                armId = falseId;
                mergeId = trueId;
                armOnTrue = false;
                if (function.blocks[falseId]->terminator.kind != CfgTerminatorKind::Branch ||
                    function.blocks[falseId]->terminator.target != trueId) {
                    continue;
                }
            }

            CfgBlock& arm = *function.blocks[armId];
            CfgBlock& merge = *function.blocks[mergeId];
            if (arm.predecessors.size() != 1 || arm.predecessors.front() != head.id ||
                merge.predecessors.size() != 2 || arm.phis.size() != 0 ||
                arm.instructions.size() > 4) {
                continue;
            }
            if (!std::all_of(arm.instructions.begin(), arm.instructions.end(),
                             safeForSmallIfConversion)) {
                continue;
            }

            struct IncomingPair {
                CfgPhi phi;
                CfgValue direct;
                CfgValue arm;
            };
            std::vector<IncomingPair> pairs;
            bool valid = !merge.phis.empty();
            for (const CfgPhi& phi : merge.phis) {
                std::optional<CfgValue> directValue;
                std::optional<CfgValue> armValue;
                for (const CfgPhiIncoming& incoming : phi.incoming) {
                    if (incoming.predecessor == head.id)
                        directValue = incoming.value;
                    else if (incoming.predecessor == armId)
                        armValue = incoming.value;
                    else
                        valid = false;
                }
                if (!directValue || !armValue) valid = false;
                if (directValue && armValue) {
                    pairs.push_back({phi, *directValue, *armValue});
                }
            }
            if (!valid) continue;

            const CfgValue condition = head.terminator.condition;
            for (CfgInstruction& instruction : arm.instructions) {
                head.instructions.push_back(std::move(instruction));
            }
            arm.instructions.clear();
            for (const IncomingPair& pair : pairs) {
                CfgInstruction select;
                select.loc = pair.phi.loc;
                select.opcode = "select";
                select.result = pair.phi.result.name;
                select.resultValue = pair.phi.result;
                select.operands = armOnTrue
                                      ? std::vector<CfgValue>{condition, pair.arm, pair.direct}
                                      : std::vector<CfgValue>{condition, pair.direct, pair.arm};
                head.instructions.push_back(std::move(select));
            }
            merge.phis.clear();
            head.terminator.kind = CfgTerminatorKind::Branch;
            head.terminator.target = mergeId;
            head.terminator.condition = {};
            arm.terminator = {};
            arm.terminator.kind = CfgTerminatorKind::Unreachable;
            rebuildEdges(function);
            changed = anyChanged = true;
            break;
        }
        if (!changed) break;
    }
    return anyChanged;
}

}  // namespace mc::cfg_opt_detail
