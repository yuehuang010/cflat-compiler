#pragma once
// PRVARG: a by-value class prvalue beside a later call argument reaches a function template
// through a wrapper. Clang elides the prvalue into the template's parameter: no move, one dtor.
namespace prvarg {
inline int ctorCount_ = 0;
inline int copyCount_ = 0;
inline int moveCount_ = 0;
inline int dtorCount_ = 0;
inline int sideCount_ = 0;
inline void resetCounts() { ctorCount_ = copyCount_ = moveCount_ = dtorCount_ = sideCount_ = 0; }
inline int ctorCount() { return ctorCount_; }
inline int copyCount() { return copyCount_; }
inline int moveCount() { return moveCount_; }
inline int dtorCount() { return dtorCount_; }
inline int sideCount() { return sideCount_; }
inline int next_side() { return ++sideCount_; }
struct Ev {
    int value;
    Ev(int n) : value(n) { ++ctorCount_; }
    Ev(const Ev& other) : value(other.value) { ++copyCount_; }
    Ev(Ev&& other) : value(other.value) { ++moveCount_; }
    ~Ev() { ++dtorCount_; }
};
template<class T> int free_tmpl(T x, int y) { return x.value * 1000 + y; }
template<class T, class U> int pair_tmpl(T a, U b) { return a.value * 1000 + b.value; }
// Later arguments that convert at the call (narrowing, derived-to-base): the direct call converts
// them at the call site on a free template; member templates keep the wrapper.
template<class T> int narrow_long(T x, int y) { return y; }
template<class T> int narrow_double(T x, int y) { return y; }
template<class T> int narrow_short(T x, short y) { return y; }
template<class T> int narrow_char(T x, char y) { return y; }
template<class T> int narrow_float(T x, float y) { return (int)(y * 2); }
struct Tb { int b; Tb(int n) : b(n) {} };
struct Dt : Tb { Dt() : Tb(33) {} Dt(int n) : Tb(n) {} };
template<class T> int slice_by_value(T x, Tb b) { return b.b; }
template<class T> int slice_bare(T x, Tb b, int y) { return b.b * 10 + y; }
// DELMOVE: a class whose copy and move are deleted, or private, is built in the template's by-value
// parameter as clang does (guaranteed elision); a move-only class (deleted copy) is the control.
struct Del {
    int value;
    Del(int n) : value(n) { ++ctorCount_; }
    Del(const Del&) = delete;
    Del(Del&&) = delete;
    ~Del() { ++dtorCount_; }
};
struct Priv {
    int value;
    Priv(int n) : value(n) { ++ctorCount_; }
    ~Priv() { ++dtorCount_; }
private:
    Priv(const Priv&);
    Priv(Priv&&);
};
struct MoveOnlyPrv {
    int value;
    MoveOnlyPrv(int n) : value(n) { ++ctorCount_; }
    MoveOnlyPrv(const MoveOnlyPrv&) = delete;
    MoveOnlyPrv(MoveOnlyPrv&& other) : value(other.value) { ++moveCount_; }
    ~MoveOnlyPrv() { ++dtorCount_; }
};
template<class T> int one_tmpl(T x) { return x.value; }
// PRVARG3: a non-constant or class default, a literal bound to `U&&`, a name starting with
// `operator` and a later argument that converts keep the elision (clang: no move, one dtor).
template<class T> int def_scalar(T x, int y, int z = next_side()) { return x.value * 100 + y * 10 + z; }
template<class T> int def_class(T x, int y, Ev z = Ev(3)) { return x.value * 100 + y * 10 + z.value; }
template<class T, class U> int literal_fwd(T x, U&& u, int y) { return x.value * 100 + (int)sizeof(u) * 10 + y; }
template<class T> int operator_named(T x, int y) { return x.value * 10 + y; }
// The base is copied when the argument is initialized, before the default writes the source.
inline Dt* slice_target_ = nullptr;
inline void set_slice_target(Dt* target) { slice_target_ = target; }
inline int slice_bump() { slice_target_->b = 99; return 1; }
template<class T> int slice_default(T x, Tb b, int z = slice_bump()) { return b.b * 10 + z; }
// A function-pointer default: its helper spells the declarator type through an alias.
inline int twice(int n) { return 2 * n; }
inline int (*pick_twice())(int) { return &twice; }
template<class T> int fn_default(T x, int y, int (*z)(int) = pick_twice()) { return x.value * 100 + y * 10 + z(1); }
struct DelOwner { template<class T> int mem(T x, int y) { return x.value * 1000 + y; } };
struct DelBase { template<class T> int bmem(T x, int y) { return x.value * 1000 + y; } };
struct DelDerived : DelBase { };
}
