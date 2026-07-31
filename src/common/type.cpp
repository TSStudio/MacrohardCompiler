#include "type.h"

#include <sstream>

namespace mc {

Type Type::invalid() {
  return {ScalarKind::Invalid, {}};
}

Type Type::voidType() {
  return {ScalarKind::Void, {}};
}

Type Type::intType() {
  return {ScalarKind::Int, {}};
}

Type Type::int64Type() {
    return {ScalarKind::Int64, {}};
}

Type Type::floatType() {
  return {ScalarKind::Float, {}};
}

Type Type::stringType() {
  return {ScalarKind::String, {}};
}

bool Type::isValid() const {
  return scalar != ScalarKind::Invalid;
}

bool Type::isVoid() const {
  return scalar == ScalarKind::Void;
}

bool Type::isNumeric() const {
    return dims.empty() &&
           (scalar == ScalarKind::Int || scalar == ScalarKind::Int64 ||
            scalar == ScalarKind::Float);
}

bool Type::isScalar() const {
  return dims.empty() && scalar != ScalarKind::Invalid && scalar != ScalarKind::Void;
}

bool Type::isArray() const {
  return !dims.empty();
}

Type Type::elementAfter(std::size_t indices) const {
  if (indices > dims.size()) {
    return Type::invalid();
  }
  Type result = *this;
  result.dims.erase(result.dims.begin(), result.dims.begin() + static_cast<std::ptrdiff_t>(indices));
  return result;
}

std::string Type::str() const {
  std::ostringstream out;
  out << scalarKindName(scalar);
  if (!dims.empty()) {
    out << '[';
    for (std::size_t i = 0; i < dims.size(); ++i) {
      if (i != 0) {
        out << ',';
      }
      if (dims[i] < 0) {
        out << '?';
      } else {
        out << dims[i];
      }
    }
    out << ']';
  }
  return out.str();
}

ConstValue ConstValue::unknown() {
  return {};
}

ConstValue ConstValue::integer(std::int64_t value) {
  ConstValue result;
  result.known = true;
  result.scalar = ScalarKind::Int;
  result.intValue = value;
  result.floatValue = static_cast<double>(value);
  return result;
}

ConstValue ConstValue::floating(double value) {
  ConstValue result;
  result.known = true;
  result.scalar = ScalarKind::Float;
  result.floatValue = value;
  result.intValue = static_cast<std::int64_t>(value);
  return result;
}

bool ConstValue::isNumeric() const {
  return known && (scalar == ScalarKind::Int || scalar == ScalarKind::Float);
}

std::int64_t ConstValue::asInt() const {
  return scalar == ScalarKind::Float ? static_cast<std::int64_t>(floatValue) : intValue;
}

double ConstValue::asFloat() const {
  return scalar == ScalarKind::Float ? floatValue : static_cast<double>(intValue);
}

bool canAssign(const Type& target, const Type& value) {
  if (target.isArray() || value.isArray()) {
    return target.scalar == value.scalar && target.isArray() == value.isArray();
  }
  if (target.scalar == value.scalar) {
    return true;
  }
  return target.isNumeric() && value.isNumeric();
}

Type commonNumericType(const Type& lhs, const Type& rhs) {
  if (!lhs.isNumeric() || !rhs.isNumeric()) {
    return Type::invalid();
  }
  if (lhs.scalar == ScalarKind::Float || rhs.scalar == ScalarKind::Float) {
    return Type::floatType();
  }
  if (lhs.scalar == ScalarKind::Int64 || rhs.scalar == ScalarKind::Int64) {
      return Type::int64Type();
  }
  return Type::intType();
}

std::string scalarKindName(ScalarKind kind) {
  switch (kind) {
    case ScalarKind::Invalid:
      return "invalid";
    case ScalarKind::Void:
      return "void";
    case ScalarKind::Int:
      return "i32";
    case ScalarKind::Int64:
        return "i64";
    case ScalarKind::Float:
      return "f32";
    case ScalarKind::String:
      return "string";
  }
  return "invalid";
}

}  // namespace mc
