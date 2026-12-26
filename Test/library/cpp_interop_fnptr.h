#pragma once
#include <functional>
#include <cstddef>
#define CPPFN_ZERO 0
#define CPPFN_ZEROL 0L
#define CPPFN_NULL __null
namespace cppfnptr {
using Cb = int (*)(int);
typedef int (*CbAlias)(int);
using VoidCb = void (*)();
inline int plus_one(int x) { return x + 1; }
inline int callback_present(Cb f) { return f ? 1 : 0; }
inline int callback_call(CbAlias f, int x) { return f ? f(x) : -1; }
inline Cb callback_return() { return &plus_one; }
inline int void_callback(VoidCb f) { if (f) { f(); return 1; } return 0; }
struct Source {
    static int callback(int x) { return x + 40; }
};
struct Sink {
    Sink() = default;
    explicit Sink(Cb f) : value(f ? f(4) : -1) {}
    int member(Cb f) { return f ? 1 : 0; }
    int value;
};
struct FunctionSink {
    int value;
    explicit FunctionSink(std::function<int(int)> f) : value(f ? 1 : 0) {}
    FunctionSink(std::function<int(int)> f, int v) : value(f ? v : -v) {}
};
struct PointerSink {
    int value;
    explicit PointerSink(int* p) : value(p ? 1 : 0) {}
};
inline int inline_callback(int (*f)(int), int x) { return f ? f(x) : -1; }
inline int std_function_callback(std::function<int(int)> f, int x) { return f(x); }
inline int std_function_present(std::function<int(int)> f) { return f ? 1 : 0; }

inline int null_slot_pick(std::function<int(int)> f) { return f ? 71 : 72; }
inline int null_slot_pick(int (*f)(int)) { return f ? 81 : 82; }
inline int null_slot_pick(int value) { return 91; }
inline int null_slot_pick_data(std::function<int(int)> f) { return f ? 101 : 102; }
inline int null_slot_pick_data(int* p) { return p ? 111 : 112; }

inline int null_ctor_born = 0;
inline int null_ctor_died = 0;
inline int null_ctor_fn_pick = 0;
inline int null_ctor_int_pick = 0;
inline int null_ctor_copy_pick = 0;
inline int null_ctor_multi_fn_pick = 0;
inline int null_ctor_multi_int_pick = 0;

inline void reset_null_ctor_counts()
{
    null_ctor_born = null_ctor_died = null_ctor_fn_pick = null_ctor_int_pick = null_ctor_copy_pick = 0;
    null_ctor_multi_fn_pick = null_ctor_multi_int_pick = 0;
}

struct NullFunctionCtorProbe {
    int value;
    NullFunctionCtorProbe(std::function<int(int)> f, int bump = 3)
        : value((f ? 201 : 200) + bump) { ++null_ctor_born; ++null_ctor_fn_pick; }
    NullFunctionCtorProbe(int n) : value(300 + n) { ++null_ctor_born; ++null_ctor_int_pick; }
    NullFunctionCtorProbe(const NullFunctionCtorProbe& other) : value(other.value)
        { ++null_ctor_born; ++null_ctor_copy_pick; }
    ~NullFunctionCtorProbe() { ++null_ctor_died; }
};

struct NullFunctionMultiCtorProbe {
    int value;
    NullFunctionMultiCtorProbe(int tag, std::function<int(int)> f, int bump = 4)
        : value(tag * 100 + (f ? 10 : 0) + bump) { ++null_ctor_born; ++null_ctor_multi_fn_pick; }
    NullFunctionMultiCtorProbe(int tag, int n, int bump = 4)
        : value(tag * 100 + n + bump) { ++null_ctor_born; ++null_ctor_multi_int_pick; }
    ~NullFunctionMultiCtorProbe() { ++null_ctor_died; }
};
}

// FNZERO: the class's only converting ctor takes std::function; literal 0 is refused at it.
namespace fnzero {
struct G {
    int value;
    G(std::function<int(int)> f) : value(f ? f(1) : 0) {}
};
}

// BRACEVAL: `T{...}` as a value expression. The counters pin construction against clang.
namespace braceval {
inline int born = 0, copied = 0, moved = 0, died = 0;
inline void reset() { born = copied = moved = died = 0; }
inline int counts() { return born * 1000 + copied * 100 + moved * 10 + died; }
struct K {
    int v;
    K() : v(7) { ++born; }
    K(int a) : v(a) { ++born; }
    K(int a, int b) : v(a * 10 + b) { ++born; }
    K(const K& o) : v(o.v) { ++copied; }
    K(K&& o) noexcept : v(o.v) { ++moved; }
    ~K() { ++died; }
    int get() const { return v; }
};
inline int take(K k) { return k.v; }
inline int takeRef(const K& k) { return k.v + died * 100; }
struct Agg { int a; int b; };
template <class T> struct Box {
    T v;
    Box(T x) : v(x) { ++born; }
    ~Box() { ++died; }
    T get() const { return v; }
};
struct Pair { K a; K b; };
struct W { K k; W(K x) : k(static_cast<K&&>(x)) {} };
struct M {
    int v;
    M(int a) : v(a) { ++born; }
    M(const M&) = delete;
    M(M&& o) noexcept : v(o.v) { ++moved; }
    ~M() { ++died; }
};
struct MP { M a; };
struct MH { M m; MH(M x) : m(static_cast<M&&>(x)) {} };
enum class E { A = 1, B = 2 };
struct Ref { const K* p; Ref(const K& k) : p(&k) {} int get() const { return p->v + died * 100; } };
struct RA { const K& r; int get() const { return r.v + died * 100; } };
}
