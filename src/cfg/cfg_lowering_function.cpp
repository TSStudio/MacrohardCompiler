#include "cfg_lowering_internal.h"

#include <algorithm>
#include <stdexcept>
#include <utility>

#include "cfg_lowering_utils.h"

namespace mc::cfg_detail {

FunctionLowerer::FunctionLowerer(
    ModuleLowerer& owner, const MirFunction& mir,
    const std::unordered_map<std::string, Binding>& globals,
    const std::unordered_map<std::string, Signature>& signatures)
    : owner_(owner), mir_(mir), globals_(globals), signatures_(signatures) {
    function_.loc = mir.loc;
    function_.name = mir.name;
    function_.returnType = llvmValueType(mir.returnType);
    incompletePhis_.reserve(16);
}

CfgBlock& FunctionLowerer::currentBlock() {
    if (!current_) throw std::runtime_error("attempted to emit into a terminated CFG path");
    return block(*current_);
}

std::size_t FunctionLowerer::createBlock(const std::string& hint) {
    std::size_t id = function_.blocks.size();
    auto result = std::make_unique<CfgBlock>();
    result->id = id;
    result->name = hint == "entry" ? "entry" : hint + "." + std::to_string(nextBlock_++);
    function_.blocks.push_back(std::move(result));
    incompletePhis_.emplace_back();
    return id;
}

std::string FunctionLowerer::freshValue() {
    return "%v" + std::to_string(nextValue_++);
}

CfgValue FunctionLowerer::emitValue(const std::string& type, const std::string& opcode,
                                    const std::string& rhs, SourceLocation loc) {
    CfgValue value{type, freshValue()};
    CfgInstruction instruction;
    instruction.loc = loc;
    instruction.result = value.name;
    instruction.opcode = opcode;
    instruction.llvmText = value.name + " = " + rhs;
    instruction.resultValue = value;
    currentBlock().instructions.push_back(std::move(instruction));
    return value;
}

void FunctionLowerer::emitVoid(const std::string& opcode, const std::string& text,
                               SourceLocation loc) {
    CfgInstruction instruction;
    instruction.loc = loc;
    instruction.opcode = opcode;
    instruction.llvmText = text;
    currentBlock().instructions.push_back(std::move(instruction));
}

void FunctionLowerer::addEdge(std::size_t from, std::size_t to) {
    auto& successors = block(from).successors;
    if (std::find(successors.begin(), successors.end(), to) == successors.end()) {
        successors.push_back(to);
    }
    auto& predecessors = block(to).predecessors;
    if (std::find(predecessors.begin(), predecessors.end(), from) == predecessors.end()) {
        predecessors.push_back(from);
    }
}

void FunctionLowerer::emitBranch(std::size_t target, SourceLocation loc) {
    std::size_t from = *current_;
    block(from).terminator.kind = CfgTerminatorKind::Branch;
    block(from).terminator.loc = loc;
    block(from).terminator.target = target;
    addEdge(from, target);
    current_.reset();
}

void FunctionLowerer::emitCondBranch(CfgValue condition, std::size_t trueTarget,
                                     std::size_t falseTarget, SourceLocation loc) {
    std::size_t from = *current_;
    CfgTerminator& term = block(from).terminator;
    term.kind = CfgTerminatorKind::CondBranch;
    term.loc = loc;
    term.condition = std::move(condition);
    term.trueTarget = trueTarget;
    term.falseTarget = falseTarget;
    addEdge(from, trueTarget);
    addEdge(from, falseTarget);
    current_.reset();
}

void FunctionLowerer::emitReturn(CfgValue value, SourceLocation loc) {
    CfgTerminator& term = currentBlock().terminator;
    term.kind = CfgTerminatorKind::Return;
    term.loc = loc;
    term.returnValue = std::move(value);
    current_.reset();
}

CfgValue FunctionLowerer::addPhi(std::size_t blockId, int variable,
                                 const std::string& type, SourceLocation loc,
                                 bool incomplete) {
    CfgPhi phi;
    phi.loc = loc;
    phi.result = {type, freshValue()};
    block(blockId).phis.push_back(std::move(phi));
    std::size_t index = block(blockId).phis.size() - 1;
    CfgValue result = block(blockId).phis[index].result;
    writeVariable(variable, blockId, result);
    if (incomplete) incompletePhis_[blockId][variable] = index;
    return result;
}

CfgValue FunctionLowerer::readVariable(int variable, const std::string& type,
                                       std::size_t blockId, SourceLocation loc) {
    auto variableIt = definitions_.find(variable);
    if (variableIt != definitions_.end()) {
        auto blockIt = variableIt->second.find(blockId);
        if (blockIt != variableIt->second.end()) return blockIt->second;
    }

    CfgBlock& target = block(blockId);
    if (!target.sealed) {
        return addPhi(blockId, variable, type, loc, true);
    }
    if (target.predecessors.empty()) {
        CfgValue undef{type, "undef"};
        writeVariable(variable, blockId, undef);
        return undef;
    }
    if (target.predecessors.size() == 1) {
        CfgValue value = readVariable(variable, type, target.predecessors.front(), loc);
        writeVariable(variable, blockId, value);
        return value;
    }

    CfgValue result = addPhi(blockId, variable, type, loc, false);
    CfgPhi& phi = target.phis.back();
    for (std::size_t predecessor : target.predecessors) {
        phi.incoming.push_back({readVariable(variable, type, predecessor, loc), predecessor});
    }
    return result;
}

void FunctionLowerer::writeVariable(int variable, std::size_t blockId, CfgValue value) {
    definitions_[variable][blockId] = std::move(value);
}

void FunctionLowerer::sealBlock(std::size_t id) {
    CfgBlock& target = block(id);
    if (target.sealed) return;
    target.sealed = true;
    auto incomplete = std::move(incompletePhis_[id]);
    incompletePhis_[id].clear();
    for (const auto& item : incomplete) {
        int variable = item.first;
        CfgPhi& phi = target.phis.at(item.second);
        for (std::size_t predecessor : target.predecessors) {
            phi.incoming.push_back(
                {readVariable(variable, phi.result.type, predecessor, phi.loc), predecessor});
        }
    }
}

void FunctionLowerer::pushScope() { scopes_.emplace_back(); }

void FunctionLowerer::popScope() { scopes_.pop_back(); }

const Binding* FunctionLowerer::lookup(const std::string& name) const {
    for (auto it = scopes_.rbegin(); it != scopes_.rend(); ++it) {
        auto found = it->find(name);
        if (found != it->end()) return &found->second;
    }
    auto found = globals_.find(name);
    return found == globals_.end() ? nullptr : &found->second;
}

void FunctionLowerer::bind(Binding binding) {
    scopes_.back().emplace(binding.sourceName, std::move(binding));
}

CfgValue FunctionLowerer::zeroValue(const Type& type) const {
    if (type.isVector()) {
        return {llvmValueType(type), "zeroinitializer"};
    }
    if (type.scalar == ScalarKind::Float) {
        return {"float", llvmFloatConstant(0.0)};
    }
    return {llvmValueType(type), "0"};
}

CfgValue FunctionLowerer::castTo(CfgValue value, const std::string& target,
                                 SourceLocation loc) {
    if (value.type == target) return value;
    const std::optional<LlvmFixedVectorType> sourceVector =
        parseLlvmFixedVectorType(value.type);
    const std::optional<LlvmFixedVectorType> targetVector =
        parseLlvmFixedVectorType(target);
    if (sourceVector && targetVector &&
        sourceVector->lanes == targetVector->lanes) {
        if (sourceVector->element == "i32" && targetVector->element == "float") {
            CfgValue result =
                emitValue(target, "sitofp",
                          "sitofp " + value.type + " " + value.name + " to " + target,
                          loc);
            lastInstruction().operands = {value};
            return result;
        }
        if (sourceVector->element == "float" && targetVector->element == "i32") {
            CfgValue result =
                emitValue(target, "fptosi",
                          "fptosi " + value.type + " " + value.name + " to " + target,
                          loc);
            lastInstruction().operands = {value};
            return result;
        }
    }
    if (value.type == "i32" && target == "float") {
        CfgValue result = emitValue("float", "sitofp", "sitofp i32 " + value.name + " to float", loc);
        lastInstruction().operands = {value};
        return result;
    }
    if (value.type == "float" && target == "i32") {
        CfgValue result = emitValue("i32", "fptosi", "fptosi float " + value.name + " to i32", loc);
        lastInstruction().operands = {value};
        return result;
    }
    if (value.type == "i1" && target == "i32") {
        CfgValue result = emitValue("i32", "zext", "zext i1 " + value.name + " to i32", loc);
        lastInstruction().operands = {value};
        return result;
    }
    if (value.type == "i1" && target == "i64") {
        CfgValue result =
            emitValue("i64", "zext", "zext i1 " + value.name + " to i64", loc);
        lastInstruction().operands = {value};
        return result;
    }
    if (value.type == "i32" && target == "i64") {
        CfgValue result =
            emitValue("i64", "sext", "sext i32 " + value.name + " to i64", loc);
        lastInstruction().operands = {value};
        return result;
    }
    if (value.type == "i64" && target == "i32") {
        CfgValue result =
            emitValue("i32", "trunc", "trunc i64 " + value.name + " to i32", loc);
        lastInstruction().operands = {value};
        return result;
    }
    if (value.type == "float" && target == "double") {
        CfgValue result = emitValue("double", "fpext", "fpext float " + value.name + " to double", loc);
        lastInstruction().operands = {value};
        return result;
    }
    throw std::runtime_error("unsupported LLVM conversion from " + value.type + " to " + target);
}

CfgValue FunctionLowerer::toBoolean(CfgValue value, SourceLocation loc) {
    if (value.type == "i1") return value;
    if (value.type == "float") {
        CfgValue zero{"float", llvmFloatConstant(0.0)};
        CfgValue result = emitValue("i1", "fcmp", "fcmp une float " + value.name + ", " + zero.name, loc);
        lastInstruction().operands = {value, zero};
        lastInstruction().symbol = "une";
        return result;
    }
    if (value.type == "i32") {
        CfgValue zero{"i32", "0"};
        CfgValue result = emitValue("i1", "icmp", "icmp ne i32 " + value.name + ", 0", loc);
        lastInstruction().operands = {value, zero};
        lastInstruction().symbol = "ne";
        return result;
    }
    if (value.type == "i64") {
        CfgValue zero{"i64", "0"};
        CfgValue result =
            emitValue("i1", "icmp", "icmp ne i64 " + value.name + ", 0", loc);
        lastInstruction().operands = {value, zero};
        lastInstruction().symbol = "ne";
        return result;
    }
    throw std::runtime_error("non-numeric value used as condition");
}

CfgValue FunctionLowerer::booleanAsInt(CfgValue value, SourceLocation loc) {
    return castTo(toBoolean(std::move(value), loc), "i32", loc);
}

}  // namespace mc::cfg_detail
