#pragma once

#include "cpp_interop_twin.h"

namespace cpptw
{
    inline int take(Twin value) { return value.value(); }
    inline int take2(Twin first, Twin second) { return first.value() + second.value(); }
    inline int t = 30;
    inline int nested_global() { return t; }
    inline int packed_counts() { return copy_count() * 100 + move_count() * 10 + dtor_count(); }
}

// T418: `c ? default : local` arguments where the local's class differs from the parameter's,
// and reference parameters whose `?:` is a prvalue in C++ (a copy, or the T&& overload).
namespace t418
{
    inline int* counts() { static int c[5] = { 0, 0, 0, 0, 0 }; return c; }
    inline void reset() { for (int i = 0; i < 5; ++i) counts()[i] = 0; }
    // ctor, copy, move, dtor, live allocations, packed one decimal digit each.
    inline int stats()
    {
        int* c = counts();
        return c[0] * 10000 + c[1] * 1000 + c[2] * 100 + c[3] * 10 + c[4];
    }
    struct Val
    {
        int* p;
        Val() : p(new int(0)) { ++counts()[0]; ++counts()[4]; }
        explicit Val(int n) : p(new int(n)) { ++counts()[0]; ++counts()[4]; }
        Val(const Val& o) : p(new int(*o.p)) { ++counts()[1]; ++counts()[4]; }
        Val(Val&& o) noexcept : p(o.p) { o.p = nullptr; ++counts()[2]; }
        ~Val() { if (p != nullptr) --counts()[4]; delete p; ++counts()[3]; }
        int value() const { return p != nullptr ? *p : -1; }
    };
    // Converts to Val through a user conversion operator (a different class arm).
    struct Conv
    {
        int field;
        Conv() : field(4) {}
        Conv(const Conv& o) : field(o.field) {}
        ~Conv() {}
        operator Val() const { return Val(field); }
    };
    inline int take_conv(Val v) { return v.value(); }
    inline int tref(const Val& v) { return 20 + v.value(); }
    // Copy from a const lvalue must pick CV(const CV&) (+200), never CV(CV&) (+100).
    struct CV
    {
        int n;
        CV() : n(0) {}
        explicit CV(int a) : n(a) {}
        CV(CV& a) : n(a.n + 100) {}
        CV(const CV& a) : n(a.n + 200) {}
        ~CV() {}
    };
    struct Host
    {
        int member(const Val& v) { return 30 + v.value(); }
        int rr(Val&& v) { return 100 + v.value(); }
        int rr(const Val& v) { return 200 + v.value(); }
        int later(Val v, int b) { return v.value() * 100 + b; }
        int same(Val a, Val b) { return a.value() * 100 + b.value(); }
        // The middle slot's overloads disagree, so no `?:` argument of a call defers.
        int take3(Val a, Val b, Val c) { return a.value() * 100 + b.value() * 10 + c.value(); }
        int take3(Val a, int b, Val c) { return 900 + b; }
        // A non-template beside a member template: clang picks the non-template.
        int pick(Val a) { return 10 + a.value(); }
        template <class T> int pick(T a) { return 20 + a.value(); }
        int pick2(Val a, Val b) { return 10 + a.value() * 10 + b.value(); }
        template <class T> int pick2(T a, int b) { return 20 + a.value(); }
        int cvmember(CV a) { return a.n; }
    };
    inline int mutate(Val& v) { *v.p = 9; return 2; }
    // A condition whose operator bool writes an earlier argument's local.
    inline Val* aimed = nullptr;
    inline void aim(Val& v) { aimed = &v; }
    inline Val globalValue = Val(7);
    inline Val namedGlobal = Val(7);
    inline Val* globalValuePointer() { return &globalValue; }
    struct Flag
    {
        Flag() {}
        Flag(const Flag&) {}
        ~Flag() {}
        operator bool() const { *aimed->p = 9; return false; }
    };
}

namespace t420field
{
    struct Wrap { cpptw::Twin tw; };
    namespace
    {
        inline int take(cpptw::Twin value) { return value.value(); }
    }
}

namespace t420move
{
    namespace
    {
        inline int take(cpptw::Twin value) { return value.value(); }
    }
}

namespace t420look
{
    namespace
    {
        inline int take(cpptw::Twin value) { return value.value(); }
    }
    inline int take(cpptw::Twin value) { return value.value(); }
    struct Look
    {
        int field;
        Look() : field(4) {}
        Look(const Look& other) : field(other.field) {}
        ~Look() {}
        operator cpptw::Twin() const { return cpptw::Twin(field); }
    };
}

namespace t420r2self
{
    struct L2
    {
        int field;
        L2() : field(4) {}
        L2(const L2& other) : field(other.field) {}
        ~L2() {}
        operator cpptw::Twin() const { return cpptw::Twin(field); }
    };
    namespace
    {
        inline int take(L2 value) { return 100 + value.field; }
    }
}

namespace t420r2overload
{
    struct L2
    {
        int field;
        L2() : field(4) {}
        L2(const L2& other) : field(other.field) {}
        ~L2() {}
        operator cpptw::Twin() const { return cpptw::Twin(field); }
    };
    namespace
    {
        inline int take(L2 value) { return 100 + value.field; }
        inline int take(cpptw::Twin value) { return 200 + value.value(); }
    }
}

namespace t461cv
{
    struct CV
    {
        int value;
        explicit CV(int n) : value(n) {}
        CV(CV& other) : value(other.value + 100) {}
        CV(const CV& other) : value(other.value + 200) {}
        ~CV() {}
    };
    inline int take(CV value) { return value.value; }
    template<class T> inline int template_take(T value) { return value.value; }
    struct Host { int member_take(CV value) { return value.value; } };
    struct Sink
    {
        int result;
        Sink(CV value) : result(value.value) {}
    };
    struct Box
    {
        CV item;
        explicit Box(int n) : item(n) {}
    };
    inline const CV& const_ref(const CV& value) { return value; }

    struct OnlyConst
    {
        int value;
        explicit OnlyConst(int n) : value(n) {}
        OnlyConst(const OnlyConst& other) : value(other.value + 200) {}
        ~OnlyConst() {}
    };
    inline int take_only_const(OnlyConst value) { return value.value; }
    struct OnlyConstHost { int member_take(OnlyConst value) { return value.value; } };
    struct OnlyConstSink
    {
        int result;
        OnlyConstSink(OnlyConst value) : result(value.value) {}
    };

    struct OnlyNonConst
    {
        int value;
        explicit OnlyNonConst(int n) : value(n) {}
        OnlyNonConst(OnlyNonConst& other) : value(other.value + 100) {}
        ~OnlyNonConst() {}
    };
    inline int take_only_nonconst(OnlyNonConst value) { return value.value; }
    struct OnlyNonConstHost { int member_take(OnlyNonConst value) { return value.value; } };
    struct OnlyNonConstSink
    {
        int result;
        OnlyNonConstSink(OnlyNonConst value) : result(value.value) {}
    };
}

