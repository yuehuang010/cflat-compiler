#pragma once

#include <cstdint>
#include <functional>
#if defined(_MSC_VER)
#include <malloc.h>
#else
#include <alloca.h>
#endif

namespace cppot
{
    // trivial_abi with a user destructor: C++ returns it in a register, but a CFlat-side result of
    // a nontrivial class goes through an sret slot. Counts are pinned to clang++ -std=c++20.
    struct [[clang::trivial_abi]] Tri
    {
        static int copies;
        static int moves;
        static int dtors;
        static int live;
        int value;
        Tri(int v) : value(v) { ++live; }
        Tri(const Tri& other) : value(other.value) { ++copies; ++live; }
        Tri(Tri&& other) : value(other.value) { ++moves; ++live; }
        ~Tri() { ++dtors; --live; }
    };
    inline int Tri::copies = 0;
    inline int Tri::moves = 0;
    inline int Tri::dtors = 0;
    inline int Tri::live = 0;

    class TriBase
    {
    public:
        virtual ~TriBase() = default;
        virtual Tri give(Tri r) { return r; }
        virtual Tri make(int x) { return Tri(x); }
    };

    inline int call_tri_give(TriBase* value, int x) { return value->give(Tri(x)).value; }
    inline int call_tri_make(TriBase* value, int x) { return value->make(x).value; }
    inline void reset_tri() { Tri::copies = 0; Tri::moves = 0; Tri::dtors = 0; }
    inline int tri_copies() { return Tri::copies; }
    inline int tri_moves() { return Tri::moves; }
    inline int tri_dtors() { return Tri::dtors; }
    inline int tri_live() { return Tri::live; }
    // TRITEMP r2: by-value parameters of a register-passed class the callee destroys.
    inline int tri_counts() { return Tri::copies * 1000 + Tri::moves * 100 + Tri::dtors * 10 + Tri::live; }
    inline int tri_take(Tri t) { return t.value; }
    inline int tri_read(const Tri& t) { return t.value; }
    inline int tri_throw(int x) { throw x; }
    inline int tri_guard(void (*fn)()) { try { fn(); } catch (int) { return 1; } return 0; }
    inline std::function<int(Tri)> tri_take_fn() { return [](Tri t) { return t.value; }; }
    struct TriPair
    {
        Tri t;
        int k;
        TriPair(Tri a, int b) : t(static_cast<Tri&&>(a)), k(b) {}
    };
    struct [[clang::trivial_abi]] TriEmpty
    {
        static int copies;
        static int dtors;
        TriEmpty() {}
        TriEmpty(const TriEmpty&) { ++copies; }
        ~TriEmpty() { ++dtors; }
    };
    inline int TriEmpty::copies = 0;
    inline int TriEmpty::dtors = 0;
    inline int tri_take_empty(TriEmpty) { return 1; }
    inline int tri_empty_counts() { return TriEmpty::copies * 10 + TriEmpty::dtors; }
    struct [[clang::trivial_abi]] TriAsg
    {
        static int dtors;
        static int live;
        int value;
        TriAsg(int v) : value(v) { ++live; }
        TriAsg(const TriAsg& other) : value(other.value) { ++live; }
        TriAsg& operator=(const TriAsg& other) { value = other.value; return *this; }
        ~TriAsg() { ++dtors; --live; }
    };
    inline int TriAsg::dtors = 0;
    inline int TriAsg::live = 0;
    struct TriAsgMaker { TriAsg make(int x) { return TriAsg(x); } };
    inline int tri_asg_counts() { return TriAsg::dtors * 10 + TriAsg::live; }
    // Its copy constructor throws once the countdown reaches zero.
    struct [[clang::trivial_abi]] TriBomb
    {
        static int fuse;
        static int dtors;
        static int live;
        int value;
        TriBomb(int v) : value(v) { ++live; }
        TriBomb(const TriBomb& other) : value(other.value) { if (--fuse == 0) throw 1; ++live; }
        ~TriBomb() { ++dtors; --live; }
    };
    inline int TriBomb::fuse = 0;
    inline int TriBomb::dtors = 0;
    inline int TriBomb::live = 0;
    inline int tri_bomb_take(TriBomb a, int x, TriBomb b) { return a.value + x + b.value; }
    inline void tri_bomb_arm(int n) { TriBomb::fuse = n; }
    inline int tri_bomb_counts() { return TriBomb::dtors * 10 + TriBomb::live; }
    // CFlat lambdas of the same class handed to C++ as a function pointer or a std::function (CLOABI).
    // The C++ side calls them with clang's own convention for Tri.
    inline int tri_apply_fp(Tri (*f)(Tri), int x) { return f(Tri(x)).value; }
    inline int tri_apply_fp_int(Tri (*f)(int), int x) { return f(x).value; }
    inline int tri_apply_std(std::function<Tri(Tri)> f, int x) { return f(Tri(x)).value; }

