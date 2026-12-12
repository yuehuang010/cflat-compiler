#pragma once
// File-scope anonymous namespace: the record's cflat name carries no header namespace.
namespace {
struct AnonDistinctRec { int a; int b; int c; };
}
namespace cppanonh1 {
inline AnonDistinctRec mk() { AnonDistinctRec w{}; w.a = 1; w.b = 2; w.c = 20; return w; }
inline int byv(AnonDistinctRec w) { return w.a + w.b + w.c; }
}
