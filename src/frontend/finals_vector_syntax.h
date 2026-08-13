#pragma once

// Finals surface-syntax adapters. Keep every switch disabled until the
// published EBNF selects the corresponding spelling. The dedicated CMake
// option enables all switches in a separate test build.
#ifndef MC_FINAL_VEC_BRACE_INITIALIZER
#define MC_FINAL_VEC_BRACE_INITIALIZER 0
#endif

#ifndef MC_FINAL_VEC_BRACE_EXPRESSION
#define MC_FINAL_VEC_BRACE_EXPRESSION 0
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
