#pragma once
#include <limits.h>

/* T137: object-like macros and an unscoped enumerator used as fixed array dimensions. */
#define ADIM_Q 3
#define ADIM_EXPR (2+1)
enum { ADIM_HE = 2 };

/* CENUMTERN: a C enumerator constant is int whatever its enum backing; the enum type is unsigned here. */
enum CetU { CET_ONE = 1, CET_TWO = 2 };
enum CetS { CET_NEG = -2, CET_POS = 3 };
enum CetBig { CBG1 = 1, CBG2 = 0x80000000u };

/* CPPENUMU: an enum with no name and a value past INT_MAX gives every enumerator the
   unsigned type (clang -std=c17), so CAW1 is unsigned int like a named wide enum's. */
enum { CAW1 = 1, CAWBIG = 0x80000000u };
static inline long long cawPassLL(long long v) { return v; }
