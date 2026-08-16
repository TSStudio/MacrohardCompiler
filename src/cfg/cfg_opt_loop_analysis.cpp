#include "cfg_optimization_internal.h"

namespace mc::cfg_opt_detail {
std::unordered_set<std::size_t> naturalLoop(const CfgFunction& function, std::size_t header,
                                            std::size_t tail) {
    std::unordered_set<std::size_t> blocks = {header, tail};
    std::vector<std::size_t> work = {tail};
    while (!work.empty()) {
        std::size_t block = work.back();
        work.pop_back();
        for (std::size_t predecessor : function.blocks[block]->predecessors) {
            if (blocks.insert(predecessor).second && predecessor != header) work.push_back(predecessor);
        }
    }
    return blocks;
}

std::string freshValueName(const CfgFunction& function, const std::string& prefix) {
    std::unordered_set<std::string> names;
    for (const CfgParameter& parameter : function.params) names.insert(parameter.value.name);
    for (const CfgInstruction& instruction : function.entryPrologue) {
        if (instruction.resultValue.valid()) names.insert(instruction.resultValue.name);
    }
    for (const auto& block : function.blocks) {
        for (const CfgPhi& phi : block->phis) names.insert(phi.result.name);
        for (const CfgInstruction& instruction : block->instructions) {
            if (instruction.resultValue.valid()) names.insert(instruction.resultValue.name);
        }
    }
    for (std::size_t index = 0;; ++index) {
        std::string candidate = "%" + prefix + "." + std::to_string(index);
        if (names.find(candidate) == names.end()) return candidate;
    }
}

std::int32_t wrappingProduct(std::int64_t lhs, std::int64_t rhs) {
    std::uint32_t bits = static_cast<std::uint32_t>(lhs) * static_cast<std::uint32_t>(rhs);
    std::int32_t result = 0;
    std::memcpy(&result, &bits, sizeof(result));
    return result;
}

const CfgInstruction* findDefinition(const CfgFunction& function, const std::string& value) {
    for (const auto& block : function.blocks) {
        for (const CfgInstruction& instruction : block->instructions) {
            if (instruction.resultValue.name == value) return &instruction;
        }
    }
    return nullptr;
}

std::optional<std::int64_t> affineOffsetFrom(
    const CfgFunction& function, const std::string& value,
    const std::string& root, std::unordered_set<std::string>& visiting) {
    if (value == root) return 0;
    if (!visiting.insert(value).second) return std::nullopt;
    const CfgInstruction* definition = findDefinition(function, value);
    if (definition == nullptr || definition->resultValue.type != "i32" ||
        definition->operands.size() != 2 ||
        (definition->opcode != "add" && definition->opcode != "sub")) {
        visiting.erase(value);
        return std::nullopt;
    }

    std::optional<std::int64_t> result;
    const CfgValue& lhs = definition->operands[0];
    const CfgValue& rhs = definition->operands[1];
    if (isNamedValue(lhs) && isConstant(rhs)) {
        auto base = affineOffsetFrom(function, lhs.name, root, visiting);
        if (base) {
            const std::int64_t delta = intConstant(rhs);
            if (definition->opcode == "add") {
                const __int128 total = static_cast<__int128>(*base) + delta;
                if (total >= std::numeric_limits<std::int64_t>::min() &&
                    total <= std::numeric_limits<std::int64_t>::max()) {
                    result = static_cast<std::int64_t>(total);
                }
            } else {
                const __int128 total = static_cast<__int128>(*base) - delta;
                if (total >= std::numeric_limits<std::int64_t>::min() &&
                    total <= std::numeric_limits<std::int64_t>::max()) {
                    result = static_cast<std::int64_t>(total);
                }
            }
        }
    } else if (definition->opcode == "add" && isConstant(lhs) && isNamedValue(rhs)) {
        auto base = affineOffsetFrom(function, rhs.name, root, visiting);
        if (base) {
            const __int128 total = static_cast<__int128>(*base) + intConstant(lhs);
            if (total >= std::numeric_limits<std::int64_t>::min() &&
                total <= std::numeric_limits<std::int64_t>::max()) {
                result = static_cast<std::int64_t>(total);
            }
        }
    }
    visiting.erase(value);
    return result;
}

bool analyzeLoopsAndLicm(CfgFunction& function) {
    function.loops.clear();
    Dominators dom = computeDominators(function);
    std::unordered_map<std::string, std::size_t> definitionBlock;
    for (const auto& block : function.blocks) {
        for (const CfgPhi& phi : block->phis) definitionBlock[phi.result.name] = block->id;
        for (const CfgInstruction& instruction : block->instructions) {
            if (instruction.resultValue.valid()) {
                definitionBlock[instruction.resultValue.name] = block->id;
            }
        }
    }

    bool changed = false;
    std::set<std::pair<std::size_t, std::size_t>> backedges;
    for (const auto& block : function.blocks) {
        for (std::size_t successor : block->successors) {
            if (dominates(dom, successor, block->id)) backedges.insert({successor, block->id});
        }
    }
    for (const auto& edge : backedges) {
        std::size_t header = edge.first;
        std::size_t tail = edge.second;
        std::unordered_set<std::size_t> loop = naturalLoop(function, header, tail);
        CfgLoopInfo info;
        info.header = header;
        info.latch = tail;
        info.blocks.assign(loop.begin(), loop.end());
        std::sort(info.blocks.begin(), info.blocks.end());
        std::set<std::size_t> exits;
        for (std::size_t blockId : info.blocks) {
            for (std::size_t successor : function.blocks[blockId]->successors) {
                if (loop.find(successor) == loop.end()) exits.insert(successor);
            }
        }
        info.exits.assign(exits.begin(), exits.end());

        for (const CfgPhi& phi : function.blocks[header]->phis) {
            const CfgPhiIncoming* outside = nullptr;
            const CfgPhiIncoming* inside = nullptr;
            for (const CfgPhiIncoming& incoming : phi.incoming) {
                if (loop.find(incoming.predecessor) == loop.end())
                    outside = &incoming;
                else if (incoming.predecessor == tail)
                    inside = &incoming;
            }
            if (!outside || !inside || !isNamedValue(inside->value)) continue;
            const CfgInstruction* definition = findDefinition(function, inside->value.name);
            if (definition == nullptr) continue;
            const CfgInstruction& update = *definition;
            if ((update.opcode != "add" && update.opcode != "sub") || update.operands.size() != 2)
                continue;
            std::int64_t step = 0;
            std::string affineBase;
            std::int64_t delta = 0;
            if (isNamedValue(update.operands[0]) && isConstant(update.operands[1])) {
                affineBase = update.operands[0].name;
                delta = intConstant(update.operands[1]);
                if (update.opcode == "sub") delta = -delta;
            } else if (update.opcode == "add" && isConstant(update.operands[0]) &&
                       isNamedValue(update.operands[1])) {
                affineBase = update.operands[1].name;
                delta = intConstant(update.operands[0]);
            } else {
                continue;
            }
            std::unordered_set<std::string> visiting;
            auto baseOffset = affineOffsetFrom(function, affineBase, phi.result.name, visiting);
            if (!baseOffset) continue;
            const __int128 totalStep = static_cast<__int128>(*baseOffset) + delta;
            if (totalStep < std::numeric_limits<std::int64_t>::min() ||
                totalStep > std::numeric_limits<std::int64_t>::max() || totalStep == 0) {
                continue;
            }
            step = static_cast<std::int64_t>(totalStep);
            info.inductionValue = phi.result.name;
            info.initialValue = outside->value;
            info.step = step;
            break;
        }
        for (const CfgPhi& phi : function.blocks[header]->phis) {
            if (phi.result.name.rfind("%sr.", 0) == 0) {
                info.derivedInductions.push_back(phi.result.name);
            }
        }
        std::vector<std::size_t> outsidePredecessors;
        for (std::size_t predecessor : function.blocks[header]->predecessors) {
            if (loop.find(predecessor) == loop.end()) outsidePredecessors.push_back(predecessor);
        }
        if (outsidePredecessors.size() != 1) {
            function.loops.push_back(std::move(info));
            continue;
        }
        std::size_t preheader = outsidePredecessors.front();
        if (function.blocks[preheader]->successors.size() != 1) {
            function.loops.push_back(std::move(info));
            continue;
        }
        info.preheader = preheader;
        info.hasPreheader = true;

        const bool containsInstrumentationBarrier =
            std::any_of(info.blocks.begin(), info.blocks.end(),
                        [&](std::size_t blockId) {
                            return std::any_of(
                                function.blocks[blockId]->instructions.begin(),
                                function.blocks[blockId]->instructions.end(),
                                [](const CfgInstruction& instruction) {
                                    return instruction.instrumentationBarrier;
                                });
                        });
        if (containsInstrumentationBarrier) {
            function.loops.push_back(std::move(info));
            continue;
        }

        std::unordered_set<std::string> invariantValues;
        bool progress = true;
        while (progress) {
            progress = false;
            for (std::size_t blockId : info.blocks) {
                if (blockId == header) continue;
                auto& instructions = function.blocks[blockId]->instructions;
                for (auto it = instructions.begin(); it != instructions.end();) {
                    if (!it->resultValue.valid() || !isHoistable(*it)) {
                        ++it;
                        continue;
                    }
                    bool invariant = true;
                    for (const CfgValue& operand : it->operands) {
                        if (!isNamedValue(operand)) continue;
                        auto found = definitionBlock.find(operand.name);
                        if (found != definitionBlock.end() && loop.find(found->second) != loop.end() &&
                            invariantValues.find(operand.name) == invariantValues.end()) {
                            invariant = false;
                            break;
                        }
                    }
                    if (!invariant) {
                        ++it;
                        continue;
                    }
                    invariantValues.insert(it->resultValue.name);
                    definitionBlock[it->resultValue.name] = preheader;
                    function.blocks[preheader]->instructions.push_back(std::move(*it));
                    it = instructions.erase(it);
                    progress = changed = true;
                }
            }
        }
        function.loops.push_back(std::move(info));
    }
    return changed;
}

}  // namespace mc::cfg_opt_detail
