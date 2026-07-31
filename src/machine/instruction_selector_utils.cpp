#include "instruction_selector_internal.h"

#include <algorithm>
#include <cstring>
#include <stdexcept>
#include <utility>

namespace mc::isel_detail {

MachineValueClass valueClass(const std::string& type) {
  if (type == "i1" || type == "i32") return MachineValueClass::Gpr32;
  if (type == "i64" || type == "ptr") return MachineValueClass::Gpr64;
  if (type == "float") return MachineValueClass::Fpr32;
  if (type == "double") return MachineValueClass::Fpr64;
  throw std::runtime_error("unsupported machine value type `" + type + "`");
}

std::size_t valueSize(MachineValueClass valueClass) {
  return valueClass == MachineValueClass::Gpr64 || valueClass == MachineValueClass::Fpr64 ? 8
                                                                                         : 4;
}

std::size_t typeSize(const Type& type) {
    std::size_t size = type.scalar == ScalarKind::Int64 ? 8 : 4;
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
