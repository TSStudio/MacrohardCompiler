#include "cfg_lowering_utils.h"

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <iomanip>
#include <sstream>
#include <stdexcept>

namespace mc::cfg_detail {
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
    throw std::runtime_error("cannot lower invalid type to LLVM IR");
}

std::string llvmValueType(const Type& type) {
    std::string element = llvmScalarType(type.scalar);
    if (type.vectorLanes <= 1) {
        return element;
    }
    if (!type.isVector()) {
        throw std::runtime_error("unsupported fixed-vector element type");
    }
    return "<" + std::to_string(type.vectorLanes) + " x " + element + ">";
}

std::string llvmObjectType(const Type& type) {
    std::string result = llvmValueType(scalarTypeOf(type));
    for (auto it = type.dims.rbegin(); it != type.dims.rend(); ++it) {
        if (*it < 0) {
            throw std::runtime_error("unsized array cannot be used as an LLVM object type");
        }
        result = "[" + std::to_string(*it) + " x " + result + "]";
    }
    return result;
}

std::string llvmParameterType(const Type& type) {
    return type.isArray() || type.scalar == ScalarKind::String ? "ptr" : llvmValueType(type);
}

std::optional<LlvmFixedVectorType> parseLlvmFixedVectorType(
    const std::string& type) {
    if (type.size() < 7 || type.front() != '<' || type.back() != '>') {
        return std::nullopt;
    }
    const std::string body = type.substr(1, type.size() - 2);
    const std::size_t separator = body.find(" x ");
    if (separator == std::string::npos) return std::nullopt;

    std::size_t consumed = 0;
    std::size_t lanes = 0;
    try {
        lanes = std::stoull(body.substr(0, separator), &consumed, 10);
    } catch (const std::exception&) {
        return std::nullopt;
    }
    if (consumed != separator || lanes < 2) return std::nullopt;

    const std::string element = body.substr(separator + 3);
    if (element != "i32" && element != "float") return std::nullopt;
    return LlvmFixedVectorType{lanes, element};
}

Type scalarTypeOf(const Type& type) {
    Type result = type;
    result.dims.clear();
    return result;
}

std::size_t elementCount(const Type& type) {
    std::size_t result = 1;
    for (std::int64_t dim : type.dims) {
        if (dim < 0) {
            throw std::runtime_error("cannot determine size of unsized array");
        }
        result *= static_cast<std::size_t>(dim);
    }
    return result;
}

std::size_t byteSize(const Type& type) {
    return elementCount(type) * type.vectorLanes *
           (type.scalar == ScalarKind::Int64 ? 8 : 4);
}

std::int64_t parseInteger(const std::string& text) {
    errno = 0;
    char* end = nullptr;
    long long value = std::strtoll(text.c_str(), &end, 0);
    if (errno != 0 || end == text.c_str()) {
        throw std::runtime_error("invalid integer literal in MIR: " + text);
    }
    return static_cast<std::int64_t>(value);
}

double parseFloating(const std::string& text) {
    errno = 0;
    char* end = nullptr;
    double value = std::strtod(text.c_str(), &end);
    if (errno != 0 || end == text.c_str()) {
        throw std::runtime_error("invalid floating literal in MIR: " + text);
    }
    return value;
}

std::string llvmFloatConstant(double value) {
    float rounded = static_cast<float>(value);
    double widened = static_cast<double>(rounded);
    std::uint64_t bits = 0;
    static_assert(sizeof(bits) == sizeof(widened), "unexpected double representation");
    std::memcpy(&bits, &widened, sizeof(bits));
    std::ostringstream out;
    out << "0x" << std::uppercase << std::hex << std::setw(16) << std::setfill('0') << bits;
    return out.str();
}

std::string escapeLlvmString(const std::string& text) {
    std::ostringstream out;
    for (unsigned char ch : text) {
        if (ch >= 32 && ch <= 126 && ch != '"' && ch != '\\') {
            out << static_cast<char>(ch);
        } else {
            out << '\\' << std::uppercase << std::hex << std::setw(2) << std::setfill('0')
                << static_cast<unsigned>(ch) << std::dec;
        }
    }
    return out.str();
}

std::string decodeStringLiteral(const std::string& literal) {
    std::string result;
    std::size_t begin = !literal.empty() && literal.front() == '"' ? 1 : 0;
    std::size_t end = literal.size() > begin && literal.back() == '"' ? literal.size() - 1
                                                                      : literal.size();
    for (std::size_t i = begin; i < end; ++i) {
        char ch = literal[i];
        if (ch != '\\' || i + 1 >= end) {
            result.push_back(ch);
            continue;
        }
        char escaped = literal[++i];
        switch (escaped) {
            case 'n':
                result.push_back('\n');
                break;
            case 't':
                result.push_back('\t');
                break;
            case 'r':
                result.push_back('\r');
                break;
            case '0':
                result.push_back('\0');
                break;
            case '\\':
                result.push_back('\\');
                break;
            case '"':
                result.push_back('"');
                break;
            default:
                result.push_back(escaped);
                break;
        }
    }
    return result;
}

}  // namespace mc::cfg_detail
