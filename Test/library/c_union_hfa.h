/* A C union with an unnamed struct member: clang passes it in FP registers (AAPCS64 HFA). */
typedef union CuhQuat { struct { float x, y, z, w; } q; float v[4]; } CuhQuat;
typedef union CuhColor { struct { unsigned char r, g, b, a; } c; unsigned int v; } CuhColor;
typedef union CuhVec2 { struct { double x, y; } p; double v[2]; } CuhVec2;
typedef union CuhMixed { struct { int i; float f; } s; long long v; } CuhMixed;
typedef struct CuhHolder { CuhQuat q; int k; } CuhHolder;
typedef int (*CuhQuatFn)(CuhQuat);

static inline CuhQuat cuhMakeQuat(int k) { CuhQuat r; r.q.x = (float)k; r.q.y = (float)(k + 1); r.q.z = (float)(k + 2); r.q.w = (float)(k + 3); return r; }
static inline CuhColor cuhMakeColor(int k) { CuhColor r; r.c.r = (unsigned char)k; r.c.g = (unsigned char)(k + 1); r.c.b = (unsigned char)(k + 2); r.c.a = (unsigned char)(k + 3); return r; }
static inline CuhVec2 cuhMakeVec2(int k) { CuhVec2 r; r.p.x = k + 0.5; r.p.y = k * 2.0; return r; }
static inline int cuhFirst(CuhQuat q) { return (int)(q.v[0] + q.v[3]); }
static inline int cuhNine(int a, int b, int c, int d, int e, int f, int g, int h, CuhQuat q) { return (int)q.v[2] * 10 + h; }
static inline int cuhCall(CuhQuatFn f, CuhQuat q) { return f(q); }
static inline int cuhColorSum(CuhColor c) { return c.c.r + c.c.g + c.c.b + c.c.a; }
static inline int cuhMixedSum(CuhMixed m) { return m.s.i + (int)m.s.f; }
/* A zero-length array makes clang's record not an HFA even though its union member is one. */
typedef struct CuhTail { CuhQuat q; float t[0]; } CuhTail;
static inline CuhTail cuhMakeTail(int k) { CuhTail r; r.q = cuhMakeQuat(k); return r; }
static inline int cuhTailFirst(CuhTail t) { return (int)(t.q.v[0] + t.q.v[3]); }
