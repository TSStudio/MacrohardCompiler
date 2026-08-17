#include "type.h"

#include <sstream>

#include "finals_vector_syntax.h"

namespace mc {

bool operator==(const Type& lhs, const Type& rhs) {
    return lhs.scalar == rhs.scalar && lhs.dims == rhs.dims &&
           lhs.vectorLanes == rhs.vectorLanes;
}

bool operator!=(const Type& lhs, const Type& rhs) { return !(lhs == rhs); }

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

Type Type::fixedVector(ScalarKind element, std::size_t lanes) {
    Type result{element, {}};
    if ((element != ScalarKind::Int && element != ScalarKind::Float) ||
        lanes < 2) {
        return Type::invalid();
    }
    result.vectorLanes = lanes;
    return result;
}

bool Type::isValid() const {
    return scalar != ScalarKind::Invalid;
}

bool Type::isVoid() const {
    return scalar == ScalarKind::Void;
}

bool Type::isNumeric() const {
    return dims.empty() && vectorLanes == 1 && hasNumericElement();
}

bool Type::hasNumericElement() const {
    return scalar == ScalarKind::Int || scalar == ScalarKind::Int64 ||
           scalar == ScalarKind::Float;
}

bool Type::isScalar() const {
    return dims.empty() && vectorLanes == 1 && scalar != ScalarKind::Invalid &&
           scalar != ScalarKind::Void;
}

bool Type::isVector() const {
    return dims.empty() && vectorLanes > 1 &&
           (scalar == ScalarKind::Int || scalar == ScalarKind::Float);
}

bool Type::isFirstClassValue() const {
    return isScalar() || isVector();
}

bool Type::isArray() const {
    return !dims.empty();
}

Type Type::vectorElement() const {
    if (!isVector()) {
        return Type::invalid();
    }
    Type result = *this;
    result.vectorLanes = 1;
    return result;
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
    if (vectorLanes > 1) {
        out << '<' << vectorLanes << " x " << scalarKindName(scalar) << '>';
    } else {
        out << scalarKindName(scalar);
    }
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
        return target.scalar == value.scalar && target.vectorLanes == value.vectorLanes &&
               target.isArray() == value.isArray();
    }
    if (target.vectorLanes != value.vectorLanes) {
        return false;
    }
    if (target.scalar == value.scalar) {
        return true;
    }
    if (target.isVector() && value.isVector()) {
#if MC_FINAL_VEC_IMPLICIT_CONVERSIONS
        return target.hasNumericElement() && value.hasNumericElement();
#else
        return false;
#endif
    }
    return target.isNumeric() && value.isNumeric();
}

Type commonNumericType(const Type& lhs, const Type& rhs) {
    const bool scalarOperands = lhs.isNumeric() && rhs.isNumeric();
    const bool matchingVectors = lhs.isVector() && rhs.isVector() &&
                                 lhs.vectorLanes == rhs.vectorLanes &&
                                 lhs.hasNumericElement() && rhs.hasNumericElement();
#if MC_FINAL_VEC_IMPLICIT_CONVERSIONS
    const bool vectorOperands = matchingVectors;
#else
    const bool vectorOperands = matchingVectors && lhs.scalar == rhs.scalar;
#endif
    if (!scalarOperands && !vectorOperands) {
        return Type::invalid();
    }
    Type result;
    if (lhs.scalar == ScalarKind::Float || rhs.scalar == ScalarKind::Float) {
        result = Type::floatType();
    } else if (lhs.scalar == ScalarKind::Int64 || rhs.scalar == ScalarKind::Int64) {
        result = Type::int64Type();
    } else {
        result = Type::intType();
    }
    result.vectorLanes = lhs.vectorLanes;
    return result;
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
