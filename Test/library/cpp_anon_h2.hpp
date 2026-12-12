#pragma once
// Same spelling as cpp_anon_h1.hpp's record, different declaring header: refused.
namespace {
struct AnonDistinctRec { long long x; int y; };
}
namespace cppanonh2 {
inline AnonDistinctRec mk() { AnonDistinctRec w{}; w.x = 7; w.y = 16; return w; }
inline int byv(AnonDistinctRec w) { return (int)w.x + w.y; }
}
