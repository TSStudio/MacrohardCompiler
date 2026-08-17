#pragma once

#include <cstddef>
#include <string_view>

// Exactly one vector type grammar is active in a compiler build. CMake sets
// MC_FINAL_VECTOR_TYPE_SYNTAX from MACROHARD_FINALS_VECTOR_TYPE_SYNTAX.
#define MC_VECTOR_TYPE_SYNTAX_INTERNAL_EXPLICIT 0
#define MC_VECTOR_TYPE_SYNTAX_COMPACT 1
#define MC_VECTOR_TYPE_SYNTAX_LANE_PREFIXED 2
#define MC_VECTOR_TYPE_SYNTAX_ELEMENT_LANE 3
#define MC_VECTOR_TYPE_SYNTAX_NESTED_LANE 4
#define MC_VECTOR_TYPE_SYNTAX_FIXED_ELEMENT 5
#define MC_VECTOR_TYPE_SYNTAX_BRACKET_LANE 6
#define MC_VECTOR_TYPE_SYNTAX_LANE_FIRST 7
#define MC_VECTOR_TYPE_SYNTAX_BARE_I32X4 8

#ifndef MC_FINAL_VECTOR_TYPE_SYNTAX
#define MC_FINAL_VECTOR_TYPE_SYNTAX MC_VECTOR_TYPE_SYNTAX_INTERNAL_EXPLICIT
#endif

#if MC_FINAL_VECTOR_TYPE_SYNTAX < MC_VECTOR_TYPE_SYNTAX_INTERNAL_EXPLICIT || \
    MC_FINAL_VECTOR_TYPE_SYNTAX > MC_VECTOR_TYPE_SYNTAX_BARE_I32X4
#error "MC_FINAL_VECTOR_TYPE_SYNTAX selects an unknown vector type grammar"
#endif

// This semantic switch follows the official vector grammar independently of
// its surface spelling. When enabled, equal-width int and float vectors use
// the same assignment and usual-arithmetic conversion rules as their scalar
// element types. It intentionally does not enable scalar-to-vector broadcast.
#ifndef MC_FINAL_VEC_IMPLICIT_CONVERSIONS
#define MC_FINAL_VEC_IMPLICIT_CONVERSIONS 1
#endif

#if MC_FINAL_VEC_IMPLICIT_CONVERSIONS != 0 && \
    MC_FINAL_VEC_IMPLICIT_CONVERSIONS != 1
#error "MC_FINAL_VEC_IMPLICIT_CONVERSIONS must be zero or one"
#endif

namespace mc {

// This is the single place to change source marker strings after the official
// EBNF is published. These spellings never escape into the canonical AST type.
inline constexpr std::string_view kInternalVectorTypeMarker = "__macrohard_vec";
inline constexpr std::string_view kFinalVectorTypeMarker = "VecType";
inline constexpr std::string_view kLanePrefixedVectorTypeMarker = "Vec";
inline constexpr std::string_view kCompactIntVectorTypeMarker = "int";
inline constexpr std::string_view kCompactFloatVectorTypeMarker = "float";
inline constexpr std::size_t kFixedVectorLaneCount = 4;

}  // namespace mc

// Expression syntax is selected independently from the type spelling. The
// defaults keep the current preparatory intrinsics available. The finals
// build must disable them and enable only expression forms in the official
// EBNF; a dedicated test build may enable several forms for coverage.
#ifndef MC_FINAL_VEC_PROVISIONAL_INTRINSICS
#define MC_FINAL_VEC_PROVISIONAL_INTRINSICS 1
#endif

#ifndef MC_FINAL_VEC_BRACE_INITIALIZER
#define MC_FINAL_VEC_BRACE_INITIALIZER 0
#endif

#ifndef MC_FINAL_VEC_BRACE_EXPRESSION
#define MC_FINAL_VEC_BRACE_EXPRESSION 0
#endif

#ifndef MC_FINAL_VEC_BRACKET_EXPRESSION
#define MC_FINAL_VEC_BRACKET_EXPRESSION 0
#endif

#ifndef MC_FINAL_VEC_SUBSCRIPT
#define MC_FINAL_VEC_SUBSCRIPT 0
#endif

#ifndef MC_FINAL_VEC_SWIZZLE
#define MC_FINAL_VEC_SWIZZLE 0
#endif

#ifndef MC_FINAL_VEC_DYNAMIC_LANE
#define MC_FINAL_VEC_DYNAMIC_LANE 0
#endif

#if MC_FINAL_VEC_SWIZZLE && !MC_FINAL_VEC_SUBSCRIPT
#error "MC_FINAL_VEC_SWIZZLE requires MC_FINAL_VEC_SUBSCRIPT"
#endif

#if MC_FINAL_VEC_DYNAMIC_LANE && !MC_FINAL_VEC_SUBSCRIPT
#error "MC_FINAL_VEC_DYNAMIC_LANE requires MC_FINAL_VEC_SUBSCRIPT"
#endif

// Exactly one dot-product surface syntax is accepted by a compiler build.
// SysY has no source-level bitwise operators: in caret mode '^' is exclusively
// the vector dot-product token, never integer XOR. Both forms produce the same
// VectorDotExpr and are otherwise invisible to later compiler layers.
#define MC_VECTOR_DOT_SYNTAX_NONE 0
#define MC_VECTOR_DOT_SYNTAX_FUNCTION 1
#define MC_VECTOR_DOT_SYNTAX_CARET 2

#ifndef MC_FINAL_VECTOR_DOT_SYNTAX
#define MC_FINAL_VECTOR_DOT_SYNTAX MC_VECTOR_DOT_SYNTAX_FUNCTION
#endif

#if MC_FINAL_VECTOR_DOT_SYNTAX < MC_VECTOR_DOT_SYNTAX_NONE || \
    MC_FINAL_VECTOR_DOT_SYNTAX > MC_VECTOR_DOT_SYNTAX_CARET
#error "MC_FINAL_VECTOR_DOT_SYNTAX selects an unknown vector dot grammar"
#endif

namespace mc {

inline constexpr std::string_view kFinalVectorDotFunctionMarker = "dot";

}  // namespace mc
