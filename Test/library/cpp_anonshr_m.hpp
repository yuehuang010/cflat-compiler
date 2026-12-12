#pragma once
namespace { inline int asMac() { return ASV; } inline int asCnt() { static int c = 0; return ++c; } }
namespace {
constexpr int AsKC = ASV;
inline int asUseKC() { return AsKC + 1; }
struct AsMth { int v() { return ASV; } int inc() { static int c = 0; return ++c; } };
inline int asUseMth() { AsMth m; return m.v(); }
inline int asUseMthState() { AsMth m; return m.inc(); }
struct AsCtor { int k; AsCtor() : k(ASV) {} };
inline int asUseCtor() { return AsCtor().k; }
}
namespace {
struct AsL { char b[ASV]; };
inline int asSz() { return (int)sizeof(AsL); }
inline int asAl() { return (int)alignof(AsL) + (int)sizeof(AsL[2]); }
template<class T> int asTt(T) { return ASV; }
inline int asUseTt() { return asTt(1); }
}
namespace {
template<class T> int asTv(T x) { return (int)x + ASV; }
template<class T> int asTcnt(T) { static int c = 0; return ++c; }
}
