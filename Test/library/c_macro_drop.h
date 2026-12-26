#pragma once
/* Function-like C macros that drop, repeat or conditionally use an argument. */
#define C_DROP_FIRST(a, b) (a)
#define C_DROP_TWICE(x) ((x) + (x))
#define C_DROP_PICK(c, a, b) ((c) ? (a) : (b))
#define C_DROP_SZ(x) sizeof(x)
#define C_DROP_SUMV(x, ...) ((x) + (__VA_ARGS__))
#define C_DROP_ALLOCN(n) ((n) * (int)sizeof(int))
#define C_DROP_TERN_THEN(c, x) (((c) ? 1 : 0) + (x))
#define C_DROP_VOIDV(fmt, ...) ((void)0)
#define C_DROP_METH(x) ((x) + (x))
#define C_DROP_TWICEV(x, ...) ((x) + (__VA_ARGS__) + (__VA_ARGS__))
#define C_DROP_NT(x) ((int)sizeof(x) + (x))
#define C_DROP_SZX(x) ((int)sizeof x)
#define C_DROP_SXP(x) ((int)sizeof x + (x))
/* C comma operator in a body: the left operand is evaluated and dropped, the right one is the value. */
#define C_DROP_COMMA(a, b) ((a), (b))
#define C_DROP_COMMA3(a, b, c) (a, b, c)
#define C_DROP_COMMAD(a, b) ((a), (b))
#define C_DROP_COMMAS(a, b) ((a), (b))
#define C_DROP_LAST(a, b) ((void)(a), (b))
#define C_DROP_SEQ(a, b) ((a), (b))
#define C_DROP_MIX(a, b) ((a), (b))
#define C_DROP_REUSE(a, b) ((a), (b))
#define C_DROP_PTR(a, b) ((a), (b))
/* A borrowing macro over no pointer argument: its result is a global pointer (ruling C2). */
static int cdrop_gval = 41;
static int* cdrop_gptr = &cdrop_gval;
#define C_DROP_GPTR(a) ((void)(a), cdrop_gptr)