namespace t461r2
{
    struct TemplateCtor
    {
        int value;
        explicit TemplateCtor(int n) : value(n) {}
        TemplateCtor(TemplateCtor& other) : value(other.value + 100) {}
        template<class U> TemplateCtor(const U& other) : value(other.value + 50) {}
        ~TemplateCtor() {}
    };
    inline int take_template(TemplateCtor value) { return value.value; }
}

// T518: anonymous-namespace functions are not bound up front, so calls go through generated
// wrappers whose parameter types are unknown before the first call.
namespace t518
{
    namespace
    {
        inline int take(cpptw::Twin value) { return value.value(); }
        inline int take2(cpptw::Twin first, cpptw::Twin second)
        { return first.value() + second.value(); }
        inline int f1(cpptw::Twin first, cpptw::Twin second)
        { return first.value() * 10 + second.value(); }
        inline int f2(cpptw::Twin first, int second)
        { return first.value() * 10 + second; }
        inline int f3(cpptw::Twin first, const cpptw::Twin& second)
        { return first.value() * 10 + second.value(); }
        inline int f5(cpptw::Twin first, cpptw::Twin second)
        { return first.value() * 10 + second.value(); }
        inline int g1(int first, int second) { return first * 10 + second; }
        inline int h3(int first) { return first; }
        inline int h3(long first, int second) { return (int)first * 10 + second; }
        template <class T> inline int tf(T first, int second) { return (int)first * 10 + second; }
        inline int ambiguous(cpptw::Twin first, int second = 3)
        { return first.value() + second; }
        inline int ambiguous(cpptw::Twin first, double second = 4.0)
        { return first.value() + (int)second; }
        inline int later(t418::Val v, int b) { return v.value() * 100 + b; }
        inline int laterRefuse(t418::Val v, int b, int ignored = t418::stats())
        { return v.value() * 100 + b; }
        inline int lref(const t418::Val& v, int b) { return v.value() * 100 + b; }
        // Review families: overloads, templates and default arguments decide by the SELECTED callee.
        inline int mixed(t418::Val x, double n) { return 1000 + x.value() * 100 + (int)n; }
        inline int mixed(const t418::Val& x, int n) { return 2000 + x.value() * 100 + n; }
        inline int over(t418::Val x, int n) { return 1000 + x.value() * 100 + n; }
        inline int over(t418::Val x, double n) { return 2000 + x.value() * 100 + (int)n; }
        template <class T> int templ(T x, int n) { return 1000 + x.value() * 100 + n; }
        inline int defargs(t418::Val x, int n, int z = 0) { return 1000 + x.value() * 100 + n + z; }
        template <class T> int guardtmpl(t418::Val x, T n) { return 1000 + x.value() * 100 + n; }
        inline int guarddef(t418::Val x, int n = 2) { return 1000 + x.value() * 100 + n; }
        // A default argument that is not a constant: the by-address call cannot supply it.
        inline int dyndef(t418::Val x, int n, int z = t418::stats()) { return 1000 + x.value() * 100 + n + z; }
    }
    // A trivially copyable class is snapshot at its argument; a non-trivial one into a by-value
    // parameter is copy-constructed there and the callee called by address; references need no copy.
    struct Pod { int n; };
    inline int mutpod(Pod& p) { p.n = 9; return 2; }
    struct NC { int n; explicit NC(int a) : n(a) {} NC(const NC&) = delete; ~NC() {} };
    inline int mutnc(NC& x) { x.n = 9; return 2; }
    struct Inc
    {
        int n;
        explicit Inc(int a) : n(a) {}
        Inc(const Inc& x) : n(x.n + 1) {}
        ~Inc() {}
        int get() const { return 2; }
        int bump() { n = 9; return 2; }
    };
    inline int readinc(const Inc&) { return 2; }
    inline int incptr(Inc* x) { x->n = 9; return 2; }
    inline int inccast(const Inc& x) { const_cast<Inc&>(x).n = 9; return 2; }
    struct Mu
    {
        mutable int n;
        explicit Mu(int a) : n(a) {}
        Mu(const Mu& x) : n(x.n) {}
        ~Mu() {}
        int poke() const { n = 9; return 2; }
    };
    struct Arm { int n; Arm() : n(4) {} explicit Arm(int a) : n(a) {} Arm(const Arm& x) : n(x.n) {} ~Arm() {} };
    struct Target
    {
        int n;
        Target() : n(10) {}
        template <class T> Target(const T&) : n(20) {}
        Target(const Target& x) : n(x.n) {}
        ~Target() {}
    };
    namespace
    {
        inline int pod(Pod x, int n) { return 1000 + x.n * 100 + n; }
        inline int pod(Pod x, double n) { return 2000 + x.n * 100 + (int)n; }
        template <class T> int podtmpl(T x, int n) { return 1000 + x.n * 100 + n; }
        inline int poddef(Pod x, int n, int z = 0) { return 1000 + x.n * 100 + n + z; }
        inline int podref(const Pod& x, int n) { return 2000 + x.n * 100 + n; }
        inline int ncref(const NC& x, int b) { return 2000 + x.n * 100 + b; }
        inline int inctake(Inc x, int b) { return 1000 + x.n * 100 + b; }
        inline int incpeek(const Inc& x) { return x.n - 5; }
        inline int incbump(Inc& x) { x.n = 9; return 2; }
        inline int convert(Target x, int b) { return 1000 + x.n * 100 + b; }
        inline int mutake(Mu x, int b) { return 1000 + x.n * 100 + b; }
        // The by-address call names clang's selected specialization, explicit arguments included.
        inline int pick(Inc x, int b) { return 1000 + x.n * 100 + b; }
        template <class T> int pick(T x, int b) { return 2000 + x.n * 100 + b; }
        template <class T> int unusedt(Inc x, int b) { return 3000 + x.n * 100 + b; }
        // Specialization arguments naming anonymous-namespace entities (spelled source-valid).
        struct Tag { static constexpr int v = 3; };
        inline int tagTarget = 4;
        template <class T = Tag> int tagged(Inc x, int b) { return 2000 + T::v + x.n * 100 + b; }
        template <int* P = &tagTarget> int tagptr(Inc x, int b) { return 3000 + *P + x.n * 100 + b; }
    }
    // A callee-destroyed parameter passed in registers ([[clang::trivial_abi]], 8 and 16 bytes).
    inline int taCopies = 0, taDeaths = 0;
    inline void tareset() { taCopies = 0; taDeaths = 0; }
    inline int tastate() { return taCopies * 10 + taDeaths; }
    struct [[clang::trivial_abi]] Ta8
    {
        long long n;
        Ta8() : n(7) {}
        Ta8(const Ta8& x) : n(x.n) { ++taCopies; }
        ~Ta8() { ++taDeaths; }
    };
    struct [[clang::trivial_abi]] Ta16
    {
        long long n, m;
        Ta16() : n(7), m(0) {}
        Ta16(const Ta16& x) : n(x.n), m(x.m) { ++taCopies; }
        ~Ta16() { ++taDeaths; }
    };
    inline int tamut8(Ta8& x) { x.n = 9; return 2; }
    inline int tamut16(Ta16& x) { x.n = 9; return 2; }
    namespace
    {
        inline int tatake8(Ta8 x, int b) { return 1000 + (int)x.n * 100 + b; }
        inline int tatake16(Ta16 x, int b) { return 1000 + (int)x.n * 100 + b; }
    }
}

