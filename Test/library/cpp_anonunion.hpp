#pragma once
// A C++ union with an unnamed struct member: a trivially copyable class clang copies bytewise.
union AuQuat { struct { float x, y, z, w; } q; float v[4]; };
union AuColor { struct { unsigned char r, g, b, a; } c; unsigned int v; };
union AuVec2 { struct { double x, y; } p; double v[2]; };
union AuMixed { struct { int i; float f; } s; long long v; };
struct AuHolder { AuQuat q; int k; };
typedef int (*AuQuatFn)(AuQuat);

inline AuQuat auMakeQuat(int k) { AuQuat r; r.q.x = (float)k; r.q.y = (float)(k + 1); r.q.z = (float)(k + 2); r.q.w = (float)(k + 3); return r; }
inline AuColor auMakeColor(int k) { AuColor r; r.c.r = (unsigned char)k; r.c.g = (unsigned char)(k + 1); r.c.b = (unsigned char)(k + 2); r.c.a = (unsigned char)(k + 3); return r; }
inline AuVec2 auMakeVec2(int k) { AuVec2 r; r.p.x = k + 0.5; r.p.y = k * 2.0; return r; }
inline int auColorSum(AuColor c) { return c.c.r + c.c.g + c.c.b + c.c.a; }
inline int auCallQuat(AuQuatFn f, AuQuat q) { return f(q); }
inline int auNine(int a, int b, int c, int d, int e, int f, int g, int h, AuQuat q) { return (int)q.v[2] * 10 + h; }

// Unnamed members C++ cannot assign as a whole.
struct AuNoAssign { struct { int k; const int c = 9; } q; };
struct AuRefMember { struct { int& r; int k; } q; };
inline AuNoAssign auMakeNoAssign(int k) { AuNoAssign r{{k}}; return r; }
inline int auRefTarget = 1;
inline AuRefMember auMakeRefMember(int k) { AuRefMember r{{auRefTarget, k}}; return r; }
