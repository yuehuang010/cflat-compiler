// Fixture: counting classes and aggregates for designated braces into C++
// aggregates. Counters c/cp/mv/d = constructions (non-copy), copies, moves, destructions.
#pragma once
#include <cstdio>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace dbr {
inline int c = 0, cp = 0, mv = 0, d = 0;
inline void sh(const char* name)
{
    std::printf("%s c%d cp%d mv%d d%d live%d\n", name, c, cp, mv, d, c + cp + mv - d);
    c = cp = mv = d = 0;
}

inline void put3(int a, int b, int c) { std::printf("%d %d %d ", a, b, c); }
// Counts since the last call, encoded c*1000 + cp*100 + mv*10 + d, then cleared.
inline int drain() { const int r = c * 1000 + cp * 100 + mv * 10 + d; c = cp = mv = d = 0; return r; }

struct CntDC {
    int v;
    CntDC() : v(0) { ++c; }
    CntDC(int x) : v(x) { ++c; }
    CntDC(const CntDC& o) : v(o.v) { ++cp; }
    CntDC(CntDC&& o) noexcept : v(o.v) { ++mv; o.v = -2; }
    ~CntDC() { ++d; v = -1; }
};

struct CntND {
    int v;
    CntND(int x) : v(x) { ++c; }
    CntND(const CntND& o) : v(o.v) { ++cp; }
    CntND(CntND&& o) noexcept : v(o.v) { ++mv; o.v = -2; }
    ~CntND() { ++d; v = -1; }
};

struct [[clang::trivial_abi]] TrivT {
    int v;
    TrivT(int x) : v(x) { ++c; }
    TrivT(const TrivT& o) : v(o.v) { ++cp; }
    TrivT(TrivT&& o) noexcept : v(o.v) { ++mv; o.v = -2; }
    ~TrivT() { ++d; v = -1; }
};

// A virtual source of a class without a default constructor: VDer::n() overrides VBase::n().
struct VBase { virtual CntND n() { return CntND(2); } virtual ~VBase() = default; };
struct VDer : VBase { CntND n() override { return CntND(4); } };
inline VBase* mk_vder() { static VDer object; return &object; }

// Trivially copyable: designated braces keep CFlat's field-by-field stores.
struct Plain { char name[8]; int k = 5; };

inline std::string mk_SS() { return std::string("ab"); }
inline std::string mk_LS() { return std::string("a string long enough to live on the heap for sure"); }
inline std::vector<int> mk_VI() { return std::vector<int>{1, 2, 3}; }
inline std::unique_ptr<int> mk_UP() { return std::make_unique<int>(8); }
inline CntDC mk_CD() { return CntDC(7); }
inline CntND mk_CN() { return CntND(7); }
inline TrivT mk_TV() { return TrivT(7); }
inline int mk_PI() { return 7; }

struct FSS { std::string t; int k = 9; };
struct OSS { FSS i; int z = 4; };
struct PSS { OSS i; int w = 5; };
struct ASS { FSS a[2]; int z = 6; };
struct FLS { std::string t; int k = 9; };
struct OLS { FLS i; int z = 4; };
struct PLS { OLS i; int w = 5; };
struct ALS { FLS a[2]; int z = 6; };
struct FVI { std::vector<int> t; int k = 9; };
struct OVI { FVI i; int z = 4; };
struct PVI { OVI i; int w = 5; };
struct AVI { FVI a[2]; int z = 6; };
struct FUP { std::unique_ptr<int> t; int k = 9; };
struct OUP { FUP i; int z = 4; };
struct PUP { OUP i; int w = 5; };
struct AUP { FUP a[2]; int z = 6; };
struct FCD { CntDC t; int k = 9; };
struct OCD { FCD i; int z = 4; };
struct PCD { OCD i; int w = 5; };
struct ACD { FCD a[2]; int z = 6; };
struct FCN { CntND t; int k = 9; };
struct OCN { FCN i; int z = 4; };
struct PCN { OCN i; int w = 5; };
struct ACN { FCN a[2]; int z = 6; };
struct FTV { TrivT t; int k = 9; };
struct OTV { FTV i; int z = 4; };
struct PTV { OTV i; int w = 5; };
struct ATV { FTV a[2]; int z = 6; };
struct FPI { int t; int k = 9; };
struct OPI { FPI i; int z = 4; };
struct PPI { OPI i; int w = 5; };
struct API { FPI a[2]; int z = 6; };

// Non-class members beside a class: CFlat converts them, clang builds the object.
enum Hue { HueRed, HueGreen };
struct Mix { const char* s; char n[8]; int (*f)(int); int k = 5; CntDC t; };
struct MixBase { int a = 1; };
struct MixD : MixBase { int k = 2; CntDC t; };
struct MixU { union { int i; float f; } u; Hue h; CntDC t; };

// Unnamed-type members, rows of any rank, base members and a non-aggregate member class.
struct Unn { struct { CntDC t; int k = 4; } in1; struct { int k; CntDC t; } a[2]; int z = 1; };
struct Row { int k = 5; CntDC t; };
struct Rows { Row g[2][2]; Row h[1][1][2]; int z = 1; };
struct PodB { int a = 1; int b = 2; };
struct BaseB { PodB pd; int ar[3]; float fl[2]; };
struct DerB : BaseB { CntDC t; };
struct BaseS { std::string name = "dn"; int a = 1; };
struct DerS : BaseS { int k = 2; CntDC t; };
struct BaseK { const PodB kp; const int kk = 3; };
struct DerK : BaseK { CntDC t; };
struct BaseU { std::unique_ptr<int> up; std::string name = "dn"; };
struct DerU : BaseU { int k = 2; CntDC t; };
struct DerN : BaseU { CntND t; };
inline std::string mkLong() { return std::string("a text long enough to live on the heap, not inline"); }
struct BaseV { std::shared_ptr<CntDC> sp; };
struct DerV : BaseV { DerS in1; CntDC t; };
inline std::shared_ptr<CntDC> mkShared() { return std::make_shared<CntDC>(3); }
struct RowL { int k = 5; std::string s = mkLong(); CntDC t; };
struct DerL : BaseU { RowL r[2]; CntDC t; };
// CFlat has no closure type for this signature: only naming `f` is an error.
struct FnKeep { std::function<std::string(std::string)> f; DerS in1; CntDC t; int k = 1; };
struct ExpD { explicit ExpD(int x = 0) : v(x) {} int v; };
struct DerE : BaseU { ExpD e; int k = 5; };
struct NonAgg { NonAgg() : a(0) {} int a; int b = 2; };
struct HasNonAgg { NonAgg na; CntDC t; };
enum class Sc : unsigned char { A, B };
struct Conv { unsigned a : 3; unsigned b : 5; bool f = false; unsigned char u[3]; Sc sc = Sc::B;
    Sc scs[2]; Hue hs[2]; CntDC t; };
}  // namespace dbr