// Bound twins for the anonymous free functions above. Their C++ defaults are intentionally absent.
namespace t518bound
{
    inline int take2(cpptw::Twin first, cpptw::Twin second)
    { return first.value() + second.value(); }
    inline int f1(cpptw::Twin first, cpptw::Twin second)
    { return first.value() * 10 + second.value(); }
    inline int f2(cpptw::Twin first, int second)
    { return first.value() * 10 + second; }
    inline int f3(cpptw::Twin first, const cpptw::Twin& second)
    { return first.value() * 10 + second.value(); }
    inline int f5(cpptw::Twin first, cpptw::Twin second)
    { return first.value() * 10 + second.value(); }
    inline int g1(int first, int second) { return first * 10 + second; }
    inline int h3(int first) { return first; }
    inline int h3(long first, int second) { return (int)first * 10 + second; }
    template <class T> inline int tf(T first, int second) { return (int)first * 10 + second; }
}

// UNBSNAP: later-argument nonlocal writes into by-value C++ calls (legs 51861-51870).

namespace rv
{
    struct C
    {
        static int live;
        int v;
        explicit C(int x) : v(x) { ++live; }
        C(const C& other) : v(other.v) { ++live; }
        C(C&& other) noexcept : v(other.v) { ++live; }
        ~C() { --live; }
    };
    inline int C::live = 0;
    inline int rr(C value) { return value.v; }
    inline int rr_adlwrap(C value) { return value.v; }
    inline int liveC() { return C::live; }
    inline t418::Val g1{7};
    inline int pure() { return 2; }
    inline int wam() { *t418::aimed->p = 9; return 2; }
    namespace
    {
        inline int fcls(t418::Val v, int b, t418::Val z = t418::globalValue)
        { return v.value() * 1000 + b * 100 + z.value(); }
        inline int fv(t418::Val v, int b, ...)
        { return v.value() * 100 + b; }
        inline int fc2(t418::Val v, int b, t418::Val z = t418::Val(1))
        { return v.value() * 100 + b; }
        inline int f(t418::Val v, int b, int z = t418::stats())
        { return v.value() * 100 + b; }
        inline int f2(t418::Val v, int b)
        { return v.value() * 100 + b; }
    }
}

namespace adlwrap2
{
    struct H
    {
        static int ctor;
        static int copies;
        static int moves;
        static int dtors;
        static int alive;
        int value;
        explicit H(int x) : value(x) { ++ctor; ++alive; }
        H(const H& other) : value(other.value + 100) { ++copies; ++alive; }
        ~H() { ++dtors; --alive; }
        static void reset() { ctor = copies = moves = dtors = alive = 0; }
        friend int hf(H value) { return value.value; }
    };
    inline int H::ctor = 0;
    inline int H::copies = 0;
    inline int H::moves = 0;
    inline int H::dtors = 0;
    inline int H::alive = 0;
    inline void resetH() { H::reset(); }
    inline int hiddenPack(int value)
    {
        return value * 100000 + H::ctor * 10000 + H::copies * 1000
            + H::moves * 100 + H::dtors * 10 + H::alive;
    }

    struct N
    {
        int value;
        explicit N(int x) : value(x) {}
    };
    inline int nestedTarget(N value, int add) { return value.value * 1000 + add; }
    inline int nestedBody(N value, int add = 9) { return nestedTarget(value, 1) + add; }
}

namespace ad
{
    struct HFT
    {
        static int ctor;
        static int copies;
        static int moves;
        static int dtors;
        static int alive;
        static int calls;
        int value;
        explicit HFT(int x) : value(x) { ++ctor; ++alive; }
        HFT(const HFT& other) : value(other.value + 100) { ++copies; ++alive; }
        HFT(HFT&& other) noexcept : value(other.value + 10) { ++moves; ++alive; }
        ~HFT() { ++dtors; --alive; }
        static void reset()
        {
            ctor = copies = moves = dtors = alive = calls = 0;
        }
        template<class T> friend int hft(HFT value, T add)
        {
            ++calls;
            return value.value + static_cast<int>(add);
        }
    };
    inline int HFT::ctor = 0;
    inline int HFT::copies = 0;
    inline int HFT::moves = 0;
    inline int HFT::dtors = 0;
    inline int HFT::alive = 0;
    inline int HFT::calls = 0;
    inline void resetHft() { HFT::reset(); }
    inline int hftPack(int value)
    {
        return value * 100000 + HFT::calls * 10000 + HFT::ctor * 1000
            + HFT::copies * 100 + HFT::moves * 10 + HFT::dtors + HFT::alive * 10000000;
    }

    inline namespace v1
    {
        struct I
        {
            static int ctor;
            static int copies;
            static int dtors;
            static int alive;
            static int calls;
            int value;
            explicit I(int x) : value(x) { ++ctor; ++alive; }
            I(const I& other) : value(other.value + 100) { ++copies; ++alive; }
            ~I() { ++dtors; --alive; }
        };
        inline int I::ctor = 0;
        inline int I::copies = 0;
        inline int I::dtors = 0;
        inline int I::alive = 0;
        inline int I::calls = 0;
        inline int itake(I value) { ++I::calls; return value.value; }
    }
    inline void resetI()
    {
        I::ctor = I::copies = I::dtors = I::alive = I::calls = 0;
    }
    inline int iPack(int value)
    {
        return value * 100000 + I::calls * 10000 + I::ctor * 1000
            + I::copies * 100 + I::dtors + I::alive * 10;
    }
}

// ADLWRAP3 r2: non-trivial copy/move constructors with trivial destructors.
namespace ad3
{
    struct H
    {
        inline static int ctor = 0;
        inline static int copies = 0;
        inline static int moves = 0;
        inline static int calls = 0;
        inline static int qualifiedCalls = 0;
        int value;
        explicit H(int x) : value(x) { ++ctor; }
        H(const H& other) : value(other.value + 100) { ++copies; }
        H(H&& other) : value(other.value + 10) { ++moves; }
        template<class T> friend int hft(H value, T add)
        {
            ++calls;
            return value.value + static_cast<int>(add);
        }
    };
    inline void resetH()
    {
        H::ctor = H::copies = H::moves = H::calls = H::qualifiedCalls = 0;
    }
    inline int hPack(int value)
    {
        return value * 100000 + (H::calls + H::qualifiedCalls) * 10000
            + H::ctor * 1000 + H::copies * 100 + H::moves * 10;
    }
    inline int qtake(H value) { ++H::qualifiedCalls; return value.value; }

