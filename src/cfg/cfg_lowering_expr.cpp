#include "cfg_lowering_internal.h"

#include <algorithm>
#include <functional>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <utility>

#include "cfg_lowering_utils.h"
#include "finals_vector_syntax.h"

namespace mc::cfg_detail {
namespace {

std::optional<std::int32_t> constantIntegerLane(const MirExpr& expression) {
    if (expression.type != Type::intType()) return std::nullopt;
    if (expression.kind == MirExprKind::Const) {
        return static_cast<std::int32_t>(parseInteger(expression.value));
    }
    if (expression.kind == MirExprKind::Cast && expression.operands.size() == 1) {
        return constantIntegerLane(*expression.operands.front());
    }
    if (expression.kind != MirExprKind::Unary || expression.operands.size() != 1) {
        return std::nullopt;
    }
    const std::optional<std::int32_t> operand =
        constantIntegerLane(*expression.operands.front());
    if (!operand) return std::nullopt;
    if (expression.op == "+") return operand;
    if (expression.op == "-") {
        return static_cast<std::int32_t>(0U - static_cast<std::uint32_t>(*operand));
    }
    return std::nullopt;
}

std::optional<std::int32_t> uniformIntegerDivisor(const MirExpr& expression) {
    if (expression.type == Type::intType()) return constantIntegerLane(expression);
    if (!expression.type.isVector() || expression.type.scalar != ScalarKind::Int) {
        return std::nullopt;
    }
    if (expression.kind == MirExprKind::VectorSplat &&
        expression.operands.size() == 1) {
        return constantIntegerLane(*expression.operands.front());
    }
    if (expression.kind != MirExprKind::VectorConstruct ||
        expression.operands.size() != expression.type.vectorLanes) {
        return std::nullopt;
    }
    const std::optional<std::int32_t> first =
        constantIntegerLane(*expression.operands.front());
    if (!first) return std::nullopt;
    for (std::size_t lane = 1; lane < expression.operands.size(); ++lane) {
        const std::optional<std::int32_t> current =
            constantIntegerLane(*expression.operands[lane]);
        if (!current || *current != *first) return std::nullopt;
    }
    return first;
}

}  // namespace

FunctionLowerer::AddressResult FunctionLowerer::lowerAddress(const MirAddress& address) {
    const Binding* binding = lookup(address.name);
    if (binding == nullptr) {
        throw std::runtime_error("unknown MIR address `" + address.name + "`");
    }
    std::vector<CfgValue> indices;
    for (const auto& index : address.indices) {
        indices.push_back(castTo(lowerExpr(*index), "i32", index->loc));
    }

    if (binding->storage == BindingStorage::ScalarSsa) {
        if (!indices.empty()) throw std::runtime_error("scalar SSA value indexed as an array");
        return {{}, binding->type, false};
    }
    if (indices.empty()) {
        return {binding->pointer, address.type, binding->parameterArray};
    }
    return {elementPointer(*binding, indices, address.loc), address.type, false};
}

CfgValue FunctionLowerer::elementPointer(const Binding& binding,
                                         const std::vector<CfgValue>& indices,
                                         SourceLocation loc) {
    Type sourceType = binding.type;
    CfgValue pointer = binding.pointer;
    std::size_t firstRegularIndex = 0;
    if (binding.parameterArray) {
        sourceType.dims.erase(sourceType.dims.begin());
        CfgValue result = emitValue("ptr", "getelementptr",
                                    "getelementptr inbounds " + llvmObjectType(sourceType) +
                                        ", ptr " + pointer.name + ", i32 " + indices.front().name,
                                    loc);
        lastInstruction().operands = {pointer, indices.front()};
        lastInstruction().objectType = sourceType;
        lastInstruction().flag = true;
        pointer = result;
        firstRegularIndex = 1;
    }
    for (std::size_t i = firstRegularIndex; i < indices.size(); ++i) {
        CfgValue result = emitValue("ptr", "getelementptr",
                                    "getelementptr inbounds " + llvmObjectType(sourceType) +
                                        ", ptr " + pointer.name + ", i32 0, i32 " +
                                        indices[i].name,
                                    loc);
        lastInstruction().operands = {pointer, indices[i]};
        lastInstruction().objectType = sourceType;
        lastInstruction().flag = false;
        pointer = result;
        if (!sourceType.dims.empty()) sourceType.dims.erase(sourceType.dims.begin());
    }
    return pointer;
}

CfgValue FunctionLowerer::decayAddress(const MirExpr& expr, AddressResult address) {
    if (address.bareParameterArray) return address.pointer;
    if (!expr.type.isArray()) return address.pointer;
    std::string objectType = llvmObjectType(expr.type);
    CfgValue result = emitValue("ptr", "getelementptr",
                                "getelementptr inbounds " + objectType + ", ptr " +
                                    address.pointer.name + ", i32 0, i32 0",
                                expr.loc);
    lastInstruction().operands = {address.pointer, {"i32", "0"}};
    lastInstruction().objectType = expr.type;
    lastInstruction().flag = false;
    return result;
}

#if MC_FINAL_VEC_DYNAMIC_LANE
CfgValue FunctionLowerer::createVectorLaneScratch(const Type& vectorType,
                                                  SourceLocation loc) {
    CfgValue scratch{"ptr", freshValue()};
    CfgInstruction alloca;
    alloca.loc = loc;
    alloca.result = scratch.name;
    alloca.opcode = "alloca";
    alloca.llvmText = scratch.name + " = alloca " + llvmObjectType(vectorType);
    alloca.resultValue = scratch;
    alloca.objectType = vectorType;
    function_.entryPrologue.push_back(std::move(alloca));
    return scratch;
}

CfgValue FunctionLowerer::dynamicVectorLanePointer(CfgValue scratch, CfgValue index,
                                                   const Type& elementType,
                                                   SourceLocation loc) {
    CfgValue pointer = emitValue(
        "ptr", "getelementptr",
        "getelementptr inbounds " + llvmObjectType(elementType) + ", ptr " +
            scratch.name + ", i32 " + index.name,
        loc);
    lastInstruction().operands = {scratch, index};
    lastInstruction().objectType = elementType;
    lastInstruction().flag = true;
    return pointer;
}

CfgValue FunctionLowerer::lowerDynamicVectorExtract(const MirExpr& expr) {
    if (expr.operands.size() != 2 || !expr.operands[0]->type.isVector()) {
        throw std::runtime_error("invalid dynamic MIR vector extract");
    }
    const MirExpr& vectorExpr = *expr.operands[0];
    const Binding* vectorBinding =
        vectorExpr.address ? lookup(vectorExpr.address->name) : nullptr;
    if (vectorExpr.kind == MirExprKind::Load && vectorExpr.address && vectorBinding &&
        vectorBinding->storage != BindingStorage::ScalarSsa) {
        AddressResult address = lowerAddress(*vectorExpr.address);
        CfgValue index =
            castTo(lowerExpr(*expr.operands[1]), "i32", expr.operands[1]->loc);
        CfgValue pointer = dynamicVectorLanePointer(
            address.pointer, index, expr.type, expr.operands[1]->loc);
        CfgValue result = emitValue(
            llvmValueType(expr.type), "load",
            "load " + llvmValueType(expr.type) + ", ptr " + pointer.name,
            expr.loc);
        lastInstruction().operands = {pointer};
        return result;
    }
    CfgValue vector = lowerExpr(vectorExpr);
    CfgValue index = castTo(lowerExpr(*expr.operands[1]), "i32", expr.operands[1]->loc);
    CfgValue scratch = createVectorLaneScratch(expr.operands[0]->type, expr.loc);
    emitVoid("store", "store " + vector.type + " " + vector.name + ", ptr " + scratch.name,
             expr.loc);
    lastInstruction().operands = {vector, scratch};
    CfgValue pointer =
        dynamicVectorLanePointer(scratch, index, expr.type, expr.operands[1]->loc);
    CfgValue result = emitValue(llvmValueType(expr.type), "load",
                                "load " + llvmValueType(expr.type) + ", ptr " + pointer.name,
                                expr.loc);
    lastInstruction().operands = {pointer};
    return result;
}

CfgValue FunctionLowerer::lowerDynamicVectorInsert(const MirExpr& expr) {
    if (expr.operands.size() != 3 || !expr.type.isVector()) {
        throw std::runtime_error("invalid dynamic MIR vector insert");
    }
    CfgValue vector = lowerExpr(*expr.operands[0]);
    CfgValue index = castTo(lowerExpr(*expr.operands[1]), "i32", expr.operands[1]->loc);
    Type elementType = expr.type.vectorElement();
    CfgValue value = castTo(lowerExpr(*expr.operands[2]), llvmValueType(elementType),
                            expr.operands[2]->loc);
    CfgValue scratch = createVectorLaneScratch(expr.type, expr.loc);
    emitVoid("store", "store " + vector.type + " " + vector.name + ", ptr " + scratch.name,
             expr.loc);
    lastInstruction().operands = {vector, scratch};
    CfgValue pointer = dynamicVectorLanePointer(scratch, index, elementType, expr.loc);
    emitVoid("store", "store " + value.type + " " + value.name + ", ptr " + pointer.name,
             expr.loc);
    lastInstruction().operands = {value, pointer};
    CfgValue result = emitValue(llvmValueType(expr.type), "load",
                                "load " + llvmValueType(expr.type) + ", ptr " + scratch.name,
                                expr.loc);
    lastInstruction().operands = {scratch};
    return result;
}
#endif

CfgValue FunctionLowerer::lowerLogical(const MirExpr& expr, CfgValue lhs) {
    lhs = toBoolean(std::move(lhs), expr.operands[0]->loc);
    std::size_t lhsBlock = *current_;
    std::size_t rhsBlock = createBlock(expr.op == "&&" ? "land.rhs" : "lor.rhs");
    std::size_t mergeBlock = createBlock(expr.op == "&&" ? "land.end" : "lor.end");
    if (expr.op == "&&") {
        emitCondBranch(lhs, rhsBlock, mergeBlock, expr.loc);
    } else {
        emitCondBranch(lhs, mergeBlock, rhsBlock, expr.loc);
    }

    sealBlock(rhsBlock);
    current_ = rhsBlock;
    CfgValue rhs = booleanAsInt(lowerExpr(*expr.operands[1]), expr.operands[1]->loc);
    std::size_t rhsEnd = *current_;
    emitBranch(mergeBlock, expr.loc);

    sealBlock(mergeBlock);
    current_ = mergeBlock;
    CfgPhi phi;
    phi.loc = expr.loc;
    phi.result = {"i32", freshValue()};
    phi.incoming.push_back({{"i32", expr.op == "&&" ? "0" : "1"}, lhsBlock});
    phi.incoming.push_back({rhs, rhsEnd});
    block(mergeBlock).phis.push_back(std::move(phi));
    return block(mergeBlock).phis.back().result;
}

CfgValue FunctionLowerer::lowerBinary(const MirExpr& expr, CfgValue lhs) {
    if (expr.op == "&&" || expr.op == "||") {
        return lowerLogical(expr, std::move(lhs));
    }
    if (expr.op == "/" && expr.type.isVector() &&
        expr.type.scalar == ScalarKind::Int &&
        expr.operands[0]->type.isVector() &&
        (expr.operands[1]->type == Type::intType() ||
         expr.operands[1]->type == expr.type)) {
        return lowerIntegerVectorDivision(expr, std::move(lhs));
    }
    CfgValue rhs = lowerExpr(*expr.operands[1]);
    bool comparison = expr.op == "==" || expr.op == "!=" || expr.op == "<" ||
                      expr.op == ">" || expr.op == "<=" || expr.op == ">=";
    const bool vectorOperands = expr.operands[0]->type.isVector() ||
                                expr.operands[1]->type.isVector();
    const bool vectorOperation = expr.type.isVector() || vectorOperands;
    if (vectorOperands && comparison) {
        throw std::runtime_error(
            "vector comparison semantics are not available before VecType is specified");
    }
    if (vectorOperation &&
        (!expr.type.isVector() || !expr.operands[0]->type.isVector() ||
         !expr.operands[1]->type.isVector())) {
        throw std::runtime_error(
            "mixed scalar/vector arithmetic is not available before VecType is specified");
    }
    if (vectorOperation) {
        const bool floating = expr.type.scalar == ScalarKind::Float;
        const bool supported = floating
                                   ? (expr.op == "+" || expr.op == "-" || expr.op == "*" ||
                                      expr.op == "/")
                                   : (expr.op == "+" || expr.op == "-" || expr.op == "*" ||
                                      expr.op == "&" || expr.op == "|" || expr.op == "^");
        if (!supported) {
            throw std::runtime_error("unsupported fixed-vector binary operation `" +
                                     expr.op + "`");
        }
    }
    std::string operandType = vectorOperation
                                  ? llvmValueType(expr.type)
                                  : (lhs.type == "float" || rhs.type == "float"
                                         ? "float"
                                         : (lhs.type == "i64" || rhs.type == "i64" ? "i64"
                                                                                   : "i32"));
    lhs = castTo(std::move(lhs), operandType, expr.loc);
    rhs = castTo(std::move(rhs), operandType, expr.loc);
    if (comparison) {
        std::string predicate;
        if (operandType == "float") {
            if (expr.op == "==") predicate = "oeq";
            if (expr.op == "!=") predicate = "une";
            if (expr.op == "<") predicate = "olt";
            if (expr.op == ">") predicate = "ogt";
            if (expr.op == "<=") predicate = "ole";
            if (expr.op == ">=") predicate = "oge";
            CfgValue cmp = emitValue("i1", "fcmp", "fcmp " + predicate + " float " + lhs.name + ", " + rhs.name, expr.loc);
            lastInstruction().operands = {lhs, rhs};
            lastInstruction().symbol = predicate;
            return castTo(std::move(cmp), "i32", expr.loc);
        }
        if (expr.op == "==") predicate = "eq";
        if (expr.op == "!=") predicate = "ne";
        if (expr.op == "<") predicate = "slt";
        if (expr.op == ">") predicate = "sgt";
        if (expr.op == "<=") predicate = "sle";
        if (expr.op == ">=") predicate = "sge";
        CfgValue cmp = emitValue("i1", "icmp",
                                 "icmp " + predicate + " " + operandType + " " +
                                     lhs.name + ", " + rhs.name,
                                 expr.loc);
        lastInstruction().operands = {lhs, rhs};
        lastInstruction().symbol = predicate;
        return castTo(std::move(cmp), "i32", expr.loc);
    }

    std::string opcode;
    if (expr.type.scalar == ScalarKind::Float) {
        if (expr.op == "+") opcode = "fadd";
        if (expr.op == "-") opcode = "fsub";
        if (expr.op == "*") opcode = "fmul";
        if (expr.op == "/") opcode = "fdiv";
    } else {
        if (expr.op == "+") opcode = "add";
        if (expr.op == "-") opcode = "sub";
        if (expr.op == "*") opcode = "mul";
        if (expr.op == "/") opcode = "sdiv";
        if (expr.op == "%") opcode = "srem";
        if (expr.op == "&") opcode = "and";
        if (expr.op == "|") opcode = "or";
        if (expr.op == "^") opcode = "xor";
        if (expr.op == "<<") opcode = "shl";
        if (expr.op == ">>") opcode = "ashr";
    }
    if (opcode.empty()) {
        throw std::runtime_error("unsupported MIR binary operator `" + expr.op + "`");
    }
    CfgValue result = emitValue(operandType, opcode,
                                opcode + " " + operandType + " " + lhs.name + ", " + rhs.name,
                                expr.loc);
    lastInstruction().operands = {lhs, rhs};
    if (opcode == "sdiv" &&
        expr.metadata.find("exact_power_of_two_division") != expr.metadata.end()) {
        lastInstruction().flag = true;
    }
    return result;
}

CfgValue FunctionLowerer::lowerIntegerVectorDivision(const MirExpr& expr,
                                                     CfgValue lhs) {
    const std::string vectorType = llvmValueType(expr.type);
    lhs = castTo(std::move(lhs), vectorType, expr.loc);
    const std::optional<std::int32_t> divisor =
        uniformIntegerDivisor(*expr.operands[1]);
    if (divisor && *divisor != 0) {
        CfgValue result = emitValue(vectorType, "fixed_vector_sdiv_const_i32", "",
                                    expr.loc);
        lastInstruction().operands = {lhs};
        lastInstruction().objectType = expr.type;
        lastInstruction().immediate = *divisor;
        return result;
    }

    const MirExpr* loweredDivisor = expr.operands[1].get();
    bool scalarDivisor = loweredDivisor->type == Type::intType();
    if (loweredDivisor->kind == MirExprKind::VectorSplat &&
        loweredDivisor->operands.size() == 1 &&
        loweredDivisor->operands.front()->type == Type::intType()) {
        loweredDivisor = loweredDivisor->operands.front().get();
        scalarDivisor = true;
    }
    CfgValue rhs = lowerExpr(*loweredDivisor);
    rhs = castTo(std::move(rhs), scalarDivisor ? "i32" : vectorType, expr.loc);
    CfgValue result{vectorType, "zeroinitializer"};
    for (std::size_t lane = 0; lane < expr.type.vectorLanes; ++lane) {
        CfgValue leftLane = emitValue(
            "i32", "extractelement",
            "extractelement " + vectorType + " " + lhs.name + ", i32 " +
                std::to_string(lane),
            expr.loc);
        lastInstruction().operands = {lhs};
        lastInstruction().immediate = static_cast<std::int64_t>(lane);

        CfgValue rightLane = rhs;
        if (!scalarDivisor) {
            rightLane = emitValue(
                "i32", "extractelement",
                "extractelement " + vectorType + " " + rhs.name + ", i32 " +
                    std::to_string(lane),
                expr.loc);
            lastInstruction().operands = {rhs};
            lastInstruction().immediate = static_cast<std::int64_t>(lane);
        }

        CfgValue quotient = emitValue(
            "i32", "sdiv",
            "sdiv i32 " + leftLane.name + ", " + rightLane.name, expr.loc);
        lastInstruction().operands = {leftLane, rightLane};
        CfgValue inserted = emitValue(
            vectorType, "insertelement",
            "insertelement " + vectorType + " " + result.name + ", i32 " +
                quotient.name + ", i32 " + std::to_string(lane),
            expr.loc);
        lastInstruction().operands = {result, quotient};
        lastInstruction().immediate = static_cast<std::int64_t>(lane);
        result = std::move(inserted);
    }
    return result;
}

CfgValue FunctionLowerer::lowerCall(const MirExpr& expr) {
    auto found = signatures_.find(expr.callee);
    if (found == signatures_.end()) {
        throw std::runtime_error("unknown MIR callee `" + expr.callee + "`");
    }
    const Signature& signature = found->second;
    std::vector<CfgValue> args;
    for (std::size_t i = 0; i < expr.operands.size(); ++i) {
        CfgValue value = lowerExpr(*expr.operands[i]);
        if (i < signature.params.size()) {
            value = castTo(std::move(value), llvmParameterType(signature.params[i]),
                           expr.operands[i]->loc);
        } else if (value.type == "float") {
            value = castTo(std::move(value), "double", expr.operands[i]->loc);
        }
        args.push_back(std::move(value));
    }

    std::string callee = expr.callee;
    if (callee == "starttime" || callee == "stoptime") {
        callee = callee == "starttime" ? "_sysy_starttime" : "_sysy_stoptime";
        args.push_back({"i32", std::to_string(expr.loc.line)});
    }
    std::ostringstream call;
    call << "call " << llvmValueType(signature.returnType) << " @" << callee << '(';
    for (std::size_t i = 0; i < args.size(); ++i) {
        if (i != 0) call << ", ";
        call << args[i].type << ' ' << args[i].name;
    }
    call << ')';
    if (signature.returnType.isVoid()) {
        emitVoid("call", call.str(), expr.loc);
        lastInstruction().operands = args;
        lastInstruction().symbol = callee;
        lastInstruction().instrumentationBarrier =
            signature.instrumentationBarrier;
        return {"void", "void"};
    }
    CfgValue result =
        emitValue(llvmValueType(signature.returnType), "call", call.str(), expr.loc);
    lastInstruction().operands = args;
    lastInstruction().symbol = callee;
    lastInstruction().instrumentationBarrier = signature.instrumentationBarrier;
    return result;
}

bool FunctionLowerer::isSpeculatableIntegerExpr(const MirExpr& expr) const {
    if (expr.type.scalar != ScalarKind::Int) return false;
    switch (expr.kind) {
        case MirExprKind::Const:
            return true;
        case MirExprKind::Load: {
            if (!expr.address || !expr.address->indices.empty()) return false;
            const Binding* binding = lookup(expr.address->name);
            return binding && binding->storage == BindingStorage::ScalarSsa;
        }
        case MirExprKind::Unary:
            return expr.operands.size() == 1 &&
                   isSpeculatableIntegerExpr(*expr.operands.front());
        case MirExprKind::Binary:
            if (expr.op == "/" || expr.op == "%" || expr.op == "&&" || expr.op == "||" ||
                expr.operands.size() != 2) {
                return false;
            }
            return isSpeculatableIntegerExpr(*expr.operands[0]) &&
                   isSpeculatableIntegerExpr(*expr.operands[1]);
        case MirExprKind::Select:
            return expr.operands.size() == 3 &&
                   isSpeculatableIntegerExpr(*expr.operands[0]) &&
                   isSpeculatableIntegerExpr(*expr.operands[1]) &&
                   isSpeculatableIntegerExpr(*expr.operands[2]);
        case MirExprKind::CountTrailingZeros:
            return expr.operands.size() == 1 &&
                   isSpeculatableIntegerExpr(*expr.operands.front());
        default:
            return false;
    }
}

CfgValue FunctionLowerer::lowerExpr(const MirExpr& expr) {
    switch (expr.kind) {
        case MirExprKind::Const:
            if (expr.type.scalar == ScalarKind::Float) {
                return {"float", llvmFloatConstant(parseFloating(expr.value))};
            }
            if (expr.type.scalar == ScalarKind::Int64) {
                return {"i64", std::to_string(parseInteger(expr.value))};
            }
            return {"i32", std::to_string(static_cast<std::int32_t>(parseInteger(expr.value)))};
        case MirExprKind::String:
            return owner_.internString(expr.value);
        case MirExprKind::Address:
            if (!expr.address) throw std::runtime_error("MIR Address expression has no address");
            return decayAddress(expr, lowerAddress(*expr.address));
        case MirExprKind::Load: {
            if (!expr.address) throw std::runtime_error("MIR Load expression has no address");
            const Binding* binding = lookup(expr.address->name);
            if (binding == nullptr) {
                throw std::runtime_error("unknown MIR load address: " + expr.address->name);
            }
            if (binding->storage == BindingStorage::ScalarSsa && expr.address->indices.empty()) {
                return readVariable(binding->variable, llvmValueType(binding->type), *current_,
                                    expr.loc);
            }
            AddressResult address = lowerAddress(*expr.address);
            std::string type = llvmValueType(expr.type);
            CfgValue result =
                emitValue(type, "load", "load " + type + ", ptr " + address.pointer.name, expr.loc);
            lastInstruction().operands = {address.pointer};
            return result;
        }
        case MirExprKind::Unary: {
            CfgValue operand = lowerExpr(*expr.operands.front());
            if (expr.op == "+") return castTo(std::move(operand), llvmValueType(expr.type), expr.loc);
            if (expr.op == "!") {
                if (expr.operands.front()->type.isVector()) {
                    throw std::runtime_error(
                        "vector logical-not semantics are not available before VecType is specified");
                }
                CfgValue boolean = toBoolean(std::move(operand), expr.loc);
                CfgValue inverted =
                    emitValue("i1", "xor", "xor i1 " + boolean.name + ", true", expr.loc);
                lastInstruction().operands = {boolean, {"i1", "1"}};
                return castTo(std::move(inverted), "i32", expr.loc);
            }
            if (expr.type.scalar == ScalarKind::Float) {
                const std::string type = llvmValueType(expr.type);
                CfgValue result =
                    emitValue(type, "fneg", "fneg " + type + " " + operand.name, expr.loc);
                lastInstruction().operands = {operand};
                return result;
            }
            const std::string type = llvmValueType(expr.type);
            operand = castTo(std::move(operand), type, expr.loc);
            if (expr.type.isVector()) {
                CfgValue result =
                    emitValue(type, "vneg", "vneg " + type + " " + operand.name, expr.loc);
                lastInstruction().operands = {operand};
                return result;
            }
            const std::string zero = expr.type.isVector() ? "zeroinitializer" : "0";
            CfgValue result =
                emitValue(type, "sub", "sub " + type + " " + zero + ", " + operand.name,
                          expr.loc);
            lastInstruction().operands = {{type, zero}, operand};
            return result;
        }
        case MirExprKind::Cast: {
            if (expr.operands.size() != 1) {
                throw std::runtime_error("MIR Cast expects one operand");
            }
            CfgValue operand = lowerExpr(*expr.operands.front());
            const std::string target = llvmValueType(expr.type);
            if (expr.op == "zext" && operand.type == "i32" && target == "i64") {
                CfgValue result =
                    emitValue("i64", "zext", "zext i32 " + operand.name + " to i64",
                              expr.loc);
                lastInstruction().operands = {operand};
                return result;
            }
            if (expr.op == "sext" || expr.op == "trunc") {
                return castTo(std::move(operand), target, expr.loc);
            }
            throw std::runtime_error("unsupported MIR Cast operation `" + expr.op + "`");
        }
        case MirExprKind::Binary: {
            std::vector<const MirExpr*> leftSpine;
            const MirExpr* cursor = &expr;
            while (cursor->kind == MirExprKind::Binary) {
                leftSpine.push_back(cursor);
                cursor = cursor->operands[0].get();
            }
            CfgValue accumulated = lowerExpr(*cursor);
            for (auto it = leftSpine.rbegin(); it != leftSpine.rend(); ++it) {
                accumulated = lowerBinary(**it, std::move(accumulated));
            }
            return accumulated;
        }
        case MirExprKind::Select: {
            if (expr.operands.size() != 3) throw std::runtime_error("MIR Select expects 3 operands");
            CfgValue condition = toBoolean(lowerExpr(*expr.operands[0]), expr.operands[0]->loc);
            if (isSpeculatableIntegerExpr(*expr.operands[1]) &&
                isSpeculatableIntegerExpr(*expr.operands[2])) {
                CfgValue thenValue = castTo(lowerExpr(*expr.operands[1]), "i32",
                                            expr.operands[1]->loc);
                CfgValue elseValue = castTo(lowerExpr(*expr.operands[2]), "i32",
                                            expr.operands[2]->loc);
                CfgValue result = emitValue(
                    "i32", "select",
                    "select i1 " + condition.name + ", i32 " + thenValue.name + ", i32 " +
                        elseValue.name,
                    expr.loc);
                lastInstruction().operands = {condition, thenValue, elseValue};
                return result;
            }
            std::size_t thenBlock = createBlock("select.then");
            std::size_t elseBlock = createBlock("select.else");
            std::size_t mergeBlock = createBlock("select.end");
            emitCondBranch(condition, thenBlock, elseBlock, expr.loc);

            sealBlock(thenBlock);
            current_ = thenBlock;
            CfgValue thenValue = castTo(lowerExpr(*expr.operands[1]), llvmValueType(expr.type),
                                        expr.operands[1]->loc);
            std::size_t thenExit = *current_;
            emitBranch(mergeBlock, expr.loc);

            sealBlock(elseBlock);
            current_ = elseBlock;
            CfgValue elseValue = castTo(lowerExpr(*expr.operands[2]), llvmValueType(expr.type),
                                        expr.operands[2]->loc);
            std::size_t elseExit = *current_;
            emitBranch(mergeBlock, expr.loc);

            sealBlock(mergeBlock);
            current_ = mergeBlock;
            CfgPhi phi;
            phi.loc = expr.loc;
            phi.result = {llvmValueType(expr.type), freshValue()};
            phi.incoming = {{thenValue, thenExit}, {elseValue, elseExit}};
            block(mergeBlock).phis.push_back(std::move(phi));
            return block(mergeBlock).phis.back().result;
        }
        case MirExprKind::VectorConstruct:
        case MirExprKind::VectorSplat: {
            if (!expr.type.isVector() || expr.operands.empty()) {
                throw std::runtime_error("invalid MIR vector construction");
            }
            const std::string vectorType = llvmValueType(expr.type);
            const std::string elementType = llvmValueType(expr.type.vectorElement());
            CfgValue result{vectorType, "zeroinitializer"};
            for (std::size_t lane = 0; lane < expr.type.vectorLanes; ++lane) {
                const MirExpr& source = expr.kind == MirExprKind::VectorSplat
                                            ? *expr.operands.front()
                                            : *expr.operands.at(lane);
                CfgValue value = castTo(lowerExpr(source), elementType, source.loc);
                CfgValue inserted = emitValue(
                    vectorType, "insertelement",
                    "insertelement " + vectorType + " " + result.name + ", " +
                        elementType + " " + value.name + ", i32 " +
                        std::to_string(lane),
                    expr.loc);
                lastInstruction().operands = {result, value};
                lastInstruction().immediate = static_cast<std::int64_t>(lane);
                result = inserted;
            }
            return result;
        }
        case MirExprKind::VectorExtract: {
#if MC_FINAL_VEC_DYNAMIC_LANE
            if (expr.operands.size() == 2) return lowerDynamicVectorExtract(expr);
#endif
            if (expr.operands.size() != 1 || !expr.operands.front()->type.isVector()) {
                throw std::runtime_error("invalid MIR vector extract");
            }
            std::int64_t lane = parseInteger(expr.value);
            const std::string resultType = llvmValueType(expr.type);
            const MirExpr& vectorExpr = *expr.operands.front();
#if MC_FINAL_VEC_DYNAMIC_LANE
            const Binding* vectorBinding =
                vectorExpr.address ? lookup(vectorExpr.address->name) : nullptr;
            if (vectorExpr.kind == MirExprKind::Load && vectorExpr.address &&
                vectorBinding && vectorBinding->storage != BindingStorage::ScalarSsa) {
                AddressResult address = lowerAddress(*vectorExpr.address);
                CfgValue pointer = dynamicVectorLanePointer(
                    address.pointer, {"i32", std::to_string(lane)}, expr.type,
                    expr.loc);
                CfgValue result = emitValue(
                    resultType, "load",
                    "load " + resultType + ", ptr " + pointer.name, expr.loc);
                lastInstruction().operands = {pointer};
                return result;
            }
#endif
            CfgValue vector = lowerExpr(vectorExpr);
            CfgValue result = emitValue(
                resultType, "extractelement",
                "extractelement " + vector.type + " " + vector.name + ", i32 " +
                    std::to_string(lane),
                expr.loc);
            lastInstruction().operands = {vector};
            lastInstruction().immediate = lane;
            return result;
        }
        case MirExprKind::VectorInsert: {
#if MC_FINAL_VEC_DYNAMIC_LANE
            if (expr.operands.size() == 3) return lowerDynamicVectorInsert(expr);
#endif
            if (expr.operands.size() != 2 || !expr.type.isVector()) {
                throw std::runtime_error("invalid MIR vector insert");
            }
            CfgValue vector = lowerExpr(*expr.operands[0]);
            const std::string elementType = llvmValueType(expr.type.vectorElement());
            CfgValue value = castTo(lowerExpr(*expr.operands[1]), elementType,
                                    expr.operands[1]->loc);
            std::int64_t lane = parseInteger(expr.value);
            const std::string vectorType = llvmValueType(expr.type);
            CfgValue result = emitValue(
                vectorType, "insertelement",
                "insertelement " + vectorType + " " + vector.name + ", " +
                    elementType + " " + value.name + ", i32 " +
                    std::to_string(lane),
                expr.loc);
            lastInstruction().operands = {vector, value};
            lastInstruction().immediate = lane;
            return result;
        }
        case MirExprKind::VectorDot: {
            if (expr.operands.size() != 2 || !expr.operands[0]->type.isVector() ||
                !expr.operands[1]->type.isVector() ||
                expr.operands[0]->type.vectorLanes !=
                    expr.operands[1]->type.vectorLanes) {
                throw std::runtime_error("invalid MIR vector dot product");
            }
            const Type vectorType = Type::fixedVector(
                expr.type.scalar, expr.operands[0]->type.vectorLanes);
            if (!vectorType.isVector() || expr.type != vectorType.vectorElement() ||
                !canAssign(vectorType, expr.operands[0]->type) ||
                !canAssign(vectorType, expr.operands[1]->type)) {
                throw std::runtime_error("invalid MIR vector dot product conversion");
            }
            const std::string llvmVectorType = llvmValueType(vectorType);
            CfgValue lhs = castTo(lowerExpr(*expr.operands[0]), llvmVectorType,
                                  expr.operands[0]->loc);
            CfgValue rhs = castTo(lowerExpr(*expr.operands[1]), llvmVectorType,
                                  expr.operands[1]->loc);
            const bool floating = vectorType.scalar == ScalarKind::Float;
            const std::string opcode =
                floating ? "fixed_vector_dot_f32" : "fixed_vector_dot_i32";
            const std::string suffix = floating ? "f32x" : "i32x";
            const std::string symbol = "__macrohard.fixed.vector.dot." + suffix +
                                       std::to_string(vectorType.vectorLanes);
            CfgValue result = emitValue(llvmValueType(expr.type), opcode, "", expr.loc);
            lastInstruction().operands = {lhs, rhs};
            lastInstruction().objectType = vectorType;
            lastInstruction().symbol = symbol;
            return result;
        }
        case MirExprKind::WideMulMod: {
            if (expr.operands.size() != 3) {
                throw std::runtime_error("MIR WideMulMod expects 3 operands");
            }
            std::vector<CfgValue> wide;
            for (const MirExprPtr& operandExpr : expr.operands) {
                CfgValue operand = castTo(lowerExpr(*operandExpr), "i32", operandExpr->loc);
                CfgValue extended = emitValue(
                    "i64", "sext", "sext i32 " + operand.name + " to i64", operandExpr->loc);
                lastInstruction().operands = {operand};
                wide.push_back(extended);
            }
            CfgValue product = emitValue("i64", "mul",
                                         "mul i64 " + wide[0].name + ", " + wide[1].name, expr.loc);
            lastInstruction().operands = {wide[0], wide[1]};
            CfgValue remainder =
                emitValue("i64", "srem",
                          "srem i64 " + product.name + ", " + wide[2].name, expr.loc);
            lastInstruction().operands = {product, wide[2]};
            CfgValue result = emitValue("i32", "trunc",
                                        "trunc i64 " + remainder.name + " to i32", expr.loc);
            lastInstruction().operands = {remainder};
            return result;
        }
        case MirExprKind::ArithmeticRecurrence: {
            if (expr.op == "piecewise-affine-signed-mod-sum") {
                return lowerPiecewiseAffineSignedModSum(expr);
            }
            if (expr.op == "affine-floor-sum") {
                return lowerAffineFloorSum(expr);
            }
            if (expr.operands.size() != 2) {
                throw std::runtime_error(
                    "ArithmeticRecurrence expects state and iteration count");
            }
            if (expr.op != "signed-divide-power-of-two") {
                throw std::runtime_error("unsupported arithmetic recurrence `" +
                                         expr.op + "`");
            }
            CfgValue value = castTo(lowerExpr(*expr.operands[0]), "i32", expr.loc);
            CfgValue count = castTo(lowerExpr(*expr.operands[1]), "i32", expr.loc);
            int shift = static_cast<int>(parseInteger(expr.value));
            if (shift < 1 || shift > 30) {
                throw std::runtime_error(
                    "signed power-of-two division recurrence has invalid shift");
            }

            int zeroThreshold = (32 + shift - 1) / shift;
            CfgValue positive = emitValue(
                "i1", "icmp",
                "icmp sgt i32 " + count.name + ", 0", expr.loc);
            lastInstruction().operands = {count, {"i32", "0"}};
            lastInstruction().symbol = "sgt";

            std::size_t activeBlock = createBlock("recurrence.active");
            std::size_t unchangedBlock = createBlock("recurrence.unchanged");
            std::size_t mergeBlock = createBlock("recurrence.end");
            emitCondBranch(positive, activeBlock, unchangedBlock, expr.loc);

            sealBlock(unchangedBlock);
            current_ = unchangedBlock;
            std::size_t unchangedExit = *current_;
            emitBranch(mergeBlock, expr.loc);

            sealBlock(activeBlock);
            current_ = activeBlock;
            CfgValue belowThreshold = emitValue(
                "i1", "icmp",
                "icmp slt i32 " + count.name + ", " +
                    std::to_string(zeroThreshold),
                expr.loc);
            lastInstruction().operands = {
                count, {"i32", std::to_string(zeroThreshold)}};
            lastInstruction().symbol = "slt";
            std::size_t shiftBlock = createBlock("recurrence.shift");
            std::size_t saturatedBlock = createBlock("recurrence.saturated");
            emitCondBranch(belowThreshold, shiftBlock, saturatedBlock, expr.loc);

            sealBlock(saturatedBlock);
            current_ = saturatedBlock;
            std::size_t saturatedExit = *current_;
            emitBranch(mergeBlock, expr.loc);

            sealBlock(shiftBlock);
            current_ = shiftBlock;
            CfgValue totalShift = emitValue(
                "i32", "mul",
                "mul i32 " + count.name + ", " + std::to_string(shift),
                expr.loc);
            lastInstruction().operands = {
                count, {"i32", std::to_string(shift)}};
            CfgValue nonnegative = emitValue(
                "i1", "icmp",
                "icmp sge i32 " + value.name + ", 0", expr.loc);
            lastInstruction().operands = {value, {"i32", "0"}};
            lastInstruction().symbol = "sge";
            std::size_t nonnegativeBlock = createBlock("recurrence.nonnegative");
            std::size_t negativeBlock = createBlock("recurrence.negative");
            emitCondBranch(nonnegative, nonnegativeBlock, negativeBlock, expr.loc);

            sealBlock(nonnegativeBlock);
            current_ = nonnegativeBlock;
            CfgValue fastQuotient = emitValue(
                "i32", "ashr",
                "ashr i32 " + value.name + ", " + totalShift.name,
                expr.loc);
            lastInstruction().operands = {value, totalShift};
            std::size_t nonnegativeExit = *current_;
            emitBranch(mergeBlock, expr.loc);

            sealBlock(negativeBlock);
            current_ = negativeBlock;
            CfgValue sign = emitValue(
                "i32", "ashr",
                "ashr i32 " + value.name + ", 31", expr.loc);
            lastInstruction().operands = {value, {"i32", "31"}};
            CfgValue highBits = emitValue(
                "i32", "shl",
                "shl i32 -1, " + totalShift.name, expr.loc);
            lastInstruction().operands = {{"i32", "-1"}, totalShift};
            CfgValue lowMask = emitValue(
                "i32", "xor",
                "xor i32 " + highBits.name + ", -1", expr.loc);
            lastInstruction().operands = {highBits, {"i32", "-1"}};
            CfgValue bias = emitValue(
                "i32", "and",
                "and i32 " + sign.name + ", " + lowMask.name, expr.loc);
            lastInstruction().operands = {sign, lowMask};
            CfgValue adjusted = emitValue(
                "i32", "add",
                "add i32 " + value.name + ", " + bias.name, expr.loc);
            lastInstruction().operands = {value, bias};
            CfgValue quotient = emitValue(
                "i32", "ashr",
                "ashr i32 " + adjusted.name + ", " + totalShift.name,
                expr.loc);
            lastInstruction().operands = {adjusted, totalShift};
            std::size_t negativeExit = *current_;
            emitBranch(mergeBlock, expr.loc);

            sealBlock(mergeBlock);
            current_ = mergeBlock;
            CfgPhi phi;
            phi.loc = expr.loc;
            phi.result = {"i32", freshValue()};
            phi.incoming = {{{"i32", "0"}, saturatedExit},
                            {value, unchangedExit},
                            {fastQuotient, nonnegativeExit},
                            {quotient, negativeExit}};
            block(mergeBlock).phis.push_back(std::move(phi));
            return block(mergeBlock).phis.back().result;
        }
        case MirExprKind::VectorMapReduce: {
            if (expr.op != "signed-add-mod" || expr.operands.size() != 4) {
                throw std::runtime_error("invalid vector map-reduction expression");
            }
            auto induction = expr.metadata.find("induction");
            if (induction == expr.metadata.end()) {
                throw std::runtime_error("vector map-reduction has no induction");
            }
            const std::int64_t modulus = parseInteger(expr.value);
            if (modulus <= 1 ||
                modulus > std::numeric_limits<std::int32_t>::max()) {
                throw std::runtime_error("invalid vector map-reduction modulus");
            }

            std::vector<CfgValue> operands;
            for (std::size_t index = 0; index < 3; ++index) {
                operands.push_back(
                    castTo(lowerExpr(*expr.operands[index]), "i32", expr.loc));
            }
            std::vector<CfgVectorExprNode> nodes;
            std::unordered_map<std::string, int> memoized;
            std::unordered_map<std::string, int> invariants;
            std::function<std::string(const MirExpr&)> key =
                [&](const MirExpr& current) -> std::string {
                std::string result = std::to_string(static_cast<int>(current.kind)) +
                                     ":" + current.op + ":" + current.value;
                if (current.address) result += ":" + current.address->name;
                result += "(";
                for (const MirExprPtr& child : current.operands) {
                    result += key(*child) + ";";
                }
                return result + ")";
            };
            auto appendNode = [&](CfgVectorExprNode node) {
                nodes.push_back(node);
                return static_cast<int>(nodes.size() - 1);
            };
            std::function<int(const MirExpr&)> lowerVector =
                [&](const MirExpr& current) -> int {
                const std::string currentKey = key(current);
                auto cached = memoized.find(currentKey);
                if (cached != memoized.end()) return cached->second;

                CfgVectorExprNode node;
                if (current.kind == MirExprKind::Const) {
                    node.opcode = CfgVectorExprOpcode::Constant;
                    node.immediate = parseInteger(current.value);
                } else if (current.kind == MirExprKind::Load && current.address &&
                           current.address->indices.empty()) {
                    if (current.address->name == induction->second) {
                        node.opcode = CfgVectorExprOpcode::Induction;
                    } else {
                        node.opcode = CfgVectorExprOpcode::Invariant;
                        auto found = invariants.find(current.address->name);
                        if (found == invariants.end()) {
                            const int operandIndex = static_cast<int>(operands.size());
                            operands.push_back(
                                castTo(lowerExpr(current), "i32", current.loc));
                            invariants.emplace(current.address->name, operandIndex);
                            node.operandIndex = operandIndex;
                        } else {
                            node.operandIndex = found->second;
                        }
                    }
                } else if (current.kind == MirExprKind::Unary &&
                           current.operands.size() == 1) {
                    node.lhs = lowerVector(*current.operands[0]);
                    if (current.op == "+") return node.lhs;
                    if (current.op != "-") {
                        throw std::runtime_error("unsupported vector unary expression");
                    }
                    node.opcode = CfgVectorExprOpcode::Negate;
                } else if (current.kind == MirExprKind::Select &&
                           current.operands.size() == 3) {
                    const MirExpr& condition = *current.operands[0];
                    if (condition.kind != MirExprKind::Binary ||
                        condition.operands.size() != 2) {
                        throw std::runtime_error("unsupported vector select expression");
                    }
                    const std::string condLhs = key(*condition.operands[0]);
                    const std::string condRhs = key(*condition.operands[1]);
                    const std::string thenKey = key(*current.operands[1]);
                    const std::string elseKey = key(*current.operands[2]);
                    const bool direct = condLhs == thenKey && condRhs == elseKey;
                    const bool reversed = condLhs == elseKey && condRhs == thenKey;
                    if (!direct && !reversed) {
                        throw std::runtime_error("vector select is not min/max");
                    }
                    node.lhs = lowerVector(*current.operands[1]);
                    node.rhs = lowerVector(*current.operands[2]);
                    const bool less = condition.op == "<" || condition.op == "<=";
                    if (!less && condition.op != ">" && condition.op != ">=") {
                        throw std::runtime_error("unsupported vector comparison");
                    }
                    const bool selectMinimum = direct == less;
                    node.opcode = selectMinimum
                                      ? CfgVectorExprOpcode::SignedMinimum
                                      : CfgVectorExprOpcode::SignedMaximum;
                } else if (current.kind == MirExprKind::Binary &&
                           current.operands.size() == 2) {
                    node.lhs = lowerVector(*current.operands[0]);
                    if (current.op == "/" || current.op == "%" ||
                        current.op == "<<" || current.op == ">>") {
                        node.immediate = parseInteger(current.operands[1]->value);
                    } else {
                        node.rhs = lowerVector(*current.operands[1]);
                    }
                    if (current.op == "+")
                        node.opcode = CfgVectorExprOpcode::Add;
                    else if (current.op == "-")
                        node.opcode = CfgVectorExprOpcode::Subtract;
                    else if (current.op == "*")
                        node.opcode = CfgVectorExprOpcode::Multiply;
                    else if (current.op == "/")
                        node.opcode = CfgVectorExprOpcode::SignedDivideConstant;
                    else if (current.op == "%")
                        node.opcode = CfgVectorExprOpcode::SignedRemainderConstant;
                    else if (current.op == "&")
                        node.opcode = CfgVectorExprOpcode::BitAnd;
                    else if (current.op == "|")
                        node.opcode = CfgVectorExprOpcode::BitOr;
                    else if (current.op == "^")
                        node.opcode = CfgVectorExprOpcode::BitXor;
                    else if (current.op == "<<")
                        node.opcode = CfgVectorExprOpcode::ShiftLeftConstant;
                    else if (current.op == ">>")
                        node.opcode = CfgVectorExprOpcode::ShiftRightConstant;
                    else
                        throw std::runtime_error("unsupported vector binary expression");
                } else {
                    throw std::runtime_error("unsupported vector map expression node");
                }
                const int result = appendNode(node);
                memoized.emplace(currentKey, result);
                return result;
            };

            const int root = lowerVector(*expr.operands[3]);
            CfgValue result = emitValue(
                "i32", "vector_map_reduce_i32",
                "call i32 @__macrohard.vector.map.reduce.i32(...)", expr.loc);
            CfgInstruction& instruction = lastInstruction();
            instruction.operands = std::move(operands);
            instruction.vectorExpression = std::move(nodes);
            instruction.immediate = modulus;
            instruction.symbol = std::to_string(root);
            return result;
        }
        case MirExprKind::CountTrailingZeros: {
            if (expr.operands.size() != 1) {
                throw std::runtime_error("CountTrailingZeros expects one operand");
            }
            CfgValue value = castTo(lowerExpr(*expr.operands.front()), "i32", expr.loc);
            CfgValue result = emitValue(
                "i32", "cttz32",
                "call i32 @llvm.cttz.i32(i32 " + value.name + ", i1 false)", expr.loc);
            lastInstruction().operands = {value};
            return result;
        }
        case MirExprKind::Call:
            return lowerCall(expr);
    }
    throw std::runtime_error("unknown MIR expression kind");
}

}  // namespace mc::cfg_detail
