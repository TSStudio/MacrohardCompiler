#include "instruction_selector_internal.h"

#include <algorithm>
#include <cstring>
#include <stdexcept>
#include <utility>

namespace mc::isel_detail {

namespace {

struct FixedVectorType {
    std::size_t lanes = 0;
    std::string element;
};

FixedVectorType parseFixedVectorType(const std::string& type) {
    if (type.size() < 7 || type.front() != '<' || type.back() != '>') {
        return {};
    }
    const std::string body = type.substr(1, type.size() - 2);
    const std::size_t separator = body.find(" x ");
    if (separator == std::string::npos) {
        return {};
    }
    std::size_t consumed = 0;
    std::size_t lanes = 0;
    try {
        lanes = std::stoull(body.substr(0, separator), &consumed, 10);
    } catch (const std::exception&) {
        return {};
    }
    if (consumed != separator || lanes < 2) {
        return {};
    }
    std::string element = body.substr(separator + 3);
    if (element != "i32" && element != "float") {
        return {};
    }
    return {lanes, std::move(element)};
}

}  // namespace

MachineValueClass valueClass(const std::string& type) {
  if (type == "i1" || type == "i32") return MachineValueClass::Gpr32;
  if (type == "i64" || type == "ptr") return MachineValueClass::Gpr64;
  if (type == "float") return MachineValueClass::Fpr32;
  if (type == "double") return MachineValueClass::Fpr64;
  FixedVectorType vector = parseFixedVectorType(type);
  if (vector.lanes != 0) {
      const std::size_t bytes = vector.lanes * 4;
      if (bytes == 8) return MachineValueClass::Vec64;
      if (bytes == 16) return MachineValueClass::Vec128;
      throw std::runtime_error("AArch64 backend supports 64- or 128-bit fixed vectors, not `" +
                               type + "`");
  }
  throw std::runtime_error("unsupported machine value type `" + type + "`");
}

std::size_t valueSize(MachineValueClass valueClass) {
    if (valueClass == MachineValueClass::Vec128) return 16;
    if (valueClass == MachineValueClass::Gpr64 || valueClass == MachineValueClass::Fpr64 ||
        valueClass == MachineValueClass::Vec64) {
        return 8;
    }
    return 4;
}

bool isFixedVectorType(const std::string& type) {
    return parseFixedVectorType(type).lanes != 0;
}

std::string fixedVectorElementType(const std::string& type) {
    return parseFixedVectorType(type).element;
}

std::size_t typeSize(const Type& type) {
    std::size_t size = (type.scalar == ScalarKind::Int64 ? 8 : 4) * type.vectorLanes;
    for (std::int64_t dim : type.dims) {
        if (dim < 0) throw std::runtime_error("unsized object in instruction selection");
        size *= static_cast<std::size_t>(dim);
    }
  return size;
}

std::uint64_t parseHexBits(const std::string& text) {
  return std::stoull(text.substr(2), nullptr, 16);
}

std::uint32_t floatBitsFromLlvm(const std::string& text) {
  std::uint64_t bits = parseHexBits(text);
  double value = 0.0;
  std::memcpy(&value, &bits, sizeof(bits));
  float rounded = static_cast<float>(value);
  std::uint32_t result = 0;
  std::memcpy(&result, &rounded, sizeof(result));
  return result;
}

bool isIntegerConstant(const CfgValue& value) {
  if (value.name.empty() || value.name == "undef") return true;
  if (value.name.front() == '%' || value.name.front() == '@') return false;
  if (isFixedVectorType(value.type)) return value.name == "zeroinitializer";
  if (value.type == "float" || value.type == "double") return false;
  return true;
}

std::int64_t integerConstant(const CfgValue& value) {
  if (value.name == "undef" || value.name.empty()) return 0;
  return std::stoll(value.name, nullptr, 10);
}

bool isPowerOfTwo(std::int64_t value) {
  return value > 0 && (value & (value - 1)) == 0;
}

int log2Exact(std::int64_t value) {
  int result = 0;
  while (value > 1) {
    value >>= 1;
    ++result;
  }
  return result;
}

std::uint64_t edgeKey(int predecessor, int successor) {
  return (static_cast<std::uint64_t>(static_cast<std::uint32_t>(predecessor)) << 32U) |
         static_cast<std::uint32_t>(successor);
}

}  // namespace mc::isel_detail