    // ADLMIX: mixed by-value call probes and exact copy/destruction counters.
    struct D
    {
        inline static int copies = 0;
        inline static int moves = 0;
        inline static int dtors = 0;
        inline static int live = 0;
        int value;
        explicit D(int x) : value(x) { ++live; }
        D(const D& other) : value(other.value + 100) { ++copies; ++live; }
        D(D&& other) : value(other.value + 10) { ++moves; ++live; }
        ~D() { ++dtors; --live; }
    };
    inline int mixCalls = 0;
    inline int mixdCalls = 0;
    inline int mix3Calls = 0;
    inline int methodCalls = 0;
    inline int mix(H a, H b) { ++mixCalls; return a.value * 1000 + b.value; }
    inline int adlMix(H a, H b) { ++mixCalls; return a.value * 1000 + b.value; }
    inline int mixd(H a, D b) { ++mixdCalls; return a.value * 1000 + b.value; }
    inline int adlMixd(H a, D b) { ++mixdCalls; return a.value * 1000 + b.value; }
    inline int mix3(int lead, H a, D b)
    {
        ++mix3Calls;
        return lead * 100000 + a.value * 1000 + b.value;
    }
    inline int adlMix3(int lead, H a, D b)
    {
        ++mix3Calls;
        return lead * 100000 + a.value * 1000 + b.value;
    }
    struct MixHost
    {
        int method(H a, D b)
        {
            ++methodCalls;
            return a.value * 1000 + b.value;
        }
    };
    inline void resetMixed()
    {
        H::ctor = H::copies = H::moves = H::calls = H::qualifiedCalls = 0;
        D::copies = D::moves = D::dtors = D::live = 0;
        mixCalls = mixdCalls = mix3Calls = methodCalls = 0;
    }
    inline int mixPack(int value)
    {
        return value * 1000 + H::copies * 100 + H::moves * 10 + mixCalls;
    }
    inline int mixdPack(int value)
    {
        return value * 1000 + H::copies * 100 + H::moves * 10
            + D::copies * 5 + D::moves * 3 + D::dtors * 2 + D::live + mixdCalls;
    }
    inline int mix3Pack(int value)
    {
        return value * 1000 + H::copies * 100 + H::moves * 10
            + D::copies * 5 + D::moves * 3 + D::dtors * 2 + D::live + mix3Calls;
    }
    inline int methodPack(int value)
    {
        return value * 1000 + H::copies * 100 + H::moves * 10
            + D::copies * 5 + D::moves * 3 + D::dtors * 2 + D::live + methodCalls;
    }

    inline namespace v1
    {
        struct I
        {
            inline static int ctor = 0;
            inline static int copies = 0;
            inline static int calls = 0;
            int value;
            explicit I(int x) : value(x) { ++ctor; }
            I(const I& other) : value(other.value + 100) { ++copies; }
        };
        inline void resetI() { I::ctor = I::copies = I::calls = 0; }
        inline int iPack(int value)
        {
            return value * 100000 + I::calls * 10000 + I::ctor * 1000 + I::copies * 100;
        }
        inline int itake(I value) { ++I::calls; return value.value; }
    }

    struct Reg { int value; };
    inline int regCalls = 0;
    inline int intCalls = 0;
    inline void resetReg() { regCalls = intCalls = 0; }
    inline int take(Reg value) { ++regCalls; return value.value + 100; }
    inline int take(int value) { ++intCalls; return value + 200; }
    inline int regPack(int value) { return value * 100 + regCalls * 10 + intCalls; }
}

// DIRORD: a by-value C++ class lvalue argument of a constructor is copied at its position, before a
// later argument runs (clang order). Events: ctor v, copy 10+v, move 20+v, dtor 30+v, T ctor 40, T dtor 41.
namespace dirord
{
    inline int events[32];
    inline int count = 0;
    inline int throwSecond = 0;
    inline int refternChoice = 0;
    inline int allocations = 0;
    inline int frees = 0;
    inline int live = 0;
    inline void record(int v) { events[count++] = v; }
    inline int size() { return count; }
    inline int at(int i) { return events[i]; }
    inline void reset(int shouldThrow)
    {
        count = 0;
        throwSecond = shouldThrow;
        allocations = 0;
        frees = 0;
    }
    struct C
    {
        int v;
        explicit C(int x) : v(x) { if (x == 2 && throwSecond) throw 2; ++live; record(x); }
        C(const C& other) : v(other.v) { ++live; record(10 + v); }
        C(C&& other) noexcept : v(other.v) { ++live; record(20 + v); }
        ~C() { --live; record(30 + v); }
    };
    struct T
    {
        T(C first, C second) { record(40); }
        ~T() { record(41); }
        static void* operator new(unsigned long n) { ++allocations; return ::operator new(n); }
        static void operator delete(void* p) noexcept { ++frees; ::operator delete(p); }
    };
    struct Host { C s; Host() : s(1) {} };
    // REFMEM3: by-value first, reference second - braced elements still run left to right.
    struct TRR { TRR(C first, const C& second) { record(42); } ~TRR() { record(43); } };
    // A nested construction whose arguments are class-returning calls (T2 44/45).
    inline C mk(int v) { return C(v); }
    struct T2 { T2(T inner, C last) { record(44); } ~T2() { record(45); } };
    // REFMEM3: a reference-member aggregate builds its by-value class member in place. CT copies
    // throw when throwSecond == 3 (ctor 50+v, copy 60+v, dtor 70+v).
    struct AR { const C& r; C m; };
    struct CT
    {
        int v;
        explicit CT(int x) : v(x) { ++live; record(50 + x); }
        CT(const CT& other) : v(other.v) { if (throwSecond == 3) throw 3; ++live; record(60 + v); }
        ~CT() { --live; record(70 + v); }
    };
    struct ART { const C& r; CT m; };
    struct ARC { const C& r; C m; };
    struct ARR { const C& r1; const C& r2; C m; };
    struct RRA { C&& r; C m; };
    struct DerivedC : C
    {
        explicit DerivedC(int x) : C(x) { record(200 + x); }
        ~DerivedC() { record(230 + v); }
    };
    // REFTERN: a member subobject past padding; the temp is the whole H (dtor 80, member 33).
    struct RH
    {
        long pad;
        C c;
        explicit RH(int x) : pad(123), c(x) {}
        ~RH() { record(80); }
    };
    inline int pick(const C& value) { record(60); return value.v + 600; }
    inline int pick(C&& value) { record(61); return value.v + 610; }
    inline int pickRvalueRef(const RRA& value)
    {
        return pick(static_cast<C&&>(value.r));
    }
    inline C global(1);
    // BRACEORD: braced elements run left to right - a class lvalue element is copied before a
    // later element's call runs (T3 46/47, g 90, side 92, bump 94 writes v += 3).
    struct T3
    {
        int sum;
        T3(C first, int x, C second) : sum(first.v * 100 + x * 10 + second.v) { record(46); }
        ~T3() { record(47); }
    };
    struct AC3 { C a; int x; C b; };
    struct AC4 { C a; int x; C b; C c; };
    struct ARV { const C& r; C a; int x; C b; };
    inline int g() { record(90); return 2; }
    inline int side() { record(92); return 1; }
    inline int bump(C& c) { c.v += 3; record(94); return 0; }
    // REFPARAM: a copy-only class (no move ctor): `move s` copies at its position.
    struct CO
    {
        int v;
        explicit CO(int x) : v(x) { ++live; record(x); }
        CO(const CO& other) : v(other.v) { ++live; record(10 + v); }
        ~CO() { --live; record(30 + v); }
    };
    inline int bumpCO(CO& c) { c.v += 3; record(94); return 0; }
    struct TCO
    {
        int sum;
        TCO(CO first, int x, C second) : sum(first.v * 100 + x * 10 + second.v) { record(46); }
        ~TCO() { record(47); }
    };
    // REFPARAM: a deleted move ctor still wins for `move s`: no copy fallback at its position.
    struct DMO
    {
        int v;
        explicit DMO(int x) : v(x) { ++live; record(x); }
        DMO(const DMO& other) : v(other.v) { ++live; record(10 + v); }
        DMO(DMO&&) = delete;
        ~DMO() { --live; record(30 + v); }
    };
    inline int bumpDMO(DMO& c) { c.v += 3; record(94); return 0; }
    struct TDMO
    {
        int sum;
        TDMO(DMO first, int x, C second) : sum(first.v * 100 + x * 10 + second.v) { record(46); }
        ~TDMO() { record(47); }
    };
    using Callback = int (*)();
    inline int guard(Callback fn)
    {
        try { return fn(); } catch (...) { return -1; }
    }
}

