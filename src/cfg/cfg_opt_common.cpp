#include "cfg_optimization_internal.h"

namespace mc::cfg_opt_detail {
bool isNamedValue(const CfgValue& value) {
    return !value.name.empty() && value.name.front() == '%';
}

bool isConstant(const CfgValue& value) {
    const bool scalarConstantType = value.type == "i1" || value.type == "i32" ||
                                    value.type == "i64" || value.type == "float" ||
                                    value.type == "double";
    return scalarConstantType && value.valid() && !value.name.empty() &&
           value.name.front() != '%' && value.name.front() != '@' &&
           value.name != "undef";
}

std::int64_t intConstant(const CfgValue& value) {
    return std::stoll(value.name, nullptr, 10);
}

double doubleFromBits(std::uint64_t bits) {
    double value = 0.0;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

double floatConstant(const CfgValue& value) {
    std::uint64_t bits = std::stoull(value.name.substr(2), nullptr, 16);
    return doubleFromBits(bits);
}

std::string floatText(double value) {
    float rounded = static_cast<float>(value);
    double widened = static_cast<double>(rounded);
    std::uint64_t bits = 0;
    std::memcpy(&bits, &widened, sizeof(bits));
    std::ostringstream out;
    out << "0x" << std::uppercase << std::hex << std::setw(16) << std::setfill('0') << bits;
    return out.str();
}

std::string doubleText(double value) {
    std::uint64_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    std::ostringstream out;
    out << "0x" << std::uppercase << std::hex << std::setw(16) << std::setfill('0') << bits;
    return out.str();
}

CfgValue intValue(const std::string& type, std::int64_t value) {
    return {type, std::to_string(value)};
}

std::int64_t signed64Bits(std::uint64_t bits) {
    return bits <= static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())
               ? static_cast<std::int64_t>(bits)
               : -1 - static_cast<std::int64_t>(~bits);
}

CfgValue floatValue(const std::string& type, double value) {
    return {type, type == "double" ? doubleText(value) : floatText(value)};
}

bool constantTruth(const CfgValue& value) {
    return value.type == "float" || value.type == "double" ? floatConstant(value) != 0.0
                                                           : intConstant(value) != 0;
}

bool isPure(const CfgInstruction& instruction) {
    return (instruction.opcode != "call" || instruction.pureCall) &&
           instruction.opcode != "store" &&
           instruction.opcode != "memset" &&
           instruction.opcode != "parallel_for" &&
           instruction.opcode != "vector_muladd_i32" &&
           instruction.opcode != "vector_dot_i32" &&
           instruction.opcode != "vector_dot_row_i32" &&
           instruction.opcode != "vector_copy_i32" &&
           instruction.opcode != "vector_copy_i32_noalias" &&
           instruction.opcode != "vector_stencil2d_i32" &&
           instruction.opcode != "vector_partitioned_row_block_i32" &&
           instruction.opcode != "vector_fill2_i32" &&
           instruction.opcode != "vector_iota_fill_i32" &&
           instruction.opcode != "vector_axpy_i32" &&
           instruction.opcode != "vector_axpy_f32" &&
           instruction.opcode != "vector_affine_i32" &&
           instruction.opcode != "vector_map_reduce_i32" &&
           instruction.opcode != "vector_conditional_dot_i32" &&
           instruction.opcode != "vector_conditional_dot_row_i32" &&
           instruction.opcode != "vector_conditional_dot_row_min_i32" &&
           instruction.opcode != "vector_divadd_f32";
}

bool isHoistable(const CfgInstruction& instruction) {
    return isPure(instruction) && instruction.opcode != "call" && instruction.opcode != "load" &&
           instruction.opcode != "alloca" &&
           instruction.opcode != "sdiv" && instruction.opcode != "srem";
}

bool instructionClobbersMemory(const CfgInstruction& instruction);

std::int64_t cfgTypeSize(const Type& type) {
    std::int64_t size = 4;
    for (std::int64_t dimension : type.dims) size *= dimension;
    return size;
}

CfgValue resolveValue(CfgValue value, const std::unordered_map<std::string, CfgValue>& replacements) {
    std::unordered_set<std::string> visited;
    while (isNamedValue(value)) {
        auto found = replacements.find(value.name);
        if (found == replacements.end() || !visited.insert(value.name).second) break;
        value = found->second;
    }
    return value;
}

void rewriteFunction(CfgFunction& function,
                     const std::unordered_map<std::string, CfgValue>& replacements) {
    auto rewrite = [&](CfgValue& value) { value = resolveValue(value, replacements); };
    for (auto& block : function.blocks) {
        for (CfgPhi& phi : block->phis) {
            for (CfgPhiIncoming& incoming : phi.incoming) rewrite(incoming.value);
        }
        for (CfgInstruction& instruction : block->instructions) {
            for (CfgValue& operand : instruction.operands) rewrite(operand);
        }
        rewrite(block->terminator.condition);
        rewrite(block->terminator.returnValue);
    }
}

bool eliminateTrivialPhis(CfgFunction& function) {
    bool changed = false;
    for (;;) {
        std::unordered_map<std::string, CfgValue> replacements;
        for (auto& block : function.blocks) {
            auto& phis = block->phis;
            for (auto phi = phis.begin(); phi != phis.end();) {
                std::optional<CfgValue> unique;
                bool different = false;
                for (const CfgPhiIncoming& incoming : phi->incoming) {
                    CfgValue value = resolveValue(incoming.value, replacements);
                    if (value.name == phi->result.name) continue;
                    if (!unique) {
                        unique = value;
                    } else if (unique->type != value.type || unique->name != value.name) {
                        different = true;
                        break;
                    }
                }
                if (!different && unique) {
                    replacements[phi->result.name] = *unique;
                    phi = phis.erase(phi);
                    changed = true;
                } else {
                    ++phi;
                }
            }
        }
        if (replacements.empty()) break;
        rewriteFunction(function, replacements);
    }
    return changed;
}

}  // namespace mc::cfg_opt_detail
