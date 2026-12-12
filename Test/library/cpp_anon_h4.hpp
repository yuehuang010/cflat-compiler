#pragma once
// AnonDistinctRec's only use here is a by-value member-function parameter.
namespace {
struct AnonDistinctRec { long long x; long long y; int z; };
}
namespace cppanonh4 {
struct User4 { int k; int use4(AnonDistinctRec w) { return (int)w.x + w.z + k; } };
}