// REFCALL: a call argument `move u` moves at its position, a C++ global (or a by-value field
// path on one) is read in a brace in order, and `&h` of a local is a fixed address for a captured
// call (ctor v, copy 10+v, move 20+v, dtor 30+v, bump 94 writes v += 3, side 92).
namespace refcall
{
    inline int events[32];
    inline int count = 0;
    inline int throwSecond = 0;
    inline int live = 0;
    inline void record(int v) { if (count < 32) events[count++] = v; }
    inline void reset(int shouldThrow) { count = 0; throwSecond = shouldThrow; }
    struct C
    {
        int v;
        explicit C(int x) : v(x) { if (x == 2 && throwSecond) throw 2; ++live; record(x); }
        C(const C& other) : v(other.v) { ++live; record(10 + v); }
        C(C&& other) noexcept : v(other.v) { ++live; record(20 + v); }
        ~C() { --live; record(30 + v); }
    };
    struct CO
    {
        int v;
        explicit CO(int x) : v(x) { ++live; record(x); }
        CO(const CO& other) : v(other.v) { ++live; record(10 + v); }
        ~CO() { --live; record(30 + v); }
    };
    struct Host { C s; Host() : s(1) {} };
    struct T3
    {
        int sum;
        T3(C first, int x, C second) : sum(first.v * 100 + x * 10 + second.v) { record(46); }
        ~T3() { record(47); }
    };
    struct AC4 { C a; int x; C b; C c; };
    inline int side() { record(92); return 1; }
    inline int bump(C& c) { c.v += 3; record(94); return 0; }
    inline int bumpCO(CO& c) { c.v += 3; record(94); return 0; }
    inline int bumpHost(Host* h) { h->s.v += 3; record(94); return 0; }
    inline int take(C first, int x, C second) { return first.v * 100 + x * 10 + second.v; }
    inline int takeCO(CO first, int x, C second) { return first.v * 100 + x * 10 + second.v; }
    struct M { int k = 0; int take(C first, int x, C second) { return first.v * 100 + x * 10 + second.v + k; } };
    inline C gs(5);
    inline Host gh;
    using Callback = int (*)();
    inline int guard(Callback fn)
    {
        try { return fn(); } catch (...) { return -1; }
    }
}

