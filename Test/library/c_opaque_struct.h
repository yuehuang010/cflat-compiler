#pragma once
/* A C record that is only ever forward-declared: it stays an unsized opaque shell. */
struct Opq;
typedef struct Opq Opq;
static inline Opq* opq_make(void) { return (Opq*)0; }
static inline int opq_tag(Opq* p) { return p == 0 ? 42 : 1; }

struct OpqSame;
typedef struct OpqSame OpqSame;
struct OpqSame { int value; };
static inline OpqSame* opq_same_make(void)
{
    static OpqSame values[2] = {{7}, {11}};
    return values;
}

struct OpqOther;
typedef struct OpqOther OpqOther;

struct OC;
struct OC* oc_ptr(void);
