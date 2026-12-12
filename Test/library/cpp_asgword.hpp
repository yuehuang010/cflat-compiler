#pragma once
namespace cpp_asgword {
struct B { int v = 0; };
struct RefAssign { int v = 0; RefAssign& operator=(int& r) { v = r; r += 10; return *this; } };
struct RefAndB { int v = 0; RefAndB& operator=(int& r) { v = r; r += 10; return *this; } RefAndB& operator=(const B& b) { v = b.v; return *this; } };
struct ByValue { int v = 0; ByValue& operator=(int r) { v = r; return *this; } };
struct BC { int b = 0; BC(int x) : b(x) {} };
struct RefB { int v = 0; RefB& operator=(int& r) { v = r; return *this; } RefB& operator=(const BC& b) { v = b.b + 200; return *this; } };
struct NoAssign { int v = 0; };
inline int se(int x) { return x; }
}