// CXXCALL: a thread_local C++ global initializes on first use; `move u` into a base-class, a
// converting-constructor or an operator<< by-value parameter moves at its position.
namespace cxxcall
{
    inline int events[32];
    inline int count = 0;
    inline int throwSecond = 0;
    inline int live = 0;
    inline void record(int v) { if (count < 32) events[count++] = v; }
    inline void reset(int shouldThrow) { count = 0; throwSecond = shouldThrow; }
    struct C
    {
        int v;
        explicit C(int x) : v(x) { if (x == 2 && throwSecond) throw 2; ++live; record(x); }
        C(const C& other) : v(other.v) { ++live; record(10 + v); }
        C(C&& other) noexcept : v(other.v) { ++live; record(20 + v); }
        ~C() { --live; record(30 + v); }
    };
    struct CO
    {
        int v;
        explicit CO(int x) : v(x) { ++live; record(x); }
        CO(const CO& other) : v(other.v) { ++live; record(10 + v); }
        ~CO() { --live; record(30 + v); }
    };
    struct CD : C { explicit CD(int x) : C(x) {} };
    struct COD : CO { explicit COD(int x) : CO(x) {} };
    struct W
    {
        int v;
        W(C&& c) : v(c.v) { ++live; record(90); }
        W(const C& c) : v(c.v) { ++live; record(89); }
        ~W() { --live; record(88); }
    };
    struct T3
    {
        int sum;
        T3(C first, int x, C second) : sum(first.v * 100 + x * 10 + second.v) { record(46); }
        ~T3() { record(47); }
    };
    struct WC
    {
        int v;
        WC(const C& c) : v(c.v) { ++live; record(89); }
        ~WC() { --live; record(88); }
    };
    struct TT { int v; TT(C&& c) : v(c.v) { record(92); } };
    struct TTC { int v; TTC(C&& c) : v(c.v) { record(97); } TTC(const TTC& o) : v(o.v) { record(98); } };
    struct TTD { int v; TTD(C&& c) : v(c.v) { record(96); } TTD(const TTD&) = delete; };
    struct M { int take(C first, int x, C second) { return first.v * 100 + x * 10 + second.v; } };
    inline int bump(C& c) { c.v += 3; record(94); return 0; }
    inline int bumpCO(CO& c) { c.v += 3; record(94); return 0; }
    inline int take(C first, int x, C second) { return first.v * 100 + x * 10 + second.v; }
    inline int takeCO(CO first, int x, C second) { return first.v * 100 + x * 10 + second.v; }
    inline int takeW(W first, int x, C second) { return first.v * 100 + x * 10 + second.v; }
    inline int takeWC(WC first, int x, C second) { return first.v * 100 + x * 10 + second.v; }
    inline int takeTT(TT first, int x, C second) { return first.v * 100 + x * 10 + second.v; }
    inline int takeTTC(TTC first, int x, C second) { return first.v * 100 + x * 10 + second.v; }
    inline int takeTTD(TTD first, int x, C second) { return first.v * 100 + x * 10 + second.v; }
    inline int operator<<(C a, int x) { return a.v * 10 + x; }
    // CXXCALL2: a class with operator int (93), a by-value converting target refused at
    // registration beside an int overload, a member operator<<, and function templates.
    struct CI
    {
        int v;
        explicit CI(int x) : v(x) { ++live; record(x); }
        CI(const CI& other) : v(other.v) { ++live; record(10 + v); }
        CI(CI&& other) noexcept : v(other.v) { ++live; record(20 + v); }
        ~CI() { --live; record(30 + v); }
        operator int() const { record(93); if (throwSecond == 2) throw 7; return v; }
    };
    struct WI
    {
        int v;
        WI(CI&& c) : v(c.v) { if (throwSecond == 2) throw 8; ++live; record(90); }
        WI(const CI& c) : v(c.v) { ++live; record(89); }
        ~WI() { --live; record(88); }
    };
    inline int bumpCI(CI& c) { c.v += 3; record(94); return 0; }
    inline int takeO(WI first, int x, CI second) { return first.v * 100 + x * 10 + second.v; }
    inline int takeO(int first, int x, int second) { return 7; }
    inline int takeA(WI first, int x, int second) { return first.v * 100 + x * 10 + second; }
    inline int takeA(int first, int x, int second) { return 7; }
    inline int takeI(int first, int x, C second) { return first * 100 + x * 10 + second.v; }
    inline int takeN(WI first, int* x) { return 1000; }
    inline int takeN(int first, int x) { return first * 100 + x * 10; }
    inline int takeF(WI first, int* x) { return 1000; }
    inline int takeF(int first, float x) { return first * 100 + (int)x * 10; }
    inline int takeR(WI first, int x) { return 1000 + first.v * 100 + x * 10; }
    inline int takeR(const CI& first, int x) { return first.v * 100 + x * 10; }
    template <class T> int ttWI(WI first, T x, C second) { return first.v * 100 + x * 10 + second.v; }
    // CXXCALL3: a template beside a non-template sibling is ranked by clang; the pick obeys CFlat's call rules.
    inline int takeK(int first, int x) { return first * 100 + x * 10; }
    template <class T> int takeK(T* first, int x) { return 1; }
    inline int takeKR(const C& first, int x) { return first.v * 100 + x * 10; }
    template <class T> int takeKR(T* first, int x) { return 1; }
    struct KM
    {
        int k(int first, int x) { return first * 100 + x * 10; }
        template <class T> int k(T* first, int x) { return 1; }
    };
    // CXXCALL3: a conversion operator returning a scalar reference into another scalar type.
    struct CR
    {
        int v;
        explicit CR(int x) : v(x) { ++live; record(x); }
        CR(const CR& other) : v(other.v) { ++live; record(10 + v); }
        CR(CR&& other) noexcept : v(other.v) { ++live; record(20 + v); }
        ~CR() { --live; record(30 + v); }
        operator const int&() const { record(93); return v; }
    };
    struct CRD
    {
        double v;
        explicit CRD(double x) : v(x) {}
        operator const double&() const { return v; }
    };
    inline int bumpCR(CR& c) { c.v += 3; record(94); return 0; }
    inline int takeID(double first, int x, C second) { return (int)first * 100 + x * 10 + second.v; }
    inline int takeIC(char first) { return (int)first * 10; }
    inline int takeIL(long long first) { return (int)first * 10; }
    inline int takeIInt(int first) { return first * 10; }
    // CXXCALL4: a lone function template, explicit template arguments, a static member template sibling.
    template <class T> int lone1(T a, int x) { return (int)(a * 100) + x; }
    template <class T> int loneB(T a, bool x) { return (int)a * 100 + (x ? 1 : 2); }
    template <class T> int loneX(T x) { return (int)(x * 1000) + 3; }
    inline int loneXS(int* p) { return 1; }
    template <class T> int loneXS(T x) { return (int)(x * 1000) + 3; }
    template <class T> int loneCR(const T& c) { return c.v * 1000 + 4; }
    struct KS
    {
        static int s(int first, int x) { return first * 100 + x * 10; }
        template <class T> static int s(T* first, int x) { return 1; }
        template <class T> int mc(T a, int x) const { return (int)(a * 100) + x; }
    };
    // CXXCALL4: reference, enum and pointer conversion results into scalar parameters.
    enum CE4 { CE4A = 3 };
    struct CD4 { double v; explicit CD4(double x) : v(x) {} operator const double&() const { return v; } };
    struct CE4R { CE4 v; explicit CE4R(CE4 x) : v(x) {} operator const CE4&() const { return v; } };
    struct CP4 { int* p; explicit CP4(int* x) : p(x) {} operator int* const&() const { return p; } };
    struct CA4
    {
        int v;
        explicit CA4(int x) : v(x) {}
        operator int() const { return v; }
        operator int*() const { return nullptr; }
    };
    inline int takeDR(const double& x) { return (int)(x * 10); }
    inline int takeDV(double x) { return (int)(x * 10); }
    inline int takeB4(bool x) { return x ? 10 : 20; }
    inline int takeQ(double x) { return 1; }
    inline int takeQ(const double& x) { return 2; }
    // CXXCALL4 r1: the `const double&` binds the operator's referent (clang: writes show through).
    inline int takeDRMut(const double& r, CD4& c) { c.v = 9.0; return (int)(r * 10); }
    inline int takeDRAddr(const double& r, const CD4& c) { return &r == &c.v ? 1 : 0; }
    enum CE4B { CE4BA = 3 };
    struct CE4V { explicit CE4V(int) {} operator CE4() const { return CE4A; } };
    inline int takeE4B(CE4B x) { return (int)x; }
    template <class T> struct Id4 { using type = T; };
    template <class T> int ndc4(T a, typename Id4<T>::type b) { return (int)a * 10 + (int)b; }
    template <class T> int ar4(T a, int b) { return (int)(a * 10) + b; }
    template <class T, class U> int ar4(T a, U b, int c) { return 1; }
    // CXXCALL5: same-arity templates; only the picked one's deduced parameters skip the narrowing check.
    template <class T> int fs5(T a, int b) { return (int)(a * 10) + b; }
    template <class T> int fs5(T a, T* b) { return 7; }
    template <class T> int fz5(T a, int b) { return (int)(a * 10) + b; }
    template <class T> int fz5(T a, T b) { return 7; }
    struct MT5
    {
        template <class T> int m(T a, int b) { return (int)(a * 10) + b; }
        template <class T> int m(T a, T* b) { return 7; }
        template <class T> static int st(T a, int b) { return (int)(a * 10) + b + 100; }
        template <class T> static int st(T a, T* b) { return 8; }
    };
    // CXXCALL5: a pack before the last parameter is non-deduced (empty without explicit arguments).
    template <class... Ts> int fp5(Ts... a, int b) { return b + (int)sizeof...(Ts) * 100; }
    // CXXCALL5: reference conversion results into `const E&` and into non-const `T&` parameters.
    enum E5 { E5Zero = 0, E5Three = 3 };
    enum class SE5 { A = 1, B = 4 };
    struct CE5 { E5 e; explicit CE5(int) : e(E5Three) {} operator const E5&() const { return e; } };
    struct CEm5 { E5 e; explicit CEm5(int) : e(E5Three) {} operator E5&() { return e; } };
    struct CSE5 { SE5 s; explicit CSE5(int) : s(SE5::B) {} operator const SE5&() const { return s; } };
    struct CDM5 { double v; explicit CDM5(double x) : v(x) {} operator double&() { return v; } };
    struct CDC5 { double v; explicit CDC5(double x) : v(x) {} operator const double&() const { return v; } };
    struct CDP5 { double v; explicit CDP5(double x) : v(x) {} operator double*() { return &v; } };
    struct CDMC5
    {
        double v;
        explicit CDMC5(double x) : v(x) {}
        operator double&() { return v; }
        operator const double&() const { return v; }
    };
    struct CIV5 { int v; explicit CIV5(int x) : v(x) {} operator int() const { return v; } };
    inline int takeER5(const E5& r, CE5& c) { c.e = E5Zero; return (int)r * 10 + (&r == &c.e ? 1 : 0); }
    inline int takeEmut5(E5& r, CEm5& c) { r = E5Zero; return c.e == E5Zero ? 5 : 6; }
    inline int takeSE5(const SE5& r, CSE5& c) { c.s = SE5::A; return (int)r * 10 + (&r == &c.s ? 1 : 0); }
    inline int crE5(const E5& r) { return (int)r; }
    inline int wr5(double& d) { d = 7.5; return 1; }
    inline int wrAddr5(double& d, CDM5& c) { return &d == &c.v ? 1 : 0; }
    inline int ovm5(double) { return 1; }
    inline int ovm5(double&) { return 2; }
    inline int ovc5(int&) { return 1; }
    inline int ovc5(double&) { return 2; }
    // CXXCALL5 r1: a const object reaches only `operator const double&() const`; through one
    // conversion function `double&` beats `const double&` (3.2.6).
    inline const CDMC5& gcmc5() { static CDMC5 c(1.0); return c; }
    inline int ovcr5(const double&) { return 1; }
    inline int ovcr5(double&) { return 2; }
    // CXXCALL6: a by-value enum takes only a conversion to that enum; explicitly specified pack
    // elements are not deduced; `double` vs `double&` tie on a mutable lvalue; `operator T&()`.
    struct CEV6 { E5 e; explicit CEV6(int) : e(E5Three) {} operator E5() const { return e; } };
    struct CDV6 { double v; explicit CDV6(double x) : v(x) {} operator double() const { return v; } };
    inline int takeEV6(E5 x) { return (int)x; }
    inline int takeEo6(E5) { return 1; }
    inline int takeEo6(long) { return 2; }
    template <class... Ts> int fp6(Ts... a, int b) { return b + (int)sizeof...(Ts) * 100; }
    template <class... Ts> int ft6(int b, Ts... a) { return b + (int)sizeof...(Ts) * 100; }
    inline const double& gcd6() { static double d = 2.0; return d; }
    struct CT6 { double v; explicit CT6(double x) : v(x) {} template <class T> operator T&() { return (T&)v; } };
    inline int ctAddr6(double& d, CT6& c) { return &d == &c.v ? 1 : 0; }
    // CXXCALL7: `operator E()` beats its own promotion to an `int` sibling; a temporary receiver converts
    // through a conversion template; a const scalar binds no non-const reference.
    inline int takeEi7(E5) { return 1; }
    inline int takeEi7(int) { return 2; }
    struct CE7 { E5 e; explicit CE7(int) : e(E5Three) {} operator const E5&() const { return e; } };
    struct CEI7 { explicit CEI7(int) {} operator E5() const { return E5Three; } operator int() const { return 7; } };
    struct M7
    {
        int takeEm7(E5) { return 1; }
        int takeEm7(int) { return 2; }
        int wrm7(double& x) { x = 7.5; return 3; }
    };
    inline int dtors7 = 0;
    struct CTD7
    {
        double v;
        explicit CTD7(double x) : v(x) {}
        CTD7(const CTD7& o) : v(o.v) {}
        ~CTD7() { ++dtors7; }
        template <class T> operator T&() { return (T&)v; }
    };
    inline CTD7 mkCTD7() { return CTD7(4.0); }
    inline CT6 mkCT7() { return CT6(4.0); }
    struct CTL7 { double v; explicit CTL7(double x) : v(x) {} template <class T> operator T&() & { return (T&)v; } };
    inline CTL7 mkCTL7() { return CTL7(4.0); }
    inline int crD7(const double& d) { return (int)(d * 10); }
    inline int byD7(double d) { return (int)(d * 10); }
    inline int wri7(int& i) { i = 9; return 1; }
    inline const int& gci7() { static int i = 2; return i; }
    inline int wrE7(E5& e) { e = E5Three; return 1; }
    inline const E5& gcE7() { static E5 e = E5Zero; return e; }
    template <class T> int tw7(T& x) { return (int)sizeof(T) + 100; }
    struct In7 { int x; const int k = 5; };
    struct Mut7 { int v; mutable int m; mutable In7 s; mutable int a[2]; };
    inline Mut7& gmut7r() { static Mut7 o{1, 2, {3}, {4, 5}}; return o; }
    inline const Mut7& gmut7() { return gmut7r(); }
    inline int ovr7(int&) { return 1; }
    inline int ovr7(const int&) { return 2; }
    struct CtorMut { int value; CtorMut(int& x) : value(x) {} };
    struct CtorConstRef { int value; CtorConstRef(const int& x) : value(10 + x) {} };
    struct CtorValue { int value; CtorValue(int x) : value(20 + x) {} };
    struct CtorForward { int value; template <class T> CtorForward(T& x) : value(30 + (int)x) {} };
    struct CtorOver { int value; CtorOver(int& x) : value(40 + x) {} CtorOver(const int& x) : value(50 + x) {} };
    enum CtorE { CtorEOne = 1, CtorESix = 6 };
    // CONSTKO: `int&` beside a by-value or `const E&` sibling; the `int&` one writes through its source.
    struct CtorOverDouble { int value; CtorOverDouble(int& x) : value(40 + x) { x = 99; } CtorOverDouble(double d) : value(20 + (int)d) {} };
    struct CtorOverEnum { int value; CtorOverEnum(CtorE& x) : value(40 + (int)x) {} CtorOverEnum(const CtorE& x) : value(50 + (int)x) {} };
    // CONSTENUM r2: aggregates (no constructor) a scalar field init `{f = v}` brace-elides into.
    struct CtorAggInt { int value; };
    struct CtorAggPair { int a; int b; };
    struct CtorAggNest { CtorAggInt inner; int z; };
    struct CtorAggBase : CtorAggInt { int w; };
    struct CtorAggDouble { double d; };
    struct CtorAggChar { char c; };
    inline int ctorAggCtorCount = 0, ctorAggDtorCount = 0;
    struct CtorAggCounted
    {
        int v;
        CtorAggCounted(int x) : v(x) { ++ctorAggCtorCount; }
        CtorAggCounted(const CtorAggCounted& o) : v(o.v) { ++ctorAggCtorCount; }
        ~CtorAggCounted() { ++ctorAggDtorCount; }
    };
    struct CtorAggOwner { CtorAggCounted dc; int k; };
    inline CtorAggOwner ctorAggOwner() { return CtorAggOwner{ CtorAggCounted(1), 0 }; }
    inline int ctorAggCtors() { return ctorAggCtorCount; }
    inline int ctorAggDtors() { return ctorAggDtorCount; }
    struct CtorAggFloat { float f; };
    struct CtorAggDefCounted
    {
        int v;
        CtorAggDefCounted() : v(-1) { ++ctorAggCtorCount; }
        CtorAggDefCounted(int x) : v(x) { ++ctorAggCtorCount; }
        CtorAggDefCounted(const CtorAggDefCounted& o) : v(o.v) { ++ctorAggCtorCount; }
        ~CtorAggDefCounted() { ++ctorAggDtorCount; }
    };
    struct CtorAggDefOwner { CtorAggDefCounted dc; int k; };
    struct CtorAggArrayAge { CtorAggDefCounted dd; int k; };
    struct CtorEnumMut { int value; CtorEnumMut(CtorE& x) : value((int)x) {} };
    struct CtorClassObj { int value; };
    inline const CtorClassObj& ctorConstObject() { static CtorClassObj value{6}; return value; }
    inline CtorClassObj& ctorMutableObject() { static CtorClassObj value{6}; return value; }
    struct CtorClassMut { int value; CtorClassMut(CtorClassObj& x) : value(x.value) {} };
    struct CtorClassConstRef { int value; CtorClassConstRef(const CtorClassObj& x) : value(80 + x.value) {} };
    struct CtorClassOver
    {
        int value;
        CtorClassOver(CtorClassObj& x) : value(90 + x.value) {}
        CtorClassOver(const CtorClassObj& x) : value(100 + x.value) {}
    };
    struct CtorClassForward
    {
        int value;
        template <class T> CtorClassForward(T& x) : value(110 + x.value) {}
    };
    struct CtorMut2 { int value; CtorMut2(int a, int& b) : value(a + b) {} };
    struct CtorAgg { int& ref; };
    inline int CtorAggGlobal = 6;
    struct MO
    {
        int v;
        explicit MO(int x) : v(x) { ++live; record(x); }
        MO(const MO& other) : v(other.v) { ++live; record(10 + v); }
        MO(MO&& other) noexcept : v(other.v) { other.v = 0; ++live; record(20 + v); }
        ~MO() { --live; record(30 + v); }
        int operator<<(int x) { return v * 10 + x; }
        int operator>>(int x) const { return v * 10 + x + 1000; }
    };
    inline int bumpMO(MO& c) { c.v += 3; record(94); return 0; }
    template <class T> int tt(T first, int x, C second) { return first.v * 100 + x * 10 + second.v; }
    template <class T> int ttW(W first, T x, C second) { return first.v * 100 + x * 10 + second.v; }
    inline thread_local C tg(6);
    using Callback = int (*)();
    inline int guard(Callback fn)
    {
        try { return fn(); } catch (...) { return -1; }
    }
}

