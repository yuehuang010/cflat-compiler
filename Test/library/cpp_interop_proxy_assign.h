#pragma once

namespace cpppa {
inline int proxy_slots[4] = {};
inline int proxy_dtor_count = 0;

struct AssignProxy {
    int* slot;
    AssignProxy(int* p) : slot(p) {}
    ~AssignProxy() { proxy_dtor_count++; }
    AssignProxy& operator=(int value) { *slot = value; return *this; }
    operator int() const { return *slot; }
};
struct AssignBox {
    AssignProxy operator[](int index) { return AssignProxy(&proxy_slots[index]); }
};

struct VoidProxy {
    int* slot;
    VoidProxy(int* p) : slot(p) {}
    void operator=(int value) { *slot = value; }
    operator int() const { return *slot; }
};
struct VoidBox {
    VoidProxy operator[](int index) { return VoidProxy(&proxy_slots[index]); }
};

struct CompoundProxy {
    int* slot;
    CompoundProxy(int* p) : slot(p) {}
    void operator|=(int value) { *slot |= value; }
    operator int() const { return *slot; }
};
struct CompoundBox {
    CompoundProxy operator[](int index) { return CompoundProxy(&proxy_slots[index]); }
};

struct TemplateAssignProxy {
    int* slot;
    TemplateAssignProxy(int* p) : slot(p) {}
    template <typename T> void operator=(T value) { *slot = (int)value; }
    operator int() const { return *slot; }
};
struct TemplateAssignBox {
    TemplateAssignProxy operator[](int index) { return TemplateAssignProxy(&proxy_slots[index]); }
};

struct ImplicitProxy { int value = 0; ~ImplicitProxy() {} };
struct ImplicitBox {
    ImplicitProxy operator[](int) { return {}; }
};

struct AmbiguousProxy {
    int value;
    AmbiguousProxy(int x) : value(x) {}
    operator int() const { return value; }
    operator long() const { return value; }
};
struct AmbiguousBox {
    AmbiguousProxy operator[](int index) { return AmbiguousProxy(index); }
};

struct MemberEqProxy {
    int value;
    operator bool() const { return value != 0; }
    bool operator==(bool rhs) const { return (value != 0) == rhs; }
};
struct MemberEqBox {
    MemberEqProxy operator[](int index) { return {index}; }
};

struct ConvertProxy {
    int value;
    operator bool() const { return value != 0; }
};
struct ConvertBox {
    ConvertProxy operator[](int index) { return {index}; }
};

struct BoolOnlyProxy {
    int value;
    operator bool() const { return value != 0; }
};
struct BoolOnlyBox {
    BoolOnlyProxy operator[](int index) { return {index}; }
};

struct IntOnlyProxy {
    int value;
    operator int() const { return value; }
};
struct IntOnlyBox {
    IntOnlyProxy operator[](int index) { return {index}; }
};

inline int proxy_int_slots[4] = {};
struct ProxyInt {
    int* slot;
    ProxyInt(int* p) : slot(p) {}
    ProxyInt& operator=(int value) { *slot = value; return *this; }
    operator int() const { return *slot; }
};
struct ProxyIntBox {
    ProxyInt operator[](int index) { return ProxyInt(&proxy_int_slots[index]); }
};

struct FreeEqProxy {
    int value;
    operator bool() const { return value != 0; }
};
inline bool operator==(FreeEqProxy lhs, bool rhs) { return (bool)lhs == rhs; }
struct FreeEqBox {
    FreeEqProxy operator[](int index) { return {index}; }
};
// --- Per-argument overload ranking ([over.match.best]): every argument's conversion sequence is
// compared on its own; better at one argument and worse at another is ambiguous.
struct RankP { int v; RankP() : v(1) {} operator int() const { return 5; } };
struct RankB { int v; RankB() : v(1) {} operator int() const { return 0; } operator bool() const { return true; } };
inline int rank_mix(int a, double b) { return 1; }
inline int rank_mix(const RankP& a, float b) { return 2; }
inline int rank_mxi(int a, int b) { return 80; }
inline int rank_mxi(const RankP& a, long b) { return 81; }
inline int rank_mxf(int a, float b) { return 82; }
inline int rank_mxf(const RankP& a, double b) { return 83; }
inline int rank_euf(int a, float b) { return 7; }
inline int rank_euf(int a, double b) { return 8; }
inline int rank_euf2(int a, double b) { return 8; }
inline int rank_euf2(int a, float b) { return 7; }
inline int rank_fd(double x) { return 10; }
inline int rank_fd(float x) { return 11; }
inline int rank_hl(long x) { return 30; }
inline int rank_hl(double x) { return 31; }
inline int rank_sx(float a, long b) { return 92; }
inline int rank_sx(double a, int b) { return 93; }
inline int rank_amb(double x) { return 40; }
inline int rank_amb(char x) { return 41; }
// C++ picks rank_k(double, int) for (int, int); CFlat accepts int -> double at a call too (ruling 2026-10-09).
inline int rank_k(long a, long b) { return 50; }
inline int rank_k(double a, int b) { return 51; }
// Member forms: the implicit object parameter is ranked like any other argument.
struct RankM {
    int bf(bool b) { return 1; }
    int bf(int i) { return 2; }
    int e(int a, float b) { return 3; }
    int e(int a, double b) { return 4; }
    int d(double x) { return 5; }
    int d(float x) { return 6; }
    int g(int a, double b) { return 7; }
    int g(long a, float b) { return 8; }
};
// Same-rank [over.ics.rank] tie-breakers: qualification and reference cv (3.2.5 / 3.2.6),
// derived-to-base distance and base over void* (4.4), the implicit object parameter; and the
// cells clang calls ambiguous because nothing tells the candidates apart.
struct RkW { int v; RkW() : v(1) {} };
struct RkBase { int b; RkBase() : b(1) {} };
struct RkMid : RkBase { int m; RkMid() : m(2) {} };
struct RkBottom : RkMid { int t; RkBottom() : t(3) {} };
inline int rk_qp(int* p) { return 31; }
inline int rk_qp(const int* p) { return 32; }
inline int rk_pv(void* p) { return 95; }
inline int rk_pv(const RkW* p) { return 96; }
inline int rk_bv(RkBase* p) { return 97; }
inline int rk_bv(void* p) { return 98; }
inline int rk_ul(unsigned x) { return 1; }
inline int rk_ul(long x) { return 2; }
inline int rk_wc(RkW& a, const RkW& b) { return 13; }
inline int rk_wc(const RkW& a, RkW& b) { return 14; }
inline int rk_dx(RkBase* a, RkMid* b) { return 25; }
inline int rk_dx(RkMid* a, RkBase* b) { return 26; }
inline int rk_qc(int* a, const int* b) { return 33; }
inline int rk_qc(const int* a, int* b) { return 34; }
inline int rk_qn(RkW* p) { return 35; }
inline int rk_qn(const RkW* p) { return 36; }
inline int rk_us(long x) { return 41; }
inline int rk_us(double x) { return 42; }
inline int rk_dflt(int, int = 0) { return 81; }
inline int rk_dflt(int, int = 0, int = 0) { return 82; }
struct RkObj {
    int f(int x) const { return 51; }
    int f(long x) { return 52; }
};
struct RkHB {
    int h(unsigned x) { return 61; }
    int h(long x) { return 62; }
};
struct RkHD : RkHB { int own; RkHD() : own(0) {} };
struct RkTgt;
struct RkSrc { int v; RkSrc() : v(0) {} operator RkTgt() const; };
struct RkTgt { int t; RkTgt() : t(0) {} RkTgt(const RkSrc&) : t(1) {} };
inline RkSrc::operator RkTgt() const { return {}; }
inline int rk_conv(RkTgt t) { return 71 + t.t; }
inline int rk_conv_ref(const RkTgt& t) { return 73 + t.t; }
// Qualification on conversion sequences: T* -> void* vs T* -> const void*, and derived-to-base
// into Base* / const Base* or Base& / const Base&; the less qualified target wins (3.2.5 / 3.2.6).
inline int rk_vp(void* p) { return 21; }
inline int rk_vp(const void* p) { return 22; }
inline int rk_bc(RkBase* p) { return 50; }
inline int rk_bc(const RkBase* p) { return 51; }
inline int rk_br(RkBase& b) { return 52; }
inline int rk_br(const RkBase& b) { return 53; }
// Remaining pick cells: string literal, unscoped enum promotion, member name hiding, template
// vs non-template, non-const conversion operator vs const-reference converting constructor.
inline int rk_cc(char* p) { return 5; }
inline int rk_cc(const char* p) { return 6; }
// c05a: typed null operand of a free operator keeps its pointee const (clang 41 / 42).
struct RkNull {};
inline int operator==(const RkNull&, int*) { return 41; }
inline int operator==(const RkNull&, const int*) { return 42; }
// c05b: C++ const pointees, const fields and const results at CFlat use sites (clang verdicts in legs).
struct C5bIn { int x = 1; };
struct C5bOut { C5bIn in; int y = 2; };
inline const C5bOut* c5b_outp() { static C5bOut o; return &o; }
struct C5bObj { int v = 3; };
struct C5bHolder { C5bObj o; const C5bObj* p = &o; const C5bObj*& cpr() { return p; } };
struct C5bLeaf { int x; const int k; };
struct C5bPtr { mutable const C5bLeaf* p; };
inline const C5bLeaf c5bOther{8, 9};
inline const C5bLeaf c5bOther2{10, 11};
inline const C5bPtr c5bPtr{&c5bOther};
struct C5bH { const int ci = 4; int mi = 5; };
inline C5bH* c5b_ph() { static C5bH h; return &h; }
struct C5bR
{
    inline static C5bObj mutableObj{3};
    inline static C5bObj secondObj{7};
    inline static C5bObj* mutableP = &mutableObj;
    inline static const C5bObj* p = &mutableObj;
    inline static const C5bObj* const q = &mutableObj;
    inline static const C5bHolder constHolder{};
    int v = 1;
    int which() { return 1; }
    int which() const { return 2; }
    int set(int x) { v = x; return 1; }
    int get() const { return v; }
};
inline C5bR* c5b_mr() { static C5bR r; return &r; }
inline const C5bR* c5b_cr() { static C5bR r; return &r; }
inline const C5bR c5bConstR{};
inline const C5bR c5bConstRs[2]{};
inline const C5bOut c5bConstOut{};
inline int c5b_pick(C5bR*) { return 1; }
inline int c5b_pick(const C5bR*) { return 2; }
inline int c5b_taker(C5bR* r) { return 1; }
inline int c5b_take(int* p) { return 1; }
inline const int* c5b_cptr() { static int v = 7; return &v; }
inline const char* c5b_cname() { static char b[4] = "ab"; return b; }
struct C5bQ { int k = 0; };
inline int operator==(const C5bQ&, C5bR*) { return 7; }
inline int operator==(const C5bQ&, const C5bR*) { return 8; }
struct C5bMH { C5bObj* p; };
inline C5bObj c5bMObj;
inline const C5bMH c5bMH{&c5bMObj};
inline const C5bMH* c5b_mh() { return &c5bMH; }
inline C5bObj* c5bRp = &c5bMObj;
inline C5bObj* const* c5b_pcp() { return &c5bRp; }
struct C5bPcp { C5bObj* const* p = &c5bRp; };
inline int c5b_pk(C5bObj*) { return 1; }
inline int c5b_pk(const C5bObj*) { return 2; }
inline C5bR c5bIndirectR{};
inline C5bR& c5b_mutref() { return c5bIndirectR; }
inline const C5bR& c5b_constref() { return c5bIndirectR; }
inline C5bR& (*c5b_mutref_fn())() { return &c5b_mutref; }
inline const C5bR& (*c5b_constref_fn())() { return &c5b_constref; }
inline const C5bR* c5b_constptr() { return &c5bIndirectR; }
inline const C5bR* (*c5b_constptr_fn())() { return &c5b_constptr; }
enum RkE { RK_EA, RK_EB };
enum RkSmall : unsigned char { RK_SA };
inline int rk_en(int x) { return 9; }
inline int rk_en(long x) { return 10; }
inline int rk_sm(unsigned char x) { return 11; }
inline int rk_sm(int x) { return 12; }
struct RkHideBase { int f(int) { return 60; } int f(double) { return 61; } int g(int) { return 62; } };
struct RkHide : RkHideBase { int f(long) { return 63; } };
struct RkHideMore : RkHide { int h() { return 64; } };
struct RkUsing : RkHideBase { using RkHideBase::f; int f(long) { return 65; } };
template <typename T> inline int rk_tp(T x) { return 70; }
inline int rk_tp(long x) { return 71; }
template <typename T> inline int rk_tn(T x) { return 72; }
inline int rk_tn(int x) { return 73; }
struct RkSource;
struct RkTarget { int k; RkTarget() : k(0) {} RkTarget(const RkSource&) : k(74) {} };
struct RkSource { int s; RkSource() : s(0) {} operator RkTarget() { RkTarget t; t.k = 75; return t; } };
inline int rk_take(RkTarget t) { return t.k; }

// Subscript overload ranking: operator[] candidates are ranked per argument like any member call,
// never picked by declaration order. Value legs 31760-31769 in Test/test_cpp_interop.cb, the
// ambiguous shapes in Test/errors/err_cpp_overload_ambiguous_per_arg.cb.
enum SubE { SubE3 = 3 };
enum class SubS { A = 3 };
struct SubConv { int v; operator int() const { return v; } };
struct SubIL { int operator[](int) { return 1; } int operator[](long) { return 2; } };
struct SubLI { int operator[](long) { return 2; } int operator[](int) { return 1; } };
struct SubIU { int operator[](int) { return 1; } int operator[](unsigned) { return 3; } };
struct SubSZ { int operator[](unsigned long) { return 4; } };
struct SubSL { int operator[](short) { return 9; } int operator[](long) { return 2; } };
struct SubCL { int operator[](int) const { return 7; } int operator[](long) { return 8; } };
struct SubLC { int operator[](long) { return 8; } int operator[](int) const { return 7; } };
struct SubDIL : SubIL {};
struct SubDLI : SubLI {};
}

