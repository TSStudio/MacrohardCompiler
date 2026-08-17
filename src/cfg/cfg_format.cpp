#include "cfg_ir.h"

#include <algorithm>
#include <sstream>
#include <stdexcept>

namespace mc {

namespace {

std::string llvmScalarType(ScalarKind scalar) {
    switch (scalar) {
        case ScalarKind::Void:
            return "void";
        case ScalarKind::Int:
            return "i32";
        case ScalarKind::Int64:
            return "i64";
        case ScalarKind::Float:
            return "float";
        case ScalarKind::String:
            return "ptr";
        case ScalarKind::Invalid:
            break;
    }
    throw std::runtime_error("invalid CFG object type");
}

std::string llvmObjectType(const Type& type) {
    std::string result = llvmScalarType(type.scalar);
    if (type.vectorLanes > 1) {
        result = "<" + std::to_string(type.vectorLanes) + " x " + result + ">";
    }
    for (auto it = type.dims.rbegin(); it != type.dims.rend(); ++it)
        result = "[" + std::to_string(*it) + " x " + result + "]";
    return result;
}

}  // namespace

std::string formatCfgInstruction(const CfgInstruction& instruction) {
    std::ostringstream out;
    if (instruction.resultValue.valid()) out << instruction.resultValue.name << " = ";
    if (instruction.opcode == "alloca") {
        out << "alloca " << llvmObjectType(instruction.objectType);
    } else if (instruction.opcode == "load") {
        out << "load " << instruction.resultValue.type << ", ptr "
            << instruction.operands.at(0).name;
    } else if (instruction.opcode == "store") {
        out << "store " << instruction.operands.at(0).type << ' '
            << instruction.operands.at(0).name << ", ptr " << instruction.operands.at(1).name;
    } else if (instruction.opcode == "getelementptr") {
        out << "getelementptr inbounds " << llvmObjectType(instruction.objectType) << ", ptr "
            << instruction.operands.at(0).name;
        if (!instruction.flag) out << ", i32 0";
        for (std::size_t i = 1; i < instruction.operands.size(); ++i) {
            out << ", " << instruction.operands[i].type << ' ' << instruction.operands[i].name;
        }
    } else if (instruction.opcode == "call") {
        out << "call " << (instruction.resultValue.valid() ? instruction.resultValue.type : "void")
            << " @" << instruction.symbol << '(';
        for (std::size_t i = 0; i < instruction.operands.size(); ++i) {
            if (i != 0) out << ", ";
            out << instruction.operands[i].type << ' ' << instruction.operands[i].name;
        }
        out << ')';
    } else if (instruction.opcode == "fixed_vector_dot_i32" ||
               instruction.opcode == "fixed_vector_dot_f32") {
        out << "call " << instruction.resultValue.type << " @" << instruction.symbol
            << '(' << instruction.operands.at(0).type << ' '
            << instruction.operands.at(0).name << ", "
            << instruction.operands.at(1).type << ' '
            << instruction.operands.at(1).name << ')';
    } else if (instruction.opcode == "fixed_vector_sdiv_const_i32") {
        const std::size_t lanes = instruction.objectType.vectorLanes;
        out << "sdiv " << instruction.resultValue.type << ' '
            << instruction.operands.at(0).name << ", <";
        for (std::size_t lane = 0; lane < lanes; ++lane) {
            if (lane != 0) out << ", ";
            out << "i32 " << instruction.immediate;
        }
        out << '>';
    } else if (instruction.opcode == "memset") {
        out << "call void @llvm.memset.p0.i64(ptr " << instruction.operands.at(0).name
            << ", i8 0, i64 " << instruction.immediate << ", i1 false)";
    } else if (instruction.opcode == "vector_muladd_i32") {
        out << "call i32 @__macrohard.vector.muladd.i32(ptr "
            << instruction.operands.at(0).name << ", ptr " << instruction.operands.at(1).name
            << ", ptr " << instruction.operands.at(2).name << ", i32 "
            << instruction.operands.at(3).name << ')';
    } else if (instruction.opcode == "vector_conditional_dot_i32") {
        out << "call i32 @__macrohard.vector.conditional.dot.i32(ptr "
            << instruction.operands.at(0).name << ", ptr "
            << instruction.operands.at(1).name << ", ptr "
            << instruction.operands.at(2).name << ", ptr "
            << instruction.operands.at(3).name << ", i32 "
            << instruction.operands.at(4).name << ')';
    } else if (instruction.opcode == "vector_dot_i32") {
        out << "call i32 @__macrohard.vector.dot.i32(ptr "
            << instruction.operands.at(0).name << ", ptr "
            << instruction.operands.at(1).name << ", i32 "
            << instruction.operands.at(2).name << ", i32 "
            << instruction.operands.at(3).name << ", i1 "
            << (instruction.symbol == "-" ? "true" : "false") << ')';
    } else if (instruction.opcode == "vector_conditional_dot_row_i32") {
        out << "call i32 @__macrohard.vector.conditional.dot.row.i32(ptr "
            << instruction.operands.at(0).name << ", ptr "
            << instruction.operands.at(1).name << ", ptr "
            << instruction.operands.at(2).name << ", ptr "
            << instruction.operands.at(3).name << ", ptr "
            << instruction.operands.at(4).name << ", i32 "
            << instruction.operands.at(5).name << ", i32 "
            << instruction.operands.at(6).name << ", i32 "
            << instruction.operands.at(7).name << ')';
    } else if (instruction.opcode == "vector_conditional_dot_row_min_i32") {
        out << "call i32 @__macrohard.vector.conditional.dot.row.min.i32(ptr "
            << instruction.operands.at(0).name << ", ptr "
            << instruction.operands.at(1).name << ", ptr "
            << instruction.operands.at(2).name << ", ptr "
            << instruction.operands.at(3).name << ", ptr "
            << instruction.operands.at(4).name << ", i32 "
            << instruction.operands.at(5).name << ", i32 "
            << instruction.operands.at(6).name << ", i32 "
            << instruction.operands.at(7).name << ')';
    } else if (instruction.opcode == "vector_dot_row_i32") {
        out << "call i32 @__macrohard.vector.dot.row.i32(ptr "
            << instruction.operands.at(0).name << ", ptr " << instruction.operands.at(1).name
            << ", ptr " << instruction.operands.at(2).name << ", i32 "
            << instruction.operands.at(3).name << ", i32 "
            << instruction.operands.at(4).name << ", i32 "
            << instruction.operands.at(5).name << ')';
    } else if (instruction.opcode == "vector_partitioned_row_block_i32") {
        out << "call i32 @__macrohard.vector.partitioned.row.block.i32(ptr "
            << instruction.operands.at(0).name << ", ptr "
            << instruction.operands.at(1).name << ", i32 "
            << instruction.operands.at(2).name << ", i32 "
            << instruction.operands.at(3).name << ", i32 "
            << instruction.operands.at(4).name << ", i32 "
            << instruction.operands.at(5).name << ", i32 "
            << instruction.operands.at(6).name << ')';
    } else if (instruction.opcode == "vector_stencil2d_i32") {
        out << "call i32 @__macrohard.vector.stencil2d.i32(ptr "
            << instruction.operands.at(0).name << ", ptr "
            << instruction.operands.at(1).name << ", ptr "
            << instruction.operands.at(2).name << ", i32 "
            << instruction.operands.at(3).name << ", i32 "
            << instruction.operands.at(4).name << ", i32 "
            << instruction.operands.at(5).name << ", i32 "
            << instruction.operands.at(6).name << ", i32 "
            << instruction.operands.at(7).name << ')';
    } else if (instruction.opcode == "vector_copy_i32" ||
               instruction.opcode == "vector_copy_i32_noalias") {
        out << "call i32 @__macrohard.vector.copy.i32(ptr "
            << instruction.operands.at(0).name << ", ptr "
            << instruction.operands.at(1).name << ", i32 "
            << instruction.operands.at(2).name << ')';
    } else if (instruction.opcode == "vector_fill2_i32") {
        out << "call i32 @__macrohard.vector.fill2.i32(ptr " << instruction.operands.at(0).name
            << ", ptr " << instruction.operands.at(1).name << ", i32 "
            << instruction.operands.at(2).name << ", i32 " << instruction.operands.at(3).name
            << ", i32 " << instruction.operands.at(4).name << ')';
    } else if (instruction.opcode == "vector_iota_fill_i32") {
        out << "call i32 @__macrohard.vector.iota.fill.i32(ptr "
            << instruction.operands.at(0).name << ", i32 " << instruction.operands.at(1).name
            << ", i32 " << instruction.operands.at(2).name << ", i32 "
            << instruction.operands.at(3).name << ')';
    } else if (instruction.opcode == "vector_axpy_i32" ||
               instruction.opcode == "vector_axpy_f32") {
        std::string scalarType = instruction.opcode == "vector_axpy_f32" ? "float" : "i32";
        out << "call i32 @__macrohard.vector.axpy."
            << (instruction.opcode == "vector_axpy_f32" ? "f32" : "i32") << '.'
            << (instruction.symbol.rfind("-", 0) == 0 ? "sub" : "add") << "(ptr "
            << instruction.operands.at(0).name << ", ptr " << instruction.operands.at(1).name
            << ", " << scalarType << ' ' << instruction.operands.at(2).name << ", i32 "
            << instruction.operands.at(3).name << ')';
    } else if (instruction.opcode == "vector_affine_i32") {
        out << "call i32 @__macrohard.vector.affine.i32(ptr "
            << instruction.operands.at(0).name << ", ptr " << instruction.operands.at(1).name
            << ", ptr " << instruction.operands.at(2).name << ", i32 "
            << instruction.operands.at(3).name << ", i32 " << instruction.operands.at(4).name
            << ", i32 " << instruction.operands.at(5).name << ')';
    } else if (instruction.opcode == "vector_divadd_f32") {
        out << "call i32 @__macrohard.vector.divadd.f32(ptr "
            << instruction.operands.at(0).name << ", float " << instruction.operands.at(1).name
            << ", float " << instruction.operands.at(2).name << ", i32 "
            << instruction.operands.at(3).name << ')';
    } else if (instruction.opcode == "vector_map_reduce_i32") {
        out << "call i32 @__macrohard.vector.map.reduce.i32(";
        for (std::size_t index = 0; index < instruction.operands.size(); ++index) {
            if (index != 0) out << ", ";
            out << instruction.operands[index].type << ' '
                << instruction.operands[index].name;
        }
        out << ')';
    } else if (instruction.opcode == "cttz32") {
        out << "call i32 @llvm.cttz.i32(i32 " << instruction.operands.at(0).name
            << ", i1 false)";
    } else if (instruction.opcode == "parallel_for") {
        out << "call i32 @" << instruction.symbol << '(';
        for (std::size_t index = 0; index < instruction.operands.size(); ++index) {
            if (index != 0) out << ", ";
            out << instruction.operands[index].type << ' ' << instruction.operands[index].name;
        }
        out << ')';
    } else if (instruction.opcode == "sitofp") {
        out << "sitofp " << instruction.operands.at(0).type << ' '
            << instruction.operands.at(0).name << " to "
            << instruction.resultValue.type;
    } else if (instruction.opcode == "fptosi") {
        out << "fptosi " << instruction.operands.at(0).type << ' '
            << instruction.operands.at(0).name << " to "
            << instruction.resultValue.type;
    } else if (instruction.opcode == "extractelement") {
        out << "extractelement " << instruction.operands.at(0).type << ' '
            << instruction.operands.at(0).name << ", i32 " << instruction.immediate;
    } else if (instruction.opcode == "insertelement") {
        out << "insertelement " << instruction.resultValue.type << ' '
            << instruction.operands.at(0).name << ", "
            << instruction.operands.at(1).type << ' '
            << instruction.operands.at(1).name << ", i32 " << instruction.immediate;
    } else if (instruction.opcode == "zext") {
        out << "zext " << instruction.operands.at(0).type << ' '
            << instruction.operands.at(0).name << " to "
            << instruction.resultValue.type;
    } else if (instruction.opcode == "fpext") {
        out << "fpext float " << instruction.operands.at(0).name << " to double";
    } else if (instruction.opcode == "sext") {
        out << "sext i32 " << instruction.operands.at(0).name << " to i64";
    } else if (instruction.opcode == "prepare_sdiv_abs") {
        out << "sext i32 " << instruction.operands.at(0).name << " to i64";
    } else if (instruction.opcode == "prepare_sdiv_reciprocal") {
        out << "add i64 " << instruction.operands.at(0).name << ", 0";
    } else if (instruction.opcode == "fast_sdiv_invariant") {
        out << "sdiv i32 " << instruction.operands.at(0).name << ", "
            << instruction.operands.at(1).name;
    } else if (instruction.opcode == "trunc") {
        out << "trunc i64 " << instruction.operands.at(0).name << " to i32";
    } else if (instruction.opcode == "icmp" || instruction.opcode == "fcmp") {
        out << instruction.opcode << ' ' << instruction.symbol << ' '
            << instruction.operands.at(0).type << ' ' << instruction.operands.at(0).name << ", "
            << instruction.operands.at(1).name;
    } else if (instruction.opcode == "fneg") {
        out << "fneg " << instruction.resultValue.type << ' '
            << instruction.operands.at(0).name;
    } else if (instruction.opcode == "select") {
        out << "select i1 " << instruction.operands.at(0).name << ", "
            << instruction.resultValue.type << ' ' << instruction.operands.at(1).name << ", "
            << instruction.resultValue.type << ' ' << instruction.operands.at(2).name;
    } else if (instruction.opcode == "shl") {
        out << "shl i32 " << instruction.operands.at(0).name << ", "
            << instruction.operands.at(1).name;
    } else if (instruction.operands.size() == 2) {
        out << instruction.opcode << ' ' << instruction.resultValue.type << ' '
            << instruction.operands.at(0).name << ", " << instruction.operands.at(1).name;
    } else {
        return instruction.llvmText;
    }
    return out.str();
}

void verifyCfg(const CfgModule& module) {
    for (const CfgFunction& function : module.functions) {
        if (function.blocks.empty()) {
            throw std::runtime_error("CFG function `" + function.name + "` has no entry block");
        }
        for (std::size_t i = 0; i < function.blocks.size(); ++i) {
            const CfgBlock& block = *function.blocks[i];
            if (block.id != i) throw std::runtime_error("CFG block id is inconsistent");
            if (!block.sealed) {
                throw std::runtime_error("CFG block `" + block.name + "` was not sealed");
            }
            if (block.terminator.kind == CfgTerminatorKind::None) {
                throw std::runtime_error("CFG block `" + block.name + "` has no terminator");
            }
            for (std::size_t successor : block.successors) {
                const auto& predecessors = function.blocks.at(successor)->predecessors;
                if (std::find(predecessors.begin(), predecessors.end(), i) == predecessors.end()) {
                    throw std::runtime_error("CFG predecessor/successor relation is inconsistent");
                }
            }
            for (const CfgPhi& phi : block.phis) {
                if (phi.incoming.size() != block.predecessors.size()) {
                    throw std::runtime_error("phi `" + phi.result.name + "` in block `" + block.name +
                                             "` does not cover every predecessor");
                }
            }
        }
    }
}

}  // namespace mc
