#pragma once
namespace cpp_asgword {
struct B { int v = 0; };
constexpr int Z0 = 0;
struct RefAssign { int v = 0; RefAssign& operator=(int& r) { v = r; r += 10; return *this; } };
struct RefAndB { int v = 0; RefAndB& operator=(int& r) { v = r; r += 10; return *this; } RefAndB& operator=(const B& b) { v = b.v; return *this; } };
struct ByValue { int v = 0; ByValue& operator=(int r) { v = r; return *this; } };
struct BC { int b = 0; BC(int x) : b(x) {} };
struct RefB { int v = 0; RefB& operator=(int& r) { v = r; return *this; } RefB& operator=(const BC& b) { v = b.b + 200; return *this; } };
struct NoAssign { int v = 0; };
struct CO { int v = 0; CO& operator=(const BC& b) { v = b.b + 200; return *this; } };
struct BYV { int v = 0; BYV& operator=(BC b) { v = b.b + 400; return *this; } };
struct ExB { int b = 0; explicit ExB(int x) : b(x) {} };
struct EXA { int v = 0; EXA& operator=(const ExB& b) { v = b.b + 300; return *this; } };
// nullptr into operator=(const C&) through a converting C(std::nullptr_t) / C(int*): clang 113 / 111.
struct BN { int b = 0; BN(decltype(nullptr)) : b(13) {} };
struct BPt { int b = 0; BPt(int* p) : b(p ? 1 : 11) {} };
struct HN { int v = 0; HN& operator=(const BN& b) { v = b.b + 100; return *this; } };
struct HP { int v = 0; HP& operator=(const BPt& b) { v = b.b + 100; return *this; } };
// A literal 0 is a null pointer constant: operator=(int*) 300, operator=(nullptr_t) 9, PZ(int*) 21.
struct PA { int v = 5; PA& operator=(int* p) { v = p ? 1 : 300; return *this; } };
struct NA { int v = 5; NA& operator=(decltype(nullptr)) { v = 9; return *this; } };
struct PZ { int b = 0; PZ() {} PZ(int* p) : b(p ? 1 : 21) {} };
// NULLASGN2 controls: integral zero ranks against pointer and nullptr_t candidates.
struct PL { int v = 5; PL& operator=(long) { v = 1; return *this; } PL& operator=(int*) { v = 2; return *this; } };
struct PI { int v = 5; PI& operator=(int) { v = 7; return *this; } PI& operator=(int*) { v = 8; return *this; } };
struct OA { int v = 0; OA& operator=(int x) { v = x * 10; return *this; } };
// NULLASGN3 r2: aggregate with int members, brace-elided zero elements (clang: a=0 b=0).
struct AsgPod { int a; int b; };
inline int se(int x) { return x; }
}