// T434: a global-namespace function template, named as a value from CFlat.
template <class T> T proxy_twice_tpl(T x) { return x * 2; }

// --- Prvalue destinations: clang copy-assigns a temporary (implicit or user operator=) and binds
// `&&`-qualified operator=; an `&`-qualified operator= on a prvalue is refused.
namespace cpppv {
struct Triv { int v = 1; };
inline Triv mkTriv() { return Triv(); }
struct RQ2 {
    int v = 0;
    RQ2& operator=(const RQ2& o) && { v = o.v + 100; return *this; }
};
inline RQ2 mkRQ2() { return RQ2(); }
struct RQA {
    int v = 0;
    RQA& operator=(const RQA& o) & { v = o.v + 100; return *this; }
};
inline RQA mkRQA() { return RQA(); }
}
namespace cpppv {
// A `&&` copy operator= with a deleted `&&` move operator=: clang selects the deleted one for a prvalue.
struct RD {
    int v = 0;
    RD() = default;
    RD(const RD&) = default;
    RD& operator=(const RD& o) && { v = o.v + 100; return *this; }
    RD& operator=(RD&&) && = delete;
};
inline RD mkRD() { return RD(); }
// Mixed qualifiers: a `&&` copy operator= viable for a prvalue beside a `&` move operator=.
struct MX {
    int v = 0;
    MX& operator=(const MX& o) && { v = o.v + 100; return *this; }
    MX& operator=(MX&& o) & { v = o.v + 200; return *this; }
};
inline MX mkMX() { return MX(); }
}
namespace cpppv {
// A `&`-qualified copy operator= beside an unqualified move operator=.
struct MQ {
    int v = 0;
    MQ() = default;
    MQ(const MQ&) = default;
    MQ& operator=(const MQ& o) & { v = o.v + 100; return *this; }
    MQ& operator=(MQ&& o) { v = o.v + 200; return *this; }
};
inline MQ mkMQ() { return MQ(); }
}
