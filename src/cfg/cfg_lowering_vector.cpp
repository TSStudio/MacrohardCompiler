#include "cfg_lowering_internal.h"

#include <stdexcept>
#include <utility>

#include "cfg_lowering_utils.h"

namespace mc::cfg_detail {
void FunctionLowerer::lowerVectorMulAdd(const MirStmt& stmt) {
    auto mode = stmt.metadata.find("mode");
    if (mode != stmt.metadata.end() &&
        (mode->second == "copy-forward-i32" ||
         mode->second == "copy-forward-i32-noalias")) {
        if (!stmt.address || !stmt.sourceAddress || !stmt.expr) {
            throw std::runtime_error("incomplete forward-copy MIR statement");
        }
        AddressResult destination = lowerAddress(*stmt.address);
        AddressResult source = lowerAddress(*stmt.sourceAddress);
        CfgValue count = castTo(lowerExpr(*stmt.expr), "i32", stmt.loc);
        const bool noAlias = mode->second == "copy-forward-i32-noalias";
        const std::string opcode =
            noAlias ? "vector_copy_i32_noalias" : "vector_copy_i32";
        emitValue("i32", opcode,
                  "call i32 @__macrohard.vector.copy.i32(ptr " +
                      destination.pointer.name + ", ptr " + source.pointer.name +
                      ", i32 " + count.name + ")",
                  stmt.loc);
        lastInstruction().operands = {
            destination.pointer, source.pointer, count};
        return;
    }
    if (mode != stmt.metadata.end() &&
        mode->second == "stencil2d-zero-pad-i32") {
        if (!stmt.address || !stmt.sourceAddress || !stmt.coefficientAddress ||
            !stmt.expr || !stmt.secondaryExpr || stmt.operands.size() != 3) {
            throw std::runtime_error("incomplete zero-padded stencil MIR statement");
        }
        AddressResult destination = lowerAddress(*stmt.address);
        AddressResult source = lowerAddress(*stmt.sourceAddress);
        AddressResult kernel = lowerAddress(*stmt.coefficientAddress);
        CfgValue rows = castTo(lowerExpr(*stmt.expr), "i32", stmt.loc);
        CfgValue columns =
            castTo(lowerExpr(*stmt.secondaryExpr), "i32", stmt.loc);
        CfgValue kernelSize =
            castTo(lowerExpr(*stmt.operands[0]), "i32", stmt.loc);
        CfgValue padding =
            castTo(lowerExpr(*stmt.operands[1]), "i32", stmt.loc);
        CfgValue repetitions =
            castTo(lowerExpr(*stmt.operands[2]), "i32", stmt.loc);
        emitValue(
            "i32", "vector_stencil2d_i32",
            "call i32 @__macrohard.vector.stencil2d.i32(ptr " +
                destination.pointer.name + ", ptr " + source.pointer.name +
                ", ptr " + kernel.pointer.name + ", i32 " + rows.name +
                ", i32 " + columns.name + ", i32 " + kernelSize.name +
                ", i32 " + padding.name + ", i32 " + repetitions.name + ")",
            stmt.loc);
        lastInstruction().operands = {
            destination.pointer, source.pointer, kernel.pointer, rows,
            columns, kernelSize, padding, repetitions};
        return;
    }
    if (mode != stmt.metadata.end() && mode->second == "dot-reduction-i32") {
        if (!stmt.address || !stmt.sourceAddress || !stmt.expr) {
            throw std::runtime_error("incomplete vector dot-reduction MIR statement");
        }
        auto reductionName = stmt.metadata.find("reduction");
        auto operation = stmt.metadata.find("operation");
        auto induction = stmt.metadata.find("induction");
        if (reductionName == stmt.metadata.end() ||
            operation == stmt.metadata.end() ||
            induction == stmt.metadata.end() ||
            (operation->second != "+" && operation->second != "-")) {
            throw std::runtime_error("invalid vector dot-reduction metadata");
        }
        const Binding* reduction = lookup(reductionName->second);
        const Binding* inductionBinding = lookup(induction->second);
        if (!reduction || reduction->storage != BindingStorage::ScalarSsa ||
            !inductionBinding ||
            inductionBinding->storage != BindingStorage::ScalarSsa) {
            throw std::runtime_error(
                "vector dot-reduction operands are not SSA scalars");
        }
        AddressResult lhs = lowerAddress(*stmt.address);
        AddressResult rhs = lowerAddress(*stmt.sourceAddress);
        CfgValue initial =
            readVariable(reduction->variable, "i32", *current_, stmt.loc);
        CfgValue count = castTo(lowerExpr(*stmt.expr), "i32", stmt.loc);
        const std::string subtract =
            operation->second == "-" ? "true" : "false";
        CfgValue result = emitValue(
            "i32", "vector_dot_i32",
            "call i32 @__macrohard.vector.dot.i32(ptr " + lhs.pointer.name +
                ", ptr " + rhs.pointer.name + ", i32 " + initial.name +
                ", i32 " + count.name + ", i1 " + subtract + ")",
            stmt.loc);
        lastInstruction().operands = {lhs.pointer, rhs.pointer, initial, count};
        lastInstruction().symbol = operation->second;
        writeVariable(reduction->variable, *current_, std::move(result));

        CfgValue executes = emitValue(
            "i1", "icmp", "icmp sgt i32 " + count.name + ", 0", stmt.loc);
        lastInstruction().symbol = "sgt";
        lastInstruction().operands = {count, CfgValue{"i32", "0"}};
        CfgValue finalInduction = emitValue(
            "i32", "select",
            "select i1 " + executes.name + ", i32 " + count.name + ", i32 0",
            stmt.loc);
        lastInstruction().operands = {executes, count, CfgValue{"i32", "0"}};
        auto vectorLower = stmt.metadata.find("vector_lower");
        if (vectorLower != stmt.metadata.end()) {
            CfgValue lower{"i32", vectorLower->second};
            CfgValue absolute = emitValue(
                "i32", "add",
                "add i32 " + finalInduction.name + ", " + lower.name,
                stmt.loc);
            lastInstruction().operands = {finalInduction, lower};
            finalInduction = std::move(absolute);
        }
        writeVariable(inductionBinding->variable, *current_,
                      std::move(finalInduction));
        return;
    }
    if (!stmt.address || !stmt.sourceAddress || !stmt.coefficientAddress ||
        !stmt.expr) {
        throw std::runtime_error("incomplete vector mul-add MIR statement");
    }
    if (mode != stmt.metadata.end() &&
        mode->second == "conditional-dot-row-min-i32") {
        if (!stmt.condition || !stmt.secondaryExpr || stmt.operands.size() != 2) {
            throw std::runtime_error(
                "incomplete vector conditional-dot-row-min MIR statement");
        }
        AddressResult destination = lowerAddress(*stmt.address);
        AddressResult maskMatrix = lowerAddress(*stmt.sourceAddress);
        AddressResult productMatrix = lowerAddress(*stmt.coefficientAddress);
        CfgValue maskScalar = lowerExpr(*stmt.condition);
        CfgValue productScalar = lowerExpr(*stmt.secondaryExpr);
        CfgValue columns = castTo(lowerExpr(*stmt.expr), "i32", stmt.loc);
        CfgValue rows = castTo(lowerExpr(*stmt.operands[0]), "i32", stmt.loc);
        CfgValue stride = castTo(lowerExpr(*stmt.operands[1]), "i32", stmt.loc);
        emitValue(
            "i32", "vector_conditional_dot_row_min_i32",
            "call i32 @__macrohard.vector.conditional.dot.row.min.i32(ptr " +
                destination.pointer.name + ", ptr " + maskMatrix.pointer.name +
                ", ptr " + productMatrix.pointer.name + ", ptr " +
                maskScalar.name + ", ptr " + productScalar.name + ", i32 " +
                rows.name + ", i32 " + columns.name + ", i32 " + stride.name +
                ")",
            stmt.loc);
        lastInstruction().operands = {
            destination.pointer, maskMatrix.pointer, productMatrix.pointer,
            maskScalar, productScalar, rows, columns, stride};
        return;
    }
    if (mode != stmt.metadata.end() && mode->second == "conditional-dot-row-i32") {
        if (!stmt.condition || !stmt.secondaryExpr || stmt.operands.size() != 2) {
            throw std::runtime_error("incomplete vector conditional-dot-row MIR statement");
        }
        AddressResult destination = lowerAddress(*stmt.address);
        AddressResult maskMatrix = lowerAddress(*stmt.sourceAddress);
        AddressResult productMatrix = lowerAddress(*stmt.coefficientAddress);
        CfgValue maskScalar = lowerExpr(*stmt.condition);
        CfgValue productScalar = lowerExpr(*stmt.secondaryExpr);
        CfgValue columns = castTo(lowerExpr(*stmt.expr), "i32", stmt.loc);
        CfgValue rows = castTo(lowerExpr(*stmt.operands[0]), "i32", stmt.loc);
        CfgValue stride = castTo(lowerExpr(*stmt.operands[1]), "i32", stmt.loc);
        emitValue(
            "i32", "vector_conditional_dot_row_i32",
            "call i32 @__macrohard.vector.conditional.dot.row.i32(ptr " +
                destination.pointer.name + ", ptr " + maskMatrix.pointer.name +
                ", ptr " + productMatrix.pointer.name + ", ptr " + maskScalar.name +
                ", ptr " + productScalar.name + ", i32 " + rows.name + ", i32 " +
                columns.name + ", i32 " + stride.name + ")",
            stmt.loc);
        lastInstruction().operands = {
            destination.pointer, maskMatrix.pointer, productMatrix.pointer,
            maskScalar, productScalar, rows, columns, stride};
        return;
    }
    if (mode != stmt.metadata.end() && mode->second == "conditional-dot-i32") {
        if (!stmt.condition || stmt.operands.size() != 0) {
            throw std::runtime_error("incomplete vector conditional-dot MIR statement");
        }
        AddressResult maskLhs = lowerAddress(*stmt.address);
        AddressResult maskRhs = lowerAddress(*stmt.sourceAddress);
        AddressResult productLhs = lowerAddress(*stmt.coefficientAddress);
        CfgValue productRhs = lowerExpr(*stmt.condition);
        CfgValue count = castTo(lowerExpr(*stmt.expr), "i32", stmt.loc);
        CfgValue result = emitValue(
            "i32", "vector_conditional_dot_i32",
            "call i32 @__macrohard.vector.conditional.dot.i32(ptr " +
                maskLhs.pointer.name + ", ptr " + maskRhs.pointer.name + ", ptr " +
                productLhs.pointer.name + ", ptr " + productRhs.name + ", i32 " +
                count.name + ")",
            stmt.loc);
        lastInstruction().operands = {maskLhs.pointer, maskRhs.pointer,
                                      productLhs.pointer, productRhs, count};
        auto reduction = stmt.metadata.find("reduction");
        if (reduction == stmt.metadata.end()) {
            throw std::runtime_error("vector conditional-dot has no reduction");
        }
        const Binding* binding = lookup(reduction->second);
        if (!binding || binding->storage != BindingStorage::ScalarSsa) {
            throw std::runtime_error("vector conditional-dot reduction is not an SSA scalar");
        }
        writeVariable(binding->variable, *current_, std::move(result));
        return;
    }
    if (mode != stmt.metadata.end() && mode->second == "dot-row-i32") {
        if (!stmt.secondaryExpr || stmt.operands.size() != 1) {
            throw std::runtime_error("incomplete vector dot-row MIR statement");
        }
        AddressResult destination = lowerAddress(*stmt.address);
        AddressResult source = lowerAddress(*stmt.sourceAddress);
        AddressResult coefficient = lowerAddress(*stmt.coefficientAddress);
        CfgValue columns = castTo(lowerExpr(*stmt.expr), "i32", stmt.loc);
        CfgValue rows = castTo(lowerExpr(*stmt.secondaryExpr), "i32", stmt.loc);
        CfgValue stride = castTo(lowerExpr(*stmt.operands[0]), "i32", stmt.loc);
        emitValue("i32", "vector_dot_row_i32",
                  "call i32 @__macrohard.vector.dot.row.i32(ptr " +
                      destination.pointer.name + ", ptr " + source.pointer.name +
                      ", ptr " + coefficient.pointer.name + ", i32 " + rows.name +
                      ", i32 " + columns.name + ", i32 " + stride.name + ")",
                  stmt.loc);
        lastInstruction().operands = {destination.pointer, source.pointer,
                                      coefficient.pointer, rows, columns, stride};
        return;
    }
    if (mode != stmt.metadata.end() &&
        mode->second == "partitioned-row-recurrence-block-i32") {
        if (!stmt.secondaryExpr || stmt.operands.size() != 3) {
            throw std::runtime_error(
                "incomplete partitioned row-recurrence block MIR statement");
        }
        AddressResult state = lowerAddress(*stmt.address);
        AddressResult coefficient = lowerAddress(*stmt.coefficientAddress);
        CfgValue columns = castTo(lowerExpr(*stmt.expr), "i32", stmt.loc);
        CfgValue outputRows =
            castTo(lowerExpr(*stmt.secondaryExpr), "i32", stmt.loc);
        CfgValue reductionRows =
            castTo(lowerExpr(*stmt.operands[0]), "i32", stmt.loc);
        CfgValue stride = castTo(lowerExpr(*stmt.operands[1]), "i32", stmt.loc);
        CfgValue coefficientStride =
            castTo(lowerExpr(*stmt.operands[2]), "i32", stmt.loc);
        emitValue(
            "i32", "vector_partitioned_row_block_i32",
            "call i32 @__macrohard.vector.partitioned.row.block.i32(ptr " +
                state.pointer.name + ", ptr " + coefficient.pointer.name +
                ", i32 " + outputRows.name + ", i32 " + reductionRows.name +
                ", i32 " + columns.name + ", i32 " + stride.name + ", i32 " +
                coefficientStride.name + ")",
            stmt.loc);
        lastInstruction().operands = {
            state.pointer, coefficient.pointer, outputRows,
            reductionRows, columns, stride, coefficientStride};
        return;
    }
    AddressResult destination = lowerAddress(*stmt.address);
    AddressResult source = lowerAddress(*stmt.sourceAddress);
    AddressResult coefficient = lowerAddress(*stmt.coefficientAddress);
    CfgValue count = castTo(lowerExpr(*stmt.expr), "i32", stmt.loc);
    CfgValue result = emitValue(
        "i32", "vector_muladd_i32",
        "call i32 @__macrohard.vector.muladd.i32(ptr " + destination.pointer.name +
            ", ptr " + source.pointer.name + ", ptr " + coefficient.pointer.name +
            ", i32 " + count.name + ")",
        stmt.loc);
    lastInstruction().operands = {destination.pointer, source.pointer, coefficient.pointer, count};
    auto aliasGuard = stmt.metadata.find("alias_guard");
    if (aliasGuard != stmt.metadata.end()) lastInstruction().symbol = aliasGuard->second;

    auto induction = stmt.metadata.find("induction");
    if (induction == stmt.metadata.end()) return;
    const Binding* binding = lookup(induction->second);
    if (!binding || binding->storage != BindingStorage::ScalarSsa) {
        throw std::runtime_error("vector loop induction is not an SSA scalar");
    }
    auto vectorLower = stmt.metadata.find("vector_lower");
    if (vectorLower != stmt.metadata.end()) {
        CfgValue lower{"i32", vectorLower->second};
        CfgValue absolute = emitValue(
            "i32", "add", "add i32 " + result.name + ", " + lower.name,
            stmt.loc);
        lastInstruction().operands = {result, lower};
        result = std::move(absolute);
    }
    writeVariable(binding->variable, *current_, std::move(result));
}

void FunctionLowerer::lowerVectorFill(const MirStmt& stmt) {
    auto mode = stmt.metadata.find("mode");
    if (mode != stmt.metadata.end() && mode->second == "periodic-iota") {
        if (!stmt.address || !stmt.condition || !stmt.secondaryExpr || !stmt.expr) {
            throw std::runtime_error("incomplete periodic iota fill MIR statement");
        }
        AddressResult destination = lowerAddress(*stmt.address);
        CfgValue replacement = castTo(lowerExpr(*stmt.condition), "i32", stmt.loc);
        CfgValue period = castTo(lowerExpr(*stmt.secondaryExpr), "i32", stmt.loc);
        CfgValue count = castTo(lowerExpr(*stmt.expr), "i32", stmt.loc);
        CfgValue result = emitValue(
            "i32", "vector_iota_fill_i32",
            "call i32 @__macrohard.vector.iota.fill.i32(ptr " + destination.pointer.name +
                ", i32 " + count.name + ", i32 " + replacement.name + ", i32 " +
                period.name + ")",
            stmt.loc);
        lastInstruction().operands = {destination.pointer, count, replacement, period};
        auto vectorLower = stmt.metadata.find("vector_lower");
        if (vectorLower != stmt.metadata.end()) {
            lastInstruction().operands.push_back(
                CfgValue{"i32", vectorLower->second});
        }
        auto induction = stmt.metadata.find("induction");
        if (induction == stmt.metadata.end()) return;
        const Binding* binding = lookup(induction->second);
        if (!binding || binding->storage != BindingStorage::ScalarSsa) {
            throw std::runtime_error("periodic iota fill induction is not an SSA scalar");
        }
        writeVariable(binding->variable, *current_, std::move(result));
        return;
    }
    if (!stmt.address || !stmt.sourceAddress || !stmt.condition || !stmt.secondaryExpr ||
        !stmt.expr) {
        throw std::runtime_error("incomplete vector fill MIR statement");
    }
    AddressResult destination0 = lowerAddress(*stmt.address);
    AddressResult destination1 = lowerAddress(*stmt.sourceAddress);
    CfgValue value0 = castTo(lowerExpr(*stmt.condition), "i32", stmt.loc);
    CfgValue value1 = castTo(lowerExpr(*stmt.secondaryExpr), "i32", stmt.loc);
    CfgValue count = castTo(lowerExpr(*stmt.expr), "i32", stmt.loc);
    CfgValue result = emitValue(
        "i32", "vector_fill2_i32",
        "call i32 @__macrohard.vector.fill2.i32(ptr " + destination0.pointer.name +
            ", ptr " + destination1.pointer.name + ", i32 " + value0.name + ", i32 " +
            value1.name + ", i32 " + count.name + ")",
        stmt.loc);
    lastInstruction().operands = {destination0.pointer, destination1.pointer, value0, value1,
                                  count};
    auto induction = stmt.metadata.find("induction");
    if (induction == stmt.metadata.end()) return;
    const Binding* binding = lookup(induction->second);
    if (!binding || binding->storage != BindingStorage::ScalarSsa) {
        throw std::runtime_error("vector fill induction is not an SSA scalar");
    }
    auto vectorLower = stmt.metadata.find("vector_lower");
    if (vectorLower != stmt.metadata.end()) {
        CfgValue lower{"i32", vectorLower->second};
        CfgValue absolute = emitValue(
            "i32", "add", "add i32 " + result.name + ", " + lower.name,
            stmt.loc);
        lastInstruction().operands = {result, lower};
        result = std::move(absolute);
    }
    writeVariable(binding->variable, *current_, std::move(result));
}

void FunctionLowerer::lowerParallelFor(const MirStmt& stmt) {
    auto worker = stmt.metadata.find("worker");
    auto induction = stmt.metadata.find("induction");
    if (worker == stmt.metadata.end() || induction == stmt.metadata.end() || !stmt.expr ||
        !stmt.secondaryExpr || stmt.operands.size() != stmt.captures.size()) {
        throw std::runtime_error("incomplete parallel-for MIR statement");
    }
    CfgValue lower = castTo(lowerExpr(*stmt.expr), "i32", stmt.loc);
    CfgValue upper = castTo(lowerExpr(*stmt.secondaryExpr), "i32", stmt.loc);
    std::vector<CfgValue> operands = {lower, upper};
    std::vector<std::string> captureTypes;
    std::string call = "call i32 @" + worker->second + "(i32 " + lower.name + ", i32 " +
                       upper.name;
    for (std::size_t index = 0; index < stmt.operands.size(); ++index) {
        CfgValue capture = lowerExpr(*stmt.operands[index]);
        std::string type = llvmParameterType(stmt.captures[index].type);
        capture = castTo(std::move(capture), type, stmt.loc);
        operands.push_back(capture);
        captureTypes.push_back(type);
        call += ", " + type + " " + capture.name;
    }
    call += ")";
    CfgValue partial = emitValue("i32", "parallel_for", call, stmt.loc);
    CfgInstruction& parallel = lastInstruction();
    parallel.operands = operands;
    parallel.symbol = worker->second;
    auto minTrip = stmt.metadata.find("parallel_min_trip");
    parallel.immediate = minTrip == stmt.metadata.end() ? 1 : parseInteger(minTrip->second);
    auto reductionOp = stmt.metadata.find("parallel_reduction_op");
    auto reductionModulus = stmt.metadata.find("parallel_reduction_modulus");
    auto strideCapture = stmt.metadata.find("parallel_stride_capture");
    auto cyclicStrideCapture =
        stmt.metadata.find("parallel_cyclic_stride_capture");
    auto threadCount = stmt.metadata.find("parallel_threads");
    const bool persistent =
        stmt.metadata.find("parallel_persistent") != stmt.metadata.end();
    std::int64_t modulus = reductionModulus == stmt.metadata.end()
                               ? 0
                               : parseInteger(reductionModulus->second);
    parallel.llvmText = call;
    CfgValue parallelResult = parallel.resultValue;
    owner_.registerParallelRegion({worker->second, worker->second, captureTypes,
                                   reductionOp == stmt.metadata.end() ? "" : reductionOp->second,
                                   modulus,
                                   parallel.immediate,
                                   strideCapture == stmt.metadata.end()
                                       ? -1
                                       : static_cast<int>(parseInteger(strideCapture->second)),
                                   cyclicStrideCapture == stmt.metadata.end()
                                       ? -1
                                       : static_cast<int>(
                                             parseInteger(cyclicStrideCapture->second)),
                                   threadCount == stmt.metadata.end()
                                       ? 4
                                       : static_cast<int>(
                                             parseInteger(threadCount->second)),
                                   persistent});

    if (stmt.address && stmt.condition && reductionOp != stmt.metadata.end()) {
        CfgValue initial = castTo(lowerExpr(*stmt.condition), "i32", stmt.loc);
        std::string opcode;
        if (reductionOp->second == "+") opcode = "add";
        if (reductionOp->second == "^") opcode = "xor";
        if (reductionOp->second == "|") opcode = "or";
        if (reductionOp->second == "&") opcode = "and";
        if (reductionOp->second == "mod+" ||
            reductionOp->second == "signed-mod+") {
            if (modulus <= 0) throw std::runtime_error("invalid modular parallel reduction");
            CfgValue sum = emitValue("i32", "add",
                                     "add i32 " + initial.name + ", " + partial.name, stmt.loc);
            lastInstruction().operands = {initial, parallelResult};
            if (reductionOp->second == "mod+") {
                CfgValue modulusValue{
                    "i32", std::to_string(static_cast<std::int32_t>(modulus))};
                CfgValue subtract = emitValue(
                    "i32", "sub",
                    "sub i32 " + sum.name + ", " + modulusValue.name,
                    stmt.loc);
                lastInstruction().operands = {sum, modulusValue};
                CfgValue above = emitValue(
                    "i1", "icmp",
                    "icmp sge i32 " + sum.name + ", " + modulusValue.name,
                    stmt.loc);
                lastInstruction().symbol = "sge";
                lastInstruction().operands = {sum, modulusValue};
                CfgValue reduced = emitValue(
                    "i32", "select",
                    "select i1 " + above.name + ", i32 " + subtract.name +
                        ", i32 " + sum.name,
                    stmt.loc);
                lastInstruction().operands = {above, subtract, sum};
                CfgValue invalid = emitValue(
                    "i1", "icmp", "icmp slt i32 " + partial.name + ", 0",
                    stmt.loc);
                lastInstruction().symbol = "slt";
                lastInstruction().operands = {parallelResult,
                                              CfgValue{"i32", "0"}};
                partial = emitValue(
                    "i32", "select",
                    "select i1 " + invalid.name + ", i32 -1, i32 " +
                        reduced.name,
                    stmt.loc);
                lastInstruction().operands = {
                    invalid, CfgValue{"i32", "-1"}, reduced};
            } else {
                CfgValue reduced = emitValue(
                    "i32", "srem",
                    "srem i32 " + sum.name + ", " +
                        std::to_string(modulus),
                    stmt.loc);
                lastInstruction().operands = {
                    sum,
                    CfgValue{
                        "i32",
                        std::to_string(static_cast<std::int32_t>(modulus))}};
                partial = std::move(reduced);
            }
        } else {
            if (opcode.empty()) throw std::runtime_error("unsupported parallel reduction");
            partial = emitValue("i32", opcode,
                                opcode + " i32 " + initial.name + ", " + partial.name, stmt.loc);
            lastInstruction().operands = {initial, parallelResult};
        }
        const Binding* reduction = lookup(stmt.address->name);
        if (!reduction || reduction->storage != BindingStorage::ScalarSsa) {
            throw std::runtime_error("parallel reduction target is not an SSA scalar");
        }
        writeVariable(reduction->variable, *current_, partial);
    }

    CfgValue executes = emitValue("i1", "icmp", "icmp slt i32 " + lower.name + ", " + upper.name,
                                  stmt.loc);
    lastInstruction().symbol = "slt";
    lastInstruction().operands = {lower, upper};
    CfgValue finalInduction = emitValue(
        "i32", "select",
        "select i1 " + executes.name + ", i32 " + upper.name + ", i32 " + lower.name, stmt.loc);
    lastInstruction().operands = {executes, upper, lower};
    const Binding* binding = lookup(induction->second);
    if (!binding || binding->storage != BindingStorage::ScalarSsa) {
        throw std::runtime_error("parallel loop induction is not an SSA scalar");
    }
    writeVariable(binding->variable, *current_, std::move(finalInduction));
}

void FunctionLowerer::lowerVectorAxpy(const MirStmt& stmt) {
    if (!stmt.address || !stmt.sourceAddress || !stmt.condition || !stmt.expr) {
        throw std::runtime_error("incomplete vector AXPY MIR statement");
    }
    auto mode = stmt.metadata.find("mode");
    if (mode != stmt.metadata.end() && mode->second == "affine-two-source") {
        if (!stmt.coefficientAddress || !stmt.secondaryExpr) {
            throw std::runtime_error("incomplete vector affine MIR statement");
        }
        AddressResult destination = lowerAddress(*stmt.address);
        AddressResult source0 = lowerAddress(*stmt.sourceAddress);
        AddressResult source1 = lowerAddress(*stmt.coefficientAddress);
        CfgValue coefficient0 = castTo(lowerExpr(*stmt.condition), "i32", stmt.loc);
        CfgValue coefficient1 = castTo(lowerExpr(*stmt.secondaryExpr), "i32", stmt.loc);
        CfgValue count = castTo(lowerExpr(*stmt.expr), "i32", stmt.loc);
        CfgValue result = emitValue(
            "i32", "vector_affine_i32",
            "call i32 @__macrohard.vector.affine.i32(ptr " + destination.pointer.name +
                ", ptr " + source0.pointer.name + ", ptr " + source1.pointer.name +
                ", i32 " + coefficient0.name + ", i32 " + coefficient1.name + ", i32 " +
                count.name + ")",
            stmt.loc);
        lastInstruction().operands = {destination.pointer, source0.pointer, source1.pointer,
                                      coefficient0, coefficient1, count};
        auto induction = stmt.metadata.find("induction");
        if (induction != stmt.metadata.end()) {
            const Binding* binding = lookup(induction->second);
            if (!binding || binding->storage != BindingStorage::ScalarSsa) {
                throw std::runtime_error("vector affine induction is not an SSA scalar");
            }
            auto vectorLower = stmt.metadata.find("vector_lower");
            if (vectorLower != stmt.metadata.end()) {
                CfgValue lower{"i32", vectorLower->second};
                CfgValue absolute = emitValue(
                    "i32", "add",
                    "add i32 " + result.name + ", " + lower.name, stmt.loc);
                lastInstruction().operands = {result, lower};
                result = std::move(absolute);
            }
            writeVariable(binding->variable, *current_, std::move(result));
        }
        return;
    }
    const bool floating = stmt.metadata.at("element_type") == "f32";
    const std::string scalarType = floating ? "float" : "i32";
    AddressResult destination = lowerAddress(*stmt.address);
    AddressResult source = lowerAddress(*stmt.sourceAddress);
    CfgValue coefficient = castTo(lowerExpr(*stmt.condition), scalarType, stmt.loc);
    CfgValue count = castTo(lowerExpr(*stmt.expr), "i32", stmt.loc);
    std::string opcode = floating ? "vector_axpy_f32" : "vector_axpy_i32";
    CfgValue result = emitValue(
        "i32", opcode,
        "call i32 @__macrohard.vector.axpy." + std::string(floating ? "f32" : "i32") +
            "(ptr " + destination.pointer.name + ", ptr " + source.pointer.name + ", " +
            scalarType + " " + coefficient.name + ", i32 " + count.name + ")",
        stmt.loc);
    lastInstruction().operands = {destination.pointer, source.pointer, coefficient, count};
    lastInstruction().symbol = stmt.metadata.at("operation");
    auto aliasGuard = stmt.metadata.find("alias_guard");
    if (aliasGuard != stmt.metadata.end() &&
        aliasGuard->second == "proven-noalias") {
        lastInstruction().symbol += "|proven-noalias";
    }
    auto induction = stmt.metadata.find("induction");
    if (induction == stmt.metadata.end()) return;
    const Binding* binding = lookup(induction->second);
    if (!binding || binding->storage != BindingStorage::ScalarSsa) {
        throw std::runtime_error("vector AXPY induction is not an SSA scalar");
    }
    auto vectorLower = stmt.metadata.find("vector_lower");
    if (vectorLower != stmt.metadata.end()) {
        CfgValue lower{"i32", vectorLower->second};
        CfgValue absolute = emitValue(
            "i32", "add", "add i32 " + result.name + ", " + lower.name,
            stmt.loc);
        lastInstruction().operands = {result, lower};
        result = std::move(absolute);
    }
    writeVariable(binding->variable, *current_, std::move(result));
}

void FunctionLowerer::lowerVectorDivAdd(const MirStmt& stmt) {
    if (!stmt.address || !stmt.condition || !stmt.secondaryExpr || !stmt.expr) {
        throw std::runtime_error("incomplete vector div-add MIR statement");
    }
    AddressResult destination = lowerAddress(*stmt.address);
    CfgValue divisor = castTo(lowerExpr(*stmt.condition), "float", stmt.loc);
    CfgValue addend = castTo(lowerExpr(*stmt.secondaryExpr), "float", stmt.loc);
    CfgValue count = castTo(lowerExpr(*stmt.expr), "i32", stmt.loc);
    CfgValue result = emitValue(
        "i32", "vector_divadd_f32",
        "call i32 @__macrohard.vector.divadd.f32(ptr " + destination.pointer.name +
            ", float " + divisor.name + ", float " + addend.name + ", i32 " + count.name +
            ")",
        stmt.loc);
    lastInstruction().operands = {destination.pointer, divisor, addend, count};
    auto induction = stmt.metadata.find("induction");
    if (induction == stmt.metadata.end()) return;
    const Binding* binding = lookup(induction->second);
    if (!binding || binding->storage != BindingStorage::ScalarSsa) {
        throw std::runtime_error("vector div-add induction is not an SSA scalar");
    }
    writeVariable(binding->variable, *current_, std::move(result));
}

}  // namespace mc::cfg_detail
