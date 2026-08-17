#include "instruction_selector_internal.h"

#include <cstdint>
#include <stdexcept>
#include <utility>

namespace mc::isel_detail {

int FunctionSelector::definitionFor(const CfgInstruction& instruction) {
    return instruction.resultValue.valid() ? virtualFor(instruction.resultValue) : -1;
}

void FunctionSelector::selectSimple(const CfgInstruction& instruction, int blockId, MachineOpcode opcode) {
    MachineInstruction& selected =
        append(blockId, opcode, definitionFor(instruction), instruction.loc);
    for (const CfgValue& value : instruction.operands) {
        selected.operands.push_back(operand(value, blockId, true, instruction.loc));
    }
}

void FunctionSelector::selectSelect(const CfgInstruction& instruction, const CfgInstruction* comparison,
                                    int blockId) {
    MachineInstruction& selected =
        append(blockId, MachineOpcode::Select32, definitionFor(instruction), instruction.loc);
    if (comparison) {
        selected.predicate = comparison->symbol;
        for (const CfgValue& value : comparison->operands) {
            selected.operands.push_back(operand(value, blockId, true, comparison->loc));
        }
    } else {
        selected.operands.push_back(operand(instruction.operands.at(0), blockId, true,
                                            instruction.loc));
    }
    selected.operands.push_back(
        operand(instruction.operands.at(1), blockId, true, instruction.loc));
    selected.operands.push_back(
        operand(instruction.operands.at(2), blockId, true, instruction.loc));
}

void FunctionSelector::selectMulAdd(const CfgInstruction& multiply, const CfgInstruction& add, int blockId,
                                    bool subtract) {
    const bool fixedVector = isFixedVectorType(add.resultValue.type);
    if (fixedVector &&
        (subtract || fixedVectorElementType(add.resultValue.type) != "i32")) {
        throw std::runtime_error("invalid fixed-vector multiply-add fusion");
    }
    MachineInstruction& selected =
        append(blockId, fixedVector ? MachineOpcode::FixedVectorMulAddI32 : (subtract ? MachineOpcode::MulSub32 : MachineOpcode::MulAdd32),
               definitionFor(add), add.loc);
    selected.operands.push_back(operand(multiply.operands[0], blockId, true, multiply.loc));
    selected.operands.push_back(operand(multiply.operands[1], blockId, true, multiply.loc));
    const CfgValue& addend = subtract ? add.operands[0]
                                      : (add.operands[0].name == multiply.resultValue.name
                                             ? add.operands[1]
                                             : add.operands[0]);
    selected.operands.push_back(operand(addend, blockId, true, add.loc));
}

void FunctionSelector::selectMemory(const CfgInstruction& instruction, int blockId, MachineOpcode opcode,
                                    bool store) {
    const CfgValue& pointer = instruction.operands.at(store ? 1 : 0);
    AddressAlias address = addressOf(pointer);
    MachineInstruction& selected =
        append(blockId, opcode, store ? -1 : definitionFor(instruction), instruction.loc);
    selected.address = {address.base, address.offset};
    noteUse(address.base);
    if (store) {
        selected.operands.push_back(operand(instruction.operands.front(), blockId, true,
                                            instruction.loc));
    }
    if (address.index.kind != MachineOperandKind::Invalid) {
        selected.predicate = "indexed-sxtw";
        selected.immediate = address.indexShift;
        selected.operands.push_back(address.index);
        noteUse(address.index);
    }
}

void FunctionSelector::selectCall(const CfgInstruction& instruction, int blockId) {
    std::vector<MachineOperand> arguments;
    for (const CfgValue& argument : instruction.operands) {
        arguments.push_back(operand(argument, blockId, true, instruction.loc));
    }
    MachineInstruction& call =
        append(blockId, MachineOpcode::Call, definitionFor(instruction), instruction.loc);
    call.symbol = instruction.symbol;
    call.instrumentationBarrier = instruction.instrumentationBarrier;
    call.operands = std::move(arguments);
}

void FunctionSelector::selectInstruction(const CfgInstruction& instruction, int blockId) {
    if (instruction.opcode == "alloca") return;
    if (instruction.opcode == "getelementptr") return selectGep(instruction, blockId);
    if (instruction.opcode == "load") {
        MachineValueClass cls = valueClass(instruction.resultValue.type);
        MachineOpcode opcode = MachineOpcode::Load32;
        if (cls == MachineValueClass::Gpr64) opcode = MachineOpcode::Load64;
        if (cls == MachineValueClass::Fpr32) opcode = MachineOpcode::LoadFloat32;
        if (cls == MachineValueClass::Fpr64) opcode = MachineOpcode::LoadFloat64;
        if (cls == MachineValueClass::Vec64) opcode = MachineOpcode::LoadVector64;
        if (cls == MachineValueClass::Vec128) opcode = MachineOpcode::LoadVector128;
        return selectMemory(instruction, blockId, opcode, false);
    }
    if (instruction.opcode == "store") {
        MachineValueClass cls = valueClass(instruction.operands.front().type);
        MachineOpcode opcode = MachineOpcode::Store32;
        if (cls == MachineValueClass::Gpr64) opcode = MachineOpcode::Store64;
        if (cls == MachineValueClass::Fpr32) opcode = MachineOpcode::StoreFloat32;
        if (cls == MachineValueClass::Fpr64) opcode = MachineOpcode::StoreFloat64;
        if (cls == MachineValueClass::Vec64) opcode = MachineOpcode::StoreVector64;
        if (cls == MachineValueClass::Vec128) opcode = MachineOpcode::StoreVector128;
        return selectMemory(instruction, blockId, opcode, true);
    }
    if (instruction.opcode == "memset") {
        AddressAlias address = addressOf(instruction.operands.front());
        if (instruction.immediate > 0 && instruction.immediate <= 128 &&
            instruction.immediate % 4 == 0 &&
            address.index.kind == MachineOperandKind::Invalid &&
            address.base.kind == MachineOperandKind::StackObject) {
            if (instruction.immediate >= 64) {
                MachineInstruction& zeroRange =
                    append(blockId, MachineOpcode::ZeroMemoryRange, -1,
                           instruction.loc);
                zeroRange.address = {address.base, address.offset};
                zeroRange.immediate = instruction.immediate;
                return;
            }
            MachineOperand zero;
            zero.kind = MachineOperandKind::IntegerImmediate;
            zero.valueClass = MachineValueClass::Gpr64;
            for (std::int64_t offset = 0; offset + 8 <= instruction.immediate;
                 offset += 8) {
                MachineInstruction& store =
                    append(blockId, MachineOpcode::Store64, -1, instruction.loc);
                store.operands = {zero};
                store.address = {address.base, address.offset + offset};
            }
            if (instruction.immediate % 8 != 0) {
                zero.valueClass = MachineValueClass::Gpr32;
                MachineInstruction& store =
                    append(blockId, MachineOpcode::Store32, -1, instruction.loc);
                store.operands = {zero};
                store.address = {address.base,
                                 address.offset + instruction.immediate - 4};
            }
            return;
        }
        MachineOperand pointer =
            operand(instruction.operands.front(), blockId, true, instruction.loc);
        MachineInstruction& call = append(blockId, MachineOpcode::Call, -1, instruction.loc);
        call.symbol = "memset";
        call.operands.push_back(pointer);
        MachineOperand zero;
        zero.kind = MachineOperandKind::IntegerImmediate;
        zero.valueClass = MachineValueClass::Gpr32;
        call.operands.push_back(zero);
        MachineOperand size;
        size.kind = MachineOperandKind::IntegerImmediate;
        size.valueClass = MachineValueClass::Gpr64;
        size.integer = instruction.immediate;
        call.operands.push_back(size);
        return;
    }
    if (instruction.opcode == "vector_muladd_i32") {
        std::vector<MachineOperand> operands;
        for (const CfgValue& value : instruction.operands) {
            operands.push_back(operand(value, blockId, true, instruction.loc));
        }
        MachineInstruction& selected =
            append(blockId, MachineOpcode::VectorMulAddI32, definitionFor(instruction),
                   instruction.loc);
        selected.operands = std::move(operands);
        selected.predicate = instruction.symbol;
        return;
    }
    if (instruction.opcode == "vector_conditional_dot_i32") {
        std::vector<MachineOperand> operands;
        for (const CfgValue& value : instruction.operands) {
            operands.push_back(operand(value, blockId, true, instruction.loc));
        }
        MachineInstruction& selected =
            append(blockId, MachineOpcode::VectorConditionalDotI32,
                   definitionFor(instruction), instruction.loc);
        selected.operands = std::move(operands);
        return;
    }
    if (instruction.opcode == "vector_dot_i32") {
        std::vector<MachineOperand> operands;
        for (const CfgValue& value : instruction.operands) {
            operands.push_back(operand(value, blockId, true, instruction.loc));
        }
        MachineInstruction& selected =
            append(blockId, MachineOpcode::VectorDotI32,
                   definitionFor(instruction), instruction.loc);
        selected.operands = std::move(operands);
        selected.predicate = instruction.symbol;
        return;
    }
    if (instruction.opcode == "vector_conditional_dot_row_i32") {
        std::vector<MachineOperand> operands;
        for (const CfgValue& value : instruction.operands) {
            operands.push_back(operand(value, blockId, true, instruction.loc));
        }
        MachineInstruction& selected =
            append(blockId, MachineOpcode::VectorConditionalDotRowI32,
                   definitionFor(instruction), instruction.loc);
        selected.operands = std::move(operands);
        return;
    }
    if (instruction.opcode == "vector_conditional_dot_row_min_i32") {
        std::vector<MachineOperand> operands;
        for (const CfgValue& value : instruction.operands) {
            operands.push_back(operand(value, blockId, true, instruction.loc));
        }
        MachineInstruction& selected =
            append(blockId, MachineOpcode::VectorConditionalDotRowI32,
                   definitionFor(instruction), instruction.loc);
        selected.operands = std::move(operands);
        selected.predicate = "row-min";
        return;
    }
    if (instruction.opcode == "vector_dot_row_i32") {
        std::vector<MachineOperand> operands;
        for (const CfgValue& value : instruction.operands) {
            operands.push_back(operand(value, blockId, true, instruction.loc));
        }
        MachineInstruction& selected =
            append(blockId, MachineOpcode::VectorDotRowI32, definitionFor(instruction),
                   instruction.loc);
        selected.operands = std::move(operands);
        return;
    }
    if (instruction.opcode == "vector_partitioned_row_block_i32") {
        std::vector<MachineOperand> operands;
        for (const CfgValue& value : instruction.operands) {
            operands.push_back(operand(value, blockId, true, instruction.loc));
        }
        MachineInstruction& selected =
            append(blockId, MachineOpcode::VectorPartitionedRowBlockI32,
                   definitionFor(instruction), instruction.loc);
        selected.operands = std::move(operands);
        return;
    }
    if (instruction.opcode == "vector_stencil2d_i32") {
        std::vector<MachineOperand> operands;
        for (const CfgValue& value : instruction.operands) {
            operands.push_back(operand(value, blockId, true, instruction.loc));
        }
        MachineInstruction& selected =
            append(blockId, MachineOpcode::VectorStencil2DI32,
                   definitionFor(instruction), instruction.loc);
        selected.operands = std::move(operands);
        return;
    }
    if (instruction.opcode == "vector_copy_i32" ||
        instruction.opcode == "vector_copy_i32_noalias") {
        std::vector<MachineOperand> operands;
        const bool fixedNoAliasCopy =
            instruction.opcode == "vector_copy_i32_noalias" &&
            instruction.operands.size() == 3 &&
            isIntegerConstant(instruction.operands[2]) &&
            integerConstant(instruction.operands[2]) == 16;
        const bool unusedResult = definitionFor(instruction) < 0;
        if (fixedNoAliasCopy && unusedResult) {
            const AddressAlias destination = addressOf(instruction.operands[0]);
            const AddressAlias source = addressOf(instruction.operands[1]);
            if (destination.index.kind == MachineOperandKind::Invalid &&
                source.index.kind == MachineOperandKind::Invalid) {
                std::vector<int> vectors;
                vectors.reserve(4);
                for (std::int64_t offset = 0; offset < 64; offset += 16) {
                    const int definition = newVirtual(MachineValueClass::Vec128);
                    MachineInstruction& load =
                        append(blockId, MachineOpcode::LoadVector128, definition,
                               instruction.loc);
                    load.address = {source.base, source.offset + offset};
                    noteUse(source.base);
                    vectors.push_back(definition);
                }
                for (std::size_t index = 0; index < vectors.size(); ++index) {
                    MachineInstruction& store =
                        append(blockId, MachineOpcode::StoreVector128, -1,
                               instruction.loc);
                    store.address = {destination.base,
                                     destination.offset +
                                         static_cast<std::int64_t>(index * 16)};
                    noteUse(destination.base);
                    MachineOperand value;
                    value.kind = MachineOperandKind::VirtualRegister;
                    value.valueClass = MachineValueClass::Vec128;
                    value.virtualRegister = vectors[index];
                    store.operands.push_back(value);
                }
                return;
            }
        }
        for (std::size_t index = 0; index < instruction.operands.size(); ++index) {
            const bool keepStackObject = fixedNoAliasCopy && index < 2;
            operands.push_back(operand(instruction.operands[index], blockId,
                                       !keepStackObject, instruction.loc));
        }
        const int definition =
            instruction.resultValue.valid() &&
                    cfgUseCount(instruction.resultValue.name) != 0
                ? definitionFor(instruction)
                : -1;
        MachineInstruction& selected =
            append(blockId, MachineOpcode::VectorCopyI32, definition, instruction.loc);
        selected.operands = std::move(operands);
        if (instruction.opcode == "vector_copy_i32_noalias") {
            selected.predicate = "noalias";
        }
        return;
    }
    if (instruction.opcode == "vector_fill2_i32") {
        std::vector<MachineOperand> operands;
        for (const CfgValue& value : instruction.operands) {
            operands.push_back(operand(value, blockId, true, instruction.loc));
        }
        MachineInstruction& selected =
            append(blockId, MachineOpcode::VectorFill2I32, definitionFor(instruction),
                   instruction.loc);
        selected.operands = std::move(operands);
        return;
    }
    if (instruction.opcode == "vector_iota_fill_i32") {
        std::vector<MachineOperand> operands;
        for (const CfgValue& value : instruction.operands) {
            operands.push_back(operand(value, blockId, true, instruction.loc));
        }
        MachineInstruction& selected =
            append(blockId, MachineOpcode::VectorIotaFillI32, definitionFor(instruction),
                   instruction.loc);
        selected.operands = std::move(operands);
        return;
    }
    if (instruction.opcode == "vector_axpy_i32" || instruction.opcode == "vector_axpy_f32") {
        std::vector<MachineOperand> operands;
        for (const CfgValue& value : instruction.operands) {
            operands.push_back(operand(value, blockId, true, instruction.loc));
        }
        MachineOpcode opcode = instruction.opcode == "vector_axpy_f32"
                                   ? MachineOpcode::VectorAxpyF32
                                   : MachineOpcode::VectorAxpyI32;
        MachineInstruction& selected =
            append(blockId, opcode, definitionFor(instruction), instruction.loc);
        selected.operands = std::move(operands);
        selected.predicate = instruction.symbol.rfind("-", 0) == 0 ? "-" : "+";
        if (instruction.symbol.find("|proven-noalias") != std::string::npos) {
            selected.symbol = "proven-noalias";
        }
        return;
    }
    if (instruction.opcode == "vector_affine_i32") {
        std::vector<MachineOperand> operands;
        for (const CfgValue& value : instruction.operands) {
            operands.push_back(operand(value, blockId, true, instruction.loc));
        }
        MachineInstruction& selected =
            append(blockId, MachineOpcode::VectorAffineI32, definitionFor(instruction),
                   instruction.loc);
        selected.operands = std::move(operands);
        return;
    }
    if (instruction.opcode == "vector_divadd_f32") {
        std::vector<MachineOperand> operands;
        for (const CfgValue& value : instruction.operands) {
            operands.push_back(operand(value, blockId, true, instruction.loc));
        }
        MachineInstruction& selected =
            append(blockId, MachineOpcode::VectorDivAddF32, definitionFor(instruction),
                   instruction.loc);
        selected.operands = std::move(operands);
        return;
    }
    if (instruction.opcode == "vector_map_reduce_i32") {
        std::vector<MachineOperand> operands;
        for (const CfgValue& value : instruction.operands) {
            operands.push_back(
                operand(value, blockId, true, instruction.loc));
        }
        MachineInstruction& selected =
            append(blockId, MachineOpcode::VectorMapReduceI32,
                   definitionFor(instruction), instruction.loc);
        selected.operands = std::move(operands);
        selected.vectorExpression = instruction.vectorExpression;
        selected.immediate = instruction.immediate;
        selected.symbol = instruction.symbol;
        return;
    }
    if (instruction.opcode == "cttz32") {
        MachineInstruction& selected =
            append(blockId, MachineOpcode::CountTrailingZeros32,
                   definitionFor(instruction), instruction.loc);
        selected.operands.push_back(
            operand(instruction.operands.at(0), blockId, true, instruction.loc));
        return;
    }
    if (instruction.opcode == "parallel_for") {
        std::vector<MachineOperand> operands;
        for (const CfgValue& value : instruction.operands) {
            operands.push_back(operand(value, blockId, true, instruction.loc));
        }
        MachineInstruction& selected =
            append(blockId, MachineOpcode::ParallelFor, definitionFor(instruction),
                   instruction.loc);
        selected.operands = std::move(operands);
        selected.symbol = instruction.symbol;
        selected.immediate = instruction.immediate;
        return;
    }
    if (instruction.opcode == "call" &&
        (instruction.symbol == "__macrohard_atomic_load_i32" ||
         instruction.symbol == "__macrohard_atomic_store_release_i32" ||
         instruction.symbol == "__macrohard_atomic_or_release_i32")) {
        std::vector<MachineOperand> operands;
        for (const CfgValue& value : instruction.operands) {
            operands.push_back(
                operand(value, blockId, true, instruction.loc));
        }
        MachineOpcode opcode = MachineOpcode::AtomicOrRelease32;
        if (instruction.symbol == "__macrohard_atomic_load_i32") {
            opcode = MachineOpcode::AtomicLoadAcquire32;
        } else if (instruction.symbol ==
                   "__macrohard_atomic_store_release_i32") {
            opcode = MachineOpcode::AtomicStoreRelease32;
        }
        MachineInstruction& selected =
            append(blockId, opcode, definitionFor(instruction), instruction.loc);
        selected.operands = std::move(operands);
        return;
    }
    if (instruction.opcode == "call") return selectCall(instruction, blockId);
    if (instruction.opcode == "prepare_sdiv_abs" ||
        instruction.opcode == "prepare_sdiv_reciprocal" ||
        instruction.opcode == "fast_sdiv_invariant") {
        MachineOpcode opcode = MachineOpcode::PrepareSignedDivAbs;
        if (instruction.opcode == "prepare_sdiv_reciprocal") {
            opcode = MachineOpcode::PrepareSignedDivReciprocal;
        } else if (instruction.opcode == "fast_sdiv_invariant") {
            opcode = MachineOpcode::FastSignedDivInvariant;
        }
        MachineInstruction& selected =
            append(blockId, opcode, definitionFor(instruction), instruction.loc);
        for (const CfgValue& value : instruction.operands) {
            selected.operands.push_back(operand(value, blockId, true, instruction.loc));
        }
        return;
    }
    if (instruction.opcode == "select") return selectSelect(instruction, nullptr, blockId);
    if (instruction.opcode == "fixed_vector_dot_i32" ||
        instruction.opcode == "fixed_vector_dot_f32") {
        if (instruction.operands.size() != 2 ||
            !isFixedVectorType(instruction.operands[0].type) ||
            instruction.operands[0].type != instruction.operands[1].type) {
            throw std::runtime_error("invalid fixed-vector dot instruction");
        }
        const bool floating = instruction.opcode == "fixed_vector_dot_f32";
        const std::string expectedElement = floating ? "float" : "i32";
        const std::string expectedResult = floating ? "float" : "i32";
        if (fixedVectorElementType(instruction.operands[0].type) != expectedElement ||
            instruction.resultValue.type != expectedResult) {
            throw std::runtime_error("fixed-vector dot type mismatch");
        }
        return selectSimple(instruction, blockId,
                            floating ? MachineOpcode::FixedVectorDotF32
                                     : MachineOpcode::FixedVectorDotI32);
    }
    if (instruction.opcode == "fixed_vector_sdiv_const_i32") {
        if (instruction.operands.size() != 1 || instruction.immediate == 0 ||
            !isFixedVectorType(instruction.resultValue.type) ||
            instruction.operands.front().type != instruction.resultValue.type ||
            fixedVectorElementType(instruction.resultValue.type) != "i32") {
            throw std::runtime_error(
                "invalid fixed-vector signed constant division instruction");
        }
        selectSimple(instruction, blockId,
                     MachineOpcode::FixedVectorSignedDivConstantI32);
        block(blockId).instructions.back().immediate = instruction.immediate;
        return;
    }
    if (instruction.opcode == "extractelement") {
        if (instruction.operands.size() != 1 ||
            !isFixedVectorType(instruction.operands.front().type)) {
            throw std::runtime_error("invalid fixed-vector extract instruction");
        }
        const bool floating =
            fixedVectorElementType(instruction.operands.front().type) == "float";
        selectSimple(instruction, blockId,
                     floating ? MachineOpcode::VectorExtractF32
                              : MachineOpcode::VectorExtractI32);
        block(blockId).instructions.back().immediate = instruction.immediate;
        return;
    }
    if (instruction.opcode == "insertelement") {
        if (!isFixedVectorType(instruction.resultValue.type) ||
            instruction.operands.size() != 2) {
            throw std::runtime_error("invalid fixed-vector insert instruction");
        }
        const bool floating =
            fixedVectorElementType(instruction.resultValue.type) == "float";
        selectSimple(instruction, blockId,
                     floating ? MachineOpcode::VectorInsertF32
                              : MachineOpcode::VectorInsertI32);
        block(blockId).instructions.back().immediate = instruction.immediate;
        return;
    }
    if (instruction.opcode == "add") {
        if (isFixedVectorType(instruction.resultValue.type)) {
            if (fixedVectorElementType(instruction.resultValue.type) != "i32") {
                throw std::runtime_error("integer add selected for a non-integer vector");
            }
            return selectSimple(instruction, blockId, MachineOpcode::VectorAddI32);
        }
        return selectSimple(instruction, blockId,
                            instruction.resultValue.type == "i64"
                                ? MachineOpcode::Add64
                                : MachineOpcode::Add32);
    }
    if (instruction.opcode == "sub") {
        if (isFixedVectorType(instruction.resultValue.type)) {
            if (fixedVectorElementType(instruction.resultValue.type) != "i32") {
                throw std::runtime_error("integer subtract selected for a non-integer vector");
            }
            return selectSimple(instruction, blockId, MachineOpcode::VectorSubI32);
        }
        return selectSimple(instruction, blockId,
                            instruction.resultValue.type == "i64"
                                ? MachineOpcode::Sub64
                                : MachineOpcode::Sub32);
    }
    if (instruction.opcode == "mul") {
        if (isFixedVectorType(instruction.resultValue.type)) {
            if (fixedVectorElementType(instruction.resultValue.type) != "i32") {
                throw std::runtime_error("integer multiply selected for a non-integer vector");
            }
            return selectSimple(instruction, blockId, MachineOpcode::VectorMulI32);
        }
        return selectSimple(instruction, blockId,
                            instruction.resultValue.type == "i64" ? MachineOpcode::Mul64
                                                                  : MachineOpcode::Mul32);
    }
    if (instruction.opcode == "sdiv") {
        selectSimple(instruction, blockId,
                     instruction.resultValue.type == "i64"
                         ? MachineOpcode::SignedDiv64
                         : MachineOpcode::SignedDiv32);
        if (instruction.flag) {
            block(blockId).instructions.back().predicate = "exact-power-of-two";
        }
        return;
    }
    if (instruction.opcode == "srem") {
        return selectSimple(instruction, blockId,
                            instruction.resultValue.type == "i64" ? MachineOpcode::SignedRem64
                                                                  : MachineOpcode::SignedRem32);
    }
    if (instruction.opcode == "and") {
        if (isFixedVectorType(instruction.resultValue.type)) {
            if (fixedVectorElementType(instruction.resultValue.type) != "i32") {
                throw std::runtime_error("bitwise and selected for a non-integer vector");
            }
            return selectSimple(instruction, blockId, MachineOpcode::VectorAnd);
        }
        return selectSimple(instruction, blockId,
                            instruction.resultValue.type == "i64"
                                ? MachineOpcode::And64
                                : MachineOpcode::And32);
    }
    if (instruction.opcode == "or") {
        if (isFixedVectorType(instruction.resultValue.type)) {
            if (fixedVectorElementType(instruction.resultValue.type) != "i32") {
                throw std::runtime_error("bitwise or selected for a non-integer vector");
            }
            return selectSimple(instruction, blockId, MachineOpcode::VectorOr);
        }
        return selectSimple(instruction, blockId,
                            instruction.resultValue.type == "i64"
                                ? MachineOpcode::Or64
                                : MachineOpcode::Or32);
    }
    if (instruction.opcode == "xor") {
        if (isFixedVectorType(instruction.resultValue.type)) {
            if (fixedVectorElementType(instruction.resultValue.type) != "i32") {
                throw std::runtime_error("bitwise xor selected for a non-integer vector");
            }
            return selectSimple(instruction, blockId, MachineOpcode::VectorXor);
        }
        return selectSimple(instruction, blockId,
                            instruction.resultValue.type == "i64"
                                ? MachineOpcode::Xor64
                                : MachineOpcode::Xor32);
    }
    if (instruction.opcode == "shl") {
        return selectSimple(instruction, blockId,
                            instruction.resultValue.type == "i64"
                                ? MachineOpcode::ShiftLeft64
                                : MachineOpcode::ShiftLeft32);
    }
    if (instruction.opcode == "ashr") {
        return selectSimple(instruction, blockId,
                            instruction.resultValue.type == "i64"
                                ? MachineOpcode::ShiftRightArithmetic64
                                : MachineOpcode::ShiftRightArithmetic32);
    }
    if (instruction.opcode == "fadd") {
        if (isFixedVectorType(instruction.resultValue.type) &&
            fixedVectorElementType(instruction.resultValue.type) != "float") {
            throw std::runtime_error("floating add selected for a non-floating vector");
        }
        return selectSimple(instruction, blockId,
                            isFixedVectorType(instruction.resultValue.type)
                                ? MachineOpcode::VectorAddF32
                                : MachineOpcode::FloatAdd32);
    }
    if (instruction.opcode == "fsub") {
        if (isFixedVectorType(instruction.resultValue.type) &&
            fixedVectorElementType(instruction.resultValue.type) != "float") {
            throw std::runtime_error("floating subtract selected for a non-floating vector");
        }
        return selectSimple(instruction, blockId,
                            isFixedVectorType(instruction.resultValue.type)
                                ? MachineOpcode::VectorSubF32
                                : MachineOpcode::FloatSub32);
    }
    if (instruction.opcode == "fmul") {
        if (isFixedVectorType(instruction.resultValue.type) &&
            fixedVectorElementType(instruction.resultValue.type) != "float") {
            throw std::runtime_error("floating multiply selected for a non-floating vector");
        }
        return selectSimple(instruction, blockId,
                            isFixedVectorType(instruction.resultValue.type)
                                ? MachineOpcode::VectorMulF32
                                : MachineOpcode::FloatMul32);
    }
    if (instruction.opcode == "fdiv") {
        if (isFixedVectorType(instruction.resultValue.type) &&
            fixedVectorElementType(instruction.resultValue.type) != "float") {
            throw std::runtime_error("floating divide selected for a non-floating vector");
        }
        return selectSimple(instruction, blockId,
                            isFixedVectorType(instruction.resultValue.type)
                                ? MachineOpcode::VectorDivF32
                                : MachineOpcode::FloatDiv32);
    }
    if (instruction.opcode == "fneg") {
        if (isFixedVectorType(instruction.resultValue.type) &&
            fixedVectorElementType(instruction.resultValue.type) != "float") {
            throw std::runtime_error("floating negate selected for a non-floating vector");
        }
        return selectSimple(instruction, blockId,
                            isFixedVectorType(instruction.resultValue.type)
                                ? MachineOpcode::VectorNegF32
                                : MachineOpcode::FloatNeg32);
    }
    if (instruction.opcode == "vneg") {
        if (!isFixedVectorType(instruction.resultValue.type) ||
            fixedVectorElementType(instruction.resultValue.type) != "i32") {
            throw std::runtime_error("integer vector negate selected for a non-i32 vector");
        }
        return selectSimple(instruction, blockId, MachineOpcode::VectorNegI32);
    }
    if (instruction.opcode == "sitofp") {
        const bool sourceVector = !instruction.operands.empty() &&
                                  isFixedVectorType(instruction.operands.front().type);
        const bool resultVector = isFixedVectorType(instruction.resultValue.type);
        if (sourceVector || resultVector) {
            if (!sourceVector || !resultVector ||
                fixedVectorElementType(instruction.operands.front().type) != "i32" ||
                fixedVectorElementType(instruction.resultValue.type) != "float" ||
                valueClass(instruction.operands.front().type) !=
                    valueClass(instruction.resultValue.type)) {
                throw std::runtime_error("invalid fixed-vector sitofp conversion");
            }
            return selectSimple(instruction, blockId,
                                MachineOpcode::VectorSignedIntToFloat32);
        }
        return selectSimple(instruction, blockId,
                            MachineOpcode::SignedIntToFloat32);
    }
    if (instruction.opcode == "fptosi") {
        const bool sourceVector = !instruction.operands.empty() &&
                                  isFixedVectorType(instruction.operands.front().type);
        const bool resultVector = isFixedVectorType(instruction.resultValue.type);
        if (sourceVector || resultVector) {
            if (!sourceVector || !resultVector ||
                fixedVectorElementType(instruction.operands.front().type) != "float" ||
                fixedVectorElementType(instruction.resultValue.type) != "i32" ||
                valueClass(instruction.operands.front().type) !=
                    valueClass(instruction.resultValue.type)) {
                throw std::runtime_error("invalid fixed-vector fptosi conversion");
            }
            return selectSimple(instruction, blockId,
                                MachineOpcode::VectorFloat32ToSignedInt);
        }
        return selectSimple(instruction, blockId,
                            MachineOpcode::Float32ToSignedInt);
    }
    if (instruction.opcode == "fpext") return selectSimple(instruction, blockId, MachineOpcode::Float32ToFloat64);
    if (instruction.opcode == "sext") return selectSimple(instruction, blockId, MachineOpcode::SignExtend32To64);
    if (instruction.opcode == "trunc") return selectSimple(instruction, blockId, MachineOpcode::Truncate64To32);
    if (instruction.opcode == "zext") {
        return selectSimple(
            instruction, blockId,
            instruction.resultValue.type == "i64"
                ? MachineOpcode::ZeroExtend32To64
                : MachineOpcode::Copy);
    }
    if (instruction.opcode == "icmp" || instruction.opcode == "fcmp") {
        MachineOpcode opcode = instruction.opcode == "icmp" ? MachineOpcode::IntCompare32
                                                            : MachineOpcode::FloatCompare32;
        selectSimple(instruction, blockId, opcode);
        block(blockId).instructions.back().predicate = instruction.symbol;
        return;
    }
    throw std::runtime_error("unsupported CFG opcode in AArch64 selector: " + instruction.opcode);
}

}  // namespace mc::isel_detail