// BVPARAM2: by-value wrapper parameters keep direct-construction temporaries alive to the full-expression end.
namespace bvparam2
{
    inline int events[32];
    inline int count = 0;
    inline int liveObjects = 0;
    inline int GA[4] = { 2, 3, 4, 5 };
    inline int* p = GA;
    inline void reset() { count = 0; }
    inline void record(int value) { events[count++] = value; }
    inline int size() { return count; }
    inline int at(int index) { return events[index]; }
    inline int live() { return liveObjects; }
    struct C
    {
        int value;
        explicit C(int x) : value(x) { ++liveObjects; record(x); }
        C(const C& other) : value(other.value) { ++liveObjects; record(10 + value); }
        C(C&& other) noexcept : value(other.value) { ++liveObjects; record(20 + value); }
        ~C() { --liveObjects; record(30 + value); }
    };
    inline int g() { record(70); return 2; }
    inline int one(C value) { record(50); return value.value; }
    // REFMEM3: a by-value parameter whose constructor takes a MUTABLE reference.
    struct R
    {
        int v;
        R(int& x) : v(x) { x += 100; ++liveObjects; record(300 + v); }
        R(const R& other) : v(other.v) { ++liveObjects; record(310); }
        R(R&& other) noexcept : v(other.v) { ++liveObjects; record(320); }
        ~R() { --liveObjects; record(330); }
    };
    inline int oneR(R value) { record(54); return value.v; }
    // REFMEM4: lvalue paths bound by R's mutable reference - C++ global, element, field.
    inline int gR = 7;
    inline int gRArr[3] = { 7, 8, 9 };
    struct RField { int f; int arr[2]; };
    struct CBox { C c; };
    struct RC
    {
        int v;
        RC(C& c) : v(c.value) { c.value += 100; ++liveObjects; record(400 + v); }
        RC(const RC& other) : v(other.v) { ++liveObjects; record(410); }
        ~RC() { --liveObjects; record(430); }
    };
    inline int oneRC(RC value) { record(56); return value.v; }
    inline int cref2(const C& first, const C& second)
    { record(60); return first.value * 10 + second.value; }
    template <class T> inline int templateOne(T value) { record(52); return value.value; }
    struct Host
    {
        int memberOne(C value) { record(51); return value.value; }
        int memberR(R value) { record(55); return value.v; }
        template <class T> int memberTemplateOne(T value) { record(53); return value.value; }
    };
    struct Add { int value; };
    inline Add addA{1};
    inline Add addB{1};
    inline int operator+(Add first, Add second)
    {
        record(80);
        return first.value + second.value;
    }
}

