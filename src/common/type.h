#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace mc {

enum class ScalarKind {
    Invalid,
    Void,
    Int,
    Int64,
    Float,
    String,
};

struct Type {
    ScalarKind scalar = ScalarKind::Invalid;
    std::vector<std::int64_t> dims;
    std::size_t vectorLanes = 1;

    static Type invalid();
    static Type voidType();
    static Type intType();
    static Type int64Type();
    static Type floatType();
    static Type stringType();
    static Type fixedVector(ScalarKind element, std::size_t lanes);

    bool isValid() const;
    bool isVoid() const;
    bool isNumeric() const;
    bool hasNumericElement() const;
    bool isScalar() const;
    bool isVector() const;
    bool isFirstClassValue() const;
    bool isArray() const;
    Type vectorElement() const;
    Type elementAfter(std::size_t indices) const;
    std::string str() const;
};

bool operator==(const Type& lhs, const Type& rhs);
bool operator!=(const Type& lhs, const Type& rhs);

struct ConstValue {
    bool known = false;
    ScalarKind scalar = ScalarKind::Invalid;
    std::int64_t intValue = 0;
    double floatValue = 0.0;

    static ConstValue unknown();
    static ConstValue integer(std::int64_t value);
    static ConstValue floating(double value);

    bool isNumeric() const;
    std::int64_t asInt() const;
    double asFloat() const;
};

bool canAssign(const Type& target, const Type& value);
Type commonNumericType(const Type& lhs, const Type& rhs);
std::string scalarKindName(ScalarKind kind);

}  // namespace mc