    // Mixed signatures (CLOABI r2): a trivial_abi Tri next to an ordinary, non-trivial Plain class.
    // Tri is callee-destroyed (trivial_abi); Plain is caller-owned and passed by address.
    struct Plain
    {
        static int copies;
        static int dtors;
        static int live;
        int value;
        Plain(int v) : value(v) { ++live; }
        Plain(const Plain& other) : value(other.value) { ++copies; ++live; }
        ~Plain() { ++dtors; --live; }
    };
    inline int Plain::copies = 0;
    inline int Plain::dtors = 0;
    inline int Plain::live = 0;
    inline void reset_plain() { Plain::copies = 0; Plain::dtors = 0; }
    inline int plain_copies() { return Plain::copies; }
    inline int plain_dtors() { return Plain::dtors; }
    inline int plain_live() { return Plain::live; }
    inline int mixed_kn(int (*f)(Tri, Plain)) { return f(Tri(3), Plain(4)); }
    inline int mixed_nk(Tri (*f)(Plain)) { return f(Plain(5)).value; }
    inline int mixed_kk(Plain (*f)(Tri)) { return f(Tri(6)).value; }
    // CFlat calls this through a function value (CLOABI r2): Tri in a register, Plain by address.
    inline int mixed_cxx_kn(Tri k, Plain n) { return k.value * 10 + n.value; }
    inline int (*mixed_get_kn())(Tri, Plain) { return mixed_cxx_kn; }

    // alignas(32) with four doubles: the CFlat body's result temporary must carry the 32-byte
    // alignment, or the ctor, copy ctor and dtor see a misaligned this. The check reads the
    // address back through a volatile pointer so the compiler cannot fold it.
    inline int al32_bad = 0;
    struct alignas(32) [[clang::trivial_abi]] Al32
    {
        double a, b, c, d;
        Al32(int v) : a(v), b(1), c(2), d(3) { check(this); }
        Al32(const Al32& o) : a(o.a), b(o.b), c(o.c), d(o.d) { check(this); }
        ~Al32() { check(this); }
        int a_int() const { return static_cast<int>(a); }
        static void check(const void* p)
        {
            static const void* volatile q;
            q = p;
            if ((reinterpret_cast<uintptr_t>(q) & 31) != 0) ++al32_bad;
        }
    };
    class Al32Base
    {
    public:
        virtual ~Al32Base() = default;
        virtual Al32 make(int x) { return Al32(x); }
    };
    inline int call_al32_make(Al32Base* value, int x) { return value->make(x).a_int(); }
    inline void reset_al32() { al32_bad = 0; }

    // Stack sweep: each call allocates 16*n bytes first, so the caller's stack reaches every
    // 32-byte phase of the result slot, not just the one a single call happens to land on.
#if defined(_MSC_VER)
#define CPPOT_ALLOCA(n) _alloca(n)
#define CPPOT_NOINLINE __declspec(noinline)
#else
#define CPPOT_ALLOCA(n) alloca(n)
#define CPPOT_NOINLINE __attribute__((noinline))
#endif
    CPPOT_NOINLINE inline void al32_frame(Al32Base* value, int n)
    {
        volatile char* pad = static_cast<volatile char*>(CPPOT_ALLOCA(16 * n));
        pad[0] = 1;
        value->make(1);
    }
    inline int al32_sweep(Al32Base* value)
    {
        for (int n = 1; n < 9; ++n) al32_frame(value, n);
        return al32_bad;
    }
#undef CPPOT_ALLOCA
#undef CPPOT_NOINLINE
    inline int al32_misaligned() { return al32_bad; }

    // Empty trivial_abi class: C++ passes and returns it in no register; its ctor and dtor counts
    // are pinned to clang++ -std=c++20.
    struct [[clang::trivial_abi]] Empty
    {
        static int ctors;
        static int dtors;
        Empty(int) { ++ctors; }
        Empty(const Empty&) { ++ctors; }
        ~Empty() { ++dtors; }
        int get() const { return 7; }
    };
    inline int Empty::ctors = 0;
    inline int Empty::dtors = 0;

    class EmptyBase
    {
    public:
        virtual ~EmptyBase() = default;
        virtual Empty mk(int x) { return Empty(x); }
    };
    inline int call_empty_mk(EmptyBase* value, int x) { return value->mk(x).get(); }
    inline void reset_empty() { Empty::ctors = 0; Empty::dtors = 0; }
    inline int empty_ctors() { return Empty::ctors; }
    inline int empty_dtors() { return Empty::dtors; }

    // CLOABI r3: a counted trivial_abi class too large for registers (clang: hidden address).
    struct [[clang::trivial_abi]] Big3
    {
        static int live;
        long long a, b, c;
        Big3(int v) : a(v), b(1), c(2) { ++live; }
        Big3(const Big3& o) : a(o.a), b(o.b), c(o.c) { ++live; }
        ~Big3() { --live; }
        int sum() const { return static_cast<int>(a * 100 + b * 10 + c); }
    };
    inline int Big3::live = 0;
    inline int big3_live() { return Big3::live; }
    inline int big3_cap_param(std::function<int(Big3)> f) { return f(Big3(4)); }
    inline int big3_cap_result(std::function<Big3(int)> f) { return f(5).sum(); }
    // C++ function pointers CFlat calls through function<> and Lambda<> (CLOABI r3).
    inline Tri mixed_cxx_pair(Tri k, Plain n) { return Tri(k.value * 10 + n.value); }
    inline Tri (*mixed_get_pair())(Tri, Plain) { return mixed_cxx_pair; }
    inline int tri_cxx_value(Tri k) { return k.value + 1; }
    inline int (*tri_get_value())(Tri) { return tri_cxx_value; }
}