// CALLPAR: overloads that disagree at a `?:` slot, template-only sets, and ADL targets.
namespace callpar
{
    inline int comp(cpptw::Twin a) { return 10 + a.value(); }
    inline int comp(t418::Val a) { return 20 + a.value(); }
    inline int convc(t418::Val a) { return 30 + a.value(); }
    inline int convc(t418::Conv a) { return 40 + a.field; }
    // `{}` into a scalar or pointer overload beside class ones is not ambiguous: clang picks int / nullptr.
    inline int g(int i) { return 30 + i; }
    inline int g(cpptw::Twin a) { return 40 + a.value(); }
    inline int g(t418::Val a) { return 50 + a.value(); }
    inline int h(t418::Val* p) { return p ? 61 : 60; }
    inline int h(cpptw::Twin) { return 70; }
    inline int h(t418::Val) { return 80; }
    template <class T> int ftpl(T a) { return 50 + a.value(); }
    template <class T> int fcr(const T& a) { return 60 + a.value(); }
    struct Host
    {
        template <class T> int tpl(T a) { return 70 + a.value(); }
        template <class T> int fw(T&& a) { return 80 + a.value(); }
    };
    namespace adl
    {
        struct A { int v = 5; };
        inline int adlf(A a) { return a.v + 1; }
        inline int adlr(const A& a) { return a.v + 2; }
        template <class T> int adlt(T, A b) { return b.v + 3; }
    }
}

// CALLRES: ADL targets beside a visible CFlat overload of the same name (one candidate set, ranked by clang).
namespace cpptw
{
    inline int callres_take(Twin value) { return value.value(); }
    inline int callres_after(Twin value) { return value.value(); }
    inline int callres_bool(Twin value) { return value.value(); }
    inline int callres_ptr(Twin value) { return value.value(); }
    inline int callres_def(Twin value) { return value.value(); }
    inline int callres_take2(Twin first, Twin second) { return first.value() + second.value(); }
    inline int callres_gen(const Twin& value) { return value.value(); }
    template <class T> int callres_tpl(T, Twin b) { return 30 + b.value(); }
    template <class T> int callres_tplx(T, Twin b) { return 30 + b.value(); }
    inline int callres_exact(Twin value) { return value.value(); }
    inline int callres_cref(const Twin& value) { return value.value(); }
    inline int callres_en(Twin, int) { return 2; }
    template <class T> int callres_gs(T) { return 2; }
    template <class T> int callres_g1(T) { return 2; }
    template <class T> int callres_gd(const T&) { return 2; }
}
