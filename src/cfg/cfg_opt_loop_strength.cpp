#include "cfg_optimization_internal.h"

namespace mc::cfg_opt_detail {
bool runInductionStrengthReduction(CfgFunction& function) {
    bool changed = false;
    std::unordered_map<std::string, CfgValue> replacements;
    for (CfgLoopInfo& loop : function.loops) {
        if (!loop.hasPreheader || loop.inductionValue.empty()) continue;

        std::size_t insidePredecessors = 0;
        for (std::size_t predecessor : function.blocks[loop.header]->predecessors) {
            if (std::find(loop.blocks.begin(), loop.blocks.end(), predecessor) != loop.blocks.end()) {
                ++insidePredecessors;
            }
        }
        if (insidePredecessors != 1) continue;

        for (std::size_t blockId : loop.blocks) {
            auto& instructions = function.blocks[blockId]->instructions;
            for (auto instruction = instructions.begin(); instruction != instructions.end();) {
                if (instruction->opcode != "mul" || instruction->resultValue.type != "i32" ||
                    instruction->operands.size() != 2) {
                    ++instruction;
                    continue;
                }
                int constantIndex = -1;
                if (instruction->operands[0].name == loop.inductionValue &&
                    isConstant(instruction->operands[1])) {
                    constantIndex = 1;
                } else if (instruction->operands[1].name == loop.inductionValue &&
                           isConstant(instruction->operands[0])) {
                    constantIndex = 0;
                }
                if (constantIndex < 0) {
                    ++instruction;
                    continue;
                }
                std::int32_t multiplier = intConstant(instruction->operands[constantIndex]);
                if (multiplier == 0 || multiplier == 1 || multiplier == -1) {
                    ++instruction;
                    continue;
                }

                CfgValue initial;
                if (isConstant(loop.initialValue)) {
                    initial = intValue("i32", wrappingProduct(intConstant(loop.initialValue), multiplier));
                } else if (isNamedValue(loop.initialValue)) {
                    initial = {"i32", freshValueName(function, "sr.init")};
                    CfgInstruction init;
                    init.loc = instruction->loc;
                    init.opcode = "mul";
                    init.result = initial.name;
                    init.resultValue = initial;
                    init.operands = {loop.initialValue, {"i32", std::to_string(multiplier)}};
                    function.blocks[loop.preheader]->instructions.push_back(std::move(init));
                } else {
                    ++instruction;
                    continue;
                }

                SourceLocation location = instruction->loc;
                std::string replacedValue = instruction->resultValue.name;
                CfgValue derived{"i32", freshValueName(function, "sr")};
                CfgValue updateValue{"i32", freshValueName(function, "sr.next")};
                CfgPhi phi;
                phi.loc = location;
                phi.result = derived;
                phi.incoming.push_back({initial, loop.preheader});
                phi.incoming.push_back({updateValue, loop.latch});
                function.blocks[loop.header]->phis.push_back(std::move(phi));

                CfgInstruction update;
                update.loc = location;
                update.opcode = "add";
                update.result = updateValue.name;
                update.resultValue = updateValue;
                update.operands = {
                    derived, {"i32", std::to_string(wrappingProduct(loop.step, multiplier))}};
                replacements[replacedValue] = derived;
                loop.derivedInductions.push_back(derived.name);
                instruction = instructions.erase(instruction);
                bool updateInvalidatesIterator = blockId == loop.latch;
                function.blocks[loop.latch]->instructions.push_back(std::move(update));
                if (updateInvalidatesIterator) instruction = instructions.begin();
                changed = true;
            }
        }
    }
    if (changed) rewriteFunction(function, replacements);
    return changed;
}

[[maybe_unused]] bool runInvariantSignedDivisionStrengthReduction(CfgFunction& function) {
    std::unordered_map<std::string, std::size_t> definitionBlock;
    for (const auto& block : function.blocks) {
        for (const CfgPhi& phi : block->phis) definitionBlock[phi.result.name] = block->id;
        for (const CfgInstruction& instruction : block->instructions) {
            if (instruction.resultValue.valid()) definitionBlock[instruction.resultValue.name] = block->id;
        }
    }
    bool changed = false;
    for (CfgLoopInfo& loop : function.loops) {
        if (!loop.hasPreheader) continue;
        std::unordered_set<std::size_t> loopBlocks(loop.blocks.begin(), loop.blocks.end());
        std::unordered_map<std::string, std::pair<CfgValue, CfgValue>> prepared;
        for (std::size_t blockId : loop.blocks) {
            for (CfgInstruction& instruction : function.blocks[blockId]->instructions) {
                if (instruction.opcode != "sdiv" || instruction.operands.size() != 2 ||
                    instruction.resultValue.type != "i32" || isConstant(instruction.operands[1])) {
                    continue;
                }
                const CfgValue divisor = instruction.operands[1];
                auto definition = definitionBlock.find(divisor.name);
                if (definition != definitionBlock.end() &&
                    loopBlocks.find(definition->second) != loopBlocks.end()) {
                    continue;
                }
                auto found = prepared.find(divisor.name);
                if (found == prepared.end()) {
                    CfgValue absolute{"i64", freshValueName(function, "div.abs")};
                    CfgInstruction prepareAbsolute;
                    prepareAbsolute.loc = instruction.loc;
                    prepareAbsolute.opcode = "prepare_sdiv_abs";
                    prepareAbsolute.result = absolute.name;
                    prepareAbsolute.resultValue = absolute;
                    prepareAbsolute.operands = {divisor};
                    CfgValue reciprocal{"i64", freshValueName(function, "div.recip")};
                    CfgInstruction prepareReciprocal;
                    prepareReciprocal.loc = instruction.loc;
                    prepareReciprocal.opcode = "prepare_sdiv_reciprocal";
                    prepareReciprocal.result = reciprocal.name;
                    prepareReciprocal.resultValue = reciprocal;
                    prepareReciprocal.operands = {absolute};
                    function.blocks[loop.preheader]->instructions.push_back(std::move(prepareAbsolute));
                    function.blocks[loop.preheader]->instructions.push_back(std::move(prepareReciprocal));
                    found = prepared.emplace(divisor.name, std::make_pair(absolute, reciprocal)).first;
                }
                instruction.opcode = "fast_sdiv_invariant";
                instruction.operands.push_back(found->second.first);
                instruction.operands.push_back(found->second.second);
                changed = true;
            }
        }
    }
    return changed;
}

bool runPointerInductionStrengthReduction(
    CfgFunction& function,
    const std::unordered_set<std::string>& constantGlobals) {
    bool changed = false;
    std::unordered_map<std::string, CfgValue> replacements;
    std::unordered_map<std::string, std::size_t> definitionBlocks;
    for (const auto& block : function.blocks) {
        for (const CfgPhi& phi : block->phis) definitionBlocks[phi.result.name] = block->id;
        for (const CfgInstruction& instruction : block->instructions) {
            if (instruction.resultValue.valid()) {
                definitionBlocks[instruction.resultValue.name] = block->id;
            }
        }
    }
    std::unordered_map<std::string, CfgInstruction> definitions;
    std::unordered_map<std::string, std::unordered_set<std::size_t>> useBlocks;
    for (const auto& block : function.blocks) {
        for (const CfgPhi& phi : block->phis) {
            for (const CfgPhiIncoming& incoming : phi.incoming) {
                if (isNamedValue(incoming.value)) useBlocks[incoming.value.name].insert(block->id);
            }
        }
        for (const CfgInstruction& instruction : block->instructions) {
            if (instruction.resultValue.valid()) {
                definitions[instruction.resultValue.name] = instruction;
            }
            for (const CfgValue& operand : instruction.operands) {
                if (isNamedValue(operand)) useBlocks[operand.name].insert(block->id);
            }
        }
        if (isNamedValue(block->terminator.condition)) {
            useBlocks[block->terminator.condition.name].insert(block->id);
        }
        if (isNamedValue(block->terminator.returnValue)) {
            useBlocks[block->terminator.returnValue.name].insert(block->id);
        }
    }

    // Unrolling commonly leaves an index as a chain such as
    // (((induction + 1) + 1) + 1).  Treat that chain as an affine offset
    // instead of requiring every GEP to use the loop phi directly.
    auto resolveAffineOffset = [&](const auto& self, const CfgValue& value,
                                   const std::string& root,
                                   std::unordered_set<std::string>& visiting)
        -> std::optional<std::int64_t> {
        if (value.name == root) return std::int64_t{0};
        if (!isNamedValue(value) || !visiting.insert(value.name).second) {
            return std::nullopt;
        }
        auto definition = definitions.find(value.name);
        if (definition == definitions.end() || definition->second.operands.size() != 2 ||
            (definition->second.opcode != "add" && definition->second.opcode != "sub")) {
            visiting.erase(value.name);
            return std::nullopt;
        }

        const CfgInstruction& affine = definition->second;
        const CfgValue* named = nullptr;
        std::int64_t constant = 0;
        bool subtract = false;
        if (isNamedValue(affine.operands[0]) && isConstant(affine.operands[1])) {
            named = &affine.operands[0];
            constant = intConstant(affine.operands[1]);
            subtract = affine.opcode == "sub";
        } else if (affine.opcode == "add" && isConstant(affine.operands[0]) &&
                   isNamedValue(affine.operands[1])) {
            named = &affine.operands[1];
            constant = intConstant(affine.operands[0]);
        }
        if (named == nullptr) {
            visiting.erase(value.name);
            return std::nullopt;
        }

        auto base = self(self, *named, root, visiting);
        visiting.erase(value.name);
        if (!base) return std::nullopt;
        const __int128 result = static_cast<__int128>(*base) +
                                (subtract ? -static_cast<__int128>(constant)
                                          : static_cast<__int128>(constant));
        if (result < std::numeric_limits<std::int64_t>::min() ||
            result > std::numeric_limits<std::int64_t>::max()) {
            return std::nullopt;
        }
        return static_cast<std::int64_t>(result);
    };

    for (CfgLoopInfo& loop : function.loops) {
        if (!loop.hasPreheader || loop.inductionValue.empty() || loop.step == 0 ||
            !loop.initialValue.valid()) {
            continue;
        }
        std::unordered_set<std::size_t> loopBlocks(loop.blocks.begin(), loop.blocks.end());

        // Canonicalize an expanded affine backedge.  After unrolling, the
        // loop phi may receive a chain such as (((i + 1) + 1) + 1).  The loop
        // analysis has already proved its total step; materialize that step
        // once in the latch so dead intermediate additions can disappear.
        auto inductionPhi = std::find_if(
            function.blocks[loop.header]->phis.begin(),
            function.blocks[loop.header]->phis.end(), [&](const CfgPhi& phi) {
                return phi.result.name == loop.inductionValue;
            });
        if (inductionPhi != function.blocks[loop.header]->phis.end()) {
            auto backedge = std::find_if(
                inductionPhi->incoming.begin(), inductionPhi->incoming.end(),
                [&](const CfgPhiIncoming& incoming) {
                    return incoming.predecessor == loop.latch;
                });
            bool directUpdate = false;
            if (backedge != inductionPhi->incoming.end() && isNamedValue(backedge->value)) {
                auto definition = definitions.find(backedge->value.name);
                if (definition != definitions.end() && definition->second.opcode == "add" &&
                    definition->second.operands.size() == 2) {
                    const CfgInstruction& update = definition->second;
                    directUpdate =
                        (update.operands[0].name == loop.inductionValue &&
                         isConstant(update.operands[1]) &&
                         intConstant(update.operands[1]) == loop.step) ||
                        (update.operands[1].name == loop.inductionValue &&
                         isConstant(update.operands[0]) &&
                         intConstant(update.operands[0]) == loop.step);
                }
            }
            if (backedge != inductionPhi->incoming.end() && !directUpdate) {
                CfgValue updateValue{"i32", freshValueName(function, "ind.next")};
                CfgInstruction update;
                update.loc = inductionPhi->loc;
                update.opcode = "add";
                update.result = updateValue.name;
                update.resultValue = updateValue;
                update.operands = {inductionPhi->result,
                                   intValue("i32", loop.step)};
                function.blocks[loop.latch]->instructions.push_back(std::move(update));
                backedge->value = updateValue;
                changed = true;
            }
        }

        struct Occurrence {
            std::size_t blockId = 0;
            std::string result;
            std::int32_t elementOffset = 0;
        };
        struct Candidate {
            CfgValue base;
            SourceLocation loc;
            std::int64_t elementStep = 0;
            Type objectType;
            bool flag = false;
            std::vector<Occurrence> occurrences;
        };

        auto isReadOnlyAddressUse = [&](const Candidate& candidate) {
            bool used = false;
            for (const Occurrence& occurrence : candidate.occurrences) {
                for (const auto& block : function.blocks) {
                    for (const CfgInstruction& instruction : block->instructions) {
                        bool mentions = false;
                        for (const CfgValue& operand : instruction.operands) {
                            if (operand.name == occurrence.result) {
                                mentions = true;
                                break;
                            }
                        }
                        if (!mentions) continue;
                        used = true;
                        if (instruction.opcode != "load") return false;
                    }
                }
            }
            return used;
        };
        std::vector<Candidate> candidates;
        for (std::size_t blockId : loop.blocks) {
            for (const CfgInstruction& instruction : function.blocks[blockId]->instructions) {
                if (instruction.opcode != "getelementptr" || instruction.operands.size() < 2 ||
                    !instruction.resultValue.valid() ||
                    instruction.resultValue.name.rfind("%ptriv", 0) == 0) {
                    continue;
                }

                // GEPs for an array element may contain several constant leading
                // indices (for example, the zero used to decay [N x i32] to i32*).
                // The old recognizer only accepted the two-operand spelling and
                // consequently missed the same pointer recurrence after array
                // decay.  Compute the normal LLVM GEP strides and require exactly
                // one varying index; all remaining constant indices are folded into
                // the base address.  A non-zero folded offset is left to the
                // original lowering path because this pass does not model a byte
                // offset in its pointer phi.
                const std::size_t indexCount = instruction.operands.size() - 1;
                const std::int64_t elementBytes =
                    (instruction.objectType.scalar == ScalarKind::Int64 ? 8 : 4) *
                    instruction.objectType.vectorLanes;
                std::vector<std::int64_t> strides;
                strides.reserve(indexCount);
                if (instruction.flag) {
                    std::int64_t objectBytes = elementBytes;
                    for (std::int64_t dimension : instruction.objectType.dims) {
                        objectBytes *= dimension;
                    }
                    strides.push_back(objectBytes);
                    for (std::size_t index = 1; index < indexCount; ++index) {
                        std::int64_t size = elementBytes;
                        for (std::size_t dimension = index;
                             dimension < instruction.objectType.dims.size(); ++dimension) {
                            size *= instruction.objectType.dims[dimension];
                        }
                        strides.push_back(size);
                    }
                } else {
                    for (std::size_t index = 0; index < indexCount; ++index) {
                        std::int64_t size = elementBytes;
                        for (std::size_t dimension = index + 1;
                             dimension < instruction.objectType.dims.size(); ++dimension) {
                            size *= instruction.objectType.dims[dimension];
                        }
                        strides.push_back(size);
                    }
                }
                if (strides.size() != indexCount) continue;

                std::size_t dynamicCount = 0;
                std::size_t dynamicPosition = 0;
                std::int64_t foldedOffset = 0;
                for (std::size_t index = 1; index < instruction.operands.size(); ++index) {
                    if (isConstant(instruction.operands[index])) {
                        foldedOffset += intConstant(instruction.operands[index]) *
                                        strides[index - 1];
                    } else {
                        ++dynamicCount;
                        dynamicPosition = index;
                    }
                }
                if (dynamicCount != 1 || foldedOffset != 0) continue;

                std::int32_t indexOffset = 0;
                const CfgValue& index = instruction.operands[dynamicPosition];
                if (index.name != loop.inductionValue) {
                    std::unordered_set<std::string> visiting;
                    auto offset = resolveAffineOffset(resolveAffineOffset, index,
                                                      loop.inductionValue, visiting);
                    if (!offset || *offset < std::numeric_limits<std::int32_t>::min() ||
                        *offset > std::numeric_limits<std::int32_t>::max()) {
                        continue;
                    }
                    indexOffset = static_cast<std::int32_t>(*offset);
                }
                CfgValue base = resolveValue(instruction.operands[0], replacements);
                auto baseDefinition = definitionBlocks.find(base.name);
                if (baseDefinition != definitionBlocks.end() &&
                    loopBlocks.find(baseDefinition->second) != loopBlocks.end()) {
                    continue;
                }
                std::int64_t stride = strides[dynamicPosition - 1];
                std::int64_t byteStep = stride * loop.step;
                if (byteStep % 4 != 0) continue;
                const std::int64_t elementStep = byteStep / 4;
                const __int128 byteOffset =
                    static_cast<__int128>(stride) * indexOffset;
                if (byteOffset % 4 != 0) continue;
                const __int128 elementOffset = byteOffset / 4;
                if (elementOffset < std::numeric_limits<std::int32_t>::min() ||
                    elementOffset > std::numeric_limits<std::int32_t>::max()) {
                    continue;
                }
                const bool startsAtZero = isConstant(loop.initialValue) &&
                                          intConstant(loop.initialValue) == 0;
                if (std::abs(elementStep) == 1 &&
                    (!startsAtZero || elementOffset != 0)) {
                    continue;
                }
                if (!startsAtZero || elementOffset != 0) {
                    const auto uses = useBlocks.find(instruction.resultValue.name);
                    if (uses == useBlocks.end() || uses->second.size() != 1 ||
                        *uses->second.begin() != blockId) {
                        continue;
                    }
                }
                auto existing = std::find_if(
                    candidates.begin(), candidates.end(), [&](const Candidate& candidate) {
                        return sameValue(candidate.base, base) &&
                               candidate.elementStep == elementStep &&
                               candidate.objectType.str() == instruction.objectType.str() &&
                               candidate.flag == instruction.flag;
                    });
                if (existing == candidates.end()) {
                    Candidate candidate;
                    candidate.base = base;
                    candidate.loc = instruction.loc;
                    candidate.elementStep = elementStep;
                    candidate.objectType = instruction.objectType;
                    candidate.flag = instruction.flag;
                    candidate.occurrences.push_back({blockId, instruction.resultValue.name,
                                                     static_cast<std::int32_t>(elementOffset)});
                    candidates.push_back(std::move(candidate));
                } else {
                    existing->occurrences.push_back({blockId, instruction.resultValue.name,
                                                     static_cast<std::int32_t>(elementOffset)});
                }
            }
        }

        for (const Candidate& candidate : candidates) {
            // An indexed load from an immutable global already has the exact
            // AArch64 addressing mode we want.  A pointer phi would replace
            // that addressing mode with an extra loop-carried pointer and an
            // increment, extending live ranges without removing any memory
            // operation.  Keep pointer induction for mutable arrays and
            // stores, where sequential addressing is still valuable.
            if (candidate.elementStep == 1 &&
                constantGlobals.find(candidate.base.name) != constantGlobals.end() &&
                isReadOnlyAddressUse(candidate)) {
                continue;
            }
            CfgValue initialPointer = candidate.base;
            if (!isConstant(loop.initialValue) || intConstant(loop.initialValue) != 0) {
                initialPointer = {"ptr", freshValueName(function, "ptriv.init")};
                CfgInstruction init;
                init.loc = candidate.loc;
                init.opcode = "getelementptr";
                init.result = initialPointer.name;
                init.resultValue = initialPointer;
                init.operands = {candidate.base, loop.initialValue};
                init.objectType = candidate.objectType;
                init.flag = candidate.flag;
                function.blocks[loop.preheader]->instructions.push_back(std::move(init));
            }

            CfgValue pointer{"ptr", freshValueName(function, "ptriv")};
            CfgValue updated{"ptr", freshValueName(function, "ptriv.next")};
            CfgPhi phi;
            phi.loc = candidate.loc;
            phi.result = pointer;
            phi.incoming = {{initialPointer, loop.preheader}, {updated, loop.latch}};
            function.blocks[loop.header]->phis.push_back(std::move(phi));

            CfgInstruction update;
            update.loc = candidate.loc;
            update.opcode = "getelementptr";
            update.result = updated.name;
            update.resultValue = updated;
            update.operands = {pointer, {"i32", std::to_string(candidate.elementStep)}};
            update.objectType = Type::intType();
            update.flag = true;
            update.llvmText = updated.name + " = getelementptr inbounds i32, ptr " +
                              pointer.name + ", i32 " + std::to_string(candidate.elementStep);
            function.blocks[loop.latch]->instructions.push_back(std::move(update));

            bool transformed = false;
            for (const Occurrence& occurrence : candidate.occurrences) {
                auto& instructions = function.blocks[occurrence.blockId]->instructions;
                auto original = std::find_if(
                    instructions.begin(), instructions.end(), [&](const CfgInstruction& instruction) {
                        return instruction.resultValue.name == occurrence.result;
                    });
                if (original == instructions.end()) continue;
                transformed = true;
                if (occurrence.elementOffset == 0) {
                    replacements[occurrence.result] = pointer;
                    instructions.erase(original);
                    continue;
                }

                CfgValue offsetPointer{"ptr", freshValueName(function, "ptriv.offset")};
                CfgInstruction offsetGep;
                offsetGep.loc = original->loc;
                offsetGep.opcode = "getelementptr";
                offsetGep.result = offsetPointer.name;
                offsetGep.resultValue = offsetPointer;
                offsetGep.operands = {pointer,
                                      intValue("i32", occurrence.elementOffset)};
                offsetGep.objectType = Type::intType();
                offsetGep.flag = true;
                offsetGep.llvmText = offsetPointer.name +
                                     " = getelementptr inbounds i32, ptr " + pointer.name +
                                     ", i32 " +
                                     std::to_string(occurrence.elementOffset);
                *original = std::move(offsetGep);
                replacements[occurrence.result] = offsetPointer;
            }
            if (transformed) {
                loop.derivedInductions.push_back(pointer.name);
                changed = true;
            }
        }
    }
    if (changed) rewriteFunction(function, replacements);
    return changed;
}

}  // namespace mc::cfg_opt_detail
