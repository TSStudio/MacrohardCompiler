#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>

#include "type.h"

namespace mc::cfg_detail {

struct LlvmFixedVectorType {
    std::size_t lanes = 0;
    std::string element;
};

std::string llvmScalarType(ScalarKind scalar);
std::string llvmValueType(const Type& type);
std::string llvmObjectType(const Type& type);
std::string llvmParameterType(const Type& type);
std::optional<LlvmFixedVectorType> parseLlvmFixedVectorType(
    const std::string& type);
Type scalarTypeOf(const Type& type);
std::size_t elementCount(const Type& type);
std::size_t byteSize(const Type& type);
std::int64_t parseInteger(const std::string& text);
double parseFloating(const std::string& text);
std::string llvmFloatConstant(double value);
std::string escapeLlvmString(const std::string& text);
std::string decodeStringLiteral(const std::string& literal);

}  // namespace mc::cfg_detail
