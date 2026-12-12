#pragma once
// AnonDistinctRec's only use here is a by-value parameter: the record is never otherwise extracted.
namespace {
struct AnonDistinctRec { long long x; long long y; int z; };
}
namespace cppanonh3 {
inline int use3(AnonDistinctRec w) { return (int)w.x + w.z; }
}
